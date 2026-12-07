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
 */

import test from 'node:test';
import assert from 'node:assert/strict';

import {Zcl} from 'zigbee-herdsman';

import definition from '../vedga_smart_meter.mjs';

const VEDGA_CLUSTER = 0xFC00;
const ATTR = {
    pulseCount: 0x0000,
    leakAfterMinutes: 0x0003,
    leakAck: 0x0004,
    flowWindowSeconds: 0x0005,
    baseVolumeMl: 0x0006,
    boardType: 0x0007,
    radioActive: 0x0008,
    batteryMv: 0x0009,
    pressureRaw: 0x000a,
    pressureZeroRaw: 0x000c,
    pressureRefMbar: 0x000e,
    tempOffset: 0x000f,
    sensorStatus: 0x0010,
    tempScale: 0x0011,
    lpRestarts: 0x0012,
};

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

test('lp_restarts is exposed as a diagnostic state', () => {
    const exp = definition.exposes.find((e) => e.property === 'lp_restarts');
    assert.ok(exp, 'lp_restarts expose');
    assert.equal(exp.access, 1);
    assert.equal(exp.category, 'diagnostic');
});

test('custom-cluster fromZigbee matches the decimal cluster name', () => {
    assert.equal(fromZigbee('64512').cluster, '64512');
});

/* --- meter / battery / sensors ----------------------------------------- */

test('metering reports become m3, L/h and the leak flag', () => {
    assert.deepEqual(convert('seMetering', {currentSummDelivered: 123456}), {water_1: 0.123});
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
    assert.deepEqual(convert('msPressureMeasurement', {measuredValue: 1234}), {pressure_1: 123.4});
    assert.deepEqual(convert('msTemperatureMeasurement', {measuredValue: 2345}), {temperature_1: 23.45});
    assert.deepEqual(convert('msPressureMeasurement', {measuredValue: -32768}, 2), {pressure_2: null});
    assert.deepEqual(convert('msTemperatureMeasurement', {measuredValue: -32768}, 2), {temperature_2: null});
});

test('location is published per endpoint', () => {
    assert.deepEqual(convert('genBasic', {locationDesc: 'Кухня'}), {location_1: 'Кухня'});
    assert.deepEqual(convert('genBasic', {locationDesc: 'Ванная'}, 2), {location_2: 'Ванная'});
});

/* --- custom cluster ---------------------------------------------------- */

test('board variant is mapped and unknown ids are passed through', () => {
    assert.deepEqual(convert('64512', {[ATTR.boardType]: 1}), {board: 'devkitc1'});
    assert.deepEqual(convert('64512', {[ATTR.boardType]: 2}), {board: 'supermini'});
    assert.deepEqual(convert('64512', {[ATTR.boardType]: 3}), {board: 3});
});

test('diagnostic attributes live on endpoint 1 only', () => {
    assert.deepEqual(convert('64512', {[ATTR.batteryMv]: 4123}), {battery_mv: 4123});
    assert.deepEqual(convert('64512', {[ATTR.lpRestarts]: 2}), {lp_restarts: 2});
    assert.deepEqual(convert('64512', {[ATTR.batteryMv]: 4123, [ATTR.lpRestarts]: 2}, 2), {});
});

test('per-endpoint attributes are published for both meters', () => {
    assert.deepEqual(convert('64512', {[ATTR.pulseCount]: 7}, 2), {pulses_2: 7});
    assert.deepEqual(convert('64512', {[ATTR.leakAfterMinutes]: 90}, 2), {leak_after_hours_2: 1.5});
    assert.deepEqual(convert('64512', {[ATTR.flowWindowSeconds]: 60}, 1), {flow_window_1: 60});
    assert.deepEqual(convert('64512', {[ATTR.baseVolumeMl]: 1500000}, 1), {base_1: 1.5});
});

test('sensor status is split into status bits and presence', () => {
    assert.deepEqual(convert('64512', {[ATTR.sensorStatus]: 3}), {sensor_status_1: 3, sensor_present_1: true});
    assert.deepEqual(convert('64512', {[ATTR.sensorStatus]: 2}), {sensor_status_1: 2, sensor_present_1: false});
});

test('temperature offset is scaled from 0.01 C units', () => {
    assert.deepEqual(convert('64512', {[ATTR.tempOffset]: -50}), {temp_offset_1: -0.5});
    assert.deepEqual(convert('64512', {[ATTR.tempScale]: -1194}), {temp_scale_1: -1194});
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

test('leak_after_hours is written as minutes', async () => {
    const {calls, entity} = fakeWriter();
    const res = await toZigbee('leak_after_hours').convertSet(entity, 'leak_after_hours_1', 2, {});
    assert.deepEqual(calls[0], {cluster: VEDGA_CLUSTER, attrs: {[ATTR.leakAfterMinutes]: {value: 120, type: Zcl.DataType.UINT16}}});
    assert.deepEqual(res.state, {leak_after_hours_1: 2});
});

test('flow_window is clamped to 10..3600 s', async () => {
    const {calls, entity} = fakeWriter();
    await toZigbee('flow_window').convertSet(entity, 'flow_window_1', 5, {});
    await toZigbee('flow_window').convertSet(entity, 'flow_window_2', 5000, {});
    assert.equal(calls[0].attrs[ATTR.flowWindowSeconds].value, 10);
    assert.equal(calls[1].attrs[ATTR.flowWindowSeconds].value, 3600);
});

test('base volume is converted to millilitres (UINT48)', async () => {
    const {calls, entity} = fakeWriter();
    await toZigbee('base').convertSet(entity, 'base_1', 1.5, {});
    assert.deepEqual(calls[0].attrs[ATTR.baseVolumeMl], {value: 1500000, type: Zcl.DataType.UINT48});
});

test('calibration and ack writes use the documented types', async () => {
    const {calls, entity} = fakeWriter();
    await toZigbee('pressure_zero_raw').convertSet(entity, 'pressure_zero_raw_1', 123, {});
    await toZigbee('pressure_ref_mbar').convertSet(entity, 'pressure_ref_mbar_2', 1000, {});
    await toZigbee('temp_offset').convertSet(entity, 'temp_offset_1', 0.25, {});
    await toZigbee('temp_scale').convertSet(entity, 'temp_scale_2', -1194, {});
    await toZigbee('leak_ack').convertSet(entity, 'leak_ack_1', 'ack', {});

    assert.deepEqual(calls[0].attrs[ATTR.pressureZeroRaw], {value: 123, type: Zcl.DataType.INT32});
    assert.deepEqual(calls[1].attrs[ATTR.pressureRefMbar], {value: 1000, type: Zcl.DataType.UINT16});
    assert.deepEqual(calls[2].attrs[ATTR.tempOffset], {value: 25, type: Zcl.DataType.INT16});
    assert.deepEqual(calls[3].attrs[ATTR.tempScale], {value: -1194, type: Zcl.DataType.INT16});
    assert.deepEqual(calls[4].attrs[ATTR.leakAck], {value: 1, type: Zcl.DataType.UINT16});
});

test('location is truncated to 16 bytes and written to genBasic', async () => {
    const {calls, entity} = fakeWriter();
    await toZigbee('location').convertSet(entity, 'location_1', 'abcdefghijklmnopqrstuvwxyz', {});
    assert.equal(calls[0].cluster, 'genBasic');
    assert.equal(calls[0].attrs.locationDesc.length, 16);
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
    assert.equal(custom.length, 6); /* three groups × two endpoints */
    for (const group of custom) {
        assert.ok(group.attrs.length <= 8, `group of ${group.attrs.length} attributes`);
    }
    const all = custom.flatMap((c) => c.attrs);
    /* leakAck is a write-only action: configure must not read it. */
    const readable = Object.entries(ATTR)
        .filter(([name]) => name !== 'leakAck')
        .map(([, id]) => id);
    for (const attr of readable) {
        assert.ok(all.includes(attr), `attribute 0x${attr.toString(16)} is read`);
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
