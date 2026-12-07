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

const ATTR = {
    pulseCount: 0x0000,
    pulsesPerLiter: 0x0001,
    /* 0x0002 is free: it used to be DebounceMs, now a compile-time constant in
     * the LP program (LPC_COUNTER_DEBOUNCE_MS). */
    leakAfterMinutes: 0x0003,
    leakAck: 0x0004,
    flowWindowSeconds: 0x0005,
    baseVolumeMl: 0x0006,
    boardType: 0x0007,
    radioActive: 0x0008,
    batteryMv: 0x0009,
    pressureRaw: 0x000a,
    tempRaw: 0x000b,
    pressureZeroRaw: 0x000c,
    pressureRefRaw: 0x000d,
    pressureRefMbar: 0x000e,
    tempOffset: 0x000f,
    sensorStatus: 0x0010,
    tempScale: 0x0011,
    lpRestarts: 0x0012,
};

// Basic cluster HWVersion -> board variant (interview reads genBasic 0-7,
// so this path works even if custom-cluster reads are unreliable).
const BOARD_NAMES = {1: 'devkitc1', 2: 'supermini'};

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
            // The device reports millilitres; publish m³ with 3 decimals.
            const ml = Number(msg.data.currentSummDelivered);
            result[`water_${ep}`] = Math.round(ml / 1000) / 1000;
        }
        if (msg.data.instantaneousDemand !== undefined) {
            result[`flow_${ep}`] = Number(msg.data.instantaneousDemand); // L/h
        }
        if (msg.data.status !== undefined) {
            result[`leak_${ep}`] = (Number(msg.data.status) & 0x01) !== 0;
        }
        return result;
    },
};

// Standard Pressure/Temperature Measurement clusters (0x0403 / 0x0402).
// 0x8000 (INT16_MIN) means "invalid" per ZCL: publish null (sensor absent).
const fzVedgaPressure = {
    cluster: 'msPressureMeasurement',
    type: ['attributeReport', 'readResponse'],
    convert: (model, msg, publish, options, meta) => {
        if (msg.data.measuredValue === undefined) return {};
        const raw = Number(msg.data.measuredValue);
        return {[`pressure_${msg.endpoint.ID}`]: raw === -32768 ? null : Math.round(raw) / 10};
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

const fzVedgaCustom = {
    // herdsman reports unknown numeric clusters under their decimal ID as a string.
    cluster: VEDGA_CLUSTER_NAME,
    type: ['attributeReport', 'readResponse'],
    convert: (model, msg, publish, options, meta) => {
        const result = {};
        const data = msg.data;
        const ep = msg.endpoint.ID;

        if (ep === 1 && data[ATTR.boardType] !== undefined) {
            const board = BOARD_NAMES[Number(data[ATTR.boardType])];
            result.board = board ?? Number(data[ATTR.boardType]);
        }
        if (ep === 1 && data[ATTR.batteryMv] !== undefined) {
            result.battery_mv = Number(data[ATTR.batteryMv]);
        }
        if (ep === 1 && data[ATTR.radioActive] !== undefined) {
            result.radio_active_permille = Number(data[ATTR.radioActive]);
        }
        if (ep === 1 && data[ATTR.lpRestarts] !== undefined) {
            result.lp_restarts = Number(data[ATTR.lpRestarts]);
        }
        if (data[ATTR.sensorStatus] !== undefined) {
            const st = Number(data[ATTR.sensorStatus]);
            result[`sensor_status_${ep}`] = st;
            result[`sensor_present_${ep}`] = (st & 0x01) !== 0;
        }
        if (data[ATTR.pressureRaw] !== undefined) {
            result[`pressure_raw_${ep}`] = Number(data[ATTR.pressureRaw]);
        }
        if (data[ATTR.tempRaw] !== undefined) {
            result[`temp_raw_${ep}`] = Number(data[ATTR.tempRaw]);
        }
        if (data[ATTR.pressureZeroRaw] !== undefined) {
            result[`pressure_zero_raw_${ep}`] = Number(data[ATTR.pressureZeroRaw]);
        }
        if (data[ATTR.pressureRefRaw] !== undefined) {
            result[`pressure_ref_raw_${ep}`] = Number(data[ATTR.pressureRefRaw]);
        }
        if (data[ATTR.pressureRefMbar] !== undefined) {
            result[`pressure_ref_mbar_${ep}`] = Number(data[ATTR.pressureRefMbar]);
        }
        if (data[ATTR.tempOffset] !== undefined) {
            result[`temp_offset_${ep}`] = Number(data[ATTR.tempOffset]) / 100;
        }
        if (data[ATTR.tempScale] !== undefined) {
            result[`temp_scale_${ep}`] = Number(data[ATTR.tempScale]);
        }
        if (data[ATTR.pulseCount] !== undefined) {
            result[`pulses_${ep}`] = Number(data[ATTR.pulseCount]);
        }
        if (data[ATTR.leakAfterMinutes] !== undefined) {
            result[`leak_after_hours_${ep}`] = Number(data[ATTR.leakAfterMinutes]) / 60;
        }
        if (data[ATTR.flowWindowSeconds] !== undefined) {
            result[`flow_window_${ep}`] = Number(data[ATTR.flowWindowSeconds]);
        }
        if (data[ATTR.baseVolumeMl] !== undefined) {
            result[`base_${ep}`] = Number(data[ATTR.baseVolumeMl]) / 1e6;
        }
        return result;
    },
};

const tzVedgaCustom = {
    key: ['leak_after_hours', 'flow_window', 'base', 'leak_ack',
          'pressure_zero_raw', 'pressure_ref_raw', 'pressure_ref_mbar', 'temp_offset', 'temp_scale'],
    convertSet: async (entity, key, value, meta) => {
        if (key.startsWith('leak_after_hours')) {
            const minutes = Math.max(0, Math.round(Number(value) * 60));
            await writeCustom(entity, ATTR.leakAfterMinutes, minutes, Zcl.DataType.UINT16);
        } else if (key.startsWith('flow_window')) {
            const seconds = Math.max(10, Math.min(3600, Math.round(Number(value))));
            await writeCustom(entity, ATTR.flowWindowSeconds, seconds, Zcl.DataType.UINT16);
        } else if (key.startsWith('base')) {
            const ml = Math.max(0, Math.round(Number(value) * 1e6));
            await writeCustom(entity, ATTR.baseVolumeMl, ml, Zcl.DataType.UINT48);
        } else if (key.startsWith('leak_ack')) {
            await writeCustom(entity, ATTR.leakAck, 1, Zcl.DataType.UINT16);
        } else if (key.startsWith('pressure_zero_raw')) {
            await writeCustom(entity, ATTR.pressureZeroRaw, Math.round(Number(value)), Zcl.DataType.INT32);
        } else if (key.startsWith('pressure_ref_raw')) {
            await writeCustom(entity, ATTR.pressureRefRaw, Math.round(Number(value)), Zcl.DataType.INT32);
        } else if (key.startsWith('pressure_ref_mbar')) {
            await writeCustom(entity, ATTR.pressureRefMbar, Math.round(Number(value)), Zcl.DataType.UINT16);
        } else if (key.startsWith('temp_offset')) {
            await writeCustom(entity, ATTR.tempOffset, Math.round(Number(value) * 100), Zcl.DataType.INT16);
        } else if (key.startsWith('temp_scale')) {
            await writeCustom(entity, ATTR.tempScale, Math.round(Number(value)), Zcl.DataType.INT16);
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
    description: 'Two water meters: m³ totals, flow L/h, leak alarm, configurable base reading',
    ota: true,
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
     * v14: LpRestarts (0xFC00/0x0012) diagnostic, DebounceMs (0x0002) removed. */
    version: '14',
    // Names "1"/"2" make z2m strip the _1/_2 suffix from exposes and route
    // the matching toZigbee write to the correct endpoint.
    endpoint: (device) => ({default: 1, '1': 1, '2': 2}),
    fromZigbee: [fzVedgaBattery, fzVedgaBasic, fzVedgaMeter, fzVedgaCustom,
                 fzVedgaPressure, fzVedgaTemperature],
    toZigbee: [tzVedgaCustom, tzVedgaLocation],
    exposes: [
        e.battery(),
        e.voltage(),
        e.numeric('water_1', ea.STATE).withUnit('m³').withValueStep(0.001).withDescription('Meter 1 total volume'),
        e.numeric('water_2', ea.STATE).withUnit('m³').withValueStep(0.001).withDescription('Meter 2 total volume'),
        e.numeric('flow_1', ea.STATE).withUnit('L/h').withDescription('Meter 1 instantaneous flow'),
        e.numeric('pressure_1', ea.STATE).withUnit('kPa').withDescription('Cold water pressure (sensor EP1)'),
        e.numeric('temperature_1', ea.STATE).withUnit('°C').withDescription('Cold water temperature (sensor EP1)'),
        e.numeric('pressure_2', ea.STATE).withUnit('kPa').withDescription('Hot water pressure (sensor EP2)'),
        e.numeric('temperature_2', ea.STATE).withUnit('°C').withDescription('Hot water temperature (sensor EP2)'),
        e.binary('sensor_present_1', ea.STATE, true, false).withCategory('diagnostic')
            .withDescription('Sensor 1 detected on the bus'),
        e.binary('sensor_present_2', ea.STATE, true, false).withCategory('diagnostic')
            .withDescription('Sensor 2 detected on the bus'),
        e.numeric('sensor_status_1', ea.STATE).withCategory('diagnostic')
            .withDescription('Sensor 1 status bits (1 present, 2 read error)'),
        e.numeric('sensor_status_2', ea.STATE).withCategory('diagnostic')
            .withDescription('Sensor 2 status bits (1 present, 2 read error)'),
        e.numeric('pressure_raw_1', ea.STATE).withCategory('diagnostic').withDescription('Sensor 1 raw pressure'),
        e.numeric('pressure_raw_2', ea.STATE).withCategory('diagnostic').withDescription('Sensor 2 raw pressure'),
        e.numeric('temp_raw_1', ea.STATE).withCategory('diagnostic').withDescription('Sensor 1 raw temperature'),
        e.numeric('temp_raw_2', ea.STATE).withCategory('diagnostic').withDescription('Sensor 2 raw temperature'),
        e.numeric('pressure_zero_raw_1', ea.ALL).withCategory('config')
            .withDescription('Sensor 1: raw value at 0 bar (calibration)'),
        e.numeric('pressure_zero_raw_2', ea.ALL).withCategory('config')
            .withDescription('Sensor 2: raw value at 0 bar (calibration)'),
        e.numeric('pressure_ref_raw_1', ea.ALL).withCategory('config')
            .withDescription('Sensor 1: raw value at the reference pressure'),
        e.numeric('pressure_ref_raw_2', ea.ALL).withCategory('config')
            .withDescription('Sensor 2: raw value at the reference pressure'),
        e.numeric('pressure_ref_mbar_1', ea.ALL).withCategory('config')
            .withDescription('Sensor 1: reference pressure, mbar'),
        e.numeric('pressure_ref_mbar_2', ea.ALL).withCategory('config')
            .withDescription('Sensor 2: reference pressure, mbar'),
        e.numeric('temp_offset_1', ea.ALL).withCategory('config').withUnit('°C')
            .withDescription('Sensor 1: temperature offset'),
        e.numeric('temp_offset_2', ea.ALL).withCategory('config').withUnit('°C')
            .withDescription('Sensor 2: temperature offset'),
        e.numeric('temp_scale_1', ea.ALL).withCategory('config')
            .withDescription('Sensor 1: temperature scale, per-mille (1000 = 1.000)'),
        e.numeric('temp_scale_2', ea.ALL).withCategory('config')
            .withDescription('Sensor 2: temperature scale, per-mille (1000 = 1.000)'),
        e.numeric('flow_2', ea.STATE).withUnit('L/h').withDescription('Meter 2 instantaneous flow'),
        e.binary('leak_1', ea.STATE, true, false).withDescription('Meter 1 continuous-flow (leak) alarm'),
        e.binary('leak_2', ea.STATE, true, false).withDescription('Meter 2 continuous-flow (leak) alarm'),
        e.numeric('leak_after_hours_1', ea.ALL).withUnit('h').withValueMin(0).withValueMax(1092.25).withValueStep(0.25),
        e.numeric('leak_after_hours_2', ea.ALL).withUnit('h').withValueMin(0).withValueMax(1092.25).withValueStep(0.25),
        e.numeric('flow_window_1', ea.ALL).withUnit('s').withValueMin(10).withValueMax(3600),
        e.numeric('flow_window_2', ea.ALL).withUnit('s').withValueMin(10).withValueMax(3600),
        e.numeric('base_1', ea.ALL).withUnit('m³').withValueStep(0.001).withDescription('Meter 1 initial reading'),
        e.numeric('base_2', ea.ALL).withUnit('m³').withValueStep(0.001).withDescription('Meter 2 initial reading'),
        e.numeric('pulses_1', ea.STATE).withDescription('Meter 1 pulse count').withCategory('diagnostic'),
        e.numeric('pulses_2', ea.STATE).withDescription('Meter 2 pulse count').withCategory('diagnostic'),
        e.enum('leak_ack_1', ea.SET, ['ack']).withDescription('Acknowledge the meter 1 leak alarm'),
        e.enum('leak_ack_2', ea.SET, ['ack']).withDescription('Acknowledge the meter 2 leak alarm'),
        e.enum('board', ea.STATE, ['devkitc1', 'supermini']).withCategory('diagnostic')
            .withDescription('Board variant (read-only)'),
        e.numeric('battery_mv', ea.STATE).withUnit('mV').withCategory('diagnostic')
            .withDescription('Battery voltage, exact (read-only)'),
        e.numeric('radio_active_permille', ea.STATE).withUnit('‰').withCategory('diagnostic')
            .withDescription('Diagnostic: per-mille of 1/min radio probes with the radio actively RX/TX ' +
                             '(0 = sleeps between polls, ~1000 = radio never sleeps)'),
        e.numeric('lp_restarts', ea.STATE).withCategory('diagnostic')
            .withDescription('Automatic LP core restarts by the safety net (read-only)'),
        e.text('location_1', ea.ALL).withDescription('Meter 1 location'),
        e.text('location_2', ea.ALL).withDescription('Meter 2 location'),
    ],
    configure: async (device, coordinatorEndpoint, logger) => {
        const ep1 = device.getEndpoint(1);
        const ep2 = device.getEndpoint(2);

        await reporting.bind(ep1, coordinatorEndpoint, ['seMetering', 'genPowerCfg']);
        await reporting.bind(ep2, coordinatorEndpoint, ['seMetering']);

        // Initial reads so values appear without waiting for the first report.
        await ep1.read('seMetering', ['currentSummDelivered', 'instantaneousDemand', 'status']).catch(() => {});
        await ep2.read('seMetering', ['currentSummDelivered', 'instantaneousDemand', 'status']).catch(() => {});
        await ep1.read('genPowerCfg', ['batteryPercentageRemaining', 'batteryVoltage']).catch(() => {});
        await ep1.read('genBasic', ['locationDesc']).catch(() => {});
        await ep2.read('genBasic', ['locationDesc']).catch(() => {});

        // The custom-cluster read must be split: one Read Attributes with all
        // 15 attributes overflows a single ZCL frame (~80 bytes) and the whole
        // response is lost (values stay N/A in the frontend).
        const vedgaCore = [ATTR.pulseCount, ATTR.pulsesPerLiter, ATTR.leakAfterMinutes, ATTR.flowWindowSeconds,
            ATTR.baseVolumeMl];
        const vedgaDiag = [ATTR.boardType, ATTR.radioActive, ATTR.batteryMv, ATTR.sensorStatus,
            ATTR.pressureRaw, ATTR.tempRaw, ATTR.lpRestarts];
        const vedgaCal = [ATTR.pressureZeroRaw, ATTR.pressureRefRaw, ATTR.pressureRefMbar, ATTR.tempOffset,
            ATTR.tempScale];

        for (const ep of [ep1, ep2]) {
            await ep.read(VEDGA_CLUSTER, vedgaCore).catch(() => {});
            await ep.read(VEDGA_CLUSTER, vedgaDiag).catch(() => {});
            await ep.read(VEDGA_CLUSTER, vedgaCal).catch(() => {});
        }

        // Sensor clusters (0x0403 / 0x0402): initial values, 0x8000 = absent.
        await ep1.read('msPressureMeasurement', ['measuredValue']).catch(() => {});
        await ep1.read('msTemperatureMeasurement', ['measuredValue']).catch(() => {});
        await ep2.read('msPressureMeasurement', ['measuredValue']).catch(() => {});
        await ep2.read('msTemperatureMeasurement', ['measuredValue']).catch(() => {});

        // battery_mv is a custom-cluster attribute: configure its reporting too,
        // otherwise the device only sends it on demand (BOOT/configure).
        await ep1.configureReporting(VEDGA_CLUSTER, [
            {attribute: {ID: ATTR.batteryMv, type: Zcl.DataType.UINT16}, minimumReportInterval: 60, maximumReportInterval: 900, reportableChange: 5},
            {attribute: {ID: ATTR.radioActive, type: Zcl.DataType.UINT16}, minimumReportInterval: 300, maximumReportInterval: 3600, reportableChange: 10},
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
                {attribute: 'instantaneousDemand', minimumReportInterval: 60, maximumReportInterval: 3600, reportableChange: 5},
                {attribute: 'status', minimumReportInterval: 60, maximumReportInterval: 3600, reportableChange: 1},
            ]).catch(() => {});

            await ep.configureReporting(VEDGA_CLUSTER, [
                {attribute: {ID: ATTR.pulseCount, type: Zcl.DataType.UINT32}, minimumReportInterval: 1, maximumReportInterval: 3600, reportableChange: 1},
                {attribute: {ID: ATTR.sensorStatus, type: Zcl.DataType.UINT8}, minimumReportInterval: 60, maximumReportInterval: 3600, reportableChange: 1},
            ]).catch(() => {});
        }
    },
};

export default definition;
