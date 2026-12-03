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
    debounceMs: 0x0002,
    leakAfterMinutes: 0x0003,
    leakAck: 0x0004,
    flowWindowSeconds: 0x0005,
    baseVolumeMl: 0x0006,
    boardType: 0x0007,
    radioActive: 0x0008,
    batteryMv: 0x0009,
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
    key: ['leak_after_hours', 'flow_window', 'base', 'leak_ack'],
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
     * v5: radio_active_permille diagnostic (0xFC00/0x0008). */
    version: '5',
    // Names "1"/"2" make z2m strip the _1/_2 suffix from exposes and route
    // the matching toZigbee write to the correct endpoint.
    endpoint: (device) => ({default: 1, '1': 1, '2': 2}),
    fromZigbee: [fzVedgaBattery, fzVedgaBasic, fzVedgaMeter, fzVedgaCustom],
    toZigbee: [tzVedgaCustom, tzVedgaLocation],
    exposes: [
        e.battery(),
        e.voltage(),
        e.numeric('water_1', ea.STATE).withUnit('m³').withValueStep(0.001).withDescription('Meter 1 total volume'),
        e.numeric('water_2', ea.STATE).withUnit('m³').withValueStep(0.001).withDescription('Meter 2 total volume'),
        e.numeric('flow_1', ea.STATE).withUnit('L/h').withDescription('Meter 1 instantaneous flow'),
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

        await ep1.read(VEDGA_CLUSTER, [ATTR.pulseCount, ATTR.pulsesPerLiter, ATTR.leakAfterMinutes,
            ATTR.flowWindowSeconds, ATTR.baseVolumeMl, ATTR.boardType, ATTR.radioActive, ATTR.batteryMv]).catch(() => {});
        await ep2.read(VEDGA_CLUSTER, [ATTR.pulseCount, ATTR.pulsesPerLiter, ATTR.leakAfterMinutes,
            ATTR.flowWindowSeconds, ATTR.baseVolumeMl]).catch(() => {});

        await ep1.configureReporting('genPowerCfg', [
            {attribute: 'batteryPercentageRemaining', minimumReportInterval: 60, maximumReportInterval: 3600, reportableChange: 2},
            {attribute: 'batteryVoltage', minimumReportInterval: 60, maximumReportInterval: 3600, reportableChange: 1},
        ]).catch(() => {});

        for (const ep of [ep1, ep2]) {
            await ep.configureReporting('seMetering', [
                {attribute: 'currentSummDelivered', minimumReportInterval: 1, maximumReportInterval: 3600, reportableChange: 1000},
                {attribute: 'instantaneousDemand', minimumReportInterval: 60, maximumReportInterval: 3600, reportableChange: 5},
                {attribute: 'status', minimumReportInterval: 60, maximumReportInterval: 3600, reportableChange: 1},
            ]).catch(() => {});

            await ep.configureReporting(VEDGA_CLUSTER, [
                {attribute: {ID: ATTR.pulseCount, type: Zcl.DataType.UINT32}, minimumReportInterval: 1, maximumReportInterval: 3600, reportableChange: 1},
            ]).catch(() => {});
        }
    },
};

export default definition;
