/*
 * Host tests of the Vedga Smart Meter external converter (zigbee2mqtt).
 *
 * The converter is pure logic: fromZigbee/toZigbee entries over herdsman
 * messages, plus configure() over the endpoint API. No device is involved, so
 * these tests run in CI with node --test.
 *
 * Several checks guard historical regressions documented in AGENTS.md:
 * the custom cluster must match '64512' (0xFC00), fromZigbee must not throw on
 * a missing msg.data, and the custom-cluster read must stay split.
 *
 * v16 (task 20): attribute IDs renumbered and frozen; raw calibration is gone
 * (set-point actions instead); leak threshold in minutes; ChannelStatus /
 * DeviceStatus diagnostics.
 */

import test from 'node:test';
import assert from 'node:assert/strict';

import {Zcl} from 'zigbee-herdsman';

import definition from '../vedga_smart_meter.mjs';

const VEDGA_CLUSTER = 0xFC00;
/* Frozen attribute IDs of the firmware (0.17.0) — keep in sync with the
 * VEDGA_ATTR_* enum in main/app_config.h. */
const ATTR = {
    pulseCount: 0x0000,
    mlPerPulse: 0x0001,
    leakAfterMinutes: 0x0002,
    leakAck: 0x0003,
    flowWindowSeconds: 0x0004,
    setCurrentVolumeMl: 0x0005,
    boardType: 0x0006,
    batteryMv: 0x0007,
    pressureSetPointMbar: 0x0008,
    tempSetPoint: 0x0009,
    channelStatus: 0x000a,
    deviceStatus: 0x000b,
    rippleWindowMs: 0x0100,
    rippleThresholdMbar: 0x0101,
    rippleForce: 0x0102,
    rippleMbar: 0x0103,
    ripplePct: 0x0104,
    rippleInfo: 0x0105,
    reedEdges: 0x0106,
    reedUnstable: 0x0107,
    reedPulse: 0x0108,
};
/* Attributes the firmware registers as write-only actions. */
const WRITE_ONLY = ['leakAck', 'setCurrentVolumeMl', 'pressureSetPointMbar', 'tempSetPoint'];
/* Attributes that only exist on EP1. */
const EP1_ONLY = ['boardType', 'batteryMv', 'deviceStatus',
    'rippleWindowMs', 'rippleThresholdMbar', 'rippleForce'];
/* Reported by the device (send_attr_report), not read in configure. */
const REPORT_ONLY = ['reedEdges', 'reedUnstable', 'reedPulse'];

function fromZigbee(cluster) {
    const entry = definition.fromZigbee.find((c) => c.cluster === cluster);
    assert.ok(entry, `fromZigbee entry for ${cluster}`);
    return entry;
}

function toZigbee(key) {
    const entry = definition.toZigbee.find((c) => c.key.includes(key));
    assert.ok(entry, `toZigbee entry for ${key}`);
    return entry;
}

function message(data, ep = 1) {
    return {endpoint: {ID: ep}, data};
}

function convert(cluster, data, ep = 1) {
    return fromZigbee(cluster).convert({}, message(data, ep), () => {}, {}, {});
}

/* --- definition -------------------------------------------------------- */

test('model identity matches the firmware Basic cluster', () => {
    assert.deepEqual(definition.zigbeeModel, ['Vedga Smart Meter']);
    assert.equal(definition.model, 'Vedga Smart Meter');
    assert.equal(definition.vendor, 'Vedga');
    assert.equal(definition.ota, true);
});

test('endpoint map keeps the _1/_2 suffix routing', () => {
    assert.deepEqual(definition.endpoint({}), {default: 1, '1': 1, '2': 2});
});

test('converter version is v18 (1 impulse per 10 litres)', () => {
    assert.equal(definition.version, '18');
});

test('custom-cluster fromZigbee matches the decimal cluster name', () => {
    assert.equal(fromZigbee('64512').cluster, '64512');
});

/* --- meter / battery / sensors ----------------------------------------- */

test('metering reports become m3, L/h and the leak flag', () => {
    assert.deepEqual(convert('seMetering', {currentSummDelivered: 123456}), {water_1: 0.1235});
    assert.deepEqual(convert('seMetering', {instantaneousDemand: 42}), {flow_1: 42});
    assert.deepEqual(convert('seMetering', {status: 1}), {leak_1: true});
    assert.deepEqual(convert('seMetering', {status: 2}, 2), {leak_2: false});
});

test('battery 0xff (ADC disabled) is filtered out', () => {
    assert.deepEqual(convert('genPowerCfg', {batteryPercentageRemaining: 0xff}), {});
    assert.deepEqual(convert('genPowerCfg', {batteryPercentageRemaining: 152, batteryVoltage: 33}),
        {battery: 76, voltage: 3.3});
});

test('pressure and temperature: invalid 0x8000 becomes null', () => {
    assert.deepEqual(convert('msPressureMeasurement', {measuredValue: 1234}), {pressure_1: 123.4, pressure_bar_1: 1.234});
    assert.deepEqual(convert('msTemperatureMeasurement', {measuredValue: 2345}), {temperature_1: 23.45});
    assert.deepEqual(convert('msPressureMeasurement', {measuredValue: -32768}, 2), {pressure_2: null, pressure_bar_2: null});
    assert.deepEqual(convert('msTemperatureMeasurement', {measuredValue: -32768}, 2), {temperature_2: null});
});

test('location is published per endpoint', () => {
    assert.deepEqual(convert('genBasic', {locationDesc: 'Кухня'}), {location_1: 'Кухня'});
    assert.deepEqual(convert('genBasic', {locationDesc: 'Ванная'}, 2), {location_2: 'Ванная'});
});

/* --- custom cluster: fromZigbee ----------------------------------------- */

test('board variant is mapped and unknown ids are passed through', () => {
    assert.deepEqual(convert('64512', {[ATTR.boardType]: 1}), {board: 'devkitc1'});
    assert.deepEqual(convert('64512', {[ATTR.boardType]: 2}), {board: 'supermini'});
    assert.deepEqual(convert('64512', {[ATTR.boardType]: 3}), {board: 3});
});

test('battery_mv and device status live on endpoint 1 only', () => {
    assert.deepEqual(convert('64512', {[ATTR.batteryMv]: 4123, [ATTR.deviceStatus]: 1}),
        {battery_mv: 4123, device_status: 1, device_lp_restarted: true});
    assert.deepEqual(convert('64512', {[ATTR.batteryMv]: 4123, [ATTR.deviceStatus]: 1}, 2), {});
    assert.deepEqual(convert('64512', {[ATTR.deviceStatus]: 0}), {device_status: 0, device_lp_restarted: false});
});

test('per-endpoint attributes are published for both meters', () => {
    assert.deepEqual(convert('64512', {[ATTR.pulseCount]: 7}, 2), {pulses_2: 7});
    assert.deepEqual(convert('64512', {[ATTR.leakAfterMinutes]: 90}, 2), {leak_after_minutes_2: 90});
    assert.deepEqual(convert('64512', {[ATTR.flowWindowSeconds]: 60}, 1), {flow_window_1: 60});
});

test('channel status is split into number and derived binaries', () => {
    assert.deepEqual(convert('64512', {[ATTR.channelStatus]: 0x01}),
        {channel_status_1: 1, sensor_present_1: true, sensor_error_1: false, counter_noisy_1: false,
         ripple_anomaly_1: false});
    assert.deepEqual(convert('64512', {[ATTR.channelStatus]: 0x02}),
        {channel_status_1: 2, sensor_present_1: false, sensor_error_1: true, counter_noisy_1: false,
         ripple_anomaly_1: false});
    assert.deepEqual(convert('64512', {[ATTR.channelStatus]: 0x0f}, 2),
        {channel_status_2: 15, sensor_present_2: true, sensor_error_2: true, counter_noisy_2: true,
         ripple_anomaly_2: false});
    assert.deepEqual(convert('64512', {[ATTR.channelStatus]: 0x10}),
        {channel_status_1: 16, sensor_present_1: false, sensor_error_1: false, counter_noisy_1: false,
         ripple_anomaly_1: true});
});

test('ripple attributes are decoded per endpoint', () => {
    assert.deepEqual(convert('64512', {[ATTR.rippleMbar]: 0xffff}),
        {ripple_mbar_1: null});
    assert.deepEqual(convert('64512', {[ATTR.rippleMbar]: 242, [ATTR.ripplePct]: 3954}, 2),
        {ripple_mbar_2: 242, ripple_pct_2: 39.54});
    assert.deepEqual(convert('64512', {[ATTR.rippleInfo]: 0x0511}),
        {ripple_samples_1: 17, ripple_crossings_1: 5});
});

test('reed diagnostics are decoded per endpoint', () => {
    assert.deepEqual(convert('64512', {[ATTR.reedEdges]: 150, [ATTR.reedUnstable]: 80, [ATTR.reedPulse]: 9}, 2),
        {reed_edges_2: 150, reed_unstable_2: 80, reed_pulse_2: 9});
});

test('pulse weight (mlPerPulse) is exposed as litres per pulse', () => {
    assert.deepEqual(convert('64512', {[ATTR.mlPerPulse]: 10000}), {liters_per_pulse_1: 10});
    assert.deepEqual(convert('64512', {[ATTR.mlPerPulse]: 1000}, 2), {liters_per_pulse_2: 1});
});

test('fromZigbee survives an empty message (regression: missing data)', () => {
    assert.deepEqual(convert('64512', {}), {});
    assert.deepEqual(convert('seMetering', {}), {});
    assert.deepEqual(convert('genPowerCfg', {}), {});
});

/* --- toZigbee ---------------------------------------------------------- */

function fakeWriter() {
    const calls = [];
    return {
        calls,
        entity: {
            write: async (cluster, attrs) => {
                calls.push({cluster, attrs});
            },
        },
    };
}

test('leak_after_minutes is written as minutes (v16, was hours)', async () => {
    const {calls, entity} = fakeWriter();
    const res = await toZigbee('leak_after_minutes').convertSet(entity, 'leak_after_minutes_1', 120, {});
    assert.deepEqual(calls[0],
        {cluster: VEDGA_CLUSTER, attrs: {[ATTR.leakAfterMinutes]: {value: 120, type: Zcl.DataType.UINT16}}});
    assert.deepEqual(res.state, {leak_after_minutes_1: 120});
});

test('flow_window is clamped to 10..3600 s', async () => {
    const {calls, entity} = fakeWriter();
    await toZigbee('flow_window').convertSet(entity, 'flow_window_1', 5, {});
    await toZigbee('flow_window').convertSet(entity, 'flow_window_2', 5000, {});
    assert.equal(calls[0].attrs[ATTR.flowWindowSeconds].value, 10);
    assert.equal(calls[1].attrs[ATTR.flowWindowSeconds].value, 3600);
});

test('current reading is converted to millilitres (UINT48)', async () => {
    const {calls, entity} = fakeWriter();
    await toZigbee('current').convertSet(entity, 'current_1', 12.345, {});
    assert.deepEqual(calls[0].attrs[ATTR.setCurrentVolumeMl], {value: 12345000, type: Zcl.DataType.UINT48});
});

test('pressure_cal: 0 is the zero point, >0 the reference point (bar → mbar)', async () => {
    const {calls, entity} = fakeWriter();
    await toZigbee('pressure_cal').convertSet(entity, 'pressure_cal_1', 0, {});
    await toZigbee('pressure_cal').convertSet(entity, 'pressure_cal_2', 4.006, {});
    assert.deepEqual(calls[0].attrs[ATTR.pressureSetPointMbar], {value: 0, type: Zcl.DataType.UINT16});
    assert.deepEqual(calls[1].attrs[ATTR.pressureSetPointMbar], {value: 4006, type: Zcl.DataType.UINT16});
});

test('liters_per_pulse is written as millilitres (UINT32)', async () => {
    const {calls, entity} = fakeWriter();
    await toZigbee('liters_per_pulse').convertSet(entity, 'liters_per_pulse_1', 10, {});
    assert.deepEqual(calls[0].attrs[ATTR.mlPerPulse], {value: 10000, type: Zcl.DataType.UINT32});
});

test('temp_cal is converted to 0.01 C units (INT16)', async () => {
    const {calls, entity} = fakeWriter();
    await toZigbee('temp_cal').convertSet(entity, 'temp_cal_1', 17.5, {});
    await toZigbee('temp_cal').convertSet(entity, 'temp_cal_2', -5.25, {});
    assert.deepEqual(calls[0].attrs[ATTR.tempSetPoint], {value: 1750, type: Zcl.DataType.INT16});
    assert.deepEqual(calls[1].attrs[ATTR.tempSetPoint], {value: -525, type: Zcl.DataType.INT16});
});

test('ripple config writes use the documented types and clamps', async () => {
    const {calls, entity} = fakeWriter();
    await toZigbee('ripple_window').convertSet(entity, 'ripple_window', 20, {});
    await toZigbee('ripple_window').convertSet(entity, 'ripple_window', 9000, {});
    await toZigbee('ripple_threshold').convertSet(entity, 'ripple_threshold', 100, {});
    await toZigbee('ripple_force').convertSet(entity, 'ripple_force', true, {});
    assert.equal(calls[0].attrs[ATTR.rippleWindowMs].value, 50);
    assert.equal(calls[1].attrs[ATTR.rippleWindowMs].value, 5000);
    assert.deepEqual(calls[2].attrs[ATTR.rippleThresholdMbar], {value: 100, type: Zcl.DataType.UINT16});
    assert.deepEqual(calls[3].attrs[ATTR.rippleForce], {value: 1, type: Zcl.DataType.UINT8});
});

test('leak_ack write stays UINT16', async () => {
    const {calls, entity} = fakeWriter();
    await toZigbee('leak_ack').convertSet(entity, 'leak_ack_1', 'ack', {});
    assert.deepEqual(calls[0].attrs[ATTR.leakAck], {value: 1, type: Zcl.DataType.UINT16});
});

test('location is truncated to 16 bytes and written to genBasic', async () => {
    const {calls, entity} = fakeWriter();
    await toZigbee('location').convertSet(entity, 'location_1', 'abcdefghijklmnopqrstuvwxyz', {});
    assert.equal(calls[0].cluster, 'genBasic');
    assert.equal(calls[0].attrs.locationDesc.length, 16);
});

/* --- exposes ----------------------------------------------------------- */

test('removed v15 properties are gone from exposes and toZigbee keys', () => {
    const gone = ['base_1', 'base_2', 'leak_after_hours_1', 'leak_after_hours_2',
        'pressure_raw_1', 'temp_raw_1', 'pressure_zero_raw_1', 'pressure_ref_raw_1',
        'pressure_ref_mbar_1', 'temp_offset_1', 'temp_scale_1', 'sensor_status_1',
        'lp_restarts', 'radio_active_permille'];
    for (const prop of gone) {
        assert.ok(!definition.exposes.some((e) => e.property === prop), `${prop} is not exposed`);
    }
    for (const key of ['base', 'leak_after_hours', 'pressure_zero_raw', 'pressure_ref_raw',
        'pressure_ref_mbar', 'temp_offset', 'temp_scale']) {
        assert.ok(!definition.toZigbee.some((t) => t.key.includes(key)), `${key} is not writable`);
    }
});

test('new v16 set-point properties are exposed as write-only', () => {
    for (const prop of ['current_1', 'current_2', 'pressure_cal_1', 'pressure_cal_2',
        'temp_cal_1', 'temp_cal_2']) {
        const exp = definition.exposes.find((e) => e.property === prop);
        assert.ok(exp, `${prop} expose`);
        assert.equal(exp.access, 2, `${prop} is SET-only`); /* ea.SET = 2 */
    }
});

test('v18 exposes liters_per_pulse (writable) and pressure_bar (state)', () => {
    for (const prop of ['liters_per_pulse_1', 'liters_per_pulse_2']) {
        const exp = definition.exposes.find((e) => e.property === prop);
        assert.ok(exp, `${prop} expose`);
        assert.equal(exp.access, 7, `${prop} is ALL`); /* ea.ALL = STATE|SET|GET = 7 */
    }
    for (const prop of ['pressure_bar_1', 'pressure_bar_2']) {
        const exp = definition.exposes.find((e) => e.property === prop);
        assert.ok(exp, `${prop} expose`);
        assert.equal(exp.access, 1, `${prop} is STATE`); /* ea.STATE = 1 */
    }
});

/* --- configure --------------------------------------------------------- */

function fakeDevice() {
    const calls = [];
    const makeEndpoint = (id) => ({
        ID: id,
        supportsInputCluster: () => true,
        bind: async (cluster) => {
            calls.push({kind: 'bind', ep: id, cluster});
        },
        read: async (cluster, attrs) => {
            calls.push({kind: 'read', ep: id, cluster, attrs});
        },
        configureReporting: async (cluster, items) => {
            calls.push({kind: 'reporting', ep: id, cluster, items});
        },
    });
    return {
        calls,
        device: {getEndpoint: (id) => makeEndpoint(id)},
        coordinator: makeEndpoint(1),
    };
}

test('configure binds both endpoints to metering and battery', async () => {
    const {calls, device, coordinator} = fakeDevice();
    await definition.configure(device, coordinator, console);

    const binds = calls.filter((c) => c.kind === 'bind');
    assert.ok(binds.some((c) => c.ep === 1 && c.cluster === 'seMetering'));
    assert.ok(binds.some((c) => c.ep === 1 && c.cluster === 'genPowerCfg'));
    assert.ok(binds.some((c) => c.ep === 2 && c.cluster === 'seMetering'));
});

test('configure splits the custom-cluster reads (ZCL frame overflow)', async () => {
    const {calls, device, coordinator} = fakeDevice();
    await definition.configure(device, coordinator, console);

    const custom = calls.filter((c) => c.kind === 'read' && c.cluster === VEDGA_CLUSTER);
    /* Per endpoint: core + channelStatus + ripple outputs; EP1 additionally
     * board/battery, the device status and the ripple config. */
    assert.equal(custom.length, 9);
    for (const group of custom) {
        assert.ok(group.attrs.length <= 8, `group of ${group.attrs.length} attributes`);
    }
    const all = custom.flatMap((c) => c.attrs);
    /* Every readable attribute is read; write-only actions are not. */
    for (const [name, id] of Object.entries(ATTR)) {
        if (WRITE_ONLY.includes(name)) {
            assert.ok(!all.includes(id), `${name} (write-only) is not read`);
        } else if (REPORT_ONLY.includes(name)) {
            assert.ok(!all.includes(id), `${name} is reported, not read`);
        } else {
            assert.ok(all.includes(id), `${name} is read`);
        }
    }
    /* EP1-only diagnostics must not be read on EP2. */
    for (const name of EP1_ONLY) {
        const id = ATTR[name];
        assert.ok(!custom.some((c) => c.ep === 2 && c.attrs.includes(id)), `${name} stays off EP2`);
    }
});

test('configure reads the sensor clusters on both endpoints', async () => {
    const {calls, device, coordinator} = fakeDevice();
    await definition.configure(device, coordinator, console);

    for (const ep of [1, 2]) {
        assert.ok(calls.some((c) => c.kind === 'read' && c.ep === ep && c.cluster === 'msPressureMeasurement'));
        assert.ok(calls.some((c) => c.kind === 'read' && c.ep === ep && c.cluster === 'msTemperatureMeasurement'));
        assert.ok(calls.some((c) => c.kind === 'reporting' && c.ep === ep && c.cluster === 'seMetering'));
    }
});
