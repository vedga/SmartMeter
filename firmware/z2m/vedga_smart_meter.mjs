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

import * as fz from 'zigbee-herdsman-converters/converters/fromZigbee';
import * as exposes from 'zigbee-herdsman-converters/lib/exposes';
import * as reporting from 'zigbee-herdsman-converters/lib/reporting';

const e = exposes.presets;
const ea = exposes.access;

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
            result.voltage = msg.data.batteryVoltage * 100; // 0.1 V units -> mV
        }
        return result;
    },
};

const fzVedgaMeter = {
    cluster: 'seMetering',
    type: ['attributeReport', 'readResponse'],
    convert: (model, msg, publish, options, meta) => {
        if (msg.data.currentSummDelivered === undefined) {
            return {};
        }
        // Firmware reports litres directly (UnitOfMeasure = 0x05).
        const litres = Number(msg.data.currentSummDelivered);
        return {[`water_${msg.endpoint.ID}`]: litres};
    },
};

const definition = {
    zigbeeModel: ['Vedga Smart Meter'],
    model: 'Vedga Smart Meter',
    vendor: 'Vedga',
    description: 'Smart meter with two dry-contact pulse inputs (water meters)',
    ota: true,
    fromZigbee: [fzVedgaBattery, fzVedgaMeter],
    toZigbee: [],
    exposes: [
        e.battery(),
        e.voltage(),
        e.numeric('water_1', ea.STATE).withUnit('L').withDescription('Meter 1 volume'),
        e.numeric('water_2', ea.STATE).withUnit('L').withDescription('Meter 2 volume'),
    ],
    configure: async (device, coordinatorEndpoint, logger) => {
        const ep1 = device.getEndpoint(1);
        const ep2 = device.getEndpoint(2);

        await reporting.bind(ep1, coordinatorEndpoint, ['seMetering', 'genPowerCfg']);
        await reporting.bind(ep2, coordinatorEndpoint, ['seMetering']);

        // Initial reads so values appear without waiting for the first report.
        await ep1.read('seMetering', ['currentSummDelivered']).catch(() => {});
        await ep2.read('seMetering', ['currentSummDelivered']).catch(() => {});
        await ep1.read('genPowerCfg', ['batteryPercentageRemaining', 'batteryVoltage']).catch(() => {});

        await ep1.configureReporting('genPowerCfg', [
            {attribute: 'batteryPercentageRemaining', minimumReportInterval: 3600, maximumReportInterval: 21600, reportableChange: 2},
            {attribute: 'batteryVoltage', minimumReportInterval: 3600, maximumReportInterval: 21600, reportableChange: 1},
        ]).catch(() => {});

        for (const ep of [ep1, ep2]) {
            await ep.configureReporting('seMetering', [
                {attribute: 'currentSummDelivered', minimumReportInterval: 1, maximumReportInterval: 3600, reportableChange: 1},
            ]).catch(() => {});
        }
    },
};

export default definition;
