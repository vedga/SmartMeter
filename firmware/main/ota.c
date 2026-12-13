#include "ota.h"

#include "app_config.h"
#include "ota_file_parser.h"
#include "status_led.h"

#include "esp_check.h"
#include "esp_rtc_time.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "ezbee/zcl/cluster/ota_upgrade.h"

static const char *TAG = "ota";

static const esp_partition_t    *s_ota_partition;
static esp_zb_ota_file_parser_t *s_ota_file_parser;
static esp_ota_handle_t          s_ota_handle;
static uint32_t                  s_ota_image_size;
static uint32_t                  s_ota_last_pct;

/* The deep-sleep wake cycle asks this before entering deep sleep: while an
 * OTA image is being downloaded the device must stay awake (the parser state
 * lives in RAM and would be lost on every sleep). */
static bool s_hold_awake;

/** How often the cycle asks for a new image. 60 s keeps the bench OTA test
 *  immediate; a production value (hours) trades OTA latency for energy (the
 *  query costs one extra awake second only when it is due). */
#define OTA_QUERY_PERIOD_S 60

/** RTC memory: the throttle spans deep sleep. */
static RTC_DATA_ATTR int64_t s_last_query_us;

void ota_reset(void)
{
    /* Cold start (power-on, RESET, an OTA reboot): the RTC throttle may hold
     * garbage from a previous firmware with a different RTC layout (task 26
     * fix) - with a garbage "last query" timestamp the device would never
     * poll for a new image. */
    s_last_query_us = 0;
}

bool ota_poll_upgrade(void)
{
    const int64_t now = esp_rtc_get_time_us();
    if (s_last_query_us != 0 &&
        now - s_last_query_us < (int64_t)OTA_QUERY_PERIOD_S * 1000000) {
        return false;
    }
    s_last_query_us = now;

    ezb_zcl_ota_upgrade_query_next_image_req_cmd_t req = {
        .cmd_ctrl = {
            .dst_addr        = EZB_ADDRESS_SHORT(0x0000),
            .dst_ep          = 1,
            .src_ep          = VEDGA_EP_METER1,
            .dis_default_rsp = true,
        },
        .payload = {
            .fc           = 0,
            .manuf_code   = VEDGA_MANUFACTURER_CODE,
            .image_type   = VEDGA_OTA_IMAGE_TYPE,
            .file_version = VEDGA_OTA_FILE_VERSION,
            .hw_version   = VEDGA_HW_VERSION,
        },
    };
    const ezb_err_t err = ezb_zcl_ota_upgrade_query_next_image_cmd_req(&req);
    ESP_LOGI(TAG, "query next image: manuf=0x%04x type=0x%04x version=0x%08lx -> %d",
             VEDGA_MANUFACTURER_CODE, VEDGA_OTA_IMAGE_TYPE,
             (unsigned long)VEDGA_OTA_FILE_VERSION, (int)err);
    return err == EZB_ERR_NONE;
}

void ota_hold_awake(bool hold)
{
    if (hold == s_hold_awake) {
        return;
    }
    s_hold_awake = hold;
    if (hold) {
        ESP_LOGW(TAG, "OTA download: staying awake");
    } else {
        ESP_LOGI(TAG, "OTA download finished: deep sleep allowed again");
    }
}

bool ota_is_holding_awake(void)
{
    return s_hold_awake;
}

void ota_setup(uint8_t ep_id)
{
    /* 223 bytes keeps a full Zigbee frame under the default MTU. */
    ezb_zcl_ota_upgrade_set_download_block_size(ep_id, 223);
    /* Be tolerant to network outages during download: up to 60 retries x 5 s
     * (5 minutes) without a block before aborting, while a single lost block
     * is re-requested quickly (5 s). */
    ezb_zcl_ota_upgrade_set_download_retry(ep_id, 60, 5000);
}

static void ota_progress_handler(ezb_zcl_ota_upgrade_client_progress_message_t *message)
{
    esp_err_t ret = ESP_OK;

    switch (message->in.progress) {
    case EZB_ZCL_OTA_UPGRADE_PROGRESS_START:
        ESP_LOGI(TAG, "start: manuf=0x%04x image=0x%04x version=0x%08lx size=%lu", message->in.start.manuf_code,
                 message->in.start.image_type, (unsigned long)message->in.start.file_version,
                 (unsigned long)message->in.start.image_size);
        status_led_set_mode(LED_MODE_OTA_RECEIVING);

        s_ota_image_size = message->in.start.image_size;
        s_ota_last_pct   = 0;

        /* A previous attempt may have left an open handle/parser behind. */
        if (s_ota_handle) {
            esp_ota_abort(s_ota_handle);
            s_ota_handle = 0;
        }
        if (s_ota_file_parser) {
            esp_zb_free_ota_file_parser(s_ota_file_parser);
            s_ota_file_parser = NULL;
        }

        s_ota_partition = esp_ota_get_next_update_partition(NULL);
        ESP_GOTO_ON_FALSE(s_ota_partition, ESP_ERR_NOT_FOUND, exit, TAG, "No OTA partition found");
        ESP_GOTO_ON_FALSE(s_ota_image_size <= s_ota_partition->size, ESP_ERR_INVALID_SIZE, exit, TAG,
                          "OTA image (%lu) exceeds partition (%lu)", (unsigned long)s_ota_image_size,
                          (unsigned long)s_ota_partition->size);

        s_ota_file_parser = esp_zb_create_ota_file_parser(message->in.start.image_size);
        ESP_GOTO_ON_FALSE(s_ota_file_parser, ESP_ERR_NO_MEM, exit, TAG, "Failed to create OTA parser");
        ret = esp_ota_begin(s_ota_partition, 0, &s_ota_handle);
        ESP_GOTO_ON_ERROR(ret, exit, TAG, "Failed to start OTA: %s", esp_err_to_name(ret));

        /* The wake cycle must not enter deep sleep during the download. */
        ota_hold_awake(true);
        break;

    case EZB_ZCL_OTA_UPGRADE_PROGRESS_RECEIVING: {
        ESP_GOTO_ON_FALSE(s_ota_file_parser != NULL, ESP_ERR_INVALID_STATE, exit, TAG,
                          "OTA parser is not initialised");
        status_led_ota_activity(message->in.receiving.file_offset);
        if (s_ota_image_size) {
            uint32_t pct = (uint32_t)((uint64_t)message->in.receiving.file_offset * 100u / s_ota_image_size);
            if (pct / 5 > s_ota_last_pct / 5) {
                s_ota_last_pct = pct;
                ESP_LOGI(TAG, "receiving: %lu%% (%lu/%lu)", (unsigned long)pct,
                         (unsigned long)message->in.receiving.file_offset, (unsigned long)s_ota_image_size);
            }
        }
        esp_zb_ota_file_parser_setup(s_ota_file_parser, message->in.receiving.block_size,
                                     message->in.receiving.block);
        do {
            uint32_t before = s_ota_file_parser->total_offset;
            ret = esp_zb_ota_file_parser_process(s_ota_file_parser);
            if (esp_zb_ota_file_parser_is_element_value(s_ota_file_parser)) {
                if (s_ota_file_parser->element.type == UPGRADE_IMAGE) {
                    /* Never write bytes beyond the declared image size (the
                     * last block can contain padding/stale data). */
                    uint32_t chunk_offset = s_ota_file_parser->total_offset - s_ota_file_parser->element.length;
                    if (chunk_offset + s_ota_file_parser->element.length <= s_ota_image_size) {
                        ESP_GOTO_ON_FALSE(s_ota_file_parser->element.total <= s_ota_partition->size,
                                          ESP_ERR_INVALID_SIZE, exit, TAG, "OTA image exceeds partition");
                        ESP_GOTO_ON_ERROR(esp_ota_write(s_ota_handle, s_ota_file_parser->element.val,
                                                        s_ota_file_parser->element.length),
                                          exit, TAG, "Failed to write OTA image");
                    }
                }
            }
            if (s_ota_file_parser->total_offset >= s_ota_image_size) {
                ret = ESP_OK;
                break;
            }
            if (ret == ESP_ERR_NOT_FINISHED && s_ota_file_parser->total_offset == before) {
                ESP_LOGW(TAG, "parser stalled at %lu, stopping", (unsigned long)before);
                ret = ESP_OK;
                break;
            }
        } while (ret == ESP_ERR_NOT_FINISHED);
        ret = ESP_OK;
        break;
    }

    case EZB_ZCL_OTA_UPGRADE_PROGRESS_CHECK:
        ESP_LOGI(TAG, "check: manuf=0x%04x image=0x%04x version=0x%08lx", message->in.check.manuf_code,
                 message->in.check.image_type, (unsigned long)message->in.check.file_version);
        ESP_GOTO_ON_FALSE(s_ota_file_parser != NULL, ESP_ERR_INVALID_STATE, exit, TAG,
                          "OTA parser is not initialised");
        status_led_set_mode(LED_MODE_OTA_VERIFY);
        ret = esp_zb_ota_file_parser_check(s_ota_file_parser);
        break;

    case EZB_ZCL_OTA_UPGRADE_PROGRESS_APPLY:
        ESP_LOGI(TAG, "apply: manuf=0x%04x image=0x%04x version=0x%08lx", message->in.apply.manuf_code,
                 message->in.apply.image_type, (unsigned long)message->in.apply.file_version);
        status_led_set_mode(LED_MODE_OTA_VERIFY);
        ESP_GOTO_ON_FALSE(s_ota_handle != 0, ESP_ERR_INVALID_STATE, exit, TAG, "OTA handle is not open");
        ret = esp_ota_end(s_ota_handle);
        s_ota_handle = 0;
        ESP_GOTO_ON_ERROR(ret, exit, TAG, "Failed to end OTA: %s", esp_err_to_name(ret));
        ret = esp_ota_set_boot_partition(s_ota_partition);
        ESP_GOTO_ON_ERROR(ret, exit, TAG, "Failed to set boot partition: %s", esp_err_to_name(ret));

        /* The image is complete and selected; the parser is no longer needed. */
        esp_zb_free_ota_file_parser(s_ota_file_parser);
        s_ota_file_parser = NULL;
        break;

    case EZB_ZCL_OTA_UPGRADE_PROGRESS_FINISH:
        ESP_LOGI(TAG, "finish, restarting in %lu s", (unsigned long)message->in.finish.count_down_delay);
        status_led_set_mode(LED_MODE_OTA_SUCCESS);
        ota_hold_awake(false);
        /* Show green for a moment, then reboot into the new image. */
        vTaskDelay(pdMS_TO_TICKS(2000));
        esp_restart();
        break;

    case EZB_ZCL_OTA_UPGRADE_PROGRESS_ABORT:
        ESP_LOGW(TAG, "aborted: status=0x%02x, cmd=0x%02x", message->info.status,
                 message->in.header ? message->in.header->cmd_id : 0xFF);
        status_led_set_mode(LED_MODE_OTA_ERROR);
        ota_hold_awake(false);
        if (s_ota_handle) {
            esp_ota_abort(s_ota_handle);
            s_ota_handle = 0;
        }
        if (s_ota_file_parser) {
            esp_zb_free_ota_file_parser(s_ota_file_parser);
            s_ota_file_parser = NULL;
        }
        break;

    default:
        ESP_LOGW(TAG, "unknown progress status: %d", message->in.progress);
        break;
    }

exit:
    if (ret != ESP_OK) {
        if (s_ota_handle) {
            esp_ota_abort(s_ota_handle);
            s_ota_handle = 0;
        }
        if (s_ota_file_parser) {
            esp_zb_free_ota_file_parser(s_ota_file_parser);
            s_ota_file_parser = NULL;
        }
        ota_hold_awake(false);
        status_led_set_mode(LED_MODE_OTA_ERROR);
    }
    message->out.result = (ret == ESP_OK) ? EZB_ZCL_STATUS_SUCCESS : EZB_ZCL_STATUS_ABORT;
}

static void ota_query_next_image_rsp_handler(ezb_zcl_ota_upgrade_query_next_image_rsp_message_t *message)
{
    if (message->in.image.status == EZB_ZCL_OTA_UPGRADE_STATUS_CODE_SUCCESS) {
        ESP_LOGI(TAG, "image available: manuf=0x%04x image=0x%04x version=0x%08lx size=%lu",
                 message->in.image.manuf_code, message->in.image.image_type,
                 (unsigned long)message->in.image.file_version, (unsigned long)message->in.image.size);
    } else {
        ESP_LOGI(TAG, "no image available (status 0x%02x)", message->in.image.status);
    }
    message->out.result = EZB_ZCL_STATUS_SUCCESS;
}

bool ota_handle_core_action(ezb_zcl_core_action_callback_id_t callback_id, void *message)
{
    switch (callback_id) {
    case EZB_ZCL_CORE_OTA_UPGRADE_CLIENT_PROGRESS_CB_ID:
        ota_progress_handler(message);
        return true;
    case EZB_ZCL_CORE_OTA_UPGRADE_QUERY_NEXT_IMAGE_RSP_CB_ID:
        ota_query_next_image_rsp_handler(message);
        return true;
    default:
        return false;
    }
}
