/**
 * zigbee2mqtt external converter for the Vedga Smart Meter (ESP32-C6).
 *
 * Two water-meter pulse inputs, one Metering endpoint each (EP1, EP2).
 * Battery reporting lives on EP1 (Power Configuration cluster).
 *
 * Requirements:
 *   - z2m >= 2.11 needs `advanced.enable_external_js: true`.
 *   - Drop this file into z2m's `external_converters` folder (ESM, `.mjs`).
 */

import {Zcl} from 'zigbee-herdsman';
import * as fz from 'zigbee-herdsman-converters/converters/fromZigbee';
import * as exposes from 'zigbee-herdsman-converters/lib/exposes';
import * as reporting from 'zigbee-herdsman-converters/lib/reporting';

const e = exposes.presets;
const ea = exposes.access;

const VEDGA_CLUSTER = 0xFC00;
// herdsman's name for an unknown numeric cluster is its DECIMAL id as a
// string: 0xFC00 == 64512 (NOT 65024 = 0xFE00 — that was an old typo which
// silently broke all fromZigbee matching for this cluster).
const VEDGA_CLUSTER_NAME = '64512';
const VEDGA_MANUF = 0x1234;

/* ZCL UTCTime: seconds since 2000-01-01 00:00:00 UTC (0xFFFFFFFF = not set).
 * The device serves the standard Time cluster 0x000A (task 25, AGENTS.md 25):
 * `localTime` is "seconds since 2000-01-01 00:00:00 LOCAL" — a wall clock, so
 * it is formatted as naive digits (the seconds are interpreted as UTC). */
const TIME_EPOCH_2000_MS = Date.parse('2000-01-01T00:00:00Z');
const TIME_UNKNOWN = 0xFFFFFFFF;

/* Attribute IDs of the custom cluster 0xFC00. Task 26 (0.22.0) moved the
 * board code to the standard Basic HWVersion and the sensor diagnostics to
 * the standard Analog Input (Basic) cluster; per the 12.12 decision the IDs
 * 0x0003 and 0x0007 are FREE and this converter does NOT process them (they
 * may be assigned to new attributes once every device runs >= 0.22.0). */
const ATTR = {
    pulseCount: 0x0000,
    mlPerPulse: 0x0001,
    setCurrentVolumeMl: 0x0002,
    batteryMv: 0x0004,
    pressureSetPointMbar: 0x0005,
    tempSetPoint: 0x0006,
    deviceStatus: 0x0008,
};

// Basic cluster HWVersion -> board variant (interview reads genBasic 0-7, so
// this path works even if custom-cluster reads are unreliable).
const BOARD_NAMES = {1: 'devkitc1', 2: 'supermini'};

/* Analog Input (Basic) Reliability codes served by the device (task 26):
 * NoSensor when absent, OpenLoop on a bus failure, UnreliableOther on a
 * failed read (values follow the ZCL enumeration of the cluster). */
const AI_RELIABILITY_NAMES = {0: 'ok', 1: 'no_sensor', 4: 'bus_error', 7: 'read_error'};

/* Home Assistant long-term statistics metadata (v21). z2m derives
 * device_class/state_class from the expose NAME (NUMERIC_DISCOVERY_LOOKUP in
 * its homeassistant extension, e.g. "water_consumed"); our per-endpoint names
 * are not in that table, so without this the entities carry only the unit and
 * HA keeps no statistics (water also never appears in the Energy dashboard).
 * The exposes API has no such fields, so the metadata is injected through
 * meta.overrideHaDiscoveryPayload, matched by the property in value_template.
 * See AGENTS.md section 24. */
const HA_METADATA = {
    water_1: {device_class: 'water', state_class: 'total_increasing'},
    water_2: {device_class: 'water', state_class: 'total_increasing'},
    pressure_bar_1: {device_class: 'pressure', state_class: 'measurement'},
    pressure_bar_2: {device_class: 'pressure', state_class: 'measurement'},
    temperature_1: {device_class: 'temperature', state_class: 'measurement'},
    temperature_2: {device_class: 'temperature', state_class: 'measurement'},
    /* Device clock drift (v24): "duration" gives HA statistics for the
     * seconds-scale offset (device clock minus coordinator clock). */
    time_offset: {device_class: 'duration', state_class: 'measurement'},
    /* Sensor fault binaries (v25): HA renders them as "OK/Problem". */
    sensor_error_1: {device_class: 'problem'},
    sensor_error_2: {device_class: 'problem'},
};

/* Format a device wall clock (LocalTime) as "YYYY-MM-DD HH:MM:SS". */
const formatWallClock = (localSecs) => {
    const d = new Date(TIME_EPOCH_2000_MS + localSecs * 1000);
    const p = (n) => String(n).padStart(2, '0');
    return `${d.getUTCFullYear()}-${p(d.getUTCMonth() + 1)}-${p(d.getUTCDate())} ` +
        `${p(d.getUTCHours())}:${p(d.getUTCMinutes())}:${p(d.getUTCSeconds())}`;
};

/* The number properties that get the box input mode (see the hook below):
 * the SET-only exposes. Matched by the property in value_template. */
const NUMBER_BOX_MODE = [
    'current_1', 'current_2',
    'pressure_cal_1', 'pressure_cal_2',
    'temp_cal_1', 'temp_cal_2',
    'liters_per_pulse_1', 'liters_per_pulse_2',
];

const writeCustom = async (entity, attribute, value, type) => {
    // NOTE: attributes are registered without a manufacturer code (Espressif
    // custom cluster pattern) — frames must NOT carry a manufacturer code,
    // otherwise the device does not match them.
    await entity.write(
        VEDGA_CLUSTER,
        {[attribute]: {value, type}},
    );
};

const fzVedgaBattery = {
    cluster: 'genPowerCfg',
    type: ['attributeReport', 'readResponse'],
    convert: (model, msg, publish, options, meta) => {
        const result = {};
        // 0xff means the ADC is disabled (attribute unknown) — skip it.
        if (msg.data.batteryPercentageRemaining !== undefined && msg.data.batteryPercentageRemaining !== 0xff) {
            result.battery = Math.round(msg.data.batteryPercentageRemaining / 2); // 0.5 % units -> %
        }
        if (msg.data.batteryVoltage !== undefined && msg.data.batteryVoltage !== 0xff) {
            result.voltage = msg.data.batteryVoltage / 10; // 0.1 V units -> V
        }
        return result;
    },
};

const fzVedgaBasic = {
    cluster: 'genBasic',
    type: ['attributeReport', 'readResponse'],
    convert: (model, msg, publish, options, meta) => {
        const result = {};
        const ep = msg.endpoint.ID;
        if (msg.data.locationDesc !== undefined) {
            result[`location_${ep}`] = msg.data.locationDesc;
        }
        /* Board code (task 26): the standard HWVersion replaces the former
         * custom BoardType attribute. Device-wide, EP1 only. */
        if (ep === 1 && msg.data.hwVersion !== undefined) {
            const board = BOARD_NAMES[Number(msg.data.hwVersion)];
            result.board = board ?? Number(msg.data.hwVersion);
        }
        return result;
    },
};

const fzVedgaMeter = {
    cluster: 'seMetering',
    type: ['attributeReport', 'readResponse'],
    convert: (model, msg, publish, options, meta) => {
        const result = {};
        const ep = msg.endpoint.ID;

        if (msg.data.currentSummDelivered !== undefined) {
            // The device reports millilitres; publish m³ with 4 decimals.
            const ml = Number(msg.data.currentSummDelivered);
            result[`water_${ep}`] = Math.round(ml / 100) / 10000;
        }
        if (msg.data.status !== undefined) {
            const status = Number(msg.data.status);
            // ZCL Metering Status (water): bit0 = CheckMeter ("a non-fatal
            // problem on the meter"). The firmware sets it for a noisy reed
            // contact of this channel OR an LP-core restart (both channels);
            // the cause is told apart by device_lp_restarted (task 26).
            result[`check_meter_${ep}`] = (status & 0x01) !== 0;
            // bit3 = PipeEmpty (task 26): inferred from the channel pressure
            // near zero (gauge), with hysteresis; never set without a sensor.
            result[`pipe_empty_${ep}`] = (status & 0x08) !== 0;
        }
        return result;
    },
};

// Standard Pressure Measurement cluster (0x0403): the raw value is in 0.1 kPa
// steps, published in bar (0.0001 bar steps). 0x8000 (INT16_MIN) means
// "invalid" per ZCL: publish null (sensor absent). v21 removed the duplicate
// kPa property — one pressure entity per channel.
const fzVedgaPressure = {
    cluster: 'msPressureMeasurement',
    type: ['attributeReport', 'readResponse'],
    convert: (model, msg, publish, options, meta) => {
        if (msg.data.measuredValue === undefined) return {};
        const raw = Number(msg.data.measuredValue);
        const bar = raw === -32768 ? null : Math.round(raw) / 1000;
        return {[`pressure_bar_${msg.endpoint.ID}`]: bar};
    },
};

const fzVedgaTemperature = {
    cluster: 'msTemperatureMeasurement',
    type: ['attributeReport', 'readResponse'],
    convert: (model, msg, publish, options, meta) => {
        if (msg.data.measuredValue === undefined) return {};
        const raw = Number(msg.data.measuredValue);
        return {[`temperature_${msg.endpoint.ID}`]: raw === -32768 ? null : Math.round(raw) / 100};
    },
};

/* Standard Time cluster (0x000A, v24): the device serves the attributes and
 * reports LocalTime every wake cycle. `time_offset` compares the device
 * clock with the z2m host clock AT RECEPTION — both are "local seconds since
 * 2000", so the difference is the clock error (≈0 right after a sync, the RC
 * drift between syncs). ±1 s of quantisation/transit jitter is normal. */
const fzVedgaTime = {
    cluster: 'genTime',
    type: ['attributeReport', 'readResponse'],
    convert: (model, msg, publish, options, meta) => {
        const result = {};
        if (msg.data.timeStatus !== undefined) {
            result.time_synced = (Number(msg.data.timeStatus) & 0x02) !== 0;
        }
        if (msg.data.localTime === undefined) return result;
        const local = Number(msg.data.localTime);
        if (local === TIME_UNKNOWN) return result;

        result.local_time = formatWallClock(local);
        const hostLocal = (Date.now() - TIME_EPOCH_2000_MS) / 1000 -
            new Date().getTimezoneOffset() * 60;
        result.time_offset = Math.round(local - hostLocal);
        return result;
    },
};

/* Standard Analog Input (Basic) cluster (0x000C, v24/task 26): the standard
 * diagnostics of the channel's pressure sensor. PresentValue (NaN while
 * unreliable) is NOT published - pressure_bar comes from the native Pressure
 * Measurement cluster, which generic gateways also understand. */
const fzVedgaAnalogInput = {
    cluster: 'genAnalogInput',
    type: ['attributeReport', 'readResponse'],
    convert: (model, msg, publish, options, meta) => {
        const result = {};
        const ep = msg.endpoint.ID;
        if (msg.data.statusFlags !== undefined) {
            // bit1 = Fault (read or bus error); OutOfService (bit3) is part of
            // the no_sensor case, which reliability names exactly.
            result[`sensor_error_${ep}`] = (Number(msg.data.statusFlags) & 0x02) !== 0;
        }
        if (msg.data.reliability !== undefined) {
            const rel = Number(msg.data.reliability);
            result[`sensor_reliability_${ep}`] = AI_RELIABILITY_NAMES[rel] ?? String(rel);
        }
        return result;
    },
};

const fzVedgaCustom = {
    // herdsman reports unknown numeric clusters under their decimal ID as a string.
    cluster: VEDGA_CLUSTER_NAME,
    type: ['attributeReport', 'readResponse'],
    convert: (model, msg, publish, options, meta) => {
        const result = {};
        const data = msg.data;
        const ep = msg.endpoint.ID;

        if (ep === 1 && data[ATTR.batteryMv] !== undefined) {
            result.battery_mv = Number(data[ATTR.batteryMv]);
        }
        if (ep === 1 && data[ATTR.deviceStatus] !== undefined) {
            const dev = Number(data[ATTR.deviceStatus]);
            result.device_status = dev;
            result.device_lp_restarted = (dev & 0x01) !== 0;
            result.device_image_first_boot = (dev & 0x02) !== 0;
            result.device_image_unconfirmed = (dev & 0x04) !== 0;
        }
        if (data[ATTR.pulseCount] !== undefined) {
            result[`pulses_${ep}`] = Number(data[ATTR.pulseCount]);
        }
        if (data[ATTR.mlPerPulse] !== undefined) {
            result[`liters_per_pulse_${ep}`] = Number(data[ATTR.mlPerPulse]) / 1000;
        }
        return result;
    },
};

const tzVedgaCustom = {
    // Set-point actions (task 20): the operator enters what the meter,
    // manometer or thermometer shows; the device captures its own raw reading
    // at the next sample (~1 s in the service window) as the calibration
    // point. No raw values cross the air.
    key: ['current', 'pressure_cal', 'temp_cal', 'liters_per_pulse'],
    convertSet: async (entity, key, value, meta) => {
        if (key.startsWith('liters_per_pulse')) {
            const ml = Math.max(1, Math.round(Number(value) * 1000));
            await writeCustom(entity, ATTR.mlPerPulse, ml, Zcl.DataType.UINT32);
        } else if (key.startsWith('current')) {
            // "The meter now reads X m³": the device recomputes its offset.
            const ml = Math.max(0, Math.round(Number(value) * 1e6));
            await writeCustom(entity, ATTR.setCurrentVolumeMl, ml, Zcl.DataType.UINT48);
        } else if (key.startsWith('pressure_cal')) {
            // 0 → capture the zero point; >0 → capture the reference point (bar → mbar).
            const mbar = Math.max(0, Math.round(Number(value) * 1000));
            await writeCustom(entity, ATTR.pressureSetPointMbar, mbar, Zcl.DataType.UINT16);
        } else if (key.startsWith('temp_cal')) {
            const c01 = Math.round(Number(value) * 100);
            await writeCustom(entity, ATTR.tempSetPoint, c01, Zcl.DataType.INT16);
        }
        return {state: {[key]: value}};
    },
};

const tzVedgaLocation = {
    key: ['location'],
    convertSet: async (entity, key, value, meta) => {
        const text = String(value).slice(0, 16);
        await entity.write('genBasic', {locationDesc: text});
        return {state: {[key]: text}};
    },
};

const definition = {
    zigbeeModel: ['Vedga Smart Meter'],
    model: 'Vedga Smart Meter',
    vendor: 'Vedga',
    description: 'Two water meters: m³ totals, pressure and temperature sensors',
    ota: true,
    meta: {
        overrideHaDiscoveryPayload: (payload) => {
            /* The update entity: z2m passes the raw Zigbee file version (e.g.
             * 335544320 = 0x14000000) straight into HA. Render the semantic
             * version instead (the OTA scheme is [minor][patch]0000, AGENTS
             * section 10). Surgical replace: if z2m ever changes the template
             * shape, this no-ops and the raw versions stay. */
            if (payload.device_class === 'firmware' && typeof payload.value_template === 'string') {
                const semantic = (name) => `{% set v = value_json['update']['${name}'] | int %}` +
                    `{{ 'unknown' if v < 0 else '0.%d.%d' % (v // 16777216, (v // 65536) % 256) }}`;
                payload.value_template = payload.value_template
                    .replace(`{{ value_json['update']['latest_version'] }}`, semantic('latest_version'))
                    .replace(`{{ value_json['update']['installed_version'] }}`, semantic('installed_version'));
                return;
            }

            /* "number" entities (the SET-only exposes): HA renders a slider by
             * default — useless for these ranges, force the typed input.
             * v23: matched explicitly. The blanket command_topic check of v22
             * also hit text.location_1/2 — the text platform has no "mode",
             * HA rejected those payloads and the locations went
             * restored/unavailable. */
            if (payload.command_topic && payload.device_class !== 'firmware') {
                const template = payload.value_template ?? '';
                for (const property of NUMBER_BOX_MODE) {
                    if (template.includes(`"${property}"`)) {
                        payload.mode = 'box';
                        break;
                    }
                }
                return;
            }

            /* Inject the HA statistics metadata (see HA_METADATA above).
             * State-only exposes are sensors; the rest is left as z2m built it. */
            const template = payload.value_template ?? '';
            for (const [property, metadata] of Object.entries(HA_METADATA)) {
                if (template.includes(`"${property}"`)) {
                    Object.assign(payload, metadata);
                    return;
                }
            }

            /* Device time (v24): HA's "timestamp" device class wants ISO 8601
             * with an offset, the z2m state is a naive wall clock. The offset
             * is taken from now() — the HA host lives in the same timezone as
             * the coordinator and the device by design (AGENTS.md 25). */
            if (template.includes('"local_time"')) {
                payload.device_class = 'timestamp';
                payload.value_template =
                    `{% if "local_time" in value_json %}` +
                    `{{ (value_json["local_time"] | replace(' ', 'T')) ~ now().strftime('%z') }}{% endif %}`;
                return;
            }
        },
    },
    /* Bump when configure() changes: z2m re-runs configure on all devices
     * whose stored meta.configured differs from this version.
     * v2: custom cluster attrs re-registered without a manufacturer code.
     * v3: fixed fromZigbee cluster match (64512, was typo '65024').
     * v4: battery reporting intervals 60 s / 1 h (was 1 h / 6 h).
     * v5: radio_active_permille diagnostic (0xFC00/0x0008).
     * v6: pressure/temperature sensors (0x0403/0x0402 + calibration attrs).
     * v7: split custom-cluster reads (one 15-attr read overflows the ZCL frame).
     * v8: same split reads on EP2 (diag/cal groups were EP1-only).
     * v9: temp_scale attribute (0xFC00/0x0011) for the temperature calibration.
     * v10: configure reporting for msPressureMeasurement/msTemperatureMeasurement.
     * v12: pressure/temperature report on change (min 1 s, delta 0.5 kPa / 0.2 C).
     * v13: re-configure after the metering/battery REPORTING fix (water_N live).
     * v11: configure reporting for the custom battery_mv/radio_active/sensor_status
     *      (device-side reporting_info_find+update is not authoritative).
     * v14: LpRestarts (0xFC00/0x0012) diagnostic, DebounceMs (0x0002) removed.
     * v15: deep-sleep release; radio_active_permille removed.
     * v16: task 20 — attribute IDs renumbered AND FROZEN; set-point
     *       calibration (current/pressure_cal/temp_cal) replaces the raw
     *       calibration attributes; leak threshold in minutes; ChannelStatus
     *       / DeviceStatus replace SensorStatus/LpRestarts.
     * v17: task 22 experiment — pressure-ripple burst (ripple_mbar/pct/
     *       samples/crossings/anomaly) + ripple_window/threshold/force,
     *       temporary attributes 0x0100-0x0105 (debug builds).
     * v18: 1 impulse per 10 litres — PulsesPerLiter (uint16) replaced by
     *       MillilitersPerPulse (uint32, 0x0001, default 10000), exposed as
     *       liters_per_pulse; volume to 4 decimals; pressure_bar + pressure_cal
     *       in bar.
     * v19: task 22 concluded — the JHM1200 cannot detect the 15-150 Hz
     *       pulsation (fixed ~8 ms no-read window caps the burst at ~80 Hz).
     *       Removed the ripple and reed attributes (0x0100-0x0108) and the
     *       ChannelStatus bit4 anomaly.
     * v20: flow and leak removed (1 impulse = 10 l makes both meaningless:
     *       demand quantises to 600 L/h per pulse, the leak latch cannot
     *       trigger across deep-sleep cycles). Custom-cluster attributes
     *       renumbered without gaps (0x0000-0x0008, frozen again). The noisy
     *       reed contact moved into the standard Metering Status bit0
     *       (CheckMeter) and is exposed as check_meter.
     * v21: Home Assistant long-term statistics: device_class/state_class
     *       injected via overrideHaDiscoveryPayload — water_1/2 (water,
     *       total_increasing, Energy dashboard), pressure_bar_1/2 (pressure),
     *       temperature_1/2 (temperature). Removed the duplicate kPa
     *       pressure_1/2 properties — one pressure entity per channel.
     * v22: HA discovery fixes — number.current_1/2 got a range HA accepts
     *       (step >= 0.001 for m³, explicit 0..99999.999; the 1..100 defaults
     *       rejected the entity), all "number" entities are forced to the box
     *       input mode, and the update entity renders the semantic version
     *       (0.X.Y) instead of the raw Zigbee file version. temp_cal_1/2
     *       range set to the sensor span (-40..150 C).
     * v23: fixed the v22 regression — mode:box was applied to every payload
     *       with a command topic, including text.location_1/2, whose platform
     *       has no "mode": HA rejected those payloads and the locations went
     *       restored/unavailable. Now only the number properties in
     *       NUMBER_BOX_MODE get the box input.
     * v24: device wall clock (task 25, AGENTS.md 25) — the device serves the
     *       standard Time cluster 0x000A and reports LocalTime every cycle.
     *       Exposed: local_time (wall clock, HA timestamp), time_synced
     *       (TimeStatus bit1), time_offset (device clock minus coordinator
     *       clock at report reception, seconds). configure reads genTime on
     *       EP1.
     * v25: attribute tidy-up (task 26, AGENTS.md 26) — the board code moved
     *       to the standard Basic HWVersion (board), the sensor diagnostics
     *       to the standard Analog Input (Basic) 0x000C: sensor_reliability
     *       (ok/no_sensor/read_error/bus_error) + sensor_error (problem
     *       binary) replace channel_status and sensor_present; new
     *       pipe_empty (Metering Status bit3, pressure near zero with
     *       hysteresis); check_meter now also covers an LP-core restart.
     *       The free custom IDs 0x0003/0x0007 are NOT processed.
     * v26: device_status grew two diagnostic bits (0.22.2, AGENTS.md 26) —
     *       bit1 device_image_first_boot (first cycle after a firmware image
     *       change; the OTA reboot can arrive as a deep-sleep wake) and bit2
     *       device_image_unconfirmed (the image is not confirmed in otadata:
     *       it will roll back at the next reset). The firmware re-tries the
     *       confirmation every cycle; this bit must never stay ON. */
    version: '26',
    // Names "1"/"2" make z2m strip the _1/_2 suffix from exposes and route
    // the matching toZigbee write to the correct endpoint.
    endpoint: (device) => ({default: 1, '1': 1, '2': 2}),
    fromZigbee: [fzVedgaBattery, fzVedgaBasic, fzVedgaMeter, fzVedgaCustom,
                 fzVedgaPressure, fzVedgaTemperature, fzVedgaTime, fzVedgaAnalogInput],
    toZigbee: [tzVedgaCustom, tzVedgaLocation],
    exposes: [
        e.battery(),
        e.voltage(),
        e.numeric('water_1', ea.STATE).withUnit('m³').withValueStep(0.0001).withDescription('Meter 1 total volume'),
        e.numeric('water_2', ea.STATE).withUnit('m³').withValueStep(0.0001).withDescription('Meter 2 total volume'),
        e.numeric('temperature_1', ea.STATE).withUnit('°C').withDescription('Cold water temperature (sensor EP1)'),
        e.numeric('temperature_2', ea.STATE).withUnit('°C').withDescription('Hot water temperature (sensor EP2)'),
        e.numeric('pressure_bar_1', ea.STATE).withUnit('bar').withValueStep(0.001).withDescription('Cold water pressure (sensor EP1)'),
        e.numeric('pressure_bar_2', ea.STATE).withUnit('bar').withValueStep(0.001).withDescription('Hot water pressure (sensor EP2)'),
        e.numeric('liters_per_pulse_1', ea.ALL).withUnit('L').withValueMin(0.1).withValueMax(1000).withValueStep(0.1)
            .withDescription('Meter 1: pulse weight, litres per impulse (10 = 1 impulse per 10 l)'),
        e.numeric('liters_per_pulse_2', ea.ALL).withUnit('L').withValueMin(0.1).withValueMax(1000).withValueStep(0.1)
            .withDescription('Meter 2: pulse weight, litres per impulse (10 = 1 impulse per 10 l)'),
        /* HA constraints for m³ numbers: step >= 0.001 (0.0001 made HA reject
         * the whole discovery), and HA defaults are min 1 / max 100 — a water
         * meter can legitimately read more, so the range is explicit.
         * 0.001 m³ = 1 l, finer than the 10 l pulse. */
        e.numeric('current_1', ea.SET).withUnit('m³').withValueMin(0).withValueMax(99999.999).withValueStep(0.001)
            .withDescription('Meter 1: enter the reading on the dial to sync'),
        e.numeric('current_2', ea.SET).withUnit('m³').withValueMin(0).withValueMax(99999.999).withValueStep(0.001)
            .withDescription('Meter 2: enter the reading on the dial to sync'),
        e.numeric('pressure_cal_1', ea.SET).withUnit('bar').withValueMin(0).withValueStep(0.001)
            .withDescription('Sensor 1: the pressure is now X bar (0 → zero point; service window)'),
        e.numeric('pressure_cal_2', ea.SET).withUnit('bar').withValueMin(0).withValueStep(0.001)
            .withDescription('Sensor 2: the pressure is now X bar (0 → zero point; service window)'),
        /* Sensor span (JHM1200): without min/max HA defaults to 1..100 °C,
         * which blocks 0.x and negative temperatures. */
        e.numeric('temp_cal_1', ea.SET).withUnit('°C').withValueMin(-40).withValueMax(150)
            .withDescription('Sensor 1: the temperature is now X (service window)'),
        e.numeric('temp_cal_2', ea.SET).withUnit('°C').withValueMin(-40).withValueMax(150)
            .withDescription('Sensor 2: the temperature is now X (service window)'),
        e.numeric('pulses_1', ea.STATE).withDescription('Meter 1 pulse count').withCategory('diagnostic'),
        e.numeric('pulses_2', ea.STATE).withDescription('Meter 2 pulse count').withCategory('diagnostic'),
        e.binary('check_meter_1', ea.STATE, true, false).withCategory('diagnostic')
            .withDescription('Meter 1: check meter (noisy reed contact, or the pulse counter core was restarted)'),
        e.binary('check_meter_2', ea.STATE, true, false).withCategory('diagnostic')
            .withDescription('Meter 2: check meter (noisy reed contact, or the pulse counter core was restarted)'),
        e.enum('board', ea.STATE, ['devkitc1', 'supermini']).withCategory('diagnostic')
            .withDescription('Board variant (read-only)'),
        e.numeric('battery_mv', ea.STATE).withUnit('mV').withCategory('diagnostic')
            .withDescription('Battery voltage, exact (read-only)'),
        e.enum('sensor_reliability_1', ea.STATE, ['ok', 'no_sensor', 'read_error', 'bus_error'])
            .withCategory('diagnostic')
            .withDescription('Sensor 1 state (standard Analog Input Reliability)'),
        e.enum('sensor_reliability_2', ea.STATE, ['ok', 'no_sensor', 'read_error', 'bus_error'])
            .withCategory('diagnostic')
            .withDescription('Sensor 2 state (standard Analog Input Reliability)'),
        e.binary('sensor_error_1', ea.STATE, true, false).withCategory('diagnostic')
            .withDescription('Sensor 1 read/bus error'),
        e.binary('sensor_error_2', ea.STATE, true, false).withCategory('diagnostic')
            .withDescription('Sensor 2 read/bus error'),
        e.binary('pipe_empty_1', ea.STATE, true, false).withCategory('diagnostic')
            .withDescription('Meter 1: pipe empty (pressure near zero, inferred)'),
        e.binary('pipe_empty_2', ea.STATE, true, false).withCategory('diagnostic')
            .withDescription('Meter 2: pipe empty (pressure near zero, inferred)'),
        e.numeric('device_status', ea.STATE).withCategory('diagnostic')
            .withDescription('Device status bits (bit0 LP restarted, bit1 first boot of a new image, bit2 image not confirmed)'),
        e.binary('device_lp_restarted', ea.STATE, true, false).withCategory('diagnostic')
            .withDescription('LP core was restarted by the safety net since power-on'),
        e.binary('device_image_first_boot', ea.STATE, true, false).withCategory('diagnostic')
            .withDescription('First cycle after a firmware image change (OTA)'),
        e.binary('device_image_unconfirmed', ea.STATE, true, false).withCategory('diagnostic')
            .withDescription('Firmware image not confirmed (will roll back at the next reset)'),
        e.text('location_1', ea.ALL).withDescription('Meter 1 location'),
        e.text('location_2', ea.ALL).withDescription('Meter 2 location'),
        e.text('local_time', ea.STATE).withCategory('diagnostic')
            .withDescription('Device date and time (local, synced from the coordinator)'),
        e.binary('time_synced', ea.STATE, true, false).withCategory('diagnostic')
            .withDescription('Device clock is synchronized with the coordinator'),
        e.numeric('time_offset', ea.STATE).withUnit('s').withCategory('diagnostic')
            .withDescription('Device clock minus coordinator clock at report reception (+ = device ahead)'),
    ],
    configure: async (device, coordinatorEndpoint, logger) => {
        const ep1 = device.getEndpoint(1);
        const ep2 = device.getEndpoint(2);

        await reporting.bind(ep1, coordinatorEndpoint, ['seMetering', 'genPowerCfg']);
        await reporting.bind(ep2, coordinatorEndpoint, ['seMetering']);

        // Initial reads so values appear without waiting for the first report.
        await ep1.read('seMetering', ['currentSummDelivered', 'status']).catch(() => {});
        await ep2.read('seMetering', ['currentSummDelivered', 'status']).catch(() => {});
        await ep1.read('genPowerCfg', ['batteryPercentageRemaining', 'batteryVoltage']).catch(() => {});
        await ep1.read('genBasic', ['locationDesc', 'hwVersion']).catch(() => {});
        await ep2.read('genBasic', ['locationDesc']).catch(() => {});

        // The custom-cluster read must be split: one 15-attr read overflows a
        // single ZCL frame (~80 bytes) and the whole response is lost (values
        // stay N/A in the frontend).
        const vedgaCore = [ATTR.pulseCount, ATTR.mlPerPulse];

        for (const ep of [ep1, ep2]) {
            await ep.read(VEDGA_CLUSTER, vedgaCore).catch(() => {});
            // Sensor diagnostics (v25): the standard Analog Input (Basic)
            // attributes. On pre-0.22.0 firmware the cluster is absent and
            // the read fails harmlessly.
            await ep.read('genAnalogInput', ['presentValue', 'statusFlags', 'reliability']).catch(() => {});
        }
        /* EP1-only attributes: exact battery voltage and the device-wide
         * status. The board code comes from genBasic.hwVersion above. */
        await ep1.read(VEDGA_CLUSTER, [ATTR.batteryMv]).catch(() => {});
        await ep1.read(VEDGA_CLUSTER, [ATTR.deviceStatus]).catch(() => {});

        // Sensor clusters (0x0403 / 0x0402): initial values, 0x8000 = absent.
        await ep1.read('msPressureMeasurement', ['measuredValue']).catch(() => {});
        await ep1.read('msTemperatureMeasurement', ['measuredValue']).catch(() => {});
        await ep2.read('msPressureMeasurement', ['measuredValue']).catch(() => {});
        await ep2.read('msTemperatureMeasurement', ['measuredValue']).catch(() => {});

        // Device time (v24, standard genTime): the values arrive by explicit
        // reports; a read makes them appear right after the join. On older
        // firmware without the cluster the read fails harmlessly.
        await ep1.read('genTime', ['time', 'timeStatus', 'localTime']).catch(() => {});

        // battery_mv is a custom-cluster attribute: configure its reporting too,
        // otherwise the device only sends it on demand (BOOT/configure).
        await ep1.configureReporting(VEDGA_CLUSTER, [
            {attribute: {ID: ATTR.batteryMv, type: Zcl.DataType.UINT16}, minimumReportInterval: 60, maximumReportInterval: 900, reportableChange: 5},
        ]).catch(() => {});

        await ep1.configureReporting('genPowerCfg', [
            {attribute: 'batteryPercentageRemaining', minimumReportInterval: 60, maximumReportInterval: 3600, reportableChange: 2},
            {attribute: 'batteryVoltage', minimumReportInterval: 60, maximumReportInterval: 3600, reportableChange: 1},
        ]).catch(() => {});

        for (const ep of [ep1, ep2]) {
            // Pressure/temperature: let z2m configure the reporting (the
            // device-side reporting_info_find is not reliable for these).
            // Report on change: the sampling period in the firmware already
            // limits the rate (60 s in production), so a small minimum
            // interval just means "send as soon as the value moves".
            await ep.configureReporting('msPressureMeasurement', [
                {attribute: 'measuredValue', minimumReportInterval: 1, maximumReportInterval: 3600, reportableChange: 5},
            ]).catch(() => {});
            await ep.configureReporting('msTemperatureMeasurement', [
                {attribute: 'measuredValue', minimumReportInterval: 1, maximumReportInterval: 3600, reportableChange: 20},
            ]).catch(() => {});

            await ep.configureReporting('seMetering', [
                {attribute: 'currentSummDelivered', minimumReportInterval: 1, maximumReportInterval: 3600, reportableChange: 1000},
                {attribute: 'status', minimumReportInterval: 60, maximumReportInterval: 3600, reportableChange: 1},
            ]).catch(() => {});

            await ep.configureReporting(VEDGA_CLUSTER, [
                {attribute: {ID: ATTR.pulseCount, type: Zcl.DataType.UINT32}, minimumReportInterval: 1, maximumReportInterval: 3600, reportableChange: 1},
                {attribute: {ID: ATTR.channelStatus, type: Zcl.DataType.UINT8}, minimumReportInterval: 60, maximumReportInterval: 3600, reportableChange: 1},
            ]).catch(() => {});
        }
    },
};

export default definition;
