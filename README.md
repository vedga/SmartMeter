# Vedga Smart Meter

Battery-powered Zigbee end device on **ESP32-C6** that reads two water meters
via dry-contact (reed) pulse inputs and reports them to **zigbee2mqtt**.

- MCU: ESP32-C6 (Super Mini and DevKitC-1 board variants)
- Stack: ESP-IDF v5.5 + ESP-Zigbee SDK (`esp-zigbee-lib`, `ezb` API)
- Role: Zigbee End Device, sleepy. The HP core sleeps **deeply** between
  wakeup cycles: one short cycle per wakeup (LP pulse, LP timer, watchdog
  timer or RESET) — persist the new litres, read the sensors and the battery
  in parallel with the Zigbee rejoin, report only the changed values, sleep
  again. The LP (ULP RISC-V) core keeps counting while the HP core sleeps.
- Sensing: two reed-switch water meters + two optional JHM1200 pressure /
  temperature sensors (cold and hot water)
- Pulse counting runs on the LP (ULP RISC-V) core, independent of the HP core
- Data model: standard Metering cluster `0x0702` + custom Vedga cluster `0xFC00`
- OTA: required, via zigbee2mqtt
- Manufacturer: `Vedga`, model: `Vedga Smart Meter`

## Hardware

### Pin assignment

| Pin | Connected to | Notes |
|---|---|---|
| GPIO0 | Meter 1 reed contact (cold water) | dry contact to GND, internal pull-up |
| GPIO1 | Meter 2 reed contact (hot water) | dry contact to GND, internal pull-up |
| GPIO6 | Pressure sensor CH1 (cold) — **SDA** | LP-I2C bus, pins fixed in silicon |
| GPIO7 | Pressure sensor CH1 (cold) — **SCL** | LP-I2C bus, pins fixed in silicon |
| GPIO18 | Pressure sensor CH2 (hot) — **SDA** | HP-I2C bus |
| GPIO19 | Pressure sensor CH2 (hot) — **SCL** | HP-I2C bus |
| GPIO3 | Battery voltage ADC | divider 253:100, 100 nF to GND (Super Mini) |
| GPIO8 | WS2812 RGB status LED | on-board |
| GPIO9 | BOOT button | report / network reset / factory reset |
| GPIO15 | Blue LED | Super Mini only, off by default |
| 3V3 | Pressure sensor supply | 100 nF decoupling at each module |
| GND | Common ground | |
| 5 V (VBUS) | Board power / 18650 charging (Super Mini) | USB or external supply |

A dry contact connects the GPIO to GND; the **LP core** (ULP RISC-V
coprocessor) counts a pulse when the line stays low for the debounce window
(default 50 ms), independently of the HP core state.

### Pressure sensors (optional, hot-pluggable)

Both channels use **KY-3V3-IIC** modules (JHM1200 die, 0…10 bar, I2C address
`0x78`, supply 3.3 V). Wire colours follow the module marking:

| Channel | Sensor type | Bus / endpoint | Wire colour | Signal | Pin |
|---|---|---|---|---|---|
| **Cold water (EP1)** | KY-3V3-IIC (JHM1200), 10 bar, addr `0x78` | LP-I2C | 🟥 red | V+ | 3V3 |
| | | | 🟨 yellow | SDA | GPIO6 |
| | | | ⬜ white | SCL | GPIO7 |
| | | | ⬛ black | V− | GND |
| **Hot water (EP2)** | KY-3V3-IIC (JHM1200), 10 bar, addr `0x78` | HP-I2C | 🟥 red | V+ | 3V3 |
| | | | 🟨 yellow | SDA | GPIO18 |
| | | | ⬜ white | SCL | GPIO19 |
| | | | ⬛ black | V− | GND |

- I2C runs at 100 kHz with internal pull-ups; both modules ship with the same
  address (`0x78`) — they live on **two separate buses**, one per channel.
- Sensors are optional: connect/disconnect them at runtime, presence is
  reported as `sensor_reliability_1/2` (`ok` / `no_sensor` / `read_error` /
  `bus_error` — the standard Analog Input Reliability attribute).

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

The default build is the deep-sleep cycle. Two bench variants exist
(`tools/build.sh <board> ...`):

| Variant | Command | Purpose |
|---|---|---|
| default | `./tools/build.sh <board> build` | the application (deep sleep cycle) |
| self-test | `VEDGA_SELFTEST=1 ./tools/build.sh <board> build` | scripted cycle/sleep/pulse checks, verdict in the log (`SELF_TEST_PASS`) |

Tests: `./tools/test.sh host|z2m|target` (see `AGENTS.md` section 17).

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
   - `water_1` / `water_2` — total volume in **m³** (4 decimals); Energy
     dashboard ready (`water`, `total_increasing`);
   - `pressure_bar_1/2` (bar), `temperature_1/2` (°C) — with Home Assistant
     long-term statistics;
   - `check_meter_1/2` — check meter: noisy reed contact of the channel, or
     the pulse-counter core was restarted (standard Metering `Status` bit0,
     CheckMeter);
   - `location_1` / `location_2` — free-text location (persisted on the device);
   - battery (`battery`, `voltage`) on EP1;
   - diagnostics: `pulses_1/2`, `sensor_reliability_1/2` (standard Analog
     Input Reliability: ok / no_sensor / read_error / bus_error),
     `sensor_error_1/2`, `pipe_empty_1/2`, `device_status` (LP core
     restarts), `local_time` / `time_synced` / `time_offset` (device clock).

   To sync the totals with the physical meter register, enter the dial reading
   into `current_1/2` (m³): the device recomputes its offset so the reported
   value matches. Pressure and temperature never need raw values: write the
   manometer/thermometer reading into `pressure_cal_1/2` / `temp_cal_1/2` and
   the device captures its own sensor reading as the calibration point.

   All of this needs the device awake: press BOOT (short presses until one
   lands in the wake window) to open the 5-minute **service window** — the
   device stays awake, re-reads the sensors every second and reports every
   change immediately, so z2m commands are guaranteed to arrive.

## Build variants (0.18.0)

`tools/build.sh <devkitc1|supermini> build` builds the **release** image. On
the Super Mini the release turns the native USB Serial/JTAG console off (field
safety: a host opening the CDC port resets the chip into download mode; power)
— flash it via OTA or boot mode (hold BOOT, tap RESET, release BOOT). The
**debug** build restores the USB console and the logs:

```bash
VEDGA_DEBUG=1 ./tools/build.sh supermini openocd-flash   # debug: live flashing
```

## OTA update

Updates are delivered through zigbee2mqtt, and the GitHub releases of this
repository serve as the update source (task 27):

- every release carries the `.zigbee` images (one per board) plus the merged
  `index.json`;
- z2m is pointed at the index once:

  ```yaml
  # configuration.yaml
  ota:
    zigbee_ota_override_index_location: https://github.com/vedga/SmartMeter/releases/latest/download/index.json
  ```

  `releases/latest/download/index.json` always resolves to the index of the
  latest release, so new releases are picked up without touching z2m again.
- z2m checks the index once per `ota.update_check_interval` (default 1 day)
  when the device polls, and marks the update as `available` in the state.
- Install: "Schedule update" for the device in the z2m frontend. The device
  fetches the image over HTTPS (sha512-verified) on its next wake cycle and
  applies it. A direct "Update" does not work for a sleeping device — the
  image notify is not delivered (`Device didn't respond to OTA request`).

To cut a release:

1. Bump `VEDGA_FW_VERSION` and `VEDGA_OTA_FILE_VERSION` in
   `firmware/main/app_config.h` (the OTA version must be higher than the
   version running on the device).
2. Build both boards and create the images (from `firmware/`):

   ```bash
   ./tools/build.sh devkitc1 build
   ./tools/build.sh supermini build
   ./tools/make_ota_image.sh devkitc1
   ./tools/make_ota_image.sh supermini   # also regenerates dist/index.json
   ```

   Set `ESP_ZIGBEE_SDK` if the SDK is not at `/opt/esp-zigbee-sdk`.
3. Publish a GitHub release with the two images and `dist/index.json`
   attached.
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

Release **v0.22.0**: the HP core runs the deep-sleep wake cycle described
above. Verified end-to-end on both boards: pairing / interview / configure in
zigbee2mqtt, litre -> z2m, changed-only reports (plus an hourly full report),
pressure/temperature and battery read every cycle, the device clock (ZCL
Time, hourly sync from the coordinator), the standard Analog Input (Basic)
sensor diagnostics, the unjoined mode (5 min steering window after RESET or a
pulse, then sleep until the next pulse or RESET), BOOT-button gestures
(report / network reset / factory reset) and OTA with rollback. The LP core
counts the reed pulses independently of the HP core; the counters and the
cycle state survive deep sleep.

Measured on the Super Mini (18650, 60 s period): 0.88 mA floor, 44.8 mA wake
peak. The floor is dominated by the WS2812 quiescent current and the board
LDO; the next step (LED power switch and/or a longer period) is tracked in
`AGENTS.md`.

## License

Licensed under the **Apache License 2.0**; see [LICENSE](LICENSE) and
[NOTICE](NOTICE).

This is a DIY/hobby design, not a certified utility meter. Use it at your own
risk; verify calibration and electrical safety before relying on it.

CI (`.github/workflows/build.yml`) builds the firmware on pushes to `main` and
on pull requests.
