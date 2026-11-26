# Vedga Smart Meter

Battery-powered Zigbee end device on **ESP32-C6** that reads two water meters
via dry-contact (reed) pulse inputs and reports them to **zigbee2mqtt**.

- MCU: ESP32-C6-DevKitC-1-N8 (8 MB flash, IEEE 802.15.4)
- Stack: ESP-IDF v5.5 + ESP-Zigbee SDK (`esp-zigbee-lib`, `ezb` API)
- Role: Zigbee End Device (always-on in stage 1; sleepy mode planned)
- Data model: standard Metering cluster `0x0702` + custom Vedga cluster `0xFC00`
- OTA: required, via zigbee2mqtt
- Manufacturer: `Vedga`, model: `Vedga Smart Meter`

## Hardware

| Signal | Pin |
|---|---|
| Meter 1 dry contact | GPIO0 (internal pull-up) |
| Meter 2 dry contact | GPIO1 (internal pull-up) |
| Battery ADC (planned) | GPIO3, divider 2:1, currently disabled |
| RGB LED (board) | GPIO8 |
| BOOT button (board) | GPIO9 |

Dry contacts connect the GPIO to GND; a pulse is a falling edge.

> The battery ADC is disabled in the default build
> (`VEDGA_BATTERY_ADC_ENABLED 0`) until the divider is confirmed on real
> hardware. Battery attributes report `0xFF` (unknown).

## Requirements

- [ESP-IDF](https://docs.espressif.com/projects/esp-idf/en/latest/esp32c6/)
  **v5.5.x** with the `esp32c6` target installed
- Python 3 (used by the OTA image tools)
- The [ESP-Zigbee-SDK](https://github.com/espressif/esp-zigbee-sdk) checkout is
  only needed to build an OTA image (for `image_builder_tool.py`)

The project pulls `esp-zigbee-lib` and `led_strip` from the ESP Component
Registry; no submodules are required.

## Build and flash

```bash
cd firmware
idf.py set-target esp32c6
idf.py build
idf.py -p /dev/ttyACM0 flash monitor
```

If the partition layout changed, erase first:

```bash
idf.py -p /dev/ttyACM0 erase-flash
idf.py -p /dev/ttyACM0 flash
```

## zigbee2mqtt

1. Enable external converters: `advanced.enable_external_js: true`
   (Settings → Advanced in the frontend, or `configuration.yaml`).
2. Copy `firmware/z2m/vedga_smart_meter.mjs` into the z2m
   `external_converters` directory and restart zigbee2mqtt.
3. Enable permit-join.
4. Power the device: it starts network steering automatically.
5. The device appears as `Vedga Smart Meter` with:
   - `water_1` / `water_2` — total volume in **m³** (3 decimals);
   - `flow_1` / `flow_2` — instantaneous flow in **L/h**;
   - `leak_1` / `leak_2` — latched continuous-flow alarm;
   - `leak_after_hours_1/2`, `flow_window_1/2`, `base_1/2` — leak threshold,
     flow window and initial meter reading (settable);
   - `location_1` / `location_2` — free-text location (persisted on the device);
   - battery (`battery`, `voltage`) on EP1.

   `base_*` is added to the pulse-derived volume, so the reported total matches
   the physical meter register. Set it once when installing the adapter.

## OTA update

1. Bump `VEDGA_FW_VERSION` and `VEDGA_OTA_FILE_VERSION` in
   `firmware/main/app_config.h` (the OTA version must be higher than the
   version running on the device).
2. Build and create the OTA image (from `firmware/`):

   ```bash
   idf.py build
   ./tools/make_ota_image.sh
   ```

   Set `ESP_ZIGBEE_SDK` if the SDK is not at `/opt/esp-zigbee-sdk`.
3. Upload `firmware/dist/*-ota-file.zigbee` via the z2m frontend OTA page, or
   use `firmware/dist/index.json` with a per-request OTA check (no global
   config change needed).
4. Verify the running partition and version in the device log and in z2m.

Recommended z2m OTA settings for this board: **50-byte blocks**, 50 ms
response delay, `image_block_request_timeout: 600000`. Blocks of 100 bytes
were observed to abort on the test network.

> `VEDGA_MANUFACTURER_CODE` is currently `0x1234`, a test placeholder used in
> both the Basic cluster and the OTA header. Register a real manufacturer code
> with the Connectivity Standards Alliance before distributing images.

## Repository layout

```text
firmware/            ESP-IDF project
firmware/main/       application sources
firmware/tools/      OTA image build script + inspector
firmware/z2m/        zigbee2mqtt external converter
.github/workflows/   CI build
AGENTS.md            detailed project/board/parameter reference
LICENSE              Apache License 2.0
NOTICE               third-party attribution
```

The Docker development environment (Dockerfile, docker-compose.yml) is kept
outside this repository on the host machine. Building the firmware only
requires ESP-IDF v5.5; a cloned `esp-zigbee-sdk` is needed only for the OTA
image tool.

## Status

Stage 1 is implemented and tested end-to-end: always-on ZED, pulse counting
with debounce, Metering + custom cluster reporting, OTA client with rollback,
RGB status LED, and BOOT-button control (report / network reset / factory
reset). The 0.10 line adds millilitre accounting, instantaneous flow, a latched
continuous-flow (leak) alarm with acknowledgement, a configurable base reading,
and a persisted Basic `LocationDescription`. Sleepy mode, battery measurement
on final hardware, and line-level noise hardening are next. See `AGENTS.md`
for the full specification, the LED mode table, and open questions.

## License

Licensed under the **Apache License 2.0**; see [LICENSE](LICENSE) and
[NOTICE](NOTICE).

This is a DIY/hobby design, not a certified utility meter. Use it at your own
risk; verify calibration and electrical safety before relying on it.

CI (`.github/workflows/build.yml`) builds the firmware on pushes to `main` and
on pull requests.
