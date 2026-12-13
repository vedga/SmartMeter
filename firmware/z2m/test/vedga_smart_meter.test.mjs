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
 * v20 (0.20.0): flow/leak removed (1 impulse = 10 l makes both meaningless);
 * custom-cluster attribute IDs renumbered without gaps and frozen again; the
 * noisy reed contact moved into the standard Metering Status bit0 (CheckMeter)
 * and exposed as check_meter.
 *
 * v21: HA long-term statistics metadata (device_class/state_class) injected
 * via meta.overrideHaDiscoveryPayload; the duplicate kPa pressure properties
 * (pressure_1/2) were removed — one pressure entity per channel (bar).
 *
 * v22: HA discovery fixes — current_1/2 expose a range HA accepts (step >=
 * 0.001 for m³, explicit 0..99999.999), all number entities are forced to the
 * box input mode, the update entity renders the semantic version instead of
 * the raw Zigbee file version, temp_cal_1/2 span the sensor range.
 *
 * v24: device wall clock (task 25, AGENTS.md 25) — the device serves the
 * standard Time cluster 0x000A (LocalTime reported every cycle); exposed as
 * local_time / time_synced / time_offset, genTime read in configure.
 *
 * v25: attribute tidy-up (task 26, AGENTS.md 26) — the board code moved to
 * the standard Basic HWVersion, the sensor diagnostics to the standard
 * Analog Input (Basic) 0x000C (sensor_reliability enum + sensor_error
 * binary replace channel_status/sensor_present); new pipe_empty from the
 * Metering Status bit3; check_meter also covers an LP-core restart. The
 * free custom IDs 0x0003/0x0007 are not processed.
 */

import test from 'node:test';
import assert from 'node:assert/strict';

import {Zcl} from 'zigbee-herdsman';

import definition from '../vedga_smart_meter.mjs';

const VEDGA_CLUSTER = 0xFC00;
/* Attribute IDs of the firmware's custom cluster — keep in sync with the
 * VEDGA_ATTR_* enum in main/app_config.h. 0x0003 (former BoardType) and
 * 0x0007 (former ChannelStatus) are FREE since 0.22.0 (task 26) and MUST NOT
 * be processed by the converter (regression test below). */
const ATTR = {
    pulseCount: 0x0000,
    mlPerPulse: 0x0001,
    setCurrentVolumeMl: 0x0002,
    batteryMv: 0x0004,
    pressureSetPointMbar: 0x0005,
    tempSetPoint: 0x0006,
    deviceStatus: 0x0008,
};
/* Attributes the firmware registers as write-only actions. */
const WRITE_ONLY = ['setCurrentVolumeMl', 'pressureSetPointMbar', 'tempSetPoint'];
/* Attributes that only exist on EP1. */
const EP1_ONLY = ['batteryMv', 'deviceStatus'];
/* Reported by the device (send_attr_report), not read in configure. */
const REPORT_ONLY = [];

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

test('converter version is v26 (device status bits, 0.22.2)', () => {
    assert.equal(definition.version, '26');
});

test('custom-cluster fromZigbee matches the decimal cluster name', () => {
    assert.equal(fromZigbee('64512').cluster, '64512');
});

/* --- meter / battery / sensors ----------------------------------------- */

test('metering reports become m3, check_meter and pipe_empty', () => {
    assert.deepEqual(convert('seMetering', {currentSummDelivered: 123456}), {water_1: 0.1235});
    /* bit0 CheckMeter + bit3 PipeEmpty (v25): the firmware sets CheckMeter
     * for a noisy reed OR an LP-core restart; PipeEmpty is the pressure-near-
     * zero inference (0x08). */
    assert.deepEqual(convert('seMetering', {status: 0x01}),
        {check_meter_1: true, pipe_empty_1: false});
    assert.deepEqual(convert('seMetering', {status: 0x08}),
        {check_meter_1: false, pipe_empty_1: true});
    assert.deepEqual(convert('seMetering', {status: 0x09}),
        {check_meter_1: true, pipe_empty_1: true});
    assert.deepEqual(convert('seMetering', {status: 0x20}, 2),
        {check_meter_2: false, pipe_empty_2: false});
    /* v20: InstantaneousDemand no longer exists on the device — ignore it if
     * an old firmware still sends it; only the standard water bits are read. */
    assert.deepEqual(convert('seMetering', {instantaneousDemand: 42}), {});
});

test('battery 0xff (ADC disabled) is filtered out', () => {
    assert.deepEqual(convert('genPowerCfg', {batteryPercentageRemaining: 0xff}), {});
    assert.deepEqual(convert('genPowerCfg', {batteryPercentageRemaining: 152, batteryVoltage: 33}),
        {battery: 76, voltage: 3.3});
});

test('pressure becomes bar, temperature becomes °C; invalid 0x8000 becomes null', () => {
    assert.deepEqual(convert('msPressureMeasurement', {measuredValue: 1234}), {pressure_bar_1: 1.234});
    assert.deepEqual(convert('msTemperatureMeasurement', {measuredValue: 2345}), {temperature_1: 23.45});
    assert.deepEqual(convert('msPressureMeasurement', {measuredValue: -32768}, 2), {pressure_bar_2: null});
    assert.deepEqual(convert('msTemperatureMeasurement', {measuredValue: -32768}, 2), {temperature_2: null});
});

test('location is published per endpoint', () => {
    assert.deepEqual(convert('genBasic', {locationDesc: 'Кухня'}), {location_1: 'Кухня'});
    assert.deepEqual(convert('genBasic', {locationDesc: 'Ванная'}, 2), {location_2: 'Ванная'});
});

/* Board code from the standard Basic HWVersion (v25: the custom BoardType
 * attribute is gone). */
test('board variant comes from genBasic hwVersion on EP1', () => {
    assert.deepEqual(convert('genBasic', {hwVersion: 1}), {board: 'devkitc1'});
    assert.deepEqual(convert('genBasic', {hwVersion: 2}), {board: 'supermini'});
    /* Device-wide: EP2 carries no board expose. */
    assert.deepEqual(convert('genBasic', {hwVersion: 2}, 2), {});
    /* An unknown code passes through as the number. */
    assert.deepEqual(convert('genBasic', {hwVersion: 3}), {board: 3});
    /* Location-only reports keep the board out. */
    assert.deepEqual(convert('genBasic', {locationDesc: 'Кухня', hwVersion: 2}),
        {location_1: 'Кухня', board: 'supermini'});
});

/* --- genAnalogInput: sensor diagnostics (v25, task 26) ------------------- */

const AI_RELIABILITY = {0: 'ok', 1: 'no_sensor', 4: 'bus_error', 7: 'read_error'};

function convertAnalog(data, ep = 1) {
    return fromZigbee('genAnalogInput').convert({}, message(data, ep), () => {}, {}, {});
}

test('Analog Input reliability becomes the sensor state enum', () => {
    for (const [code, name] of Object.entries(AI_RELIABILITY)) {
        assert.deepEqual(convertAnalog({reliability: Number(code)}),
            {[`sensor_reliability_1`]: name});
    }
    /* An unknown code passes through as the number. */
    assert.deepEqual(convertAnalog({reliability: 9}), {sensor_reliability_1: '9'});
    assert.deepEqual(convertAnalog({reliability: 7}, 2), {sensor_reliability_2: 'read_error'});
});

test('Analog Input statusFlags bit1 becomes sensor_error', () => {
    assert.deepEqual(convertAnalog({statusFlags: 0x02}), {sensor_error_1: true});
    assert.deepEqual(convertAnalog({statusFlags: 0x08}), {sensor_error_1: false});
    assert.deepEqual(convertAnalog({statusFlags: 0x0A}, 2), {sensor_error_2: true});
});

test('Analog Input presentValue is not published (pressure_bar stays on the measurement cluster)', () => {
    assert.deepEqual(convertAnalog({presentValue: 40.06, statusFlags: 0}), {sensor_error_1: false});
    assert.deepEqual(convertAnalog({presentValue: NaN}), {});
});

test('fromZigbee survives an empty message (regression: missing data)', () => {
    assert.deepEqual(convert('64512', {}), {});
    assert.deepEqual(convert('seMetering', {}), {});
    assert.deepEqual(convert('genPowerCfg', {}), {});
    assert.deepEqual(convert('genTime', {}), {});
    assert.deepEqual(convert('genAnalogInput', {}), {});
});

/* The free custom IDs (0x0003 former BoardType, 0x0007 former ChannelStatus)
 * must NOT be processed: a future release may assign new attributes to them. */
test('free custom IDs 0x0003/0x0007 are not processed (task 26)', () => {
    assert.deepEqual(convert('64512', {0x0003: 2}), {});
    assert.deepEqual(convert('64512', {0x0007: 1}), {});
    assert.deepEqual(convert('64512', {0x0003: 2, 0x0007: 1}), {});
});

/* --- genTime: device wall clock (v24, task 25) --------------------------- */

const TIME_EPOCH_2000 = Date.parse('2000-01-01T00:00:00Z');

function convertTime(data, ep = 1) {
    return fromZigbee('genTime').convert({}, message(data, ep), () => {}, {}, {});
}

/* localTime encodes a WALL clock ("seconds since 2000-01-01 00:00:00 local");
 * the digits must not depend on the host timezone. */
test('local_time is formatted as naive wall-clock digits', () => {
    assert.equal(convertTime({localTime: 0, timeStatus: 0x02}).local_time, '2000-01-01 00:00:00');
    assert.equal(convertTime({localTime: 86399, timeStatus: 0x02}).local_time, '2000-01-01 23:59:59');
    assert.equal(convertTime({localTime: 86400, timeStatus: 0x02}).local_time, '2000-01-02 00:00:00');
});

test('time_synced follows TimeStatus bit1', () => {
    assert.equal(convertTime({timeStatus: 0x02}).time_synced, true);
    assert.equal(convertTime({timeStatus: 0}).time_synced, false);
    /* z2m's master value 0b1101 has bit1 CLEAR (it is the master, not a
     * slave) — the device never sends that, but do not misread it either. */
    assert.equal(convertTime({timeStatus: 0b1101}).time_synced, false);
});

test('time_offset compares the device clock with the host clock at reception', (t) => {
    t.mock.method(Date, 'now', () => Date.UTC(2026, 11, 12, 14, 5, 59));
    /* Host local seconds since 2000 (same naive clock the device reports). */
    const hostLocal = (Date.UTC(2026, 11, 12, 14, 5, 59) - TIME_EPOCH_2000) / 1000 -
        new Date().getTimezoneOffset() * 60;

    /* Device 3 s behind. */
    const behind = convertTime({localTime: hostLocal - 3, timeStatus: 0x02});
    assert.equal(behind.time_offset, -3);
    assert.equal(behind.time_synced, true);
    assert.match(behind.local_time, /^\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}$/);

    /* Device 2 s ahead. */
    const ahead = convertTime({localTime: hostLocal + 2});
    assert.equal(ahead.time_offset, 2);
});

test('localTime 0xFFFFFFFF (not synced) publishes no wall clock', () => {
    const out = convertTime({localTime: 0xFFFFFFFF, timeStatus: 0});
    assert.deepEqual(out, {time_synced: false});
});

test('fromZigbee survives an empty message (regression: missing data)', () => {
    assert.deepEqual(convert('64512', {}), {});
    assert.deepEqual(convert('seMetering', {}), {});
    assert.deepEqual(convert('genPowerCfg', {}), {});
    assert.deepEqual(convert('genTime', {}), {});
});

/* --- custom cluster: fromZigbee ----------------------------------------- */

test('battery_mv and device status live on endpoint 1 only', () => {
    assert.deepEqual(convert('64512', {[ATTR.batteryMv]: 4123, [ATTR.deviceStatus]: 1}),
        {battery_mv: 4123, device_status: 1, device_lp_restarted: true,
         device_image_first_boot: false, device_image_unconfirmed: false});
    assert.deepEqual(convert('64512', {[ATTR.batteryMv]: 4123, [ATTR.deviceStatus]: 1}, 2), {});
    assert.deepEqual(convert('64512', {[ATTR.deviceStatus]: 0}),
        {device_status: 0, device_lp_restarted: false,
         device_image_first_boot: false, device_image_unconfirmed: false});
});

test('device status bits 1/2: image first boot and unconfirmed image (v26)', () => {
    assert.deepEqual(convert('64512', {[ATTR.deviceStatus]: 0x02}),
        {device_status: 2, device_lp_restarted: false,
         device_image_first_boot: true, device_image_unconfirmed: false});
    assert.deepEqual(convert('64512', {[ATTR.deviceStatus]: 0x04}),
        {device_status: 4, device_lp_restarted: false,
         device_image_first_boot: false, device_image_unconfirmed: true});
    assert.deepEqual(convert('64512', {[ATTR.deviceStatus]: 0x07}),
        {device_status: 7, device_lp_restarted: true,
         device_image_first_boot: true, device_image_unconfirmed: true});
});

test('device_status exposes carry the new diagnostic binaries (v26)', () => {
    const names = definition.exposes.map((x) => x.property?.name ?? x.property).filter(Boolean);
    assert.ok(names.includes('device_image_first_boot'));
    assert.ok(names.includes('device_image_unconfirmed'));
});

test('per-endpoint attributes are published for both meters', () => {
    assert.deepEqual(convert('64512', {[ATTR.pulseCount]: 7}, 2), {pulses_2: 7});
    assert.deepEqual(convert('64512', {[ATTR.mlPerPulse]: 5000}), {liters_per_pulse_1: 5});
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

test('removed v19 properties (task 22 ripple experiment) are gone', () => {
    const gone = ['ripple_window', 'ripple_threshold', 'ripple_force',
        'ripple_mbar_1', 'ripple_mbar_2', 'ripple_pct_1', 'ripple_pct_2',
        'ripple_samples_1', 'ripple_samples_2', 'ripple_crossings_1', 'ripple_crossings_2',
        'ripple_anomaly_1', 'ripple_anomaly_2',
        'reed_edges_1', 'reed_edges_2', 'reed_unstable_1', 'reed_unstable_2',
        'reed_pulse_1', 'reed_pulse_2'];
    for (const prop of gone) {
        assert.ok(!definition.exposes.some((e) => e.property === prop), `${prop} is not exposed`);
    }
    for (const key of ['ripple_window', 'ripple_threshold', 'ripple_force']) {
        assert.ok(!definition.toZigbee.some((t) => t.key.includes(key)), `${key} is not writable`);
    }
});

test('removed v20 properties (flow/leak) are gone; check_meter replaces counter_noisy', () => {
    const gone = ['flow_1', 'flow_2', 'leak_1', 'leak_2',
        'leak_after_minutes_1', 'leak_after_minutes_2',
        'flow_window_1', 'flow_window_2', 'leak_ack_1', 'leak_ack_2',
        'counter_noisy_1', 'counter_noisy_2'];
    for (const prop of gone) {
        assert.ok(!definition.exposes.some((e) => e.property === prop), `${prop} is not exposed`);
    }
    for (const key of ['leak_after_minutes', 'flow_window', 'leak_ack']) {
        assert.ok(!definition.toZigbee.some((t) => t.key.includes(key)), `${key} is not writable`);
    }
    /* The noisy reed contact now lives in the standard Metering Status bit0. */
    for (const prop of ['check_meter_1', 'check_meter_2']) {
        const exp = definition.exposes.find((e) => e.property === prop);
        assert.ok(exp, `${prop} expose`);
        assert.equal(exp.access, 1, `${prop} is STATE`); /* ea.STATE = 1 */
    }
});

test('removed v21 properties (duplicate kPa pressure) are gone from exposes', () => {
    for (const prop of ['pressure_1', 'pressure_2']) {
        assert.ok(!definition.exposes.some((e) => e.property === prop), `${prop} is not exposed`);
    }
});

test('removed v25 properties (task 26: statuses moved to standard clusters) are gone', () => {
    for (const prop of ['channel_status_1', 'channel_status_2', 'sensor_present_1', 'sensor_present_2']) {
        assert.ok(!definition.exposes.some((e) => e.property === prop), `${prop} is not exposed`);
    }
    /* The new standard-cluster views are in. */
    for (const prop of ['sensor_reliability_1', 'sensor_reliability_2', 'pipe_empty_1', 'pipe_empty_2']) {
        const exp = definition.exposes.find((e) => e.property === prop);
        assert.ok(exp, `${prop} expose`);
        assert.equal(exp.access, 1, `${prop} is STATE`); /* ea.STATE = 1 */
    }
    /* The kept problem binary. */
    const err = definition.exposes.find((e) => e.property === 'sensor_error_1');
    assert.ok(err, 'sensor_error_1 expose');
});

test('v25 sensor_reliability enum spans the device states', () => {
    for (const prop of ['sensor_reliability_1', 'sensor_reliability_2']) {
        const exp = definition.exposes.find((e) => e.property === prop);
        assert.deepEqual(exp.values, ['ok', 'no_sensor', 'read_error', 'bus_error']);
    }
});

test('v24 exposes the device time diagnostics as state-only sensors', () => {
    for (const prop of ['local_time', 'time_synced', 'time_offset']) {
        const exp = definition.exposes.find((e) => e.property === prop);
        assert.ok(exp, `${prop} expose`);
        assert.equal(exp.access, 1, `${prop} is STATE`); /* ea.STATE = 1 */
    }
});

/* --- Home Assistant metadata (meta.overrideHaDiscoveryPayload) ---------- */

function haPayload(property, extra = {}) {
    return {
        value_template: `{% if "${property}" in value_json %}{{ value_json["${property}"] }}{% endif %}`,
        ...extra,
    };
}

test('overrideHaDiscoveryPayload adds HA statistics metadata to state sensors', () => {
    const apply = definition.meta.overrideHaDiscoveryPayload;

    const expected = {
        water_1: {device_class: 'water', state_class: 'total_increasing'},
        water_2: {device_class: 'water', state_class: 'total_increasing'},
        pressure_bar_1: {device_class: 'pressure', state_class: 'measurement'},
        pressure_bar_2: {device_class: 'pressure', state_class: 'measurement'},
        temperature_1: {device_class: 'temperature', state_class: 'measurement'},
        temperature_2: {device_class: 'temperature', state_class: 'measurement'},
    };
    for (const [property, metadata] of Object.entries(expected)) {
        const payload = haPayload(property, {name: 'Meter', unit_of_measurement: 'x'});
        apply(payload);
        for (const [key, value] of Object.entries(metadata)) {
            assert.equal(payload[key], value, `${property}.${key}`);
        }
        /* The entity name must survive: without it HA renames the entities. */
        assert.equal(payload.name, 'Meter', `${property}: name is kept`);
    }
});

test('overrideHaDiscoveryPayload forces box mode on number entities, leaves their values alone', () => {
    const apply = definition.meta.overrideHaDiscoveryPayload;

    /* SET-only exposes become "number" entities (command_topic). */
    const number = haPayload('current_1', {command_topic: true, unit_of_measurement: 'm³',
        value_min: 0, value_max: 99999.999, value_step: 0.001});
    apply(number);
    assert.equal(number.mode, 'box');
    assert.equal(number.device_class, undefined);
    assert.equal(number.state_class, undefined);

    const cal = haPayload('pressure_cal_1', {command_topic: true});
    apply(cal);
    assert.equal(cal.mode, 'box');

    /* Sensors that are not in the table keep whatever z2m derived. */
    const battery = haPayload('battery', {device_class: 'battery', state_class: 'measurement'});
    apply(battery);
    assert.equal(battery.mode, undefined);
    assert.deepEqual(battery, {device_class: 'battery', state_class: 'measurement', value_template: battery.value_template});
});

test('overrideHaDiscoveryPayload does not touch text entities (v22 regression)', () => {
    const apply = definition.meta.overrideHaDiscoveryPayload;

    /* text.location_1/2: the text platform has no "mode", HA rejected the
     * whole payload when v22 added it (locations went restored/unavailable). */
    const location = haPayload('location_1', {command_topic: true, state_topic: true});
    apply(location);
    assert.equal(location.mode, undefined);
    assert.deepEqual(Object.keys(location).sort(), ['command_topic', 'state_topic', 'value_template']);

    const location2 = haPayload('location_2', {command_topic: true, state_topic: true});
    apply(location2);
    assert.equal(location2.mode, undefined);
});

test('overrideHaDiscoveryPayload makes local_time an HA timestamp sensor', () => {
    const apply = definition.meta.overrideHaDiscoveryPayload;

    const payload = haPayload('local_time', {name: 'Meter'});
    apply(payload);
    assert.equal(payload.device_class, 'timestamp');
    /* The naive wall clock gets an offset from now() (HA host timezone =
     * coordinator timezone = device timezone by design). */
    assert.match(payload.value_template, /\{% if "local_time" in value_json %\}/);
    assert.match(payload.value_template, /replace\(' ', 'T'\)/);
    assert.match(payload.value_template, /now\(\)\.strftime\('%z'\)/);
    assert.equal(payload.name, 'Meter');
});

test('overrideHaDiscoveryPayload gives time_offset duration statistics', () => {
    const apply = definition.meta.overrideHaDiscoveryPayload;

    const payload = haPayload('time_offset', {name: 'Meter', unit_of_measurement: 's'});
    apply(payload);
    assert.equal(payload.device_class, 'duration');
    assert.equal(payload.state_class, 'measurement');
    assert.equal(payload.unit_of_measurement, 's');
});

test('overrideHaDiscoveryPayload renders the semantic version in the update entity', () => {
    const apply = definition.meta.overrideHaDiscoveryPayload;

    /* The template z2m 2.14.3 generates for the update entity. */
    const raw = `{% if "update" in value_json %}` +
        `{"latest_version":"{{ value_json['update']['latest_version'] }}",` +
        `"installed_version":"{{ value_json['update']['installed_version'] }}",` +
        `"update_percentage":{{ value_json['update'].get('progress', 'null') }},` +
        `"in_progress":{{ (value_json['update'].get('state') == 'updating')|lower }}}{% endif %}`;
    const payload = {device_class: 'firmware',
        command_topic: 'zigbee2mqtt/bridge/request/device/ota_update/update',
        value_template: raw};
    apply(payload);

    /* Raw passthrough is gone, the semantic-version expression is in. */
    assert.ok(!payload.value_template.includes(`{{ value_json['update']['latest_version'] }}`));
    assert.ok(!payload.value_template.includes(`{{ value_json['update']['installed_version'] }}`));
    assert.match(payload.value_template, /'0\.%d\.%d' % \(v \/\/ 16777216, \(v \/\/ 65536\) % 256\)/);
    assert.ok(payload.value_template.includes('update_percentage')); /* the rest is kept */
    assert.ok(payload.value_template.includes('in_progress'));

    /* The Jinja expression must mirror this computation of the OTA version
     * scheme [minor][patch]0000: 0x14000000 is "0.20.0". */
    const toSemantic = (v) => `0.${v >>> 24}.${(v >>> 16) & 255}`;
    assert.equal(toSemantic(0x14000000), '0.20.0');
});

test('current_1/2 expose a range HA accepts (step >= 0.001 for m³)', () => {
    for (const prop of ['current_1', 'current_2']) {
        const exp = definition.exposes.find((e) => e.property === prop);
        assert.ok(exp, `${prop} expose`);
        assert.equal(exp.value_min, 0);
        assert.equal(exp.value_max, 99999.999);
        assert.equal(exp.value_step, 0.001);
        assert.equal(exp.access, 2); /* ea.SET */
    }
});

test('temp_cal_1/2 span the sensor range (-40..150 C)', () => {
    for (const prop of ['temp_cal_1', 'temp_cal_2']) {
        const exp = definition.exposes.find((e) => e.property === prop);
        assert.ok(exp, `${prop} expose`);
        assert.equal(exp.value_min, -40);
        assert.equal(exp.value_max, 150);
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
    /* Per endpoint: core (pulse count + weight); EP1 additionally the exact
     * battery voltage and the device status. The former board and
     * channel-status reads are gone (v25). */
    assert.equal(custom.length, 4);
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

test('configure reads and configures reporting for existing metering attributes only', async () => {
    const {calls, device, coordinator} = fakeDevice();
    await definition.configure(device, coordinator, console);

    for (const ep of [1, 2]) {
        const read = calls.find((c) => c.kind === 'read' && c.ep === ep && c.cluster === 'seMetering');
        assert.deepEqual([...read.attrs].sort(), ['currentSummDelivered', 'status']);
        const rep = calls.find((c) => c.kind === 'reporting' && c.ep === ep && c.cluster === 'seMetering');
        const names = rep.items.map((i) => i.attribute).sort();
        assert.deepEqual(names, ['currentSummDelivered', 'status']);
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

test('configure reads genTime on EP1 only (device time, v24)', async () => {
    const {calls, device, coordinator} = fakeDevice();
    await definition.configure(device, coordinator, console);

    const reads = calls.filter((c) => c.kind === 'read' && c.cluster === 'genTime');
    assert.equal(reads.length, 1);
    assert.equal(reads[0].ep, 1);
    assert.deepEqual([...reads[0].attrs].sort(), ['localTime', 'time', 'timeStatus']);
    /* The device reports the time itself — no configure-reporting for it. */
    assert.ok(!calls.some((c) => c.kind === 'reporting' && c.cluster === 'genTime'));
});

test('configure reads the Analog Input diagnostics and the board code (v25)', async () => {
    const {calls, device, coordinator} = fakeDevice();
    await definition.configure(device, coordinator, console);

    /* Sensor diagnostics on both endpoints (pre-0.22.0 firmware: harmless
     * failed reads). */
    const ai = calls.filter((c) => c.kind === 'read' && c.cluster === 'genAnalogInput');
    assert.equal(ai.length, 2);
    for (const r of ai) {
        assert.deepEqual([...r.attrs].sort(), ['presentValue', 'reliability', 'statusFlags']);
    }

    /* The board code from the standard Basic cluster, EP1 only. */
    const basic = calls.filter((c) => c.kind === 'read' && c.cluster === 'genBasic' &&
                                     c.attrs.includes('hwVersion'));
    assert.equal(basic.length, 1);
    assert.equal(basic[0].ep, 1);

    /* The free custom IDs (0x0003/0x0007) are not read. */
    const custom = calls.filter((c) => c.kind === 'read' && c.cluster === VEDGA_CLUSTER);
    assert.ok(!custom.some((c) => c.attrs.includes(0x0003) || c.attrs.includes(0x0007)));
});
