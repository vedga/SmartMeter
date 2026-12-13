# AGENTS.md — Zigbee-устройство «Vedga Smart Meter» на ESP32-C6

> # ⛔ НИКАКИХ КОСТЫЛЕЙ БЕЗ СОГЛАСОВАНИЯ
>
> **НИ ОДНО обходное решение — костыль, «подпорка», временный обход, дублирующий
> атрибут/кластер, эмпирическая константа, отключение проверки — НЕ ДОБАВЛЯЕТСЯ
> БЕЗ ЯВНОГО СОГЛАСИЯ ПОЛЬЗОВАТЕЛЯ.**
>
> Перед любым таким изменением ОБЯЗАТЕЛЬНО, одним сообщением:
> 1. назвать **корневую причину** и доказательства (лог, код, спецификация);
> 2. перечислить **нормальные (штатные) решения** и почему они не подходят;
> 3. перечислить **варианты обхода** и их цену (что ломается/усложняется);
> 4. получить явное «да» на конкретный вариант.
>
> Уже добавленные обходы помечать в коде и удалять/легализовать только после
> согласования. Нарушение этого правила считается дефектом процесса.

Справочник по проекту, целевой плате и окружению разработки. Предназначен для
агентов (OpenCode и других), работающих над этим проектом. Держи актуальным.

---

## Token & Context Optimization Rules

- **NEVER read or search** inside `build/`, `managed_components/`, `.git/`, or
  `sdkconfig` (unless specifically debugging a Kconfig option). Rely on
  `sdkconfig.defaults` instead. (Reading a specific SDK header to confirm an
  API signature is allowed when needed.)
- **Filter build logs:** always run
  `idf.py build 2>&1 | grep -E "error:|warning:|FAILED:|ninja: build stopped" | tail -n 40`
  instead of raw `idf.py build` so successful compilation lines do not flood the
  context.
- **Targeted file reads:** read specific line ranges of large files instead of
  dumping entire files into context.
- **Minimal diffs:** when editing C/H files, modify only the necessary functions;
  never rewrite an entire file if a small patch suffices.
- **Concise responses:** keep explanations brief (1–3 sentences) and focus on
  code execution.

---

## Zigbee lock rule (critical)

- Any `ezb_*` / `esp_zb_*` call made **outside** a Zigbee callback (app signal
  handler, ZCL core action handler, custom-cluster callbacks) must be wrapped:
  ```c
  esp_zigbee_lock_acquire(portMAX_DELAY);
  /* ... ezb_* call ... */
  esp_zigbee_lock_release();
  ```
  (`esp_zb_lock_acquire` is the V1 alias of `esp_zigbee_lock_acquire`.)
- Do **not** take the lock inside Zigbee callbacks: they already run in the
  Zigbee context, and taking it there can deadlock.
- Keep the critical section short; no long blocking work while holding the lock
  (NVS/flash are independent of the Zigbee lock).
- When adding or editing Zigbee calls, **always check this and remind the user**.
- Examples: `main.c` `do_report` / `do_net_reset` / `do_factory_reset` /
  `commissioning_retry_cb` take the lock; `ota.c` progress handler runs in the
  callback and must not.

---

## 1. О проекте

Разрабатываем **батарейное Zigbee-устройство** (Zigbee End Device, ZED) на базе
ESP32-C6, которое считывает показания **двух водосчётчиков** по сухим контактам
(герконам), двух датчиков давления и температуры типа KY-3V3-IIC (JHM1200) и передаёт их в сеть **zigbee2mqtt**.

Стек — ESP-Zigbee SDK (компонент `esp-zigbee-lib`, API `ezb`) в составе ESP-IDF
v5.5.

Ключевые требования:

- **OTA обязательна** (обновление через zigbee2mqtt).
- Производитель в ZCL Basic: **`Vedga`**.
- Подключение к существующей сети zigbee2mqtt; при необходимости — внешний
  конвертер z2m (лежит в `firmware/z2m/`).
- Питание от **2×AA** (DevKitC) / **18650** (Super Mini); HP-ядро спит
  **глубоко** между циклами пробуждения (sleepy ZED), LP-ядро считает импульсы
  независимо. Энергетика пола сна и LED — отдельная следующая задача (раздел 11).
- Сухие контакты **без внешних подтяжек** — внутренние pull-up включаются в
  прошивке.

---

## 2. Целевые платы

Прошивка собирается под **два варианта плат** (Kconfig `VEDGA_BOARD`, сборка —
`tools/build.sh <board>`); код общий, различия — в `main/boards/board_*.h` и
`sdkconfig.defaults.<board>`.

| | DevKitC-1-N8 | Super Mini |
|---|---|---|
| Модуль/чип | ESP32-C6-WROOM-1 | ESP32-C6FH4 (QFN32, rev v0.2) |
| Flash | **8 МБ** SPI | **4 МБ** embedded |
| PSRAM | нет | нет |
| Радио | Wi-Fi 6, BLE 5, 802.15.4 | те же |
| WS2812 (GPIO8) | порядок **RGB** | порядок **GRB** |
| Доп. LED | нет | **GPIO15**, синий, активный высокий (strapping; в конфиге, по умолчанию off) |
| BOOT (GPIO9) | да | да |
| Консоль/прошивка | CH343 мост → UART0 (`ttyACM0`) | нативный USB Serial/JTAG (`303a:1001`) |
| JTAG | нативный USB (второй порт) | тот же USB (работает параллельно с приложением) |
| Разделы | `partitions.csv` (3×1.5 МБ) | `partitions_4mb.csv` (3×1.25 МБ) |
| OTA image type | `0x0001` | `0x0002` |
| BoardType (0xFC00) | 1 | 2 |
| HWVersion (Basic) | 1 | 2 |

Общее для обеих плат: RISC-V 32-bit одно ядро HP @ 160 МГц + LP-ядро, SRAM
512 КБ HP + 16 КБ LP, ROM 320 КБ, кристалл 40 МГц. Полезный heap при загрузке
~404 КБ (DevKitC). MAC не публикуется (`esptool.py read_mac`).

### Встроенная периферия (важно!)

| Элемент | Подключение | Примечание |
|---|---|---|
| RGB-светодиод | **GPIO8** | Адресуемый WS2812 (драйвер `led_strip`); порядок байт — из board-заголовка |
| Кнопка **BOOT** | **GPIO9** | Strapping-pin; «BOOT»+«RESET» = режим прошивки |
| Кнопка **RESET** | **EN** | Аппаратный сброс чипа (не GPIO); на Super Mini есть |
| LED (Super Mini) | **GPIO15** | Синий, strapping (JTAG source); конфигурируется, по умолчанию off |

Strapping-пины обеих плат: GPIO8, GPIO9, GPIO15, MTMS(GPIO4), MTDI(GPIO5) — не
занимай их без оглядки на состояние при старте.

### USB-порты

**DevKitC-1** (два порта):

| Порт | USB-устройство (VID:PID) | В контейнере | Назначение |
|---|---|---|---|
| USB-C → UART (мост) | CH343 `1a86:55d3` | `/dev/ttyACM0` | **прошивка + serial-монитор** (UART0) |
| USB-C (нативный ESP32-C6) | `303a:1001` | `/dev/ttyACM1` | serial-консоль + **JTAG** (raw USB) |

Правило: прошивка/монитор — `/dev/ttyACM0`; JTAG-отладка (openocd
`board/esp32c6-builtin.cfg`, транспорт `usb_jtag`) — по raw USB `303a:1001`.

**Super Mini** (один порт, нативный USB `303a:1001` = `ttyACM0`):

- Прошивка: `tools/build.sh supermini openocd-flash` (работает всегда, без
  boot-режима) или esptool/idf.py после ручного входа в download mode
  (зажать BOOT → RESET → отпустить BOOT).
- **Ловушка 1**: открытие CDC-порта любым терминалом ядро сопровождает
  assert'ом DTR/RTS, а USB-Serial/JTAG аппаратно завязан на EN/GPIO9 →
  **чип уходит в download mode** (`wait usb download`). Обычный `idf.py
  monitor` на этой плате убивает приложение. Для чтения логов/команд без
  сброса использовать libusb-клиент `tools/usj_host.py` (см. «Отладка Super
  Mini» ниже). **С 0.18.0 (release-сборка) USB выключен целиком** (консоль
  NONE + PHY off) — ловушка исчезает вместе с портом; отладка — только
  debug-сборка (`VEDGA_DEBUG=1`).
- **Ловушка 2**: USB bus reset при нечитанных CDC-данных клинит OUT-эндпоинт
  до полного power cycle (esp-idf issue #19192). Симптом: read работает,
  все write дают timeout. Лечение: передёрнуть кабель (на хосте — перeauthorize
  `1-x` устройства через sysfs, из контейнера sysfs read-only).
- **Ловушка 3 (2026-12-02/03, окончательная версия): «заморозка» чипа — это
  halt от JTAG.** Симптомы: светодиод застыл/не мигает, `xTickCount` не растёт
  (часто читается 0), радио не опрашивает родителя (`s_ieee802154_state=0`),
  в z2m при этом наши отчёты идут, а **нисходящие команды падают**
  (`configure`: `Bind ... Delivery failed`) — потому что остановленный CPU не
  шлёт poll'ы и не забирает буферизованные кадры. Причина: gdb-attach
  останавливает ядро, а openocd при `shutdown` (в т.ч. по `timeout`) **не
  возобновляет** CPU; заодно такого состояния не переживает USB-SJ — дальше
  openocd отвечает `Unsupported DTM version: -1`, CDC — `Errno 5/16`.
  Практика (обязательно): во время функциональных проверок (configure,
  OTA, замеры) **не подключаться по JTAG вообще**; если подключился — последней
  командой `resume`/`reset run`, сеанс один, не пачкой в фоне; после серии
  «заморозок» лечить полным power cycle (батарея + кабель). Расшифровка
  сбросов в CDC-логе: `rst:0x3 (LP_SW_HPSYS)` — сброс USB-SJ от openocd,
  `rst:0x18 (JTAG_CPU)` — `reset run` после прошивки; download mode они НЕ
  означают. ModemManager проверен — нашего порта не трогал (страховка
  `ID_MM_DEVICE_IGNORE` для 303a:1001 всё равно рекомендована).
- JTAG vendor-интерфейс работает **одновременно** с приложением и CDC:
  openocd подключается к живому устройству и может прошивать
  (`program_esp`) — основной путь прошивки Super Mini.
- После `esptool write_flash --after hard_reset` приложение стартует
  нормально (boot:0x8); но если чип попал в download mode через DTR-strap,
  из него можно выйти только power cycle (esptool issue #970).

### Super Mini «из коробки» в странном состоянии (опыт bring-up)

Заводская прошивка может циклически падать: `ttyACM0` пересоздаётся каждые
несколько секунд, `lsusb` показывает `303a:1001` нестабильно, esptool падает
с `Write timeout`. Порядок действий:

1. Войти в download mode: зажать **BOOT** → нажать **RESET** → отпустить
   **BOOT**. Признаки: порт перестал пересоздаваться, в консоли ROM-баннер
   `ESP-ROM:esp32c6-...` и `wait usb download`.
2. Прошить: `tools/build.sh supermini openocd-flash` (JTAG не зависит от
   состояния CDC). Либо esptool с `--before no_reset` на свежевошедшем
   download mode.
3. Если после прошивки чип остался в download mode (в логе `wait usb
   download`, баннер приложения не идёт) — **полный power cycle** (вынуть/
   вставить кабель; из download mode через USB-SJ иначе не выйти).
4. Диагностика «зависшего» CDC: порт открывается, `read` возвращает данные
   (ROM-баннер), `write` — timeout. Причины: DTR/RTS assert (чип в download)
   либо клин OUT-эндпоинта (ловушка 2). Лечится power cycle / reauthorize на
   хосте; USB softreset через pyusb (`dev.reset()`) — только после полного
   дренирования данных, иначе воспроизводится клин.
5. `flash_id` после power cycle в download mode показывает чип/flash: у нашей
   платы ESP32-C6FH4 (QFN32) rev v0.2, 4 МБ embedded.

---

## 3. Окружение разработки

Разработка идёт **в Docker-контейнере** на базе `espressif/idf:release-v5.5`.
Dockerfile и docker-compose.yml **в репозиторий не входят** — это локальное
окружение агента/разработчика, файлы хранятся отдельно на хост-машине.
Для сборки firmware достаточно ESP-IDF v5.5 и клонированного `esp-zigbee-sdk`.

- **ESP-IDF**: v5.5.6 (`/opt/esp/idf`), таргет `esp32c6`.
- **Тулчейн**: `riscv32-esp-elf` (RISC-V), cmake 3.30, ninja, esptool 4.13, openocd.
- **Node.js**: 24.23.0, пользовательская установка без root в `~/.local` (тесты
  конвертера z2m, раздел 17). В неинтерактивных оболочках не на PATH. `/home/dev/.local`
  вынесен в том `nodelocal` — установка переживает пересоздание контейнера; PATH-строки
  в `~/.bashrc`/`~/.profile` живут в слое контейнера и пропадают — скрипты ищут `node`
  сами (`command -v node || "$HOME/.local/bin/node"`).
- **Zigbee SDK**: клонирован в `/opt/esp-zigbee-sdk` (источник `esp-zigbee-lib`).
  Компонент подтягивается менеджером в `firmware/managed_components`.
- Пользователь в контейнере: `dev` (UID 1000), группы `dialout`, `plugdev`.
- Кэш менеджера компонентов: `/opt/esp/root_managed_components` (владелец
  `dev`). Redirect `IDF_TOOLS_PATH` не нужен.

### Доступ к плате

Плата проброшена в локальный контейнер через `devices:` (в compose, который
хранится на хосте). Перед работой убедиться, что видны узлы `/dev/ttyACM0` и
`/dev/ttyACM1`.

> Наблюдение 2026-12-06: Super Mini видна в `lsusb` (`303a:1001`) и доступна через
> usbfs (`/dev/bus/usb/…`, группа `plugdev`), но узла `/dev/ttyACM0` в контейнере
> нет. Без него работают openocd (`openocd-flash`) и libusb (`tools/usj_host.py`),
> не работают esptool и `idf.py monitor`. Узел нужно добавить в `devices:` на хосте.

---

## 4. Структура репозитория

```
/workspace
├── AGENTS.md                  ← этот файл
├── README.md                  ← краткое описание и быстрый старт
├── LICENSE                    ← Apache License 2.0
├── NOTICE                     ← атрибуция сторонних компонентов
├── .github/workflows/build.yml ← CI-сборка прошивки
└── firmware/                  ← прошивка устройства
    ├── CMakeLists.txt
    ├── components/            ← lpc_core / lpc_hal / lpc_link (стек LP-счётчика),
    │                             wake_core (чистая логика цикла сна, host-тесты)
    ├── test_app/              ← стендовые тесты (отдельный проект, DevKitC-1)
    ├── partitions.csv         ← DevKitC: 8 МБ, factory + ota_0 + ota_1 (1.5 МБ)
    ├── partitions_4mb.csv     ← Super Mini: 4 МБ, factory + ota_0 + ota_1 (1.25 МБ)
    ├── sdkconfig.defaults     ← общие настройки (обе платы)
    ├── sdkconfig.defaults.devkitc1   ← 8 МБ, UART-консоль
    ├── sdkconfig.defaults.supermini  ← 4 МБ, USB Serial/JTAG-консоль
    ├── sdkconfig.defaults.deepsleep_selftest ← стендовый самотест (bench)
    ├── sdkconfig.mbedtls_minimal
    ├── main/
    │   ├── main.c             ← инициализация стека, ZCL-модель, сигналы
    │   ├── app_config.h       ← ID, строки, версии, атрибуты; включает board-заголовок
    │   ├── boards/            ← описания плат (пины, LED-порядок, image type)
    │   ├── Kconfig.projbuild  ← выбор платы, стендовый самотест, LP-хуки
    │   ├── wake_mgr.c / .h    ← оркестратор цикла сна (шаги 0–6)
    │   ├── net_mgr.c / .h     ← исход сети (join / unreachable / окно), poll
    │   ├── report_mgr.c / .h  ← отчёты только изменённого (тень + часовой полный)
    │   ├── meter.c / .h       ← счёт импульсов, NVS, отчёты по требованию
    │   ├── pressure.c / .h    ← JHM1200 на двух шинах, чтение по требованию
    │   ├── battery.c / .h     ← АЦП батареи (включён на Super Mini)
    │   ├── ota.c / .h         ← OTA-клиент + флаг «не спать во время загрузки»
    │   ├── button.c / .h      ← BOOT: жесты, удержание при пробуждении
    │   ├── status_led.c / .h  ← WS2812 + AUX LED (GPIO15, off)
    │   └── ota_file_parser.c / .h
    ├── tools/
    │   ├── build.sh           ← сборка/прошивка варианта платы (build-<board>/)
    │   ├── test.sh            ← host / z2m / target тесты (раздел 17)
    │   ├── make_ota_image.sh  ← сборка OTA-образа + index-<board>.json
    │   ├── inspect_ota.py     ← печать заголовка OTA-образа (проверка)
    │   └── usj_host.py / usj_follow.py ← логи Super Mini через libusb
    ├── dist/                  ← (генерируется) OTA-образы, в git не входит
    └── z2m/
        └── vedga_smart_meter.mjs  ← внешний конвертер zigbee2mqtt (ESM)
```

---

## 5. Сборка и прошивка

Вариант платы выбирается при сборке; у каждой платы свой каталог сборки и
свой sdkconfig (не конфликтуют):

```bash
cd /workspace/firmware
./tools/build.sh devkitc1 build            # DevKitC (8 МБ) — release
./tools/build.sh supermini build           # Super Mini (4 МБ) — release: USB off, без логов

VEDGA_DEBUG=1 ./tools/build.sh supermini build    # debug: USB-консоль, логи, test-хуки
VEDGA_DEBUG=1 ./tools/build.sh supermini openocd-flash   # debug: прошивка «на живую»

./tools/build.sh devkitc1 flash monitor    # esptool через CH343 (/dev/ttyACM0)
./tools/build.sh supermini flash           # Super Mini release: только из download mode
                                           # (BOOT → RESET → отпустить BOOT), esptool с --before no_reset
```

Release/debug-матрица (0.18.0, задача 21): release Super Mini — **без USB и
без логов** (полевая безопасность: CDC-порт = ловушка download mode; экономия
в окне бодрствования). Отладка Super Mini — debug-сборка (`VEDGA_DEBUG=1`):
openocd-flash и `tools/usj_host.py` работают как раньше. Selftest
(`VEDGA_SELFTEST=1`) неявно включает debug-настройки. Прошивка release-платы:
OTA или boot-режим; «на живую» — только debug. DevKitC не менялся (UART).

- **Сборка по умолчанию — цикл deep sleep** (задача 19). Отдельного варианта
  «light sleep» больше нет: в 0.16.0 удалены `sleep_mgr` и все периодические
  задачи приложения.
- Стендовый самотест: `VEDGA_SELFTEST=1 ./tools/build.sh <board> build|flash`
  (каталог `build-<board>-selftest`, фрагмент `sdkconfig.defaults.deepsleep_selftest`).
- `idf.py build` без параметров собирает вариант по умолчанию (devkitc1) в
  `build/`.
- OpenOCD для прошивки берёт оффсеты из `build-<board>/flasher_args.json`
  (factory в 4-МБ таблице лежит на 0x20000, не на 0x10000!).

При смене раскладки разделов (как при переходе с тестового примера) — стереть
 flash целиком:

```bash
idf.py -p /dev/ttyACM0 erase-flash && idf.py -p /dev/ttyACM0 flash
```

### Сборка OTA-образа

```bash
cd /workspace/firmware
./tools/build.sh supermini build
./tools/make_ota_image.sh supermini   # → dist/1234-0002-0C010000-ota-file.zigbee + dist/index-supermini.json
```

Скрипт читает `manufacturer code` / `file version` из `main/app_config.h`, а
`image type` — из `main/boards/board_<board>.h` (те же константы использует
OTA-клиент), расхождения исключены. Image type уникален per board — z2m
доставляет образ по нему (`queryNextImageRequest`), поэтому образы плат не
перепутаются. Перед выпуском обновления поднять `VEDGA_OTA_FILE_VERSION`.

### Замечания

- **Размер флеша**: задаётся per board — `CONFIG_ESPTOOLPY_FLASHSIZE_8MB`
  (DevKitC) / `_4MB` (Super Mini) в `sdkconfig.defaults.<board>`.
- **OTA-разделы**: DevKitC — 3×1.5 МБ, Super Mini — 3×1.25 МБ. Приложение
  занимает ~0.6 МБ, запаса хватает на обеих.
- **Менеджер компонентов**: кэш в `/opt/esp/root_managed_components`, владелец
  `dev`.
- **DevKitC**: esptool на `/dev/ttyACM1` (нативный USB) не работал — прошивать
  через `/dev/ttyACM0` (CH343). **Super Mini**: см. ловушки в разделе 2;
  надёжный путь — `openocd-flash`.
- JTAG-отладка: `openocd -f board/esp32c6-builtin.cfg` (GDB на `:3333`).
  На ESP32-C6 встроенный USB-JTAG при сбросе может кратковременно
  «отваливаться» от шины (известная особенность, не критично).
- Предупреждения kconfig про «unknown kconfig symbol MBEDTLS_*» — старые,
  атрибуция символов из `sdkconfig.mbedtls_minimal` (не влияют на сборку).

---

## 6. Спецификация устройства

### 6.1. Счётчики и входы

| Параметр | Значение |
|---|---|
| Количество счётчиков | 2 |
| Тип входа | сухой контакт (геркон), замыкание на GND |
| Подтяжка | внутренняя `GPIO_PULLUP_ENABLE` (внешних нет) |
| Пины | **GPIO0** — счётчик 1, **GPIO1** — счётчик 2 |
| Логика входа | LP-ядро; фронты ANYEDGE, импульс = пара стабильных переходов |
| Антидребезг | окно 50 мс, `LPC_COUNTER_DEBOUNCE_MS` в коде LP (из z2m не настраивается) |
| Цена импульса | 1 импульс = 1 литр (настраивается); внутренний учёт — в мл |
| Хранение | NVS, namespace `vedga`: `m1_cnt`, `m1_base`, `m1_mlpp`, `m1_loc` |
| Сохранение | в каждом цикле пробуждения при ненулевой дельте (deep-sleep цикл, задача 19) |

### 6.1.1. Датчики давления холодной/горячей воды (JHM1200, реализовано в 0.12.5)

| Параметр | Значение |
|---|---|
| Датчики | 2 × KY-3V3-IIC (JHM1200), 10 Bar; адрес у обоих 0x78 (меняется только заводским OTP) |
| **Шины** | **холодная (EP1) — LP-I2C** (`LP_I2C_NUM_0`), SDA=**GPIO6**, SCL=**GPIO7** (пины зашиты в кремнии); **горячая (EP2) — HP-I2C** (`I2C_NUM_0`), SDA=**GPIO18**, SCL=**GPIO19** |
| Подтяжки SDA/SCL | внутренние (~45 кОм) + 100 кГц; при проблемах — внешние 4.7–10 кОм на 3V3 |
| Питание датчиков | рельса **3V3** (сенсор 1.8–3.6 В; от батареи напрямую нельзя, 5 В — нельзя), 100 нФ у каждого модуля |
| Потребление | standby 0.1 мкА, замер ~30 мкА на датчик — незначительно для бюджета |
| Ограничение по температуре | спецификация до **+60 °C** — горячая вода 60–75 °C выше спецификации (см. TODO) |
| Наличие датчика | **динамическое**: probe каждые 60 с; нет ACK → `MeasuredValue = 0x8000` (invalid) + статус в Analog Input (Reliability/StatusFlags, 0.22.0); 3 ошибки подряд → «отключён», повторный probe ловит подключение на ходу |

**⚠️ Поправка к более раннему тексту: у ESP32-C6 ОДИН HP-I2C**
(`SOC_HP_I2C_NUM = 1`; второе значение в `SOC_I2C_NUM` — это LP-I2C).
LP-I2C **доступен из штатного драйвера `i2c_master` со стороны HP-ядра**
(порт `LP_I2C_NUM_0`, `SOC_LP_I2C_SUPPORTED = 1`), но его пины **жёстко
зашиты: SDA = GPIO6, SCL = GPIO7** (`LP_I2C_SDA_IOMUX_PAD` /
`LP_I2C_SCL_IOMUX_PAD`). Ограничения LP-I2C: FIFO 16 байт, клок
`RTC_FAST`/`XTAL_D2`; retention в light sleep не поддерживается при
`PM_POWER_DOWN_PERIPHERAL_IN_LIGHT_SLEEP` (у нас этот конфиг ВЫКЛЮЧЕН,
поэтому состояние шины в light sleep сохраняется).

**Распиновка проводов (подтверждена по маркировке модуля, 03.12.2026)**

| Цвет провода | Сигнал | Холодная (EP1, LP-I2C) | Горячая (EP2, HP-I2C) |
|---|---|---|---|
| 🟥 красный | **V+** | 3V3 | 3V3 |
| 🟨 жёлтый | **SDA** | GPIO6 | GPIO18 |
| ⬜ белый | **SCL** | GPIO7 | GPIO19 |
| ⬛ чёрный | **V−** | GND | GND |

```
ХОЛОДНЫЙ (LP-I2C, сторона 1)          ГОРЯЧИЙ (HP-I2C, сторона 2)
🟥 ── 3V3 (перемычка со стороны 2)     🟥 ── 3V3
🟨 ── GPIO6 (SDA)                      🟨 ── GPIO18 (SDA)
⬜ ── GPIO7 (SCL)                      ⬜ ── GPIO19 (SCL)
⬛ ── GND (перемычка со стороны 2)     ⬛ ── GND
у каждого: 100 нФ между V+ и V−, у модуля
```

Свободный резерв платы: GPIO2, GPIO5, GPIO10, GPIO14, GPIO20; GPIO4 — резерв под
датчик заряда (ADC1_CH4); GPIO12/13 = USB D−/D+ (заняты), GPIO23 выведен
неудобно. GPIO10 используется стендовым тестовым приложением для эмуляции
герконов (раздел 17).

**Протокол JHM1200 (проверено на живых датчиках 04.12.2026, 0.12.5; с 0.19.0 —
чтение «по готовности», без фиксированных пауз):**
запись `0xAC` → **непрерывный опрос busy чтением ОДНОГО байта статуса**
(бит5=1 — идёт конверсия; retry-on-NACK покрывает «no-read» окно ~8 мс;
guard по времени ~1 с `esp_timer_get_time()`, не по счётчику попыток; задача
блокирована в драйвере I2C, CPU не крутится) → затем чтение 6 байт: статус +
24-бит давление (MSB first) + **16-бит температура (беззнаковая!)**.
⚠️ Читать 6 байт «в цикле» вместо однобайтного опроса нельзя: пока идёт
конверсия датчик 6 байт не отдаёт, чтение упирается в таймаут
(`ESP_ERR_TIMEOUT`, в логе `busy poll: 64 64 64 ...`).
Давление: `raw/2^24 * (CAL_H - CAL_L) + CAL_L`, для модуля 0…1 МПа
`CAL_L=-125000 Па`, `CAL_H=1125000 Па` → в нашей двухточечной форме
`zero_raw = 0x199999` (10 % шкалы) = 0 бар, `ref_raw = 0xFFFFFF` = 11.25 бар.
Температура: заводская формула `T = raw/2^16 * 190 - 40` даёт на этих
модулях ~77 °C при комнатной — нужна линейная поправка: `TempScale`
(int16, ‰) и `TempOffset` (int16, 0.01 °C); дефолты — эмпирический фит
семейства (scale `-1194`, offset `+110.06 °C`) → на стенде 17.5/18.8 °C.
Реальные считанные кадры: `04 18 d6 96 9e 1a` (status 0x04, raw_p 1627798,
raw_t 40474). Абсолютное давление требует CAL_L/CAL_H
из паспорта модуля (не получены), поэтому давление считается линейно по
**двум точкам калибровки**, записываемым через z2m и хранимым в NVS:
`PressureZeroRaw` (raw при 0 бар), `PressureRefRaw` (raw при опорном
давлении), `PressureRefMbar` (опорное давление, мбар), плюс `TempOffset`.
Диагностика (0.22.0, задача 26): штатный Analog Input (Basic) `0x000C` на
каждом канале — `Reliability` (NoFaultDetected / NoSensor / OpenLoop /
UnreliableOther), `StatusFlags` (Fault, OutOfService), `OutOfService`;
`PresentValue` — давление в кПа, NaN при недостоверном чтении. В z2m это
`sensor_reliability_N` + `sensor_error_N` (problem). До 0.22.0 был кастомный
`ChannelStatus` (bit0 present, bit1 read error, bit2 bus error). Шумный
контакт геркона (серия дребезга выше порога `VEDGA_COUNTER_NOISY_SERIES` с
загрузки LP) — стандартный бит Metering `Status` bit0 CheckMeter (раздел
8.3); с 0.22.0 CheckMeter ставится и при перезапуске LP. Сырые значения
(`PressureRaw`, `TempRaw`) и наружные калибровки
(`PressureZeroRaw/RefRaw/RefMbar`, `TempOffset/TempScale`) удалены ещё в
0.17.0: калибровка — set-point действиями (`PressureSetPointMbar`,
`TempSetPoint`, раздел 20), математику считает pure-компонент `calib_core`
(host-тесты). Стандартные кластеры: Pressure Measurement `0x0403` и
Temperature Measurement `0x0402` на EP1/EP2 (MeasuredValue: 0.1 кПа и
0.01 °C; `0x8000` = invalid; Min/Max/Tolerance заполнены).

### 6.1.2. Reporting: стандартные атрибуты Metering/Power Config (фикс 2026-12-04)

> **Актуально для 0.16.0:** в цикле deep sleep отчёты шлются **явно**
> (`report_mgr` — только изменившиеся значения, полный раз в час), а не
> движком ZCL-reporting (его min-interval 1 с цикл ~1 с не успевает). Фикс
> access `REPORTING` ниже по-прежнему нужен: без него z2m не может
> сконфигурировать свои записи и чтения атрибутов отдают `NOT_FOUND`.

Симптом: `water_N`/`battery` в z2m не обновлялись, `report ... 0x0702/0x0000`
возвращал `NOT_FOUND`, Configure Reporting не создавал запись.

Корень: в ESP-Zigbee SDK v2 стандартные атрибуты **Metering** (`0x0702/0x0000`,
`0x0400`, `0x0300`) и **Power Configuration** (`0x0001/0x0020`, `0x0021`)
регистрируются с access `0x01` (**READ**, без `REPORTING`). Давление/температура
(`0x0403`/`0x0402`) уже `0x05` (READ|REPORTING) — их трогать не нужно.

Фикс (`main.c` `cluster_mark_reportable`): на **дескрипторе кластера до**
`ezb_af_endpoint_add_cluster_desc()` вызвать
`ezb_zcl_cluster_get_attr_desc()` + `ezb_zcl_attr_desc_set_access(access | REPORTING)`.
После регистрации эндпоинта сеттер возвращает `INV_STATE` — момент критичен.

**USB ≠ питание:** `usb_serial_jtag_is_connected()` — это наличие **хоста**
(SOF-пакеты раз в 1 мс), а не наличие 5 В. От блока питания/зарядки (только VBUS,
без данных) функция возвращает `false`. Для детекта внешнего питания нужен
GPIO4/ADC1_CH4 + делитель (TODO, раздел 12), софтово это не определяется.


**Light sleep и цифровые пины (напоминание, проверено 2026-12-04):** при
`CONFIG_PM_SLP_DISABLE_GPIO` / `CONFIG_ESP_SLEEP_GPIO_RESET_WORKAROUND` (оба
включены) IDF изолирует **все** пины в sleep-состоянии
(`esp_sleep_config_gpio_isolate()`): вход/выход и внутренние подтяжки
отключаются. LP-пины (GPIO0–7) в RTC-функции сохраняют подтяжки (LP-домен
всегда запитан), а ЦИФРОВЫЕ пины (GPIO8+) — НЕТ: шина «висит», датчик/I2C
«залипает». Правило: любой сигнал на цифровом пине, рассчитанный на
внутреннюю подтяжку (I2C, дискретные входы), должен задавать
sleep-конфигурацию: `gpio_sleep_set_direction(pin, GPIO_MODE_INPUT)` +
`gpio_sleep_set_pull_mode(pin, GPIO_PULLUP_ONLY)` — реализовано в
pressure.c (`bus_pins_sleep_config`) для обеих шин.
**НЕ использовать `gpio_sleep_sel_dis()`**: на IDF 5.5.6 он оставлял пад в
изолированном sleep-состоянии и после пробуждения — шина HP-I2C переставала
отвечать даже при активном HP (проверено 2026-12-04).
Восстановление при сбоях: `i2c_master_bus_reset()` после КАЖДОЙ неудачной
транзакции — таймаут оставляет операцию в очереди драйвера, и все последующие
возвращают ESP_ERR_INVALID_STATE («ready queue full»); одного сброса при
переходе в absent недостаточно. Реализовано в pressure.c (sensor_probe /
sensor_read). Внешние подтяжки I2C на следующей ревизии платы закрывают класс
проблемы аппаратно.

### 6.2. Питание

Питание и chemistry задаются per build:
- **DevKitC**: 2×AA (3.2 В свежая, 2.0 В порог), `CONFIG_VEDGA_POWER_AA=y`,
  АЦП батареи выключен (делитель не подключён).
- **Super Mini**: **Li-ion 18650 2500 мА·ч (защищённый)** на встроенном
  заряднике платы (TP4054, заряд по USB-C), `CONFIG_VEDGA_POWER_LIION_1S=y`.

| Параметр | Значение |
|---|---|
| Измерение | АЦП GPIO3 (`ADC1_CH3`), делитель от BAT калиброван: **NUM/DEN = 253/100** (против мультиметра 3972.5/1571 мВ), +100 нФ на пине |
| Кривая Li-ion | кусочно-линейная, 3.4 В → 0 % … 4.2 В → 100 % (battery.c); на зарядке % неинформативен (рельса 4.0–4.2 В) |
| Кластер | Power Configuration `0x0001` на EP1 |
| Отчёт | BatteryVoltage (0.1 В) + BatteryPercentageRemaining (0.5 %), delta 0.1 В / 1 %, min 60 с / max 3600 с |
| Детектирование отсутствия батареи | при зарядке без батареи рельса уползает к ~4.2 В (регуляция TP4054) + transient-сброс; достоверно отличить от «полной батареи» по напряжению нельзя — в прошивке не детектируется |
| Отладка | команда `bat` в LED-test консоли: 8 отсчётов АЦП, pin/pack мВ |
| Обновление battery_mv в z2m | **по требованию**: BOOT (force report) или configure. Auto-reporting намеренно не настроен — экономия батареи (диагностический режим). Штатные voltage/battery репортятся сами: delta 0.1 В / 1 %, min 60 с / max 1 ч |
| Статус | **включено на Super Mini** (`VEDGA_BATTERY_ADC_ENABLED 1` в `board_supermini.h`) |

Пороги/кривая — Kconfig `VEDGA_POWER_SOURCE` (AA / Li-ion 1S), см.
`main/Kconfig.projbuild` и `app_config.h`.

**Ранняя реализация счёта на HP (0.11–0.12, удалена в 0.13.0; историческая
справка).** Вход — уровневое прерывание
(`GPIO_INTR_LOW_LEVEL`, замыкание → LOW). В ISR: `gpio_ll_intr_disable()`, уровень
пробуждения переводится на **противоположный** (`int_type` = уровень wakeup), и
заводится one-shot `esp_timer` на `debounce_ms`. В колбэке (задача `esp_timer`):
читается установившийся уровень; переход `1→0` → в очередь `meter` (счёт/поток/NVS/
отчёт — в задаче, один писатель); прерывание и wakeup перенастраиваются на
**следующий** переход (замкнут → ждём HIGH, разомкнут → ждём LOW). Поэтому залипший
геркон не вызывает циклов пробуждения, а дребезг/помеха отсекаются проверкой через
окно. Схема проверена на живой системе: с вынутым USB (реальный light sleep) одно
удержание даёт ровно +1 л.

> Ранний вариант (ISR по NEGEDGE + латч в задаче + один сэмпл) давал ложные
> импульсы от болтающегося провода (10/с) и шторм прерываний (WDT на 6 с). Заменён
> на уровневый FSM.

**Счётчик импульсов — на LP-ядре (ULP RISC-V), единственная реализация.**
LP считает импульсы независимо от HP (не теряет их при флеш-записях HP, переживёт
deep sleep), HP только персистит и отчитывается. HP-FSM (уровневое прерывание +
esp_timer) удалена.

- Реализация 0.14.0 — компоненты `firmware/components/`: `lpc_core` (чистая
  логика, host-тесты), `lpc_hal` (адаптер; LP-часть `lp/lpc_hal_lp.c`), `lpc_link`
  (сторона HPC). `main/ulp/main.c` — тонкий `main()`, вызывающий
  `lpc_core_step()`. Автомат: фронты ANYEDGE, уровень сравнивается с
  зафиксированным; импульс — пара стабильных переходов (закрытие + размыкание),
  литр засчитывается по истечении окна дебаунса канала.
  `ulp_lp_core_halt()` по-прежнему **перезапускает** программу при каждом
  пробуждении, состояние — в LP RAM (`lpc_shared`).
- **КРИТИЧНО: `lpc_link_init()` обязан вызываться из `meter_init()`.** В
  рефакторинге 0.13.0 эквивалентный вызов случайно потерялся, и счётчик какое-то
  время продолжал работать: LP-ядро живёт в LP-домене и **переживает сбросы HP**,
  продолжая крутить бинарник, загруженный предыдущей прошивкой. Отказ проявляется
  только после события, сбрасывающего LP-домен, и выглядит как «герконы не
  считают». Диагностика: строка `lpc_link: lp: boot=0x... wakes=...` (раз в
  минуту). С 0.14.0 бинарник перезагружается на холодном старте и после сбросов,
  но **не** при пробуждении от LP (иначе LP RAM обнулилась бы и счётчики
  потерялись).
- **RTC hold**: `rtc_gpio_hold_en()` защёлкивает конфигурацию пада в
  RTC-домене, и защёлка **переживает сброс CPU/JTAG**. После краша или старой
  прошивки пин может «подняться» зафиксированным без подтяжки, и все
  последующие конфигурации молча игнорируются (симптом: мультиметр показывает
  ~0.5 В на пине геркона). В `lpc_link_init()` перед `rtc_gpio_init()` всегда
  вызывается парный `rtc_gpio_hold_dis()`.
- HP: `lpc_link_init()` (`hold_dis` + `rtc_gpio_*` + pull-up ДО загрузки
  бинарника; `ulp_lp_core_load_binary` + `run` с
  `wakeup_source = HP_CPU|LP_IO|LP_TIMER`; `esp_sleep_enable_ulp_wakeup()`;
  `esp_sleep_enable_timer_wakeup(LPC_WATCHDOG_S)`). Задача `meter` раз в 100 мс
  забирает дельту `lpc_shared.pulse[]` через `lpc_link_poll()` — NVS/отчёты
  остаются на HP.
- **Страховка (0.14.0).** У LP есть сердцебиение (`LPC_HEARTBEAT_MS` = 10 с):
  каждый запуск инкрементит `wake_count`. `lpc_link_poll()` считает LP живым,
  пока счётчик растёт; если он замер на `LPC_WATCHDOG_S` (60 с), LP
  перезапускается (`ulp_lp_core_load_binary` + `run`), счётчик перезапусков в
  RTC-памяти увеличивается и публикуется в z2m (с 0.17.0 — бит DeviceStatus). Причина
  пробуждения (`ESP_SLEEP_WAKEUP_TIMER`) в light sleep не различима — там же
  будят таймеры Zigbee, — поэтому решение принимается по живости LP, а не по
  причине; в deep-sleep идеологии таймерный будильник останется источником
  пробуждения для этой проверки.
- **Сборка**: ULP-конфиг теперь в `sdkconfig.defaults` (`ULP_COPROC_ENABLED`,
  `ULP_COPROC_TYPE_LP_CORE`, `ULP_COPROC_RESERVE_MEM=8128`), обычный
  `tools/build.sh <board> build` строит LP-прошивку.
  Эта проблема была, когда ULP-компонент подключался условно (первый configure
  генерировал `config/sdkconfig.cmake` без ULP-символов); после переноса ULP-конфига
  в `sdkconfig.defaults` чистая сборка проходит с первого раза.
- Грабли: `ulp` и `esp_driver_uart` — безусловные `REQUIRES` (в early-expansion
  проходе конфиг ещё не применён, условный REQUIRES теряется); official-пример
  `gpio_intr_pulse_counter` в IDF 5.5.6 не собирается под esp32 по умолчанию
  (target), а `ulp_lp_core_wait_for_intr()` (WFI) по LP_IO в light sleep не будится —
  рабочая модель именно halt+wakeup_source.
- Проверено на живой системе: с вынутым кабелем (HP в light sleep) импульс
  считается и доходит до z2m за ≤3 с (poll-латентность).

### 6.3. Роль в сети

| Параметр | Значение |
|---|---|
| Тип устройства | Zigbee End Device (ZED) |
| Режим | **sleepy ZED в deep sleep** (`VEDGA_SLEEPY 1`): HP спит глубоко между циклами, каждый цикл — один короткий wakeup (импульс LP / таймер LP / сторож-таймер / RESET); `rx_on_when_idle = false`, poll/keepalive **3000 мс**, fast poll 200 мс; `VEDGA_SLEEPY 0` = always-on (отладка) |
| ED timeout | 64 мин |
| Каналы | 11–26 (`0x07FFF800`) |
| PAN | любой (steering) |
| Commissioning | Zigbee 3.0, permit-join, **без install code** |
| Distributed security | выключена |
| Координатор | zigbee2mqtt (внешний) |

> **⚠️ `rx_on_when_idle` перетирается NIB из NVS при join (найдено 2026-12-02).**
> Вызов `ezb_nwk_set_rx_on_when_idle(false)` до `esp_zigbee_start()` НЕ переживает
> старт стека: NIB, восстановленный из NVS, при join возвращает
> `macRxOnWhenIdle=1` (флаг от эпохи always-on). Последствие: радио в непрерывном
> RECEIVE, ~76 мА вместо ~1 мА (замерено).
> **Два места, где флаг выставляется** (оба обязательны):
> 1. в `EZB_ZDO_SIGNAL_SKIP_STARTUP` (до `EZB_BDB_MODE_INITIALIZATION`) — он уходит
>    в **association MAC capability**; без этого родитель не буферизует кадры для
>    нас (отчёты доходят, а команды/configure/bind падают с `Delivery failed`);
> 2. в `net_mgr_on_joined()` после каждого join (перекрыть NIB).
> Проверка: `configure` проходит; радио активно только в окнах цикла (в deep
> sleep его нет вовсе).

---

## 7. Zigbee-параметры: вопросы и ответы

Зафиксированы с заказчиком; использовать как исходные данные.

| № | Вопрос | Ответ |
|---|---|---|
| 1 | Роль и режим сна | **ZED, sleepy, deep sleep между циклами** (решение 2026-12-07, задача 19); всегда-на-приёме — только отладочный `VEDGA_SLEEPY 0` |
| 2 | Модель данных | **Metering `0x0702` + кастомный кластер Vedga `0xFC00`** |
| 3 | Эндпоинты | **EP1 и EP2**, по одному счётчику на эндпоинт |
| 4 | Manufacturer code | **`0x1234`** — временный, до регистрации в CSA |
| 5 | Reporting | **по изменению + раз в час** (min 1 с, max 3600 с) |
| 6 | Commissioning | **Zigbee 3.0, permit-join, без install code** |
| 7 | GPIO герконов | **GPIO0 и GPIO1**, внутренние pull-up |
| 8 | Импульсы | **1 импульс = 10 л** (ITELMA WFW2, исполнение «10»; см. раздел 23), антидребезг **50 мс** |
| 9 | Батарея | **2×AA**, отчёт напряжения и процента |

---

## 8. ZCL-модель

### 8.1. Эндпоинты

| EP | Device ID | Кластеры (server, кроме OTA) |
|---|---|---|
| 1 | `0x0053` Meter Interface | Basic `0x0000`, Identify `0x0003`, Metering `0x0702`, Pressure `0x0403`, Temperature `0x0402`, Analog Input `0x000C`, Vedga `0xFC00`, Power Config `0x0001`, Time `0x000A` (server + client) |
| 2 | `0x0053` Meter Interface | Basic `0x0000`, Identify `0x0003`, Metering `0x0702`, Pressure `0x0403`, Temperature `0x0402`, Analog Input `0x000C`, Vedga `0xFC00` |

OTA Upgrade `0x0019` — **client** на EP1; Time `0x000A` — server (атрибуты
времени и пояса) + client (часовая синхронизация у z2m) на EP1 (раздел 25).
Analog Input `0x000C` — диагностика датчика канала (Reliability/StatusFlags/
OutOfService) и дубль давления в кПа, задача 26.

### 8.2. Basic (оба EP)

| Атрибут | Значение |
|---|---|
| ZCLVersion | 8 |
| ApplicationVersion | 16 (`VEDGA_APP_VERSION`, номер сборки) |
| HWVersion | 1 (DevKitC) / **2 (Super Mini)** — код платы; конвертер маппит его в `board` |
| ManufacturerName | `Vedga` |
| ModelIdentifier | `Vedga Smart Meter` |
| DateCode | `20261212` |
| PowerSource | Battery (`0x03`) |
| SWBuildID | семантическая версия из `VEDGA_FW_VERSION` (например `0.22.0`) |
| LocationDescription | `0x0010`, строка ≤16 байт, read/write, persist в NVS (`m1_loc`/`m2_loc`) |

> `ModelIdentifier` должен **точно** совпадать с `zigbeeModel` в конвертере z2m.

### 8.3. Metering `0x0702` (оба EP)

| Параметр | Значение |
|---|---|
| MeteringDeviceType | `0x02` (Water) |
| UnitOfMeasure | `0x05` (litres) |
| CurrentSummationDelivered | объём в **миллилитрах** (uint48), `SummationFormatting=3` |
| Multiplier / Divisor | `1` / `1` (uint24) |
| Status | bitmap8 (вода): bit0 CheckMeter — «проверьте счётчик»: шумный контакт геркона этого канала (`series_max ≥ VEDGA_COUNTER_NOISY_SERIES`) или перезапуск LP-ядра (обе причины, причина различается по DeviceStatus); bit3 PipeEmpty — давление близко к нулю (вывод по давлению, гистерезис 50/100 мбар, раздел 26); остальные 0 |
| SummationFormatting | `0x03` |

`CurrentSummationDelivered` = base + импульсы × `MillilitersPerPulse`, где
base вычисляется устройством при записи `SetCurrentVolumeMl` (0xFC00/0x0002):
base = введённое показание − уже насчитанное.
z2m публикует `water_1/2` в м³ с 4 знаками (`raw / 1e6`).
`InstantaneousDemand`/`DemandFormatting` удалены в 0.20.0: при 1 импульсе =
10 л квант расхода — 600 л/ч, значения фиктивны; расход при необходимости
считает HA по истории объёма (раздел 24).

### 8.4. Кастомный кластер Vedga `0xFC00` (оба EP)

> **IDs заморожены с 0.20.0** (перенумерация без дыр, раздел 24). Задача 26
> (0.22.0) удалила BoardType (0x0003 → штатный Basic HWVersion) и ChannelStatus
> (0x0007 → штатный Analog Input Basic); **по решению 12.12 эти два ID
> объявлены свободными**: новые атрибуты могут занять их в релизе ПОСЛЕ
> обновления всех устройств на ≥ 0.22.0, и конвертер v25+ их не обрабатывает.
> Остальные ID не меняются и не переиспользуются, новые получают следующий
> свободный (0x0009).

| ID | Атрибут | Тип | Доступ | Смысл |
|---|---|---|---|---|
| `0x0000` | PulseCount | uint32 | read + report | импульсы с загрузки LP |
| `0x0001` | MillilitersPerPulse | uint32 | read/write + persist | мл на импульс; default 10000 = 10 л/имп |
| `0x0002` | SetCurrentVolumeMl | uint48 | write (действие) | «сейчас на счётчике X мл» → устройство само пересчитывает смещение (`base = X − посчитано`) |
| `0x0003` | — свободно — | | | было BoardType (теперь Basic HWVersion, раздел 8.2) |
| `0x0004` | BatteryVoltageMv | uint16 | read + report | напряжение батареи, мВ |
| `0x0005` | PressureSetPointMbar | uint16 | write (действие) | «сейчас давление X мбар» → снять текущий raw как точку калибровки: 0 = ноль, >0 = опорная |
| `0x0006` | TempSetPoint | int16 (0.01 °C) | write (действие) | «сейчас температура X» → 1-я точка = смещение, 2-я (ΔT ≥ 2 °C) = ещё и наклон |
| `0x0007` | — свободно — | | | было ChannelStatus (теперь Analog Input Basic, раздел 8.1) |
| `0x0008` | DeviceStatus | uint8 | read + report (EP1) | bit0 LP-ядро перезапускалось страховкой; bit1 первый старт нового образа (после OTA); bit2 образ не подтверждён (откатится при следующем сбросе, пока `ota_confirm_image` не восстановит); 3–7 резерв |

Кластер manufacturer-specific (ID 0xFC00); атрибуты зарегистрированы БЕЗ
manufacturer code (std-паттерн) — z2m читает/пишет по числовым ID.
Write-действия (`SetCurrentVolumeMl`, `PressureSetPointMbar`,
`TempSetPoint`) в колбэке только ставят флаг/сохраняют значение: чтение I2C
и NVS делает цикл (сервисное окно, раздел 20). Формула давления — прежняя
двухточечная, но точки снимает устройство само; математика — `calib_core`
(pure, host-тесты), defaults — номинал модуля (0x199999/0xFFFFFF/11250) и
семействный фит температуры (scale −1194, offset +110.06 °C).

---

## 9. zigbee2mqtt

Целевая версия для теста: **z2m 2.14.3 / frontend 2.15.1 / herdsman-converters
26.125.0 / zigbee-herdsman 11.2.0**.

- Внешний конвертер: `firmware/z2m/vedga_smart_meter.mjs` (ESM, `.mjs`).
- В z2m **2.11+ внешние JS-конвертеры выключены по умолчанию** — нужен
  `advanced.enable_external_js: true` (frontend Settings → Advanced или
  `configuration.yaml`).
- Файл конвертера кладётся в `external_converters/` (рядом с
  `configuration.yaml`).
- `zigbeeModel` = `Vedga Smart Meter`, `vendor` = `Vedga`, `ota: true`.
- Показывает `water_1`/`water_2` (**м³, 4 знака**), `pulses_1/2`,
  `pressure_bar_1/2` (бар), `temperature_1/2` (°C),
  `liters_per_pulse_1/2` (вес импульса, л), `location_1/2`, `board` (вариант
  платы), `battery_mv` (точное напряжение батареи в мВ, diagnostic),
  `battery`/`voltage` (стандартные, напряжение в вольтах).
- **Действия (set-point, раздел 20):** `current_1/2` (м³ с циферблата —
  устройство само пересчитает смещение), `pressure_cal_1/2` (бар: 0 = снять
  точку нуля, >0 = опорная точка), `temp_cal_1/2` (°C: 1-я запись = смещение,
  2-я при другой температуре = ещё и наклон). Работают в
  **сервисном окне** по BOOT (короткие нажатия BOOT; иначе команда до
  спящего устройства не доходит).
- **Диагностика:** `sensor_reliability_1/2`
  (`ok`/`no_sensor`/`read_error`/`bus_error` — штатный Analog Input Basic
  Reliability), binary `sensor_error_1/2` (HA device_class `problem`),
  binary `pipe_empty_1/2` (Metering Status bit3), `device_status` + binary
  `device_lp_restarted` (EP1). Удалены в v25: `channel_status_1/2` и
  `sensor_present_1/2` (выводились из ChannelStatus).
- **Отчёты — только изменённое** (плюс полный раз в час и после входа в сеть):
  z2m хранит последние значения, поэтому это штатно; latency последнего
  сообщения = период пробуждения (60 с) + время цикла.
- Удалены в v16: `pressure_raw_*`, `temp_raw_*`, `pressure_zero_raw_*`,
  `pressure_ref_raw_*`, `pressure_ref_mbar_*`, `temp_offset_*`, `temp_scale_*`,
  `base_*` (→ `current_*`), `leak_after_hours_*` (→ минуты), `lp_restarts`
  (→ бит `device_status`), `radio_active_permille` (0.16.0).
- Удалены в v20: `flow_1/2`, `leak_1/2`, `leak_after_minutes_1/2`,
  `flow_window_1/2`, `leak_ack_1/2`, `counter_noisy_1/2` (шумный геркон →
  Metering `Status` bit0 CheckMeter → `check_meter_1/2`); причина — 1 импульс
  = 10 л (раздел 24).
- Удалены в v21: `pressure_1/2` (кПа) — дубль `pressure_bar_1/2`, один датчик
  давления на канал.
- **HA-метаданные (v21):** z2m берёт `device_class`/`state_class` из
  встроенной таблицы по **имени expose** (`water_consumed`, `temperature`…);
  имена с суффиксом эндпоинта в неё не попадают, а exposes API этих полей не
  имеет. Конвертер задаёт их через `meta.overrideHaDiscoveryPayload`:
  `water_1/2` → `water`/`total_increasing` (долгосрочная статистика и
  дашборд «Энергия»), `pressure_bar_1/2` → `pressure`/`measurement`,
  `temperature_1/2` → `temperature`/`measurement` (раздел 24).
- **Правки HA discovery (v22):** `current_1/2` получили диапазон 0…99999.999
  и шаг 0.001 (HA отвергала discovery: для `m³` шаг должен быть ≥ 0.001, а
  дефолт HA 1…100 не вмещал показания счётчика); все `number`-сущности
  переведены в `mode: box`; update-сущность показывает семантическую версию
  (0.20.0) вместо raw fileVersion; `temp_cal_1/2` — диапазон датчика
  −40…150 °C (раздел 24).
- **Фикс v23:** `mode: box` из v22 применялся ко всем payload с командной
  темой, включая `text.location_1/2` (у платформы text поля `mode` нет — HA
  отвергал discovery целиком, локации уходили в restored). Теперь box получают
  только number-свойства (`current_*`, `pressure_cal_*`, `temp_cal_*`,
  `liters_per_pulse_*`), остальные commandable-сущности не трогаются.
- Версия конвертера — **26** (v26: `device_status` получил биты 1/2 — бинарные
  `device_image_first_boot` (первый цикл после смены образа) и
  `device_image_unconfirmed` (образ не подтверждён в otadata, откатится при
  следующем сбросе, пока `ota_confirm_image` не восстановит); описания
  `device_status` обновлены. v25: диагностика датчиков переехала в штатный
  Analog Input Basic `0x000C` — `sensor_reliability_1/2`
  (`ok`/`no_sensor`/`read_error`/`bus_error`) + binary `sensor_error_1/2`
  (`problem`); новый `pipe_empty_1/2` из Metering Status bit3; `board` из
  `genBasic.hwVersion`; `channel_status_1/2` и `sensor_present_1/2`
  удалены; check_meter покрывает и перезапуск LP; свободные ID `0x0003`/
  `0x0007` не обрабатываются. IDs атрибутов 0xFC00: `0x0003`/`0x0007`
  свободны (раздел 8.4); bump версии заставляет z2m заново выполнить
  configure на устройстве).
- **Вариант платы** определяется штатным Basic `HWVersion` (0x0003, раздел
  8.2): конвертер маппит `1→devkitc1`, `2→supermini`. При появлении новых
  ревизий — добавить в `BOARD_NAMES` в конвертере.
- configure (и чтение `board`) выполняется **только при подключении
  устройства к сети** — re-interview его НЕ запускает. Для перечитывания на
  живом устройстве — MQTT `bridge/request/device/configure` `{"id": "<ieee>"}`
  (или bump `version` конвертера: z2m сам пере-конфигурирует устройства при
  следующем событии lastSeen/announce).
- **Кластер Metering `0x0702` в herdsman называется `seMetering`**, атрибуты:
  `currentSummDelivered` (сырые мл), `status` (bit0 — CheckMeter/шумный
  геркон). Не `msMetering`/`currentSummationDelivered`.
- Reporting: configure конвертера настраивает Configure Reporting
  (currentSummDelivered, status, pulseCount, channelStatus, battery_mv,
  давление/температура/батарея), но реальный путь в deep-sleep прошивке —
  явные отчёты устройства «только изменённое»; записи, созданные
  Configure Reporting до перезагрузки устройства, кадров не доставляют.
- Батарея `0xFF` (АЦП выключен) в конвертере фильтруется, чтобы не показывать
  фиктивные 127 %.
- Кастомный кластер `0xFC00` z2m видит как неизвестный numeric-кластер:
  herdsman формирует имя из десятичного ID — **`'64512'`** (0xFC00; историческая
  опечатка `'65024'` = 0xFE00 годами ломала fromZigbee-матчинг: чтения и отчёты
  по кластеру приходили, но не попадали в конвертер). Атрибуты читаются по
  числовым ID **без** `{manufacturerCode}`: атрибуты кластера регистрируются в
  прошивке через `ezb_zcl_custom_cluster_desc_add_attr` (std-паттерн из
  examples/customized_devices), и кадры кластера ходят без manuf-кода.
  Регистрация custom cluster в herdsman не нужна.
- Диагностическая заметка: если значения кастомных атрибутов не обновляются —
  в первую очередь проверяйте совпадение `cluster` в fromZigbee (`'64512'`).
  Ещё три «тихие» ловушки herdsman/z2m: записи readResponse со статусом ошибки
  (UNSUPPORTED_ATTRIBUTE и т.п.) молча пропускаются; **исключение JS в
  fromZigbee-конвертере** (например, `Exception while calling fromZigbee
  converter: ... is not defined`) тоже не останавливает z2m — состояние просто
  показывает устаревший кэш; re-interview не запускает configure. Первое, что
  стоит делать при «значения не обновляются»: смотреть лог z2m на
  `Exception while calling fromZigbee`.

---

## 10. OTA

| Параметр | Значение |
|---|---|
| Кластер | OTA Upgrade `0x0019`, client, EP1 |
| Manufacturer code | `0x1234` (временно) |
| Image type | DevKitC `0x0001` / **Super Mini `0x0002`** (per board, из `main/boards/`) |
| File version | `0x15000000` (текущая 0.21.0; повышать при каждом релизе, общий для плат) |
| Разделы | `factory`, `ota_0`, `ota_1` |
| Block size (client max) | 223 байта (`ezb_zcl_ota_upgrade_set_download_block_size`) |
| z2m block size | 50 байт (проверено; 100 байт приводят к abort) |
| Режим сна при OTA | с первого ответа OTA до конца загрузки устройство **не спит** (флаг в `ota.c`, `ota_is_holding_awake()`): состояние парсера и смещение образа живут в RAM и терялись бы на каждом сне |
| Запуск OTA | **инициативный запрос устройства**: сервер не может протолкнуть Image Notify спящему узлу (родитель держит кадр ~7.7 с, период 60 с) — цикл сам шлёт `queryNextImageRequest` раз в `OTA_QUERY_PERIOD_S` (`ota_poll_upgrade()`, 60 с на стенде), ответ приходит в poll'ах того же окна бодрствования. Кнопка Update в z2m лишь кладёт образ в хранилище (её немедленный notify спящему узлу закономерно падает) |

Образ для z2m собирается из `build-<board>/vedga_water_meter.bin` инструментом
`/opt/esp-zigbee-sdk/tools/image_builder_tool/image_builder_tool.py` с теми же
`manufacturer code` / `file version` из `app_config.h` и `image type` из
board-заголовка (обёрнуто в `firmware/tools/make_ota_image.sh <board>`, см.
раздел 5). Скрипт также генерирует `dist/index-<board>.json` (запись OTA-индекса
с `sha512`/`fileSize`).

Способы доставки образа в z2m (без глобальных правок конфига):

1. **Override-индекс на GitHub** (основной путь, задача 27): один раз задать
   `ota.zigbee_ota_override_index_location:
   https://github.com/vedga/SmartMeter/releases/latest/download/index.json`
   (README, «OTA update»). Далее: выпуск релиза с образами и `index.json` →
   z2m помечает `available` → «Запланировать обновление» (без файла).
2. **«Запланировать обновление» с загрузкой файла** (без настройки индекса):
   в OTA-диалоге устройства загрузить `dist/*-ota-file.zigbee` **нужной
   платы** и выбрать **запланировать**, а не «Update» — он шлёт Notify,
   который спящее устройство не примет, и завершается ошибкой
   `Device didn't respond to OTA request`, причём файл при этом НЕ
   назначается. Назначенный образ подхватывается при ближайшем запросе
   устройства. Эквивалент по MQTT:
   `bridge/request/device/ota_update/schedule` с
   `{"id": "...", "url": "<путь к образу внутри контейнера z2m>"}`.
3. **Per-request check с локальным index**: скопировать `index-<board>.json` +
   `.zigbee` в data-каталог z2m-контейнера и отправить
   `bridge/request/device/ota_update/check` с `{"id":"...","url":"<путь к index>"}`.
   Тогда z2m покажет `update.state: available`. `configuration.yaml` не меняется.

Проверка заголовка образа перед загрузкой: `python3 tools/inspect_ota.py dist/*.zigbee`.

После OTA устройство перезагружается; в логе видно `partition=ota_0` (или
`ota_1`), новую версию и `reset_reason`. z2m после OTA делает re-interview и
re-configure.

### Версионирование: три разных «версии», не путать

1. **`SWBuildID`** (Basic `0x0006`, строка) — человекочитаемая семантическая
   версия `major.minor.patch` (например, `0.2.0`). z2m показывает её на
   странице **Info**. На OTA не влияет, можно менять свободно (до 16 символов).
2. **`VEDGA_OTA_FILE_VERSION`** (32-бит) — версия OTA-образа и атрибут
   `CurrentFileVersion` OTA-кластера. z2m сравнивает её численно с версией файла;
   следующая должна быть **больше** предыдущей. На OTA-странице z2m раскладывает
   её на 4 байта `[app release][app build][stack release][stack build]` — это
   **не** версия ESP-Zigbee SDK, а соглашение ZCL. Например, `0x00020000` →
   «приложение 0.2, стек 0.0», а `0x00000002` → «приложение 0.0, стек 0.0,
   build 2» (так получилось у v2 — просто число 2).
3. **`Zigbee Stack Version` в заголовке OTA** (2 байта, `-s` в image_builder,
   по умолчанию `0x0002`) — поле спецификации Zigbee OTA, тоже не версия
   ESP-Zigbee SDK. На отображение OTA-страницы z2m не влияет.

Версия ESP-Zigbee SDK — это версия компонента `espressif/esp-zigbee-lib`
(см. `dependencies.lock`). В OTA-файл она автоматически не попадает; при
необходимости пишем её в `SWBuildID`, `DateCode` или header string.

### Правило для следующих агентов

- Версию менять **только в `main/app_config.h`**:
  `VEDGA_FW_VERSION` (semver, идёт в `SWBuildID`) и
  `VEDGA_OTA_FILE_VERSION` (32-бит, OTA). CMake сам читает `VEDGA_FW_VERSION`
  и подставляет в `esp_app_desc_t.version` — в CMake вручную не дублировать.
- `VEDGA_OTA_FILE_VERSION` должна монотонно расти. Схема:
  `0x{app_release_hex}{patch_hex}0000`, где `app_release_hex` — две hex-цифры
  (например, `03` = app 0.3), `patch_hex` — patch (например, `00`).
  Примеры: `0.3.0` → `0x03000000`, `0.3.1` → `0x03010000`, `0.4.0` → `0x04000000`.
  Полный semver с patch всегда дублируется в `SWBuildID`.
- После смены версии: `idf.py reconfigure` (CMake перечитывает
  `VEDGA_FW_VERSION`; без этого `project_version` останется старым), затем
  `idf.py build && tools/make_ota_image.sh`, затем
  `python3 tools/inspect_ota.py dist/*.zigbee`, и только потом OTA.
- Скорость OTA: дефолт z2m (50 байт / 250 мс) даёт ~45 мин на 568 КБ. Для
  ускорения — `image_block_response_delay: 50` (frontend OTA settings /
  per-request / `ota:`). Размер блока **оставить 50** (см. ниже), тогда ~15 мин.
- **Не ставить `default_maximum_data_size: 100`**: на этой сети 100-байтные
  блоки приводят к потере первого блока (фрагментация) и abort через ~20 с.
  50 байт проверено. 64 — только как отдельный эксперимент.

### OTA: перезагрузка и подтверждение образа (0.22.2, обязательные правила)

- **После APPLY новый образ вводится в работу только через
  `esp_restart()`.** FINISH не снимает `ota_hold_awake`: если дать циклу
  заснуть до рестарта, новый образ стартует как deep-sleep wake (загрузчик
  не перезагружает RTC-память) и унаследует RTC-раскладку предыдущего
  образа — класс отката 0.22.0 на объекте (раздел 26). Признак на объекте
  13.12: часы показывали 2002-й (унаследованные мл воды), OTA-опрос был
  заблокирован ~20 дней.
- **Первый старт нового образа всегда холодный**, независимо от причины
  сброса. Признак — штатный `ESP_OTA_IMG_PENDING_VERIFY`
  (`ota_image_first_boot()`): `wake_mgr` сбрасывает всё RTC-состояние,
  `lpc_link_init(..., fw_changed)` перезагружает LP-программу и базовые
  счётчики (пульсы после последнего drain старого образа уже записаны им в
  NVS). Без этого «первый старт после OTA — лотерея на чужих данных».
- **Подтверждение образа — с проверкой и в каждом цикле**
  (`ota_confirm_image()`): state читается обратно, потерянная запись otadata
  восстанавливается через `esp_ota_set_boot_partition(running)`; загрузчик
  на КАЖДОМ пробуждении (в том числе deep-sleep wake) переводит
  `PENDING_VERIFY → ABORTED`, поэтому «подтвердил один раз и забыл»
  недостаточно. Пока образ не подтверждён — бит 2 `DeviceStatus`
  (`device_image_unconfirmed` в z2m); бит 1 — первый старт образа.
- Диагностика отката на объекте (если повторится): `esptool.py
  --before no_reset --after no_reset read_flash 0xf000 0x2000 otadata.bin`
  (download mode: BOOT → RESET), потом RESET. Вторая запись `otadata`
  (байты 60–63): `ABORTED` — образ стартовал и не подтвердился (прошивка);
  пустая/`NEW` — запись потеряна или образ не загружался (flash/otadata).

### OTA: известные грабли (первый цикл тестов)

- **Блоки 100 байт** → клиент не получает первый блок, abort через ~20 с.
- **Зависание на последнем блоке** (v3): парсер мог зациклиться на
  zero-length/паддинг-элементе после конца образа → watchdog в задаче `zigbee`.
  Исправлено в v3:
  - `esp_zb_ota_file_parser_process()` останавливается при
    `total_offset >= total_image_size`;
  - в `ota.c` добавлен guard на отсутствие прогресса и запись только в
    пределах `s_ota_image_size`;
  - retry/timeout OTA-клиента: `ezb_zcl_ota_upgrade_set_download_retry(ep, 5, 10000)`.
- После зависания помогло: `esptool.py --after hard_reset chip_id`, устройство
  вернулось на `ota_0` (v2). Для установки исправленной v3 — flash по USB +
  `erase_region 0xf000 0x2000` (otadata), чтобы загрузиться с `factory`;
  NVS/сеть при этом сохраняются.
 - Текущее состояние: в репозитории **0.22.2 (`0x16000002`)** — фикс OTA-отката
   (перезагрузка через `esp_restart()`, холодный первый старт нового образа,
   самовосстановление подтверждения; см. раздел 26). На объекте — 0.22.1
   (0x16000001; после RESET состояние чистое). История версий — в git-тегах.

### Статус-светодиод (RGB WS2812, GPIO8)

Модуль `main/status_led.c/.h` (драйвер `espressif/led_strip`, 1 LED). Порядок
байт задаётся в board-заголовке: DevKitC — **RGB**, Super Mini — **GRB**
(проверено экспериментально при bring-up Super Mini). Там же — необязательный
AUX LED (Super Mini: GPIO15, синий; сконфигурирован, по умолчанию выключен,
`status_led_aux_set()` — no-op на платах без него). Задача LED с приоритетом
**6** (выше задачи `zigbee`), поэтому рисует паттерны даже при зависшей задаче
Zigbee. Остальные модули только шлют события в очередь / обновляют
volatile-счётчики.

| Режим | Индикация |
|---|---|
| BOOT | белая вспышка |
| STEERING | синий 500/500 мс |
| JOINED | зелёный heartbeat (50 мс раз в 5 с) — в deep-sleep прошивке не используется (доступен из LED-теста) |
| SERVICE | зелёный heartbeat (50 мс раз в 1 с) — сервисное окно / окно после свежего join: устройство бодрствует и принимает команды (0.18.0) |
| OTA_RECEIVING | жёлтая вспышка 150 мс после каждых ~2,5 с принятых данных (`LED_OTA_BYTES_PER_BLINK`); при отсутствии блоков >10 с — попеременные красный/оранжевый по 300 мс (застой) |
| OTA_VERIFY | голубой 150/150 мс (check/apply) |
| OTA_SUCCESS | зелёный 2 с → перезагрузка |
| OTA_ERROR | красный ~10 с → возврат в предыдущий сетевой режим |
| NET_RESET_ARMED | синий быстрый (удержание кнопки 5 с) |
| FACTORY_RESET_ARMED | красный быстрый (удержание кнопки 10 с) |

Отладочный режим: `VEDGA_LED_TEST 1` в `app_config.h` — после старта не
поднимается Zigbee, а работает консоль `led off|boot|steering|joined|receiving|verify|success|error`
(команды шлём через `/dev/ttyACM0`, напр. `printf 'led steering\n' > /dev/ttyACM0`;
на Super Mini ввод идёт через `usb_serial_jtag` драйвер — обычный monitor чип
сбросит, см. «Отладка Super Mini»).
Для продакшена и OTA-теста `VEDGA_LED_TEST 0`.

**Зависание LED-задачи (инцидент 2026-12-01, исправлено в 0.12.2).** Задача
`led` встала навсегда внутри `led_strip_refresh()` на 100-мс «activity pulse»
(цвет `0,48,48`, отправляется по короткому нажатию BOOT): кадр ушёл на полосу
(WS2812 защёлкнул cyan → «постоянное тусклое сине-зелёное свечение»), а
ожидание «transmit done» RMT не вернулось — правдоподобная причина: вход в
light sleep / переключение APB-клока ровно в момент передачи. Продержалось ~11 ч
(диагностировано чтением `s_mode`/`s_last_color`/`s_pulse_until_ms` из RAM
через JTAG на живом чипе; `xTickCount` подтвердил отсутствие перезагрузок).
Фикс в `status_led.c`: PM-lock `ESP_PM_NO_LIGHT_SLEEP` вокруг `led_strip_refresh()`
(кадр <1 мс, на сон не влияет), проверка/лог возврата и длительности кадра,
счётчик тиков LED-задачи + esp_timer-сторож (нет прогресса ~60 с → перезагрузка,
до этого — освобождение «осиротевшего» PM-lock). Стресс-тест
(`VEDGA_LED_STRESS 1`: 300 пульсов по 150 мс сразу после join, каждый попадает
на пробуждение из light sleep) — 300/300 без сбоев.

### Кнопка BOOT (GPIO9, активный низкий)

Модуль `main/button.c/.h` — опрос каждые 20 мс, антидребезг аппаратный
(конденсатор на плате). Жесты (по отпусканию):

| Длительность | Действие | LED |
|---|---|---|
| < 1 с | короткое нажатие: force report — замер давления/температуры + `meter_force_report()` (0.19.0: НЕ открывает сервисное окно) | голубая вспышка |
| 1–5 с | ничего (мёртвая зона) | белая вспышка на 1 с |
| 5–10 с | **сброс сети** (`ezb_bdb_reset_via_local_action()`, NVS `vedga` сохраняется) | синий быстрый при удержании, затем steering |
| > 10 с | **factory reset** (`meter_erase_nvs()` + сброс сети + `esp_restart()`) | красный быстрый при удержании, красный ~2 с, перезагрузка |

Удержание кнопки в момент подачи питания игнорируется (strapping-pin →
download mode). Обработчик кнопки шлёт события в control-очередь; сами
действия (announce/reset) выполняются в задаче `ctrl` под Zigbee-lock.

### OTA rollback (проверено)

- `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y` в `sdkconfig.defaults` (меняет
  **bootloader** — после изменения нужен `idf.py flash` по USB; OTA обновляет
  только app). В `sdkconfig` подтверждается как
  `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y` + `CONFIG_APP_ROLLBACK_ENABLE=y`.
- После `esp_zigbee_start()` вызывается
  `esp_ota_mark_app_valid_cancel_rollback()`. Новая OTA-прошивка стартует с
  `ota_state=1` (PENDING_VERIFY), затем подтверждается.
- Отладочный флаг `VEDGA_OTA_SKIP_MARK_VALID=1` пропускает подтверждение:
  прошивка остаётся PENDING_VERIFY, и после **аппаратного RESET** bootloader
  откатывается на предыдущий валидный слот.
- Проверено: v10→v11 happy path (`ota_state=1` → marked valid, остался v11);
  v11→v12 (skip) → RESET → откат на v11 (`ota_0`, `0.9.2`).

### Отладчик JTAG (важно)

- Встроенный USB-JTAG на C6 (`303a:1001`) **не подключается**, пока включён
  вторичный USB-консольный порт: `CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG=y`
  (симптомы: `libusb_get_string_descriptor_ascii() failed -9`,
  `Unsupported DTM version: -1`, `Could not identify target type`).
- Для JTAG-отладки выключить вторичный консоль
  (`CONFIG_ESP_CONSOLE_SECONDARY_NONE=y`), перепрошить по USB, затем
  `openocd -f board/esp32c6-builtin.cfg` (GDB `:3333`).
- На **Super Mini** обе настройки консоли и так выключают вторичный порт
  (USB-Serial/JTAG — primary), и JTAG **работает одновременно** с запущенным
  приложением и CDC-консолью: openocd подключается и прошивает на живом
  устройстве (`program_esp`).
- OTA-«зависание» (устройство ждёт блоки, z2m не шлёт) — это **не зависание
  CPU**: watchdog не срабатывает, задача Zigbee в обычном ожидании; состояние
  OTA-машины находится в закрытой `esp-zigbee-lib`. Причина — заклинившая
  сессия z2m (после обрыва); лечится abort/перезапуском z2m, а не отладчиком.

### Отладка Super Mini (логи без сброса чипа)

Любое открытие `/dev/ttyACM0` терминалом/monitor'ом assert'ит DTR/RTS и
сбрасывает чип в download mode (см. раздел 2). Для логов и консольных команд
используется `tools/usj_host.py` — libusb-клиент, который claim'ит CDC
data-интерфейс напрямую и не трогает line state (нужен `pip install pyusb`):

```bash
python3 tools/usj_host.py                          # держит порт, ждёт команды
echo 'led steering' > /tmp/opencode/cmd.fifo       # отправить команду
tail -f /tmp/opencode/device.log                   # смотреть вывод
# пути/VID:PID настраиваются: --fifo, --log, --vid, --pid, --serial
```

При завершении (Ctrl+C/SIGTERM) скрипт возвращает CDC-интерфейс ядру, и
esptool/idf.py снова видят tty. Для `VEDGA_LED_TEST=1` на Super Mini консоль
ввода внутри прошивки работает через `usb_serial_jtag` драйвер (не через
stdin/vfs).

---

## 11. Энергопотребление (этап 2)

**Текущий режим (0.16.0): deep sleep.** HP спит глубоко между циклами; один
цикл ~2.1 с (boot ~76 мс, стек/rejoin ~0.5 с, прогрев 1.5 с, отчёты) на период
60 с. Замер (Super Mini, 18650, DMM в разрыве BAT+, MIN/MAX 5–10 мин):
**MIN 0.88 мА / MAX 44.8 мА**, оценка среднего **~2.4 мА**. Пол сна
(0.88 мА) — чип + LDO/зарядная цепь + quiescent WS2812; он же был в
light-sleep замерах (0.89–0.93 мА), т.е. не изменился. Deep-sleep выигрывает
только после: (а) сокращения бодрствования (прогрев 1.5 -> ~0.4 с),
(б) удлинения периода (5 мин -> ~1.1 мА) или (в) отключения питания WS2812
(пол -> ~0.1–0.2 мА). Это следующая задача по энергетике (вне 19).

Историческое (light-sleep эпоха, до 0.16.0) — оставлено как справка:

- sleepy ZED уже включён; пробуждение по герконам — уровневое GPIO-wakeup
  (`gpio_wakeup_enable(pin, level)` + `esp_sleep_enable_gpio_wakeup()`), per-pin
  уровень **поддерживается** (это не EXT1, где режим один на маску);
- использовать light/deep sleep между импульсами;
- будить по GPIO (герконы) и по таймеру отчёта;
- проверить, что OTA и команды z2m не теряются при сне;
- замерить средний ток и время жизни 2×AA.

### Deep Sleep: стратегия пробуждения и антиутечка (проверенные решения)

Входы герконов — GPIO0/GPIO1, внутренние подтяжки ~45 кОм. Нормально-замкнутый
контакт при включённой подтяжке даёт ~67 мкА (3.0 В / 45 кОм). **В штатном
режиме это не проблема**: геркон замкнут только на время импульса (50–200 мс
на литр) → в среднем <1 мкА. Проблема ~67–75 мкА непрерывно — это **залипший
контакт** (неисправность/магнит рядом).

Правила:

1. **EXT1 wake на GPIO0/GPIO1, режим `ESP_EXT1_WAKEUP_ANY_LOW`** (IDF 5.5:
   `esp_sleep_enable_ext1_wakeup_io(mask, ESP_EXT1_WAKEUP_ANY_LOW)`, старый
   `esp_sleep_enable_ext1_wakeup` — deprecated). Импульс (LOW) будит чип.
   `ANY_HIGH` для наших входов не подходит: в покое линия HIGH.
2. **EXT1 — level-triggered**: вход в сон с уже замкнутым контактом →
   немедленное пробуждение → цикл → разряд. Поэтому перед сном читать каждый
   контакт: если LOW (импульс в процессе или залипание) — **не включать EXT1
   на этом пине**; вместо этого таймер-пробуждение (1–5 с) с короткой выборкой
   при подтяжке. Средний ток при залипании — единицы нА, размыкание ловится
   опросом.
3. **Разная полярность на два пина в одном EXT1 не выражается** (режим один на
   всю маску; per-pin уровни — только deprecated `..._with_level_mask`).
   Схема «замкнут → снять подтяжку → будить по HIGH» нерабочая: разомкнутая
   линия повиснет в воздухе и фронт не поймать.
4. **Аппаратное решение (следующая ревизия платы):** внешние подтяжки **1 МОм**
   + 100 нФ вместо внутренних: при залипании ~3 мкА вместо 67, фронты
   надёжные, фильтрация помех на длинных проводах.
5. **Другие утечки, критичнее геркона:**
   - **Делитель АЦП батареи** (GPIO3) — если постоянные резисторы на GND,
     течёт непрерывно (2×100 кОм → 15 мкА). Нужен ключ на MOSFET или
     высокоомный делитель.
   - **WS2812** — потребляет сотни мкА даже «выключенная» (внутренний IC).
     В sleeping-версии питание LED гасить (MOSFET) или демонтировать.
   - Super Mini: LDO/зарядная цепь на плате, ~54 мкА от BAT (замер вендора) —
     для релизной платы выбирать компоненты.
6. Целевой ток сна ~10–20 мкА; каждое допущение проверять мультиметром.

### Замер тока (2026-11-29, Super Mini на 18650, DMM в разрыве BAT+, диапазон mA)

Измерено DT-9931 (mA-диапазон 600.0 мА, MIN/MAX за ~3 мин; DMM дискретно
сэмплирует и не ловит 10–20 мс радио-бёрсты честно — MAX занижен):

- **MIN 0.93→0.89 мА** — пол сна: light sleep C6 + «тёмная» WS2812 (~0.3–1 мА,
  главный статический расходник) + LDO/плата. Пол «дышит» от напряжения
  батареи (ток покоя масштабируется от VBAT);
- MAX 3.82 мА — частичное попадание в poll-бёрст (реальный пик выше);
- **Оценка среднего ≈ 1.0–1.2 мА** (пол + poll-бёрст ~30 мА×20 мс/3 с) →
  18650 2500 мА·ч ≈ **~3 месяца** на одном заряде;
- µA-поддиапазон не использовать: шунт в сотни Ом → при бёрстах проседает
  питание (потеря сети/ребуты).

**⚠️ Поправка 2026-12-02.** Замер 29.11 отражал ЗДОРОВОЕ sleepy-состояние
(NIB ещё нёс rxOnWhenIdle=0). После реjoin'ов NIB «испортился» (см. блок в
разделе 6.3) и устройство месяц тянуло ~76 мА — все попытки теста разряда
и «странное поведение батареи» объясняются именно этим, а не элементом.
После фикса 0.12.3 (пере-установка rx_on_when_idle при каждом join):
DT-9931 за 60 с — **MIN 3.6 мА / MAX 11.7 мА** (MAX — попадание в зелёную
вспышку heartbeat + poll-бёрст). Пол сна 3.6 мА против 0.9 мА 29.11 —
открытый вопрос: кандидаты WS2812/quiescent, окна fast-poll, артефакт
дискретной выборки DMM. Истинное среднее даст интеграл по напряжению
(тест разряда, попытка 3b).

Следующие рычаги: демонтаж/ключ питания WS2812 (минус 0.3–0.7 мА), poll
3→10 с (минус ~0.1 мА), затем deep sleep.

### Тест разряда (интеграл = эталон среднего тока)

- **Попытка 3c (старт 03.12, после 0.12.4):** sleepy полностью рабочий
  (configure в z2m проходит). Старт — с батареи,
  кабель вынут, фиксируем мультиметр + `battery_mv` (BOOT). Отличие от 3/3b:
  теперь `battery_mv` репортится **каждые 15 мин** (0.12.4,
  `VEDGA_BATTERY_MV_REPORT_MAX_S=900`) → кривая напряжения видна в истории z2m
  без амперметра и без провода. Амперметр в разрыв на ночь больше не ставим
  (в попытке 3b его цепь спровоцировала срабатывание защиты BMS — плата
  обесточилась, «1.144 В» было напряжением разомкнутой защиты, банк цел).
  Ожидание: единицы мВ за сутки на плато 3.9–4.0 В. Перед запуском
  `VEDGA_BATTERY_MV_REPORT_MAX_S` вернуть в 0 для релиза.
- Попытка 2 (2026-12-01 23:31 МСК, 4.131 В покой): **аннулирована** — утром
  2026-12-02 обнаружено зависание LED-задачи (постоянный cyan, инцидент
  из раздела «Статус-светодиод») и чип был сброшен в download mode хост-пробером
  при подключении USB (ловушка 3); последние ночные данные не годятся.
  Полезный вывод: device 4128 мВ vs мультиметр 4131 мВ — расхождение 3 мВ
  (0.07 %) — АЦП-тракт точен по всему диапазону; после снятия с зарядки
  4.13 → 3.97 В за часы — нормальная релаксация (z2m `battery` 99→92 %).
- Попытка 1 (2026-11-29 22:56 МСК, 3.957 В): завершилась аномально — к утру
  3.12 В при измеренном поле сна 0.89–0.93 мА (за ночь должно было уйти
  ~10 мА·ч — напряжение не должно было сдвинуться). Причины не установлены:
  подозрение на реальную ёмкость элемента (фальшивка/деградация) либо фазу
  без light sleep (сейчас главный подозреваемый — зависший LED/прочее на
  0.12.1). Попытка 3 из полного заряда даст ответ: быстрый провал —
  элемент на замену; ровный разряд — аномалия первой ночи была софтом.
- Контрольные точки: замерять мультиметром BAT-пад + сверять `battery`/`voltage`
  в z2m (voltage квантован 0.1 В и репортится по delta/изменению, max 1 ч).
- Расчёт через 24–48 ч: падение мВ → Li-ion кривая (battery.c) → израсходованные
  мА·ч → средний ток = мА·ч / часы. Сверить с оценкой 1.0–1.2 мА.
- Ожидание по кривой: 4.1 → 4.0 (часы-сутки, плато), 3.9 (плато), затем
  ускоряющиеся шаги 3.8 → 3.7 → 3.6 → 3.5; при ~3.45–3.5 `battery` ≈ 5–8 %;
  ниже ~3.3 устройство теряет связь (радио), ~3.0 — умирает.

### Тест заряда (2026-11-30, тот же элемент после глубокого разряда)

- **Старт: 2026-11-30 ≈20:05–20:10 МСК, ток заряда 108.4 мА (CC), зелёный LED
  платы горит.** Элемент был глубоко разряжен (3.127 В перед зарядкой).
- Метрика ёмкости: **время до погасания зелёного LED** (терминация TP4054):
  ёмкость ≈ средний ток × часы. Фазы: precharge (BAT < ~3.0 В, ток ~1/10
  programmed) → CC (полный ток) → CV (ток спадает). Рассчитать интегралом по
  фазам (время × ток каждой).
- Подтверждено (20:3x МСК): **площадка зарядника горячая → термальная
  стабилизация**: ток снижен 108 → 65–70 мА (кристалл на термопределе при
  ~2 Вт рассеивания). Заряд термически ограничен до конца — ток будет плавно
  падать по мере роста VBAT (диссипация растёт).
- Для релизной платы: зарядный резистор ≤0.3–0.5 А и медь под тепло;
  постоянный термал при ~1 А — признак плохого теплового дизайна.
- Не оставлять первый полный заряд без присмотра.

Проверено на практике: «совет» про «disable pull-up + wake on HIGH для
залипшего геркона» **не работает** (см. п. 3) — не повторять.

---

## 12. Открытые вопросы (TODO)

- [x] Подтвердить пин и делитель АЦП батареи: GPIO3, делитель от BAT
      откалиброван (253/100), АЦП включён на Super Mini; Li-ion кривая SOC.
- [x] Замер потребляемого тока (DMM, mA-диапазон): пол сна 0.9 мА,
      среднее ~1.0–1.2 мА (оценка; INA219/интеграл разряда — для уточнения);
      по результатам решён вопрос WS2812/poll interval.
- [ ] Зарегистрировать реальный manufacturer code в Connectivity Standards Alliance.
- [ ] Уточнить модель/серийный номер и формат DateCode для релиза.
- [x] Проверить поведение z2m-конвертера на целевой версии zigbee2mqtt.
- [x] Проверить OTA end-to-end через z2m (v2→…→v11, LED-индикация). Подпись/rollback — ниже.
- [x] Реализовать индикацию режимов на RGB-LED (см. «Статус-светодиод», раздел 10).
- [x] Включить rollback (`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE` +
      `esp_ota_mark_app_valid_cancel_rollback()`) и проверить (happy path + откат).
- [x] Реализовать управление кнопкой BOOT (report / сброс сети / factory reset).
- [x] Поддержка двух плат (Kconfig `VEDGA_BOARD`, board-заголовки, `tools/build.sh`);
      Super Mini bring-up: LED GRB, кнопки, сеть — проверено на 0.11.0.
- [x] Прогнать OTA на Super Mini (4-МБ раскладка, image type 0x0002) —
      0.11.0 → 0.12.0, полный цикл, rollback mark-valid подтверждён.
- [ ] Датчик наличия зарядки: зарезервировать **GPIO4** (ADC1_CH4; strapping-
      пин, но конфигурируется после старта — прецедент GPIO15). Сверить со
      схемой: на 5V-паде ожидается ~5 В только при подключённом USB/внешнем
      источнике (не step-up от батареи — иначе 5V не индикатор). Если рельса
      не детектируется напрямую — делитель как на батарее: 2×1.1 МОм + 100 нФ
      (ratio 2:1 → 5 В → 2.5 В на пине, в пределах АЦП). Firmware: чтение при
      старте/периодически → состояние `charging` (не hibernate на зарядке,
      индикация заряда).
- [ ] Режим транспортировки: если устройство не в сети (LED синий, steering)
      дольше 10–15 мин → **deep sleep без источников пробуждения** (выход —
      кнопка RESET = hardware reset; BOOT не использовать: удержание BOOT при
      старте = download mode). Перед сном гасить WS2812 (чёрный цвет).
      Ожидаемый ток: чип ~7 мкА + WS2812 quiescent 0.3–1 мА + плата — т.е.
      выигрыш против steering (~10–30 мА) в 10–30 раз; для полного нуля —
      демонтаж/ключ питания WS2812 (см. раздел 11).
- [x] Датчики давления/температуры: 2 × KY-3V3-IIC (JHM1200, 10 Bar),
      реализованы в 0.12.5 (см. раздел 6.1.1). Холодная — LP-I2C GPIO6/7,
      горячая — HP-I2C GPIO18/19, наличие определяется динамически (probe
      раз в 60 с, датчики можно подключать/отключать на ходу).
      Осталось: стендовая проверка с реальными датчиками (I2C ACK, сырые
      значения, правдоподобность давления/температуры) и двухточечная
      калибровка на объекте (CAL_L/CAL_H от продавца не получены).
- [ ] Уточнить пересчёт температуры JHM1200: сейчас raw_t трактуется как
      0.01 °C + `TempOffset`; проверить по эталонному термометру.
- [x] Вынести libusb-хелпер логов Super Mini в `firmware/tools/` —
      `tools/usj_host.py` (нужен `pip install pyusb`).
- [ ] Решить, нужен ли `factory`-раздел в релизной раскладке (сейчас есть).
- [ ] Продумать защиту от дребезга/помех на длинных проводах герконов.
- [x] Этап 2: sleepy-режим реализован (`VEDGA_SLEEPY`, light sleep, poll 3 с,
      на батарее 18650); OTA в sleepy-режиме проверена (0.12.0 → 0.12.1,
      ~18.5 мин без сбоев, OTA-lock держит устройство бодрствующим); команды
      z2m работают (латентность ≤ poll 3 с). Осталось: замер тока, кривая %
      при разряде.
- [ ] Уточнить калибровку % батареи: кривая показывает 90–95 % при
      3.95–4.0 В, но за часы на батарее + OTA израсходовано явно <10 %.
      Сверить по данным долгого разряда (Тест разряда, раздел 11) и
      откалибровать таблицу в battery.c.
      Пояснение (2026-12-02): скачок `battery` 99→92 % после снятия с зарядки —
      НЕ аномалия калибровки: на зарядке рельса 4.0–4.2 В (кривая даёт 99 %),
      после отключения — релаксация к 3.97 В (кривая 92 %). Всё по таблице.
- [ ] Обезвредить CDC-проберы на хост-машине (страховка, не доказанный
      виновник): udev-правило `ENV{ID_MM_DEVICE_IGNORE}="1"` для
      303a:1001 (usb + tty) и `systemctl restart ModemManager`. Разбор
      2026-12-02 показал, что MM наш порт не трогал; реальная проблема —
      заморозка чипа при USB/JTAG-манипуляциях (ловушка 3, раздел 2).
- [ ] Добавить CI-сборку (GitHub Actions, обе платы) и релизные артефакты.

---

## 13. Инженерные правила (обязательны)

1. **Всегда исправляем корневую причину.** Если симптом устранён обходным путём
   (костылём, «подпоркой», повторной публикацией, эмпирической константой) —
   это не решение, а долг: он фиксируется как незакрытая проблема с явным
   описанием корня.
2. **Никаких костылей без согласования.** Прежде чем добавить обходной путь,
   спросить пользователя и объяснить: (а) в чём корень, (б) почему обход
   предлагается, (в) что нужно, чтобы исправить по-настоящему, (г) когда это
   будет сделано. Молча «подпереть» поведение нельзя.
3. **Диагностика — не костыль.** Временные логи/счётчики/атрибуты допустимы для
   поиска корня, но должны быть помечены (в коде и в задаче) и удалены или
   переведены в штатную диагностику после исправления.
4. **Решение считается принятым, только если понятен механизм** (почему
   работает), а не только результат «стало лучше». Нет объяснения — нет фикса.
5. **Сначала ищем инструмент в SDK.** Перед началом любой реализации проверить,
   нет ли в ESP-IDF готового средства: официальный API, компонент, пример или
   примитив (например, критическая секция HP↔LP `ulp_lp_core_spinlock_*`).
   Если подходящее средство есть — предложить его пользователю и объяснить,
   почему своего не пишем. Своя реализация — только когда готового нет или оно
   не подходит, с явным обоснованием.

---

## 14. Правило проверки правок

Каждое изменение (прошивка, конвертер, конфигурация) считается завершённым
только после подтверждения **ожидаемого результата** в живой системе, а не по
факту «собралось без ошибок»:

- **Прошивка**: ожидаемая строка в логе устройства / значение в z2m / поведение
  светодиода. Пример: добавили атрибут — убедись, что он отвечает на чтение
  (configure в z2m) и публикуется, а не только что «registration OK».
- **Конвертер z2m**: после правки fromZigbee/toZigbee — смотреть лог z2m на
  `Exception while calling fromZigbee converter` и проверить свежие значения в
  состоянии устройства. Ошибка JS в конвертере не ломает z2m — значения просто
  молча перестают обновляться, а в состоянии остаётся устаревший кэш.
- Правка, сделанная «вслепую» (без проверки), должна быть помечена как
  гипотеза и проверена первым же действием.

Типовой контрпример (2026-11-29): правка конвертера случайно удалила
`const data = msg.data;` — все сообщения кастомного кластера кидали исключение,
в z2m не было видно ни ошибок, ни пропажи старых значений (кэш), и проблема
выглядела как «устройство не отвечает». Найдена только по строке
`Exception while calling fromZigbee converter` в логе z2m.

---

## 15. Полезные ссылки

- ESP32-C6-DevKitC-1: https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32c6/esp32-c6-devkitc-1/
- ESP32-C6 Datasheet: https://www.espressif.com/sites/default/files/documentation/esp32-c6_datasheet_en.pdf
- ESP32-C6-WROOM-1 Datasheet: https://www.espressif.com/sites/default/files/documentation/esp32-c6-wroom-1_wroom-1u_datasheet_en.pdf
- ESP-Zigbee SDK: https://github.com/espressif/esp-zigbee-sdk
- zigbee2mqtt: https://www.zigbee2mqtt.io/

---

## 16. Git и публикация

- Основная ветка — `main`; история — **один коммит** (публикация без внутренней
  истории разработки).
- `user.name` = `Igor V. Nikolaev`, `user.email` = `support@vedga.com` (локальная
  конфигурация в `/workspace/.git/config`).
- Лицензия — **Apache-2.0** (`LICENSE`), атрибуция — `NOTICE`.
- Сгенерированные артефакты (`firmware/build/`, `firmware/dist/`,
  `firmware/managed_components/`, `firmware/sdkconfig`, `firmware/sdkconfig.old`)
  в git не входят (см. `.gitignore`).

### Публикация (push)

- Публикация выполняется только по явному запросу пользователя и после
  подтверждения: перед push показать `git remote -v`, ветку,
  `git log --oneline`, `git status --short`.
- Команда: `git push -u origin main`.
- Релизный тег (`vX.Y.Z`) добавляется **только после подтверждения
  пользователя**. Агент предлагает тег, когда это имеет смысл: завершённая и
  проверенная функциональность, зафиксированная версия прошивки/OTA, готовый
  релиз. Без подтверждения тег не создаётся и не публикуется.
- Запрещены `git push --force` и переписывание опубликованной истории без
  отдельного явного согласия.
- Remote `origin` — HTTPS-URL репозитория (например,
  `https://github.com/<account>/SmartMeter.git`).
- Токен передаётся через переменную окружения `GH_TOKEN`; credential helper
  читает её из окружения, токен не хранится в `.git/config`. Не коммитить
  токен и не выводить его в чат/логи; `.env` остаётся в `.gitignore`.

### Релизные артефакты (правило)

- В `firmware/dist/` держать **только образы текущего релиза** (обе платы) и
  `index-*.json`; при выпуске новой версии старые `*-ota-file.zigbee` удалять —
  они при необходимости пересобираются из соответствующего git-тега.
- В GitHub-релиз загружать **только артефакты текущего релиза**; устаревшие
  прошивки повторно не публиковать и не перезаливать в старые релизы.
- Старые релизы/теги остаются как история; в их описании — пометка о замене
  («Superseded by vX.Y.Z»), без файлов.

### USB-Serial/JTAG и deep sleep (0.16.0)

**⚠️ Плата в deep sleep большую часть времени НЕ видна в `lsusb`** (и
`/dev/ttyACM*` отсутствует): USB-SJ существует только в окне бодрствования
(~2 с из 60 с). **Отсутствие устройства в `lsusb` НЕ означает, что плата не
подключена** — это нормальное состояние спящей платы. **Release-сборка
(0.18.0+) не видна в `lsusb` вообще** — USB выключен прошивкой; отладочная
видимость — только в debug-сборке (`VEDGA_DEBUG=1`). Проверять/прошивать
только опросом в цикле: `lsusb` каждые ~1 с (устройство мелькнёт) или
`openocd-flash` с повторами (в среднем попадание раз из ~10–20 при периоде
60 с). Не делать выводов «кабель/порт не тот» по одному пустому `lsusb`.

**Проблема:** при deep sleep HP-домен обесточен, периферия USB-SJ
отключается, хост видит отключение — `ttyACM` пропадает/пересоздаётся на
каждом пробуждении. Openocd/esptool ловят только окна бодрствования
(~2 с из 60); ядро успевает занять CDC-интерфейс, и длительное
libusb-чтение зависает на устаревшем хэндле.

**Практика:**
- прошивка Super Mini: `openocd-flash` в цикле — попадание в окно
  бодрствования (в среднем раз из ~10–20 попыток при периоде 60 с);
- логи: `tools/usj_host.py` (для always-on) или `tools/usj_follow.py` —
  переподключается к устройству на каждом окне (пробует claim с ретраями);
- DevKitC: UART (CH343) живёт независимо от чипа — логи переживают deep
  sleep, это отладочная плата по умолчанию.

Историческое (light-sleep эпоха): `sleep_mgr` держал `ESP_PM_NO_LIGHT_SLEEP`,
пока подключён USB-хост; в 0.16.0 `sleep_mgr` удалён вместе со всем
light-sleep кодом.

### ZCL write-колбэк: нельзя публиковать атрибуты (2026-12-03)

`ezb_zcl_set_attr_value()` **сам вызывает** зарегистрированный
`write_attr_cb`. Поэтому публикация атрибута изнутри write-колбэка
рекурсивно возвращается в колбэк, а `esp_zigbee_lock_acquire()` в колбэке
(Zigbee-контекст) даёт рекурсию/дедлок. Наблюдение: `pressure`-задача
публиковала калибровку → рекурсия → **stack protection fault**, ребут каждые
~8.5 с (маскировалось под «USB мигает»). Правило: в `write_attr_cb` только
сохранять значение (NVS) и, при необходимости, выполнять действия; **никаких
`ezb_*` публикаций**. Плюс: так как `set_attr_value` вызывает колбэк,
повторная публикация того же значения не должна писать в NVS — сравнивать с
текущим значением (защита флеша).

### NVS: что и где пишется (аудит 2026-12-03, 0.12.5)

Namespace `vedga` — только счётчики и настройки. Полный список писателей:

| Модуль | Ключи | Задача-владелец | Триггер |
|---|---|---|---|
| `meter.c` `meter_persist_locked` | `m{1,2}_cnt/base/mlpp` | цикл (wake_mgr `apply_delta`) | каждый цикл при ненулевой дельте (0.20.0; ключи `ppl/leak/win/lflag` удалены, чистятся factory reset) |
| `main.c` `location_persist` | `m{1,2}_loc` | `ctrl` (через `CTRL_SAVE_LOCATION`) | запись LocationDescription из z2m |
| `pressure.c` `pressure_persist_dirty` | `p{1,2}_zero/refraw/refmbar/toff` | `pressure` (task notification) | запись калибровки из z2m |
| `meter.c` `meter_erase_nvs` | `erase_all` | `ctrl` | factory reset |

> **LocationDescription (Basic 0x0010):** хранится как ZCL-строка
> `[длина][текст ≤16]`; **длина — авторитет, NUL-терминатора в буфере нет**.
> В NVS пишется строкой через временный C-буфер, собранный по длине
> (`memcpy(len) + '\0'`); загрузка читает в буфер большего размера и
> **обрезает** длинные значения, а не стирает их. Старый баг (без терминатора)
> уводил `nvs_set_str` за границу буфера, сохранял строку >16 символов, и при
> следующей загрузке `ESP_ERR_NVS_INVALID_LENGTH` трактовался как «ключа нет» —
> значение стиралось (проявлялось на холодном канале, т.к. его буфер стоит
> перед буфером горячего).

**Правила (обязательны для новых модулей):**

1. **Никогда не писать в NVS из Zigbee-колбэка.** Колбэк только обновляет
   RAM-состояние и будит задачу-владельца (очередь `ctrl` или
   `xTaskNotifyGive`). Причина: flash-операция — единицы–десятки мс, она
   стопорит задачу Zigbee; плюс несколько задач, пишущих в один namespace,
   дают лишние open/close и конкурентные `commit`.
2. **Один писатель на данные.** Каждый набор ключей пишет только его
   владелец-задача (у счётчиков — `meter`, у локаций — `ctrl`, у калибровки —
   `pressure`).
3. **`storage_pause()` перед `meter_erase_nvs()`.** Все пути записи проверяют
   `storage_is_paused()`; иначе запоздавший импульс/запись z2m между `erase_all`
   и `esp_restart()` воскресит ключ, и он переживёт ребут.
4. **Не публиковать атрибуты из `write_attr_cb`** (см. блок про рекурсию):
   `ezb_zcl_set_attr_value` сам вызывает колбэк, а `esp_zigbee_lock_acquire()`
   в Zigbee-контексте — путь к дедлоку.
5. **Идемпотентность:** повторная публикация значения (в т.ч. при старте, чтобы
   отдать в чтение значения из NVS) не должна доходить до NVS — сравнивать с
   текущим значением (защита флеша).


## 17. Тестирование

**Правила (обязательны):**

1. **Тесты необходимы для каждого разрабатываемого модуля.** Модуль считается готовым
   только вместе с тестами. Код делится на чистую логику (алгоритмы, парсеры,
   конечные автоматы — тестируется на хосте, без моков) и адаптеры к периферии
   (тонкий слой над GPIO, I2C, АЦП, Zigbee — на хосте заменяется моком, проверяется
   на плате). Логика не вызывает периферию напрямую.
2. **Перед генерацией финальной прошивки прогоняются все тесты** — на хосте, на плате
   и тесты конвертера z2m. Прошивка с непройданными тестами не выпускается и не уходит
   в OTA.

**Где что лежит:**

- Логика и адаптеры — IDF-компоненты в `firmware/components/` (`lpc_*`,
  `wake_core`).
- Тесты компонента — рядом с ним: `test/` — на плату, `host_test/` — на хост.
- На плату всё собирает один общий тестовый проект `firmware/test_app/`.
- Тесты конвертера z2m — `firmware/z2m/test/` (Node, встроенный раннер `node --test`).

**Инфраструктура (IDF 5.5.6):**

- **Хост.** Сборка под Linux target (`IDF_TARGET=linux`, `set(COMPONENTS main)`),
  Unity, моки через CMock: `idf_component_mock(...)`, мок — компонент с тем же
  именем, что оригинал, обнаруженный позже него. CMock не заменяет `static inline` и
  закрытые библиотеки (`esp-zigbee-lib` не линкуется на Linux target), поэтому всё
  общение с периферией и Zigbee идёт через собственный адаптер, который и мокается.
  Нужны Ruby и libbsd — в контейнере есть.
- **Конвертер z2m.** Нужны Node.js и пакеты `zigbee-herdsman@11.2.0`,
  `zigbee-herdsman-converters@26.125.0` из npm (конвертер их импортирует). В CI —
  `actions/setup-node`. В контейнере Node.js 24.23.0 стоит пользовательской установкой
  без root: `~/.local/bin/node`; строка PATH добавлена в начало `~/.bashrc` и в
  `~/.profile`, но неинтерактивная оболочка их не читает — скрипты ищут `node` сами
  (`command -v node || "$HOME/.local/bin/node"`).
- **Плата.** Unity с раннером IDF; тесты из `test/` компонента подключаются через
  `BUILD_TESTS` / `TEST_COMPONENTS`.
  - DevKitC-1: вывод через UART (`/dev/ttyACM0`).
  - Super Mini: прошивка — `tools/build.sh supermini openocd-flash`; вывод — только
    через libusb (`tools/usj_host.py`), CDC-порт терминалом не открывать (download
    mode). В тестах с засыпанием HPC USB-SJ отваливается на время сна: приложение
    копит результаты в RAM и печатает их при подключённом хосте, раннер ждёт
    переподключения.
- **Имитация герконов на плате.** Два уровня:
  1. виртуальные уровни — тестовый крючок адаптера, LPC читает уровень из переменной;
     сценарии любой точности, без проводов;
  2. реальные пины — две перемычки GPIO2→GPIO0 и GPIO10→GPIO1; свободные GPIO в
     режиме open-drain: низ = замкнуто, отпускание = разомкнуто под внутренней
     подтяжкой. Перемычки ставит человек на стенде один раз.
- **CI.** Хост-тесты и тесты конвертера — в workflow; тесты на плате — на стенде.

Команды запуска (раздел 17):

```bash
cd firmware
./tools/test.sh host              # lpc_core + wake_core, Linux target (~40 s)
./tools/test.sh z2m               # z2m converter, Node (~5 s)
./tools/test.sh target            # DevKitC-1 on the bench (~4 min)
./tools/test.sh target supermini  # build + manual flash/read instructions

# Firmware self-test (bench): scripted cycle/sleep/pulse checks, verdict in the log
VEDGA_SELFTEST=1 ./tools/build.sh devkitc1 build flash
```

Текущее покрытие: host **51** (lpc_core 14 + wake_core 25: отчёты/тень/
инвалидация/план сна/предел цикла/сетевая машина + calib_core 12), конвертер
**28**, стенд `ALL_TESTS_PASS`, самотест прошивки `SELF_TEST_PASS`.

## 18. Задание на разработку: LPC — счётчики, таймеры, протокол с HPC

Исходное описание — «Ядро LPC» и «Подсчёт импульсов с дебаунсом (LPC)».
Дата: 2026-12-06. Начинаем с LPC; остальные блоки — следующие задачи.

**Граница задачи.** LP-часть полностью и HPC-часть как модуль связи на текущей
прошивке (light sleep, Zigbee sleepy, задача `meter`). Переделка идеологии HPC
(deep sleep: NVS → I2C → восстановление Zigbee → отчёты) — отдельная следующая
задача. Страховка от отказа LPC включается в текущую прошивку и покрывается тестами.

**Состав работ:**

1. **Компоненты** (`firmware/components/`):
   - `lpc_core` — чистая логика: таблица LPC-таймеров, автомат счёта импульсов парами
     с дебаунсом, порог будления, применение запросов HPC. Без include'ов IDF и
     периферии.
   - `lpc_hal` — адаптер: уровни пинов, триггер, аппаратный счётчик, будильник,
     будление HPC. Содержит тестовый крючок виртуальных уровней (только тестовая
     сборка).
   - `lpc_link` — сторона HPC: загрузка и запуск LPC (только при холодном старте и
     при перезапуске по страховке), задание и отмена таймера (запрос, пинок, ожидание
     применения с таймаутом), чтение счётчиков, причина пробуждения, страховка:
     сердцебиение LP + `lpc_link_poll()` с `LPC_WATCHDOG_S`, при остановке —
     перезапуск LPC и инкремент счётчика перезапусков, плюс собственный будильник
     `esp_sleep_enable_timer_wakeup(LPC_WATCHDOG_S)`.
   - `main/ulp/main.c` — тонкий `main()`, вызывает `lpc_core`.
2. **Атрибуты и NVS.** Убрать `DebounceMs` (0xFC00/0x0002: кластер, write-callback,
   ключи `m1_deb`/`m2_deb`, параметр `meter_lp_init()`). Добавить `LpRestarts`
   (0xFC00/0x0012, uint16, read + report), в конвертере z2m — `lp_restarts`.
3. **Константы, стартовые значения.** `LPC_COUNTER_DEBOUNCE_MS` = 50,
   `LPC_COUNTER_WAKEUP` = 1, `LPC_HEARTBEAT_MS` = 10 000, `LPC_WATCHDOG_S` = 60 —
   все в `components/lpc_core/include/lpc_config.h`. Окно пересматривается после
   замера дребезга на реальных счётчиках, страховка — после выбора периода
   keepalive.
4. **Тесты на хосте** (`host_test/`, Linux target, CMock на `lpc_hal`):
   - таймеры: прошедшее время по счётчику, модуль 2^48, равные и кратные значения,
     пустая таблица, ранние пробуждения не сдвигают, перебег — сработал, обработчики
     до минимума, отмена;
   - счёт: пары переходов, независимость каналов, дребезг в окне, фронт в момент
     истечения таймера, потерянный фронт, импульс короче окна, залипший геркон,
     холодный старт при замкнутом герконе;
   - порог будления и обнуление `since_wake`;
   - запросы HPC: применение по поколению, отмена, запрос короче идущего будильника;
     сторона HPC: ожидание применения, таймаут;
   - страховка: классификация причин, решение о перезапуске, счётчик перезапусков.
5. **Тесты на плате** (`test/`, собирает `firmware/test_app/`):
   - перебег для 1 мс / 50 мс / 10 с;
   - тестовый таймер 10 с при щелчках на 3-й и 6-й секунде — срабатывает на 10-й,
     а не на 16-й;
   - реальные пины: N импульсов дают N по каждому каналу, дребезг, залипание;
   - виртуальные уровни: сценарии хоста на настоящем LP-таймере;
   - запрос HPC при остановленном и при работающем LPC (шторм фронтов);
   - пробуждение HPC по импульсу и по таймеру: задержка, причина;
   - страховка: не срабатывает в штатной работе; LPC остановлен (`ulp_lp_core_stop()`)
     и LPC завис (тестовый крючок) — пробуждение по таймеру, перезапуск, счёт
     возобновляется, счётчик перезапусков растёт;
   - оба аппаратных канала LP_TIMER одновременно;
   - LPC переживает программный сброс HPC и перезагрузку после deep sleep: счётчики
     сохраняются, будильник и триггер вооружены;
   - интеграция на текущей прошивке: счёт → будление → чтение → отчёт.
6. **Тесты конвертера z2m** (`firmware/z2m/test/`): fromZigbee и toZigbee для каждого
   свойства, кластер `'64512'`, отсутствие `msg.data`, записи с ошибочным статусом,
   фильтр `battery` 0xFF, маппинг `board`, `lp_restarts`; регрессии из раздела 9.
7. **Инструменты и CI.** `tools/test.sh [host|target|z2m|all]`. `make_ota_image.sh`
   перед сборкой образа гоняет хост-тесты и тесты конвертера. В workflow — те же.
8. **Документация.** Обновить 6.1, 6.2, 8.4, таблицу NVS, строку статуса в «Ядре LPC»,
   команды в разделе 17.

**Гонки, которые обязаны быть покрыты тестами** (на хосте — сценариями с заданным
чередованием событий, на плате — на реальном железе):

- R1. Запрос HPC пришёл, пока LPC выполняла цикл после чтения запросов: пинок не
  теряется, HPC дожидается `applied_gen == req_gen`.
- R2. LPC считает импульс, пока HPC читает счётчики: чтение одним словом, дельты;
  «счётчик пошёл назад» после перезапуска LPC.
- R3. LPC будит HPC, когда HPC активен: событие не теряется, HPC перечитывает
  состояние перед сном.
- R4. Импульс пришёл между обнулением `since_wake` и будлением: остаётся в
  накопительном счётчике.
- R5. Таймер HPC сработал между чтением состояния и перезарядкой перед сном.
- R6. HPC перезаряжает таймер, чья ячейка вот-вот истечёт.
- R7. Импульс и срабатывание таймера HPC в одном пробуждении LPC: обе причины
  различимы.

**Критерии приёмки:**

- Все тесты проходят: хост и конвертер — в CI, плата — Super Mini на стенде.
- Обе платы собираются: `tools/build.sh devkitc1 build` и
  `tools/build.sh supermini build`.
- Перечень «Проверка таймеров и счёта» закрыт, кроме замера дребезга на реальных
  счётчиках.
- На текущей прошивке литр по каждому каналу доходит до z2m как раньше, configure
  проходит, `lp_restarts` виден в z2m.
- Документация обновлена.

**Статус (2026-12-06): реализовано в 0.14.0.**

- Хост-тесты: 11/11 (`tools/test.sh host`, в CI).
- Конвертер z2m: 22/22 (`tools/test.sh z2m`, в CI).
- Обе платы собираются; OTA-образы 0.14.0 собраны (`dist/`, типы 0x0001/0x0002);
  `make_ota_image.sh` сам прогоняет хост-тесты и тесты конвертера.
- Стендовый прогон `tools/test.sh target` на DevKitC-1 (07.12): **ALL_TESTS_PASS**.
  Перебег таймеров (1 мс → 1,24 мс; 50 мс → 50,2 мс; 1 с → 1000,3 мс; 3 с → 3001 мс),
  раннее пробуждение не сдвигает таймер (3002 мс вместо 16000), пары/дребезг, шторм
  запросов (потерянный пинок закрыт в LPC проверкой ожидающего триггера перед halt,
  HPC-повтор оставлен страховкой), пробуждение HPC из light sleep (cause ULP, 201 мс),
  страховка (останов и зависание LP перезапускаются, `LpRestarts` растёт), подтяжки
  входов в active-состоянии — PASS.
- Deep sleep, две стадии (07.12) — обе PASS:
  - стадия 2, разомкнутые линии: нет фантомных импульсов, уровень остался open
    (внутренние подтяжки пережили глубокий сон), HPC проснулся от LP (cause ULP,
    `wake_count` вырос);
  - стадия 3, прижатая через **`rtc_gpio_hold_en`** линия: уровень пережил сон,
    незавершённая пара осталась pending и завершилась при отпускании линии после
    пробуждения (pulse +1, half=0), подтяжка вернула линию в open.
  - **Находка для deep-sleep идеологии:** цифровой `gpio_hold_en` уровень
    **не** переживает deep sleep (изоляция пинов при входе в сон перекрывает
    защёлку) — для LP-падов нужен `rtc_gpio_hold_en` (защёлка в RTC-домене).
    И наоборот: `rtc_gpio_hold_en` переживает сброс CPU/JTAG — перед
    переконфигурацией пада обязателен парный `rtc_gpio_hold_dis()`
    (реализовано в `lpc_link_init`).
- `test_06_real_pins` (N импульсов на реальных пинах) и `test_09` (подтяжка
  GPIO1) с перемычками GPIO2→GPIO0 и GPIO10→GPIO1 — PASS; без перемычек
  `test_06` честно пропускается (`TEST_IGNORE`), счётчики при этом продолжают
  работать. Эмулирующий пин канала 1 — GPIO10: у GPIO14 на стендовой плате
  плохой контакт, заменили (GPIO14 остаётся свободным резервом).
- Замер дребезга (07.12, стенд DevKitC-1, провод-касание вместо геркона —
  намеренно худший случай контакта). Режим сеанса в test_app:
  `CONFIG_LPC_BOUNCE_SESSION=y`
  (`SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.bounce"`),
  счёт на реальных пинах GPIO0/GPIO1 касанием провода к GND, диагностика
  (`pulses/edges/unstable/series_max`) печатается каждые 2 с. Результаты:
  GPIO0 10 медленных касаний → 11 импульсов, 40 фронтов, серия до 7 (одно
  двойное счисление: дребезг с паузой больше окна сформировал ложную пару);
  GPIO1 10 касаний → ровно 10, серия до 5; «быстрые» касания человека
  (~100 мс) длиннее окна и считаются полными импульсами; залипание 3–5 с и
  отпуск → ровно +1; `unstable` = 0 за весь сеанс; фон на открытых входах —
  ноль фронтов. Вывод: **окно 50 мс оставляем** — запас ×10–50 к дребезгу
  геркона (0,1–2 мс), двойной счёт возможен только у контакта, «грязного»
  дольше окна, геркону это не свойственно. Автоматы и подтяжки статистику не
  исказили. **Замер на реальных счётчиках остаётся** — в ручной прогон
  включить и **deep sleep**: HPC уходит в глубокий сон, импульсы считаются LP —
  после пробуждения сверить счётчики LP/z2m с показаниями самого счётчика;
  разомкнутые линии не должны давать фантомных импульсов (это же автотест
  стадии deep sleep проверяет).

**Не входит в задачу:** идеология HPC, GPIO4, замер окна дебаунса на реальных
счётчиках, сквозные тесты с живым z2m (остаются ручными по разделу 14).


**Ядро LPC**

> Статус: реализовано в 0.14.0 (компоненты `firmware/components/lpc_*`, задача 18).
> Проверено host-тестами и стендовым прогоном (`tools/test.sh`); с 0.16.0 HPC
> спит глубоко и забирает счётчики LP один раз за цикл (задача 19), периодической
> задачи `meter` больше нет.

Термины: **LPC** — LP-ядро (ULP RISC-V), **HPC** — основное ядро. LPC считает импульсы
герконов (GPIO0, GPIO1) с дебаунсом, ведёт таймеры — для собственных нужд и по
инициативе HPC — и будит HPC из light/deep sleep. Основную часть времени LPC стоит в
**halt**: `ulp_lp_core_halt()` полностью сбрасывает ядро, программа начинается заново
при каждом пробуждении, поэтому всё состояние таймеров — глобальные переменные в
LP RAM. Источники пробуждения LPC: фронты герконов (LP_IO, ANYEDGE), аппаратный
LP-таймер (LP_TIMER) и запрос HPC (HP_CPU: запуск и «пинок»). Выполнив работу, LPC
обязано снова остановиться (вернуться из `main()`).

**АЦП на LPC невозможен.** API АЦП для LPC (`ulp_lp_core_lp_adc_shared.h`) и режим
`ADC_ULP_MODE_LP_CORE` драйвера собираются только при `SOC_LP_ADC_SUPPORTED`
(`adc_oneshot.c:107–138`); в IDF 5.5.6 этот флаг объявлен только для ESP32-P4, у C6
его нет. API `ulp_riscv_adc.h` относится к ULP-RISC-V (ESP32-S2/S3) и в сборку LPC не
входит (`ulp/CMakeLists.txt:21–31`). Аппаратно у C6 АЦП — это `APB_SARADC` в
HP-домене: драйвер обязан включать периферию APB (`adc_ll.h:43`), в LP-домене есть
`lp_timer`, `lp_io`, `lp_i2c`, `lp_uart`, но нет `lp_adc`; в deep sleep HP-домен
обесточен. Поэтому напряжения измеряет только HPC: батарея — GPIO3 (`ADC1_CH3`), как
сейчас.

**Пороги замера батареи** (HPC, GPIO3). В `battery.c` полный диапазон АЦП принят
3300 мВ, программной калибровки нет, поэтому 1 шаг АЦП ≈ 0,81 мВ на пине, а с
делителем 253/100 (раздел 6.2) ≈ 2,0 мВ на батарее. Отсюда:

- Порог 1 мВ (0,001 В) недостижим: он меньше одного шага АЦП.
- Реалистичный порог — 10 мВ (0,01 В), около 5 шагов. Он работает, только если размах
  шума замера меньше порога: иначе показания переходят порог туда и обратно и дают
  ложные отчёты. Шум не замерен; значение константы и её имя — после замера.
- Порог относится только к диагностическому `battery_mv`: до десяти отчётов на каждые
  0,1 В изменения. Стандартные атрибуты имеют свои дельты отчёта — `BatteryVoltage`
  0,1 В, `BatteryPercentageRemaining` 1 %.

**GPIO4 — резерв** (`ADC1_CH4`, датчик наличия внешнего питания, раздел 12).
Предварительно там будет АЦП — тогда измеряет HPC, — но решение не окончательное.
Альтернатива — цифровой вход: GPIO4 — это `LP_GPIO4`, LPC может следить за уровнем в
deep sleep и будить HPC при подключении и отключении питания. Для цифрового
использования делитель должен давать около 3 В: запланированный в разделе 12
делитель 2:1 даёт 2,5 В при 5 В — на грани порога логической единицы (0,75 × 3,3 В
≈ 2,48 В по даташиту). Если эта альтернатива будет принята, появится третья причина
пробуждения HPC — правило «ячейка таймера равна 0» из п. 3 станет недостаточным.

1. **Аппаратный LP-таймер**

   - Счётчик 48 бит, тактируется RTC_SLOW_CLK — в проекте внутренний RC 136 кГц
     (`CONFIG_RTC_CLK_SRC_INT_RC=y`), 1 тик = 7,35 мкс. Счётчик идёт во всех режимах
     сна, включая deep sleep: это тот же счётчик, что `rtc_time_get()`, на нём же
     сделан таймер пробуждения HPC из deep sleep.
   - У LPC ровно **один** аппаратный будильник — аппаратный канал 1 LP_TIMER
     (`ulp_lp_core_lp_timer_set_wakeup_time()`). Аппаратный канал 0 — у HPC: IDF
     использует его для `esp_sleep_enable_timer_wakeup()`. Все LPC-таймеры
     мультиплексируются на этот один будильник. Будильник одноразовый — ставится
     заново перед каждым halt.
   - Автоперезарядка IDF (`sleep_duration_us/ticks` в shared cfg) должна оставаться 0,
     иначе `lp_core_startup.c` перезапишет будильник после возврата из `main()`.
   - Причина пробуждения по таймеру читается в `ulp_lp_core_update_wakeup_cause()`;
     после обработки статус очищается (`ulp_lp_core_lp_timer_intr_clear()`), иначе
     следующий halt даст ложную причину LP_TIMER.

2. **Программные таймеры LPC**

   Количество таймеров — константа времени компиляции `LPC_MAX_TIMERS` (не более 32:
   маска 32-битная). Каждый таймер — ячейка `uint32` в LP RAM с оставшимся временем в
   миллисекундах (до 49,7 суток); 0 — таймер не активен, поэтому минимальный интервал
   1 мс, а «сработать сразу» выразить нельзя. Рядом: 32-битная маска сработавших
   таймеров и `last_ticks` — показание аппаратного счётчика, взятое непосредственно
   перед последней установкой будильника.

   Алгоритм на **каждое** пробуждение, независимо от причины:

   1. Прочитать аппаратный счётчик и вычислить `elapsed_ms` — реально прошедшее время
      с `last_ticks` (разность тиков по модулю 2^48). Тики → мс через калиброванный
      коэффициент: `ticks_per_s = ulp_lp_core_lp_timer_calculate_sleep_ticks(1000000)`.
   2. Для каждой активной ячейки: `ячейка ≤ elapsed_ms` → таймер сработал (бит в
      маске, `ячейка = 0`); иначе `ячейка −= elapsed_ms`.
   3. Выполнить обработчики сработавших таймеров (они могут установить новые
      таймеры), применить запросы HPC (п. 3).
   4. Найти минимум по активным ячейкам. Если есть активные — поставить будильник на
      минимум (`минимум × 1000` мкс), иначе не ставить. Запомнить показание счётчика
      в `last_ticks`, остановиться.

   Свойства:

   - Будильник всегда ставится на ближайший таймер, остальные продолжают считать.
     Таймеры с одинаковыми значениями срабатывают на одном пробуждении, каждый ставит
     свой бит; с кратными — сначала ближний, дальний продолжает.
   - Пробуждение от геркона или запроса HPC раньше будильника ничего не сдвигает:
     вычитается реально прошедшее время.
   - Таймеры одноразовые: после срабатывания нужна явная установка. Периодический
     таймер — перезарядкой в обработчике; для точного среднего периода перезаряжать
     на `период − перебег`.
   - Перебег (прошло больше остатка) — норма: это задержка пробуждения и работы LPC.
     Диагностика — максимальный наблюдённый перебег в мс.
   - Ячейки и маску пишет **только LPC**. Маску формирует и очищает диспетчер LPC в
     рамках одного пробуждения; обработчики только читают свои биты. Обработчики
     выполняются до поиска минимума, иначе перезаряженный таймер не попадёт в
     будильник.

3. **Таймеры HPC**

   Все сроки HPC (опрос датчиков, отчёты, keepalive) идут через LPC-таймеры: своя
   мультипликативная имплементация на HPC не делается. Пока HPC активен, хватает
   `esp_timer`.

   HPC не пишет ячейки таймеров. В LP RAM выделен блок запросов: на каждый HPC-таймер
   `req_ms[i]` (интервал в мс; 0 = отменить) и счётчик поколений `req_gen[i]`. Перед
   сном HPC записывает интервалы, инкрементирует поколения (одна 32-битная запись
   фиксирует запрос) и «пинает» LPC: `ulp_lp_core_sw_intr_trigger()` (источник HP_CPU
   уже включён). LPC при любом пробуждении сверяет `req_gen[i]` со своим
   `applied_gen[i]` и переносит `req_ms[i]` в ячейку; HPC ждёт `applied_gen == req_gen`
   (с таймаутом).

   **Пинок и его потеря.** Триггер HP_CPU — одноразовый источник пробуждения
   (комментарий SDK: «1 single wakeup»): пинок, пришедший пока LPC выполняется,
   пробуждения не планирует, а только оставляет бит в `PMU_HP_SW_TRIGGER_INT_RAW`
   (проверено на стенде 2026-12-06: запрос висел до 100 мс). Корень лечится в LPC:
   перед halt он читает этот бит (`lpc_hal_kick_pending()`) и, если пинок был,
   выполняет ещё один шаг вместо засыпания. На HPC остаётся повтор пинка до
   `applied_gen` — страховка на окно в несколько инструкций между проверкой и halt.
   Порядок данных: поля запроса — одиночные 32-битные слова (атомарны на обоих
   ядрах), но между чтением `req_gen` и `req_ms` на LP стоит
   `__sync_synchronize()`, чтобы компилятор не поднял устаревшее чтение `req_ms`
   выше проверки поколения; сами поля не `volatile` — барьера достаточно.
   Критическая секция HP↔LP в SDK есть (`ulp_lp_core_spinlock_t` +
   `ulp_lp_core_enter_critical()`), для одиночных слов она не нужна; понадобится
   только для многословных сообщений.

   Все LPC-таймеры одноразовые. Перед каждым сном HPC перезаряжает все свои таймеры;
   период — константа или переменная в NVS. После пробуждения причина определяется по
   shared-памяти: ячейка HPC-таймера равна 0 — сработал он (перед сном он всегда был
   активен), иначе HPC будил счётчик импульсов. Срабатывание во время цикла HPC видно
   при перечитывании перед сном.

   Номера таймеров: 0 и 1 — дебаунс входных каналов GPIO0 и GPIO1, 2..3 —
   HPC-таймеры (`LPC_HP_TIMER_FIRST` / `LPC_HP_TIMER_COUNT`), 4 — сердцебиение LP
   (`LPC_HEARTBEAT_TIMER`, 10 с; HPC не будит).

   Свойства:

   - Период складывается из заданного и длительности цикла HPC; для опроса датчиков
     и keepalive это несущественно. Если понадобится точный период, HPC хранит
     абсолютный срок (8 байт в `RTC_DATA_ATTR`) и задаёт интервал как «срок − сейчас».
   - До реализации проверить на стенде, сохраняется ли «пинок», пришедший пока LPC
     ещё выполнялась.
     **Проверено на стенде (2026-12-06): пинок, пришедший во время работы LPC,
     теряется.** Поэтому HPC повторяет пинок в цикле ожидания `applied_gen` (до
     `ESP_ERR_TIMEOUT`); протокол «запрос + повторный пинок + подтверждение»
     покрыт тестом `test_04_request_storm` в `tools/test.sh target`.

   **Страховка от отказа LPC.** Сбои, которые она ловит: исключение в LP-программе
   (обработчик IDF зависает в цикле, `vector.S:123–124`), зацикливание логики,
   потеря вооружённых источников пробуждения. Механизм: у LP есть сердцебиение
   `LPC_HEARTBEAT_MS` = 10 с, каждый запуск инкрементит `wake_count`;
   `lpc_link_poll()` держит LP живым, пока счётчик растёт, и после
   `LPC_WATCHDOG_S` (60 с) тишины перезапускает его («загрузка + запуск»),
   инкрементит счётчик перезапусков (RTC-память, атрибут `LpRestarts`) и
   публикует его в z2m. Дополнительно перед сном HPC ставит свой будильник
   `esp_sleep_enable_timer_wakeup()` на `LPC_WATCHDOG_S`: в текущей прошивке он
   почти инертен (HPC и так просыпается каждые 3 с), но гарантирует запуск
   проверки, когда HPC уйдёт в глубокий сон. Причина пробуждения
   `ESP_SLEEP_WAKEUP_TIMER` в light sleep не различима — там же будят таймеры
   Zigbee, — поэтому решение принимается по живости LP, а не по причине. Литры
   за время отказа теряются.

**Подсчёт импульсов с дебаунсом (LPC)**

Каналы независимы: входной канал 0 — GPIO0, входной канал 1 — GPIO1. Таймер дебаунса
входного канала — LPC-таймер с тем же номером (0, 1). Не путать три номера: входной
канал (0 = GPIO0, 1 = GPIO1), LPC-таймер (номер в таблице программных таймеров) и
аппаратный канал LP_TIMER (сравнивающее устройство периферии).

Окно дебаунса — `#define LPC_COUNTER_DEBOUNCE_MS` в коде LP; атрибут `DebounceMs`
(0xFC00/0x0002) и его ключи в NVS убираем. Условие пробуждения по пинам — любой
фронт (ANYEDGE), ставится один раз; факт изменения определяется сравнением текущего
уровня с зафиксированным. Причина LP_IO общая для всех пинов, поэтому на каждом
пробуждении LPC читает уровни обоих пинов независимо от причины пробуждения.

На каждом пробуждении LPC, по каждому входному каналу:

1. Сработал таймер канала. Текущий уровень равен зафиксированному — переход
   стабилен: после последнего изменения прошло не меньше окна. Первый переход пары
   только запоминается, второй даёт +1 к счётчикам. Уровень не равен — переход не
   стабилен, счёта нет. Окно закрывается.
2. Текущий уровень отличается от зафиксированного: зафиксировать уровень, запустить
   таймер канала на окно заново.

Счётчики канала: `pulse[ch]` — накопительный счёт импульсов с загрузки LPC, HPC
читает дельты; `since_wake[ch]` — прирост с последнего пробуждения HPC. Импульс —
пара стабильных переходов (фронт и спад в любом порядке), 1 импульс = 1 л.

HPC пробуждается от LPC в двух случаях: `since_wake` любого канала достиг
`LPC_COUNTER_WAKEUP` единиц (`#define`, по умолчанию 1) — тогда LPC обнуляет оба
`since_wake`; либо сработал таймер HPC (п. 3 раздела «Ядро LPC»). В обоих случаях LPC
вызывает `ulp_lp_core_wakeup_main_processor()`. Перед уходом в deep sleep HPC
перечитывает счётчики и таймеры: сигнал пробуждения активный HPC не прерывает.

Загрузка LP-бинарника (`ulp_lp_core_load_binary()` + `ulp_lp_core_run()`) — только
при холодном старте и при перезапуске по страховке (п. 3 раздела «Ядро LPC»): загрузка
обнуляет весь резерв LP RAM и при обычном пробуждении HPC из deep sleep стёрла бы
счётчики и состояние LPC.

Ограничения: длительность замкнутого и разомкнутого состояния должна быть не меньше
окна, иначе импульс считается неверно. Окно подбирается по замеру дребезга: больше
самой длинной серии дребезга с запасом и меньше этих длительностей с запасом.
Залипший геркон пробуждений не вызывает. При загрузке LPC текущий уровень
фиксируется без счёта.

Диагностика (реализована в 0.14.0, поля в `lpc_shared`, пишет LP, читает HPC):
`wake_count`, `late_max_ms`, `edges[ch]` (все фронты канала; чистый импульс
стоит 2), `unstable[ch]` (окна, истёкшие с изменившимся уровнем — признак
пропущенных фронтов/помех), `series_max[ch]` (самая длинная серия фронтов
подряд, каждый внутри предыдущего окна дебаунса, — длина серии дребезга;
чистый контакт даёт 1).

**Проверка таймеров и счёта:** тестовый LPC-таймер на 10 с; геркон щёлкает на 3-й и
6-й секунде — таймер срабатывает на 10-й (плюс задержка пробуждения), а не на 16-й.
Замерить перебег для интервалов 1 мс / 50 мс / 10 с — это основа для порога
«позднего» срабатывания, если он понадобится. Далее: оба аппаратных канала LP_TIMER
одновременно в deep sleep (1 — будильник LPC, 0 — страховка HPC); запрос HPC при
остановленном и при работающем LPC; LPC с счётчиками и вооружёнными источниками
пробуждения переживает перезагрузку HPC после deep sleep; N литров по каждому каналу
дают N импульсов; замер дребезга для подбора окна; страховка срабатывает при
остановленном LPC и не срабатывает в штатной работе.

Автоматизировано в `tools/test.sh target` (стендовое приложение
`firmware/test_app`): перебег таймеров, раннее пробуждение, пары/дребезг,
шторм запросов, пробуждение HPC из light sleep, страховка (останов и зависание),
выживание после deep sleep, подтяжки входов в active и deep sleep (фантомные
импульсы, уровень после пробуждения) и hold закрытой линии через deep sleep.
N импульсов на реальных пинах закрыт перемычками (см. статус задачи 18).
Вручную остаются: замер дребезга на реальных счётчиках (сеанс
`CONFIG_LPC_BOUNCE_SESSION` уже готов — по нему можно гнать геркон/магнит
на объекте) и сверка счёта LP со счётчиком в deep sleep.

> **Ловушка для deep-sleep идеологии:** после пробуждения HPC из deep sleep его
> RAM (в том числе `s_seen` в `lpc_link`) теряется, и первый `lpc_link_poll()`
> отдаст все импульсы с момента старта LP — включая уже принятые до сна. Перед
> внедрением deep sleep на HPC хранить `s_seen` в RTC-памяти.

---

## 19. Задание на разработку: HPC в deep sleep

Дата: 2026-12-07. Следующая задача после 18 (LPC). **Правило:** если уже
принятый тест работает неверно, сначала выяснить причину — тест изначально
написан неверно или изменилась тестируемая логика — и **проконсультироваться с
пользователем до правки** теста или логики. Логика делится на модули: чистая
логика без IDF (host-тесты) и адаптеры (плата); каждый модуль — с юнит-тестами,
сценарии — с интеграционными тестами.

### 19.1. Алгоритм (согласован 2026-12-07)

HPC по умолчанию в **deep sleep**. Источники пробуждения: LPC (порог счётчика
`LPC_COUNTER_WAKEUP` или таймер HPC), аппаратный сторож-таймер
(`LPC_WATCHDOG_S`), **RESET** (аппаратный сброс). **BOOT (GPIO9) из deep sleep
будить не может** — GPIO9 не LP-пад (RTC-пады на C6 только GPIO0–7); из deep
sleep устройство будится кнопкой RESET и расходом воды.

Цикл пробуждения (одинаков для любой причины):

| Шаг | Действие |
|---|---|
| 0 | `nvs_flash_init`; `lpc_link_init` (cause=ULP → счётчики LP сохраняются, иначе — свежий LP); время по RTC-счётчику |
| 1 | Живость LP по `wake_count` (метка в RTC-памяти): молчит → перезапуск **LP-ядра**, `LpRestarts++`, событие в report. Сам сторож-таймер — не ошибка, а штатная проверка |
| 2 | `lpc_link_poll` → дельта; дельта ≠ 0 → запись в NVS **немедленно** (на любом пробуждении, не только по счётчику) |
| 3 | Параллельно, каждый процесс со своим таймаутом: старт стека Zigbee; датчики EP1/EP2 (независимые шины I2C); АЦП батареи. Отсутствие датчика/сети — не ошибка (фиксируется в атрибутах, как сейчас) |
| 4 | Исход сети (ожидание ≤ `VEDGA_NET_WAIT_MS`): **(a)** в сети → report изменившихся значений; **(b)** знает сеть, сети нет → без report; **(c)** factory new → режим регистрации `VEDGA_JOIN_WINDOW_S`: успех → report, таймаут → сон «не в сети» |
| 5 | Пришли новые импульсы за время работы и состояние (a) → повтор с шага 2; не более `VEDGA_CYCLE_MAX_LOOP` раз |
| 6 | Перед сном: финальный poll LP (R5), подтверждение отправки report (или таймаут), flush NVS/логов, LED off, `lpc_link_timer_set(VEDGA_WAKE_PERIOD_S)`, `esp_deep_sleep_start()` |

**Сон «не в сети»** (после таймаута регистрации): без стандартного таймера;
будят счётчик, RESET и сторож-таймер (сторож в этом состоянии выполняет только
шаги 0–2 — проверку LP, без попытки регистрации). Пробуждение по счётчику или
RESET → новый цикл → новое окно регистрации 5 мин.

**Исключение из сети, пока устройство спало** (2026-12-07, реальный случай):
z2m удалил устройство из сети, когда оно было недоступно; устройство продолжает
считать себя членом сети (NIB сохранён) и при пробуждении пытается rejoin.
Различение исходов:
- **сети не слышно** (`EZB_BDB_STATUS_NO_NETWORK`, замерено 5–8 с) — координатор
  выключен/вне зоны: это штатный исход (b), устройство спит и повторяет попытку
  каждый период; сеть вернулась — rejoin удался. Сеть из-за этого НЕ сбрасываем
  (иначе отключение координатора осиротило бы счётчик);
- **сеть слышна, но членство отклонено** (`EZB_BDB_STATUS_TCLK_EX_FAILURE` или
  `EZB_ZDO_SIGNAL_LEAVE`) — устройство удалено: локальный сброс сети
  (аналог удержания BOOT 5 с, NVS счётчиков сохраняется) → режим регистрации
  (исход (c));
- **rejoin «успешен», но z2m устройство не знает** (insecure rejoin со стандартным
  ключом может пройти мимо приложения) — сигнала на устройстве нет; восстановление
  у пользователя: удержание BOOT ≥5 с при пробуждении (сброс сети) → steering +
  permit-join в z2m. Поэтому удержание BOOT (шаг «кнопка») обязано работать и в
  deep-sleep режиме.

**«Изменившееся» значение** — изменилось с последнего **отправленного** report:
флаги в RTC-памяти; при исходе (b) значения остаются «грязными» и уходят в
следующем успешном цикле; после RESET — report всего. Полный report не реже
`VEDGA_REPORT_ALL_S` (стандартный max-interval, чтобы z2m не потерял
`lastSeen`/availability; z2m хранит последние значения, отчёт только изменений
корректен). Reports явные: движок ZCL-reporting (min 1 с) за цикл ~1 с не
успевает.

**Кнопка BOOT:** из deep sleep не будит; удержание BOOT при пробуждении
удерживает устройство бодрствующим до отпускания — длинные нажатия (сброс сети
5 с / factory reset 10 с) работают как сейчас.

**OTA:** состояние загрузки в RAM теряется при deep sleep → с первого ответа
OTA до конца загрузки устройство не спит (существующий OTA-lock).

**LED:** обычные циклы без индикации (энергия); регистрация / OTA / ошибка — как
сейчас. Оптимизация LED — следующий шаг.

**Флаг `VEDGA_DEEP_SLEEP`**: 0 = текущий light-sleep режим (`sleep_mgr`),
1 = этот режим. Позволяет включать по готовности и откатываться.

### 19.2. Константы

| Имя | Значение | Смысл |
|---|---|---|
| `VEDGA_WAKE_PERIOD_S` | 2 | стандартный период пробуждения (через LP-таймер); отладка |
| `VEDGA_NET_WAIT_MS` | 8000 | ожидание исхода сети за цикл (замер E1: нет сети — 5–8 с) |
| `VEDGA_JOIN_WINDOW_S` | 300 | окно регистрации factory new |
| `VEDGA_REPORT_ALL_S` | 3600 | полный report не реже (ZCL max-interval) |
| `VEDGA_CYCLE_MAX_LOOP` | 10 | предел повторов шага 5 |
| `VEDGA_SENSOR_TIMEOUT_MS` | 1000 | общий предел чтения одного датчика |
| `VEDGA_COLLECT_TIMEOUT_MS` | 5000 | общий дедлайн этапа сбора |
| `LPC_WATCHDOG_S` | 60 (есть) | сторож LP; пока период ≤ 60 с — он же предел периода отчетов |

### 19.3. Модули

**Чистая логика (без IDF, host-тесты, Linux + CMock):**

- `components/wake_core` — машина решений цикла: входы (причина пробуждения,
  живость LP, дельта, исход сети, состояние «не в сети», elapsed) → действия
  (persist / restart LP / какие значения «грязные» и что отчётывать / следующий
  шаг / период или сон «не в сети»); состояние — структура, которую адаптер
  кладёт в RTC-память.
- `components/meter_core` — математика flow-окна по прошедшему времени (тик
  1 с в deep sleep отсутствует): продвижение кольца на elapsed-секунды,
  импульсы пробуждения относятся к корзине пробуждения; расчёт мл/л·ч.

**Адаптеры (`main/`):**

- `wake_mgr` — оркестратор цикла (шаги 0–6): порядок инициализации, запуск
  параллельного сбора, ожидание, report, вход в deep sleep. Выбирается флагом
  `VEDGA_DEEP_SLEEP`; `sleep_mgr` остаётся для light-sleep режима.
- `net_mgr` — исход сети по сигналам стека (`DEVICE_REBOOT` / `STEERING` /
  factory new / недоступность), окно регистрации, политика poll.
- `report_mgr` — «грязные» флаги значений и явная отправка только изменённых
  атрибутов (metering, custom 0xFC00, pressure, temperature, battery, board).
- `meter` / `pressure` / `battery` — API по требованию; периодические задачи в
  deep-sleep режиме не создаются.
- `lpc_link` — `s_seen` и метка живости → RTC-память (ловушка из раздела 18).

**Параллельный сбор (шаг 3).** Оркестратор — задача `main`. Стек Zigbee — в
своей задаче (`esp_zigbee_start` неблокирующий); обработчик сигналов только
фиксирует состояние и выставляет бит события (NVS/блокировок в Zigbee-контексте
нет). Датчики — по задаче на канал, полный цикл существующим `sensor_read()` со
своими таймаутами I2C (шины LP-I2C и HP-I2C независимы). Батарея — АЦП в
оркестраторе, пока тот ждёт. Синхронизация — event group (`SENS1_DONE`,
`SENS2_DONE`, `NET_RESOLVED`, `BATTERY_DONE`), `xEventGroupWaitBits` с
дедлайном. Таймауты трёхуровневые: транзакции I2C (существующие) → операция
(`VEDGA_SENSOR_TIMEOUT_MS`, `VEDGA_NET_WAIT_MS`) → сбор
(`VEDGA_COLLECT_TIMEOUT_MS`); зависшая операция не блокирует цикл и попадает в
отчёт как «недоступно», с предупреждением в лог.

### 19.4. Тесты

**Host (Linux + CMock):** `wake_core` — таблица решений (причина × живость ×
дельта × исход сети × состояние), «грязные» флаги (в т.ч. (b) → следующий цикл,
RESET → всё), предел шага 5, переходы в/из «не в сети»; `meter_core` — flow-окно
при коротком/длинном/переполненном elapsed, перенос корзины.

**Плата (`test_app`):** `s_seen` через deep sleep — нет двойного счёта после
нескольких снов; wake по сторожу при остановленном LP → перезапуск,
`LpRestarts` растёт, счёт возобновляется; RESET → обычный цикл; время цикла.

**Интеграционные в реальной прошивке** (Kconfig-режим самотестирования, вердикт
в логе, по образцу стендовых стадий LPC): счётчик → report; сети нет (исход b);
таймаут регистрации → сон «не в сети» → wake по счётчику → окно снова;
удержание BOOT; OTA-lock. Сквозные с живым z2m — вручную (раздел 14).

### 19.5. Этапы

| Этап | Содержание | Стенд |
|---|---|---|
| 0 | Стендовые эксперименты (временная диагностика, помечается и удаляется): E1 — сигналы стека, когда сеть известна, а координатор выключен (как отличить (a) от (b); запасной вариант — подтверждение отправки report); E2 — время и энергия цикла boot → report → сон, время конверсии JHM1200 и старта стека; E3 — пишет ли стек во flash при каждом старте (счётчики кадров; риск износа при периоде 2 с); E4 — `esp_timer`/RTC-время через deep sleep | DevKitC-1 |
| 1 | Каркас: RTC-память, `wake_core` + host-тесты, оркестратор, report изменений, вход в сон | DevKitC-1 |
| 2 | Ветки: окно регистрации, «сети нет», сторожной путь, удержание BOOT, OTA-lock | Super Mini |
| 3 | Приёмка: все тесты, обе платы, замер тока, AGENTS (6.3, 11, 12) | обе |

**Выбор стенда:** этапы 0–1 — DevKitC-1: UART-консоль (CH343) переживает deep
sleep, логи стабильны; Super Mini в deep sleep теряет USB-SJ (логи только через
`usj_host.py` с переподключением, прошивка через openocd). Этапы 2+ — Super
Mini: есть делитель АЦП батареи и датчики давления.

**Сборка:** deep-sleep цикл — **основной режим** (0.16.0), отдельного варианта
нет: `./tools/build.sh <board> build|flash`.

**Самотест (стенд):** `VEDGA_SELFTEST=1 ./tools/build.sh <board> build|flash`
— каталог `build-<board>-selftest`, фрагмент `sdkconfig.defaults.deepsleep_selftest`
(`CONFIG_VEDGA_DEEP_SELFTEST=y` + `CONFIG_LPC_TEST_HOOKS=y`). Фазы: 10 циклов
механики (RTC-время, живость LP, причины пробуждения, загрузка); инъекция
импульса → проверка «импульс сохранён в NVS и пережил перезагрузку»; проверка
классификации «unjoined: таймер = только проверка живости»; инъекция в
unjoined → проверка «импульс = полный цикл, засчитан». Вердикт
`SELF_TEST_PASS` в логе; инъекции добавляют литры в счётчик стенда.

### 19.6. Критерии приёмки

- Все тесты зелёные (host, конвертер, стенд); обе платы собираются.
- В режиме `VEDGA_DEEP_SLEEP=1`: литр доходит до z2m за ≤ период + время цикла;
  датчики и батарея читаются каждый цикл; отчётываются только изменившиеся
  значения (плюс полный раз в час); RESET → report; не в сети: 5 мин окна,
  затем сон до RESET/расхода; длинные нажатия BOOT работают; OTA проходит.
- Документация обновлена.

**Статус (2026-12-07): реализовано и принято на обеих платах; в 0.16.0
(`0x10000000`) light-sleep путь удалён — deep-sleep цикл единственный.**

- **Рефакторинг 0.16.0:** удалён `sleep_mgr` и весь light-sleep код
  (PM/light-sleep, USB-lock, периодические задачи `meter`/`pressure`/
  `battery`, движковые таблицы reporting, атрибут `radio_active_permille`);
  OTA-флаг «не спать» живёт в `ota.c`, настройка poll — в `net_mgr`;
  `radio_active_permille` (0xFC00/0x0008) удалён из прошивки и конвертера
  (v15). Документация (README, AGENTS) приведена к deep-sleep реализации.

- Цикл работает end-to-end: пробуждение по LP-таймеру каждые **60 с** (период
  `WAKE_PERIOD_S`; 2 с — стендовое значение), импульс геркона будит немедленно;
  boot 30–76 мс, сеть восстанавливается за ~0,5 с, бодрствование ~2,1 с на цикл
  (из них 1,5 с — прогрев с частым poll), между циклами — deep sleep.
  LP-счётчики и состояние цикла переживают сон
  (`s_seen` в RTC, LP сохраняется при любом deep-sleep wake
  (`esp_reset_reason == ESP_RST_DEEPSLEEP`), а не только при cause=ULP).
- **Замеры этапа 0:** E1 — сеть есть: `DEVICE_REBOOT` SUCCESS за ~0,5 с; сети
  нет: `NO_NETWORK` за 5–8 с → `WAKE_NET_WAIT_MS` = 8000 (в плане было 3000).
  E2 — boot 76 мс, цикл ~0,6 с (доминирует стек); конверсия JHM1200 не
  измерена (на DevKitC датчиков нет — измерить на Super Mini).
  E3 — NVS за ~10 циклов **не меняется**: стек не пишет flash при каждом
  старте, износа при периоде 2 с нет. E4 — время переживает deep sleep:
  база времени — `esp_rtc_get_time_us()` (проверено самотестом).
- **Самотест:** `CONFIG_VEDGA_DEEP_SELFTEST` (10 циклов: RTC-время, живость и
  счётчики LP, причины пробуждения, время загрузки) — `SELF_TEST_PASS` на
  DevKitC.
- **Отличия от исходного плана:** flow-окно реализовано в `wake_core`
  (`meter_core` не понадобился); отчёт «только изменённого» — по маске групп в
  логе цикла (`report: mask=0x..`, steady-циклы = 0x00); сценарий «сеть
  слышна, но членство отклонено» (`TCLK_EX_FAILURE`/`LEAVE`) → локальный сброс
  сети + окно регистрации; «rejoin прошёл, но z2m не знает» — сигнала нет,
  восстановление удержанием BOOT ≥5 с (сброс сети) при пробуждении.
- **Тесты:** host **43** (lpc_core 14 + wake_core 29), конвертер z2m 22/22,
  стенд `ALL_TESTS_PASS` (включая тест «дельта после deep sleep = 0»); плюс
  **самотест прошивки** `SELF_TEST_PASS` (см. «Самотест» выше) и host-тесты
  сетевой машины (в wake_core: вся таблица «сигнал × статус × factory-new»,
  таймаут, план действий цикла).
- **Сквозная приёмка на DevKitC-1 (07.12):** повторный pairing проходит,
  интервью z2m без `left the network`; литр (касание GPIO0) -> `cycle` ловит
  импульс в окне бодрствования (или будит по счётчику), отчёт `mask=0x01`,
  z2m: `water_1` 0 -> 0.001, `flow_1` 60 -> 0, `pulses_1` 1. После свежего
  join — полный отчёт (инвалидация теневой копии), затем только изменения.
- **Найдено и исправлено при приёмке:** (1) сброс сети по удержанию BOOT
  усыплял устройство через 46 мс, leave не успевал — добавлено «ожидание
  leave» (`net_mgr_expect_reset`/`net_mgr_reset_pending`, до 5 с);
  (2) устройство засыпало раньше обмена ключом с TC и poll — z2m видел
  `left the network` и Bind timeout: добавлен прогрев после вступления
  (1,5 с частого poll каждый цикл) и **15 с** после свежего join для
  интервью/configure; (3) при входе в новую сеть теневые значения
  инвалидируются — первый цикл отчётывает всё.
- **Configure в z2m — проходит** (07.12): после прогрева устройство отвечает
  на все чтения конвертера в окне бодрствования (`location_2`, `base_1`,
  `flow_window_1`, `leak_after_hours_1`, калибровки давления, `board`,
  `radio_active_permille`…), Bind timeout исчез.
- **Super Mini, этап 2 (07.12):** deep-цикл работает на 4-МБ плате (boot 30 мс,
  сеть за ~0,75 с, полный отчёт `mask=0x3f`); делитель АЦП батареи даёт
  4085 мВ / 98 % в цикле; `board=supermini`; **оба** EP отдают
  `sensor_present=false` (исправление «пачки отчётов» — разнесение групп
  отчётов с паузами 15 мс и досылка 300 мс — подтверждено; до фикса EP2 был
  N/A); счётчики/калибровки/локации этой платы пережили все перепрошивки и
  сон (0.018/0.028 м³, 18/28 импульсов из NVS); литр в deep-режиме:
  `water_1` 0.018 -> 0.019.
- **Живые датчики в deep-цикле (07.12):** холодный JHM1200 на EP1
  (GPIO6/7) читается каждый цикл; наддув меняет `pressure_1`, температура
  правдоподобна; отсутствующий горячий — `sensor_present_2=false`, без ошибок.
- **Замер тока (Super Mini, 18650, период 60 с):** MIN **0.88 мА** (пол сна:
  чип+LDO+quiescent WS2812, как в ноябре 0.89–0.93), MAX **44.8 мА** (пик
  пробуждения), оценка среднего **~2.4 мА** (доля бодрствования ~2.1 с/60 с).
  Вывод: deep-sleep выигрывает только после (а) сокращения бодрствования
  (прогрев 1.5 с -> ~0.4 с), (б) удлинения периода или (в) отключения
  питания WS2812 (пол 0.88 -> ~0.1–0.2 мА) — задача по энергопотреблению
  (следующий шаг, вне 19).
- **Режим «не в сети» проверен (07.12, Super Mini):** сброс сети по BOOT ->
  устройство пропадает из z2m; после периода **само** открывает 5-минутное
  окно регистрации (синее); окно истекает -> сон без периодического таймера;
  **импульс GPIO0** -> новое окно (steering) => «расход воды будит в режим
  готовности к регистрации» подтверждено; permit-join во время окна ->
  вступление, интервью и **`Successfully configured`** (прогрев 15 с работает
  и при периоде 60 с).
- **Найдено при проверке «не в сети» и исправлено:** (1) в сторож-цикле
  «не в сети» (без стека) `meter_apply_delta` публиковал значения в
  несуществующую ZCL-модель — добавлено «тихое» применение дельты
  (`meter_apply_delta_quiet`) до старта стека; (2) во время 5-минутного окна
  регистрации LP не вычерпывался — добавлен посекундный `tick` в
  `net_mgr_join_window` (литры пишутся в NVS сразу, а не по концу окна).
  Один импульс в переходе «не в сети» остался не засчитанным, причина
  однозначно не установлена (возможные: дребезг касания, гонка с
  перезагрузкой); после исправлений счёт проверен: `water_1` 0.019 -> 0.020.
- **OTA в deep-sleep проверена (07.12, Super Mini, образ type 0x0002):**
  серверный Image Notify спящему узлу не доставляется (родитель держит кадр
  ~7.7 с при периоде 60 с) — z2m пишет `Device didn't respond to OTA request`.
  Решение: устройство само шлёт `queryNextImageRequest` раз в
  `OTA_QUERY_PERIOD_S` (`ota_poll_upgrade()`, 60 с на стенде); z2m отвечает из
  своего OTA-хранилища, куда образ попадает кнопкой Update (её немедленный
  notify падает — это ожидаемо). Дальше OTA-lock держит устройство
  бодрствующим всю загрузку (~55 мин при 50 байт / 50 мс), затем перезагрузка,
  mark-valid, ре-интервью и возобновление отчётов. Версия на устройстве и в
  репозитории — **0.16.1** (`0x10010000`).



---

## 20. Задание: калибровка и диагностика без «сырых» значений, сервисное окно (0.17.0)

Дата: 2026-12-07. Следующая задача после 19 (deep sleep). **Причина:** калибровка
давления/температуры требовала записи «сырых» значений (`pressure_zero_raw`,
`pressure_ref_raw`, `temp_scale`, `temp_offset`) — это неудобно и не нужно:
устройство может снять значения само. Попутно — наведение порядка в статусах.

### 20.1. Сервисное окно (0.19.0)

**Сервисное окно на 5 минут** открывается в трёх случаях — **при первом join**
(factory-new или factory-reset → вступление), **при подаче питания** и **по
кнопке RESET** (оба на ESP32-C6 дают `ESP_RST_POWERON`): устройство бодрствует
с быстрым poll (команды z2m доходят гарантированно), датчики перечитываются
~раз в секунду и изменившееся сразу отчётывается — чтобы сразу выставить
параметры. Окно **НЕ** открывается: при rejoin после OTA/программного сброса,
по watchdog-таймеру LPC и пробуждениям от LPC, и по короткому нажатию BOOT
(короткий BOOT — это **force report**: замер давления/температуры + отчёт
счётчиков). Длинные жесты (5/10 с) работают как раньше. LED — штатная
индикация, отдельная оптимизация позже. Энергия: ~2.5 мА·ч на использование.

### 20.2. Атрибуты 0xFC00 — новая нумерация, **IDs замораживаются**
(дальше ID не меняются и не переиспользуются; новые — следующие свободные.
0.20.0: перенумерация без дыр после удаления flow/leak — см. раздел 24;
таблица ниже историческая, для 0.17.0)

| ID | Атрибут | Тип / доступ | Смысл |
|---|---|---|---|
| 0x0000 | PulseCount | uint32, read+report | импульсы с загрузки LP |
| 0x0001 | PulsesPerLiter | uint16, r/w+persist | импульсов на литр |
| 0x0002 | LeakAfterMinutes | uint16, r/w+persist, **default 120** | непрерывный поток → протечка; 0 = off |
| 0x0003 | LeakAck | uint16, write | сброс защёлкнутой протечки |
| 0x0004 | FlowWindowSeconds | uint16, r/w+persist | окно расхода, 10–3600 |
| 0x0005 | SetCurrentVolumeMl | uint48, write | «сейчас на счётчике X» → устройство само пересчитывает смещение |
| 0x0006 | BoardType | uint8, read (EP1) | вариант платы |
| 0x0007 | BatteryVoltageMv | uint16, read+report (EP1) | напряжение батареи, мВ |
| 0x0008 | PressureSetPointMbar | uint16, write (per EP) | «сейчас давление X мбар» → снять текущий raw как точку калибровки |
| 0x0009 | TempSetPoint | int16 (0.01 °C), write (per EP) | «сейчас температура X» → подогнать калибровку |
| 0x000A | ChannelStatus | uint8, read+report (per EP) | см. 20.3 |
| 0x000B | DeviceStatus | uint8, read+report (EP1) | см. 20.3 |

Удалены: PressureRaw, TempRaw, PressureZeroRaw (наружу), PressureRefRaw,
PressureRefMbar (заменены на PressureSetPoint), TempOffset, TempScale
(внутри остаются как fitted-параметры), BaseVolumeMl (→ SetCurrentVolumeMl),
RadioActive (0.16.0), LpRestarts (→ DeviceStatus bit0). **Формула давления** —
прежняя двухточечная: `P = (raw − zero) × ref_mbar / (ref_raw − zero)`, но
точки снимает устройство по команде.

### 20.3. Диагностика

**ChannelStatus** (uint8, на каждом EP — счётчик + датчик канала):
bit0 датчик присутствует; bit1 ошибка чтения датчика; bit2 ошибка шины;
bit3 шумный контакт геркона (серия дребезга > порога с включения — ранний
признак деградации контакта/наводок; порог-константа, уточняется по
наблюдениям). Протечка — в штатном Metering Status, не дублируется.

**DeviceStatus** (uint8, EP1): bit0 LP-ядро перезапускалось страховкой
(литры за время отказа могли потеряться); 1–7 резерв под будущие ошибки.
«Сеть известна, но недоступна» и «не в сети» — не включены: без сети статус
не прочитать, а когда сеть вернётся — биты уже сброшены.
«Геркон залит замкнут» — не обнаруживаемо: остановка потока на замкнутом
магните — норма.

В конвертере: числовые `channel_status_1/2`, `device_status` + удобные
binary: `sensor_present_1/2`, `sensor_error_1/2`, `counter_noisy_1/2`,
`device_lp_restarted`.

### 20.4. Калибровка (сервисное окно)

1. Нажать BOOT → окно 5 мин.
2. Счётчики: `current_1/2` (м³ с циферблата) → `water_N` = введённое.
3. Давление (каждый канал): система без давления → `pressure_cal_N` = 0;
   подать известное давление → `pressure_cal_N` = показание манометра (мбар).
   Устройство снимает raw в обеих точках само; наклон = по двум точкам.
4. Температура: `temp_cal_N` = показание термометра (первая точка —
   смещение; вторая при другой температуре — ещё и наклон).
5. Пороги: `leak_after_minutes_1/2` (default 120), `flow_window_1/2`,
   `location_1/2`, `leak_ack_1/2` при необходимости.
В том же окне работает `configure` z2m.

### 20.5. Конвертер v16

`current_1/2` (write, м³), `pressure_cal_1/2` (write, мбар), `temp_cal_1/2`
(write, °C), `leak_after_minutes_1/2` (мин), `channel_status_1/2` (число),
`device_status` (число), binary `sensor_present_1/2`, `sensor_error_1/2`,
`counter_noisy_1/2`, `device_lp_restarted`. Удалены: `pressure_raw_*`,
`temp_raw_*`, `pressure_zero_raw_*`, `pressure_ref_raw_*`,
`pressure_ref_mbar_*`, `temp_offset_*`, `temp_scale_*`, `base_*`,
`leak_after_hours_*`, `radio_active_permille`, `lp_restarts`.

### 20.6. Тесты и приёмка

host: `wake_core` — залипание/шумность (где тестируемо), DeviceStatus,
ChannelStatus-биты, тайминги окна; конвертер: все новые свойства и
отсутствие удалённых; самотест; стенд с z2m по разделу 14 — полный сценарий
монтажа в сервисном окне. LpRestarts-счётчик сохраняется в RTC как
внутреннее состояние (бит DeviceStatus), сам атрибут 0x0012 удалён.

**Статус (2026-12-07): реализовано и принято на стенде в 0.17.0
(чистая пара, configure, калибровка); литр/«только изменённое»/энергия окна —
контрольные пункты далее по списку.**

- Прошивка 0.17.0 (`0x11000000`, APP_VERSION 26): новая нумерация 0xFC00
  (12 атрибутов, IDs заморожены), set-point калибровка (`PressureSetPointMbar`,
  `TempSetPoint` — колбэк ставит флаг, raw-захват и NVS делает цикл в
  `sensor_poll`), `SetCurrentVolumeMl`, `LeakAfterMinutes` default 120,
  `ChannelStatus` (bit3 = шумный геркон по `series_max` ≥
  `VEDGA_COUNTER_NOISY_SERIES`), `DeviceStatus` (bit0 = LP-перезапуск,
  репортится в BOARD-группе). Магия `wake_state_t` bumped (0x57414B32) —
  RTC-состояние старой прошивки отбрасывается.
- Сервисное окно: короткое нажатие BOOT → флаг в `wake_mgr` →
  `service_window_run()` — 5 мин (`WAKE_SERVICE_WINDOW_S`) быстрого poll,
  датчики раз в секунду, отчёт изменений сразу; повторные нажатия продлевают;
  длинные жесты (5/10 с) не изменились. GPIO9 из deep sleep не будит —
  нажимать нужно в окно бодрствования (несколько коротких нажатий подряд;
  попадание видно по голубой вспышке).
- Новый pure-компонент `components/calib_core` (математика калибровки:
  двухточечное давление, температурный фит «новейшая точка точно, старшая —
  с ошибкой усечения ≤ ~0.1 °C», номиналы модуля в `calib_*_defaults`);
  host-тесты `components/calib_core/host_test/` (12).
- Конвертер **v16** (`z2m/vedga_smart_meter.mjs`): `current_*`,
  `pressure_cal_*`, `temp_cal_*`, `leak_after_minutes_*` (default 120),
  `channel_status_*`, `device_status` + бинарные
  `sensor_present/sensor_error/counter_noisy/device_lp_restarted`; raw- и
  fit-свойства удалены. Тесты конвертера переписаны — **25**.
- Тесты: host **56** (lpc_core 14 + wake_core 30 + calib_core 12),
  конвертер 25/25. Обе платы собираются, OTA-образы 0.17.0 в `dist/`
  (0001 DevKitC / 0002 Super Mini).
- Грабли host-инфраструктуры: elf на Linux-таргете не выходит сам —
  `exit(UNITY_END())` обязателен (иначе CI виснет до timeout);
  округление фабричной кривой — к ближайшему (14999.7 → 15000, было
  усечение); инт-фит «пинует» новейшую точку, старшая — ±усечение.
- **Стенд, чистый re-pair (07.12, 23:47):** после factory reset → Permit join
  — интервью и **`Successfully configured (definition v16)`** в штатное
  15-секундное окно после join (гонка бинда первой попытки не повторилась).
  `board: "supermini"`, defaults из свежего NVS (`leak_after_minutes: 120`,
  `flow_window: 60`, локации пустые), счётчики с нуля, диагностика живая
  (`channel_status_1: 1` холодная / `0` горячая отсутствует), state полностью
  чистый (старых ключей нет — пара пересоздана). Калибровка в сервисном окне
  работает (`pressure_cal`/`temp_cal`/`current` — «всё устанавливается»).
- **Найдено и исправлено в 0.17.0:** factory reset отправлял Leave, но
  перезагружался через 2 с — рестарт обгонял фиксацию очистки сети, устройство
  грузилось с прежними ключами и **rejoin'улось без permit-join** (07.12,
  23:36:30). Фикс: политика `wake_core_factory_reset_plan()` (pure, host-тест)
  + ожидание завершения leave штатной механикой `net_mgr` (до
  `WAKE_RESET_GRACE_MS` = 5 с), устройство держится бодрствующим
  (`app_factory_reset_in_flight`). Покрыты сценарии: живой координатор /
  force-removed (грейс истекает) / factory-new (leave пропускается).
- Осталось по приёмке 20: литр → z2m на новой паре, «только изменённое»
  (steady mask=0x00), замер энергии сервисного окна.


---

## 21. Задание: LED сервисного окна + release/debug-матрица USB (0.18.0)

Дата: 2026-12-07/08. Следующая задача после 20. **Причина:** в сервисном окне
не видно, что окно открыто — команды z2m набираются «вслепую» (запрос
заказчика по итогам приёмки 20). Решение заказчика (08.12): без синего фона
и TX-вспышек — в окне зелёное мигание, вне окна — текущее поведение
(энергосбережение). По USB — release Super Mini без USB (запрос заказчика).

### 21.1. LED

- **Сервисное окно (5 мин) и окно после свежего join (15 с):** зелёный
  heartbeat **50 мс раз в 1 с** — новый режим `LED_MODE_SERVICE` (паттерн
  существующего JOINED-мигания с периодом 1 с вместо 5 с). Показывает
  «устройство активно и готово принимать команды».
- **Вне окон** — LED выключен (текущее поведение). Голубая вспышка на нажатие
  BOOT остаётся. OTA/steering/error приоритетнее: закрытие окна не гасит
  чужой режим (гвард по текущему режиму).
- Энергия: ~0.5 мА среднего только пока окно открыто (≈0.04 мА·ч на окно).
- Маппинг «окно → LED» — pure-функция `wake_core_window_led()` в `wake_core`
  (host-тест: открытие/продление/закрытие, после join), адаптер — `wake_mgr` +
  `status_led` (геттер текущего режима для guarded OFF).

### 21.2. USB: release по умолчанию, debug по флагу

**Причина:** (а) полевой риск — любой хост, открывший CDC-порт, апаратно
роняет чип в download mode (ловушка 1, раздел 2); устройство заряжается от
USB-C — риск реальный; (б) логи в поле читать некому; (в) USB-SJ тратит
энергию в каждом окне бодрствования (deep sleep ничего не стоит — HP-домен
обесточен). USB-locks из light-sleep эпохи не существуют с 0.16.0.

| Сборка | Запуск | Super Mini | DevKitC |
|---|---|---|---|
| Release (default) | `tools/build.sh <board> build` → `build-<board>` | консоль `NONE`, логи `NONE`, USB-SJ PHY выключен приложением | UART-консоль и логи как сейчас |
| Debug | `VEDGA_DEBUG=1 tools/build.sh …` → `build-<board>-debug` | USB-консоль, логи INFO, `ZB_DEBUG_MODE`, `LPC_TEST_HOOKS` | логи INFO + `LPC_TEST_HOOKS` |
| Selftest | `VEDGA_SELFTEST=1 …` → `build-<board>-selftest` | неявно включает debug-настройки (нужна консоль для вердикта) | как сейчас |

Фрагменты: `sdkconfig.defaults.supermini` = release; новые
`sdkconfig.defaults.supermini_debug` / `sdkconfig.defaults.devkitc1_debug`.
`VEDGA_CONSOLE_USB` (board-заголовок) теперь выводится из sdkconfig —
драйвер консоли и PHY-off код сами включаются/выключаются по варианту.

Прошивка release-платы Super Mini: **OTA** (основной путь) или **boot-режим**
(BOOT+RESET → ROM download, не зависит от консоли приложения);
openocd «на живую» и `tools/usj_host.py` — только для debug-сборки.
CI дополнительно собирает debug-варианты.

### 21.3. Эксперименты (стенд, Super Mini)

- **E1:** консоль `NONE` — пропадает ли плата из `lsusb` (ROM может оставлять
  USB-SJ включённым; тогда нужен явный shutdown PHY — уже реализован
  под флагом варианта). Затем: ловушка DTR/RTS исчезла (открытие CDC-порта
  не роняет чип), boot-режим прошивается, OTA на release-сборке работает.
- **E2:** время и ток окна бодрствования с USB и без (DMM) — фактическая
  экономия фиксируется здесь.

### 21.4. Тесты и приёмка

- host: `wake_core_window_led()` (окна/приоритеты);
- сборка: обе платы × release/debug + CI debug-джоба;
- стенд: LED-окно глазами (heartbeat в окне, dark вне, гвард OTA),
  E1/E2, selftest на debug-сборке.

**Статус (08.12): реализовано и принято на стенде (E1), release v0.18.0.**
Host 58 (lpc 14 + wake 32 + calib 12), сборка 4 вариантов (2 платы ×
release/debug) — OK, OTA-образы 0.18.0 (`0x12000000`) в `dist/`.
- **E1 принят (Super Mini, 08.12):** release-сборка не появляется в `lsusb`
  вообще (монитор 3,5 мин — ноль появлений; PHY-off работает), устройство
  при этом живо в z2m (отчёты, `battery_mv`, давление реагирует на наддув),
  LED-окно подтверждено (зелёный heartbeat 1/с, закрытие — dark), ловушка
  DTR/RTS исчезла вместе с портом, прошивка через boot-режим (download mode)
  работает: esptool `--before no_reset` → все разделы → hard reset →
  приложение загрузилось, USB погас. **Найдено и задокументировано:**
  esptool `--after hard_reset` по USB-SJ **не перезагружает чип** из
  download mode (дважды подтверждено 08.12: печатает "Hard resetting...",
  чип остаётся в "wait usb download", USB висит постоянно; "Staying in
  bootloader" в ответ на chip_id). После прошивки — нажать RESET вручную;
  build.sh печатает напоминание. Утренний неверный вывод «BOOT зажат»
  исправлен.
- **E2 (ток) отложен** — амперметром при случае; не блокирует.
- Замечание z2m: `sw_version` обновляется только на re-interview (кэш),
  на плате версия подтверждена фактом прошивки.

---

## 22. Задание: пульсация давления — эксперимент на отладочной сборке (0.19.0)

Дата: 2026-12-08. После 21. **Причина:** кавитация/воздух в трубе — гул
(15–150 Гц, доминирующий тон 30–80 Гц) и дрожание стрелки манометра.
Нужен удалённый признак аномалии (не частота).

### 22.1. Чтение — по готовности данных (решение 08.12)

Никаких фиксированных ожиданий: `0xAC` → непрерывный опрос **одного байта
статуса** (каждая транзакция ~0,3–0,5 мс, задача блокирована в драйвере,
CPU не крутится; шина занята только датчиком) → busy снят → 6-байтный кадр.
Guard от залипшего busy — **по времени** (дедлайн ~1 с по esp_timer), не по
счётчику попыток. Конвейер «читать прошлый результат + стартовать следующий»
отклонён (требует знания t_conv). Регулярное чтение раз в цикл — та же
процедура. Частота выборок burst ≈ 1/(t_conv + ~1,5 мс).

### 22.2. Эксперимент — только в debug-сборках

Kconfig `VEDGA_RIPPLE_EXPERIMENT` (default n, включён в
`sdkconfig.defaults.*_debug`). Release не содержит эксперимента до заморозки
дизайна. Эксперимент удалённо управляем через z2m — без USB-логов.

**Временные атрибуты — диапазон 0x0100–0x01FF «experimental»** (дополнение
к заморозке: production IDs продолжаются с 0x000C, экспериментальные
меняются/удаляются свободно):

| ID | Атрибут | Тип / доступ | Смысл |
|---|---|---|---|
| 0x0100 | RippleWindowMs | uint16, r/w (EP1), RTC | окно burst, мс; default 200 (`PRESS_RIPPLE_WINDOW_MS`), 50–5000 |
| 0x0101 | RippleThresholdMbar | uint16, r/w (EP1), RTC | порог аномалии, мбар (`PRESS_RIPPLE_MIN_MBAR`) |
| 0x0102 | RippleForce | uint8, r/w (EP1), RTC | 1 = burst всегда (**default в debug** — работает без герконов), 0 = только при расходе |
| 0x0103 | RippleMbar | uint16, read+report (per EP) | размах последнего окна, мбар; 0xFFFF = нет данных |
| 0x0104 | RipplePct | uint16, read+report (per EP) | размах, 0.01 % от среднего |
| 0x0105 | RippleInfo | uint16, read+report (per EP) | [15:8] пересечения знака (шаг 5), [7:0] N выборок в окне |

Конфиг — в RTC-памяти (переживает deep sleep, сбрасывается питанием — без
износа флеша и «мусора»). `ChannelStatus` bit4 = аномалия **последнего
мокрого измерения** (не latched — решено заказчиком).

### 22.3. Алгоритм (pure `ripple_core` + host-тесты)

N сырых отсчётов за окно; N < 8 (`RIPPLE_MIN_SAMPLES`) → invalid:
1. **медиана-3** — гасит одиночные пики (ошибки преобразования), пилу
   сохраняет;
2. **линейный детренд** (МНК по индексу) — «норма меняется плавно» уходит
   в прямую;
3. **робастный размах** — сортировка остатков, отбросить по одному
   экстремуму с каждого конца (k = max(1, N/10));
4. размах в мбар (через калибровку) и % от среднего; среднее burst =
   отчётное `pressure_N` (бесплатное усреднение);
5. **пересечения знака остатков** — форма: ≥2–3 «пила», 0–1 «ступень»;
6. аномалия = размах_мбар ≥ порог (абсолютный; % информационно).

Ограничения (честно): слепые частоты (гул, алиасящийся в < 1 периода на
окно, съедается детрендом; полосовой характер гула и джиттер выборки
смягчают); снимок раз в цикл (прерывистость — на стороне z2m/HA); ступень
не отличима от пилы без пересечений. Порог подбирается по шумовому полу
(E2′): порог ≈ 5–10 × пол.

### 22.4. Запуск burst

В задаче цикла после обычного чтения датчиков (стек реjoin'ится параллельно
— ноль задержки литру; до 2×window на два датчика, шины независимы),
условие: `RippleForce=1` ИЛИ `lph > 0` на канале, датчик present.
**В сервисном окне** — burst в каждом секундном тике: живой просмотр
`ripple_*` при настройке.

### 22.5. Конвертер v17 (тот же файл)

Запись: `ripple_window` (мс), `ripple_threshold` (мбар), `ripple_force`
(0/1). Чтение: `ripple_mbar_N`, `ripple_pct_N` (%), `ripple_samples_N`,
`ripple_crossings_N`, binary `ripple_anomaly_N` (bit4 ChannelStatus).
На release-устройстве чтения безвредно возвращают «нет атрибута».
Bump версии → z2m переконфигурирует.

### 22.6. Сценарий на объекте (нужен только Super Mini, debug-сборка)

1. Сервисное окно: `ripple_force=1`, `ripple_window=200`, статика →
   несколько циклов → **шумовой пол** (`ripple_mbar`).
2. `ripple_window=1000`, открыт кран → `ripple_samples` → **t_conv ≈
   window/N** и полоса.
3. Порог ≈ 5–10 × пол.
4. Гул (кавитирующий режим) → `ripple_mbar/pct`, пересечения,
   `ripple_anomaly` → заморозка дизайна → production (атрибуты с 0x000C,
   временные удаляются).

### 22.7. Энергия и решения перед релизом

Debug: burst всегда (~+0.4 с бодрствования на цикл ≈ +0.03 мА среднего) —
приемлемо. **Перед релизом** выбрать: (а) только при расходе; (б) при
расходе + редкий фоновый замер (раз в час — гидроудар/насос); (в) всегда —
по фактическим цифрам E2′.

**Статус (08.12): реализовано, прошито на Super Mini (debug), ждёт стенда на
объекте.** Host 67 (lpc 14 + wake 32 + calib 12 + ripple 9), конвертер 27/27
(v17), сборка 4 вариантов. Debug-сборка (`VEDGA_DEBUG=1`) несёт эксперимент
за `CONFIG_VEDGA_RIPPLE_EXPERIMENT`, release не меняется. Прошивка через
openocd (5-я попытка, ловля окна бодрствования — boot-режим не нужен, пока
стоит debug с USB). Сценарий на объекте — по 22.6 через z2m.

**Итог (09.12): эксперимент закрыт — детектирование пульсации 15–150 Гц на
JHM1200 невозможно.** Прогон сетки команд на стенде (автопроба, отдельная
сборка `VEDGA_SENSOR_PROBE=1` — сетка `0xB0–0xB7`/`0xA0–0xA7` × 1/3 байта × 2
датчика, время конверсии + статус-байт через z2m) дал однозначную картину:

- Get_Cal_S (`0xB0–0xB7`) и Get_Raw (`0xA0–0xA7`) принимают **оба** датчика —
  они идентичны (статус-байт кадра 0x04 у всех команд и обоих EP). Ранняя
  «разница EP1/EP2» была артефактом измерения, не свойством чипов.
- OSR масштабируется линейно по младшим 3 битам опкода: `0xB0` (128x) ≈ 200 мс
  → `0xB7`/`0xA7` (1x) ≈ 4–6 мс. Get_Raw (1 измерение, без авто-нуля) ~2×
  быстрее Get_Cal_S (4 под-измерения) при том же OSR.
- 3-байтовая посылка (`0xB7,0,0`) даёт то же, что 1-байтовая — окно NACK не
  сокращается.
- Фиксированное окно «no read» **~8 мс** после команды ограничивает частоту
  burst до **~80 Гц**, а цель 15–150 Гц (доминирующий тон 30–80 Гц) требует
  ≥300 Гц — на этом датчике физически недостижимо.

Итог: burst остаётся на `0xB7` (Get_Cal_S, OSR 1x, 1 байт, непрерывный
ретрай-on-NACK без паузы) в debug-сборке как справочный; в production не
идёт. Атрибуты 0x0100–0x0108 и `ChannelStatus` bit4 (ripple_anomaly) удалены
из прошивки и конвертера (v19).

Замечания процесса:
- `tools/usj_follow.py` (наследие прошлой модели) **ненадёжен** — молчит даже
  при видимой плате; не использовать. Захват USB-логов делать напрямую
  (pyusb: find → claim → read с коротким таймаутом); venv: `/tmp/opencode/venv`
  (pyusb), IDF-venv read-only.
- Прошивка Super Mini в download mode через esptool: `--after hard_reset` по
  USB-SJ НЕ перезагружает чип (см. раздел 21) — после esptool нажать RESET;
  openocd-flash делает reset сам.

**Итог (09.12, task 22b): второй подход — детектор всплесков/гула (ФВЧ +
адаптивный порог на сырых `0xA7`) — тоже закрыт с выводом «невозможно».**
В debug-сборке был собран альтернативный детектор (компонент `spike_core`:
ФВЧ `baseline += ac/4`, порог `|ac| > 4·noise_floor` с необновляемым при
всплеске полом, оконный размах), считывавший `Get_Raw 0xA7` (OSR 1x,
4-байтный кадр) в burst 500 мс. Стендовый прогон (несколько открытий/закрытий
крана + свист в трубе при открытом кране) дал:
- `spikes_*`/`ac_peak_*`/`ac_range_*` репортятся корректно, но всплеск от
  медленного открытия/закрытия крана не виден: `ac_peak` (~450–700 LSB)
  остался на уровне шума — ФВЧ (срез ~3.5 Гц) поглощает перепад давления как
  «DC», кратковременный `spikes_2=1` был шумовым выбросом;
- свист (высокочастотный) не пойман: `ac_range` на канале со свистом не выше
  фона — тот же потолок ~80 Гц из итога task 22.
Вывод: JHM1200 не даёт признак пульсации/кавитации ни по амплитуде (медленный
перепад съедается ФВЧ), ни по частоте (>80 Гц не сэмплируется). Эксперимент
(атрибуты 0x0100–0x0102, компонент `spike_core`, `VEDGA_RIPPLE_EXPERIMENT`,
debug-конвертер `vedga_smart_meter_debug.mjs`) удалён. Сохранено полезное:
**чтение датчика «по готовности» без фиксированных пауз** (раздел 6.1.1).


---

## 23. 1 импульс = 10 литров (ITELMA WFW2, 0.19.0)

Дата: 2026-12-08. **Причина (первоначальное предположение оказалось неверным
и исправлено):** считалось, что геркон стоит на циферблате ×0.0001 м³ →
«1 импульс = 0.1 л (10 имп/л)». По паспорту (Гос. реестр СИ № 54418-13) у
счётчиков ITELMA WFW2 импульсный выход в исполнении **«10»** даёт **1 импульс
= 10 литров**, длительность замыкания **~0,6 с** (есть и исполнение «01» =
1 имп/л). Механическая шкала точнее (0.01 л), но геркон замыкается раз в 10 л —
ради ресурса контакта. Прошивка считала «1 импульс = 1 л» (`PulsesPerLiter` =
1), поэтому объём был занижен ровно в 10 раз (~14 м³ недосчёта). «0 импульсов»
в коротких прогонах (1–3 л) — норма: импульс приходит только раз в 10 л.

### Реализация (0.19.0)

1. **Прошивка:** атрибут `PulsesPerLiter` (uint16, «имп/л») заменён на
   **`MillilitersPerPulse`** (uint32, ID `0x0001`, дефолт **10000** = 10 л/имп).
   Формула `total_ml = base_ml + pulses × ml_per_pulse`. NVS-ключи `m{1,2}_ppl`
   → `m{1,2}_mlpp`; `VEDGA_ML_PER_PULSE_DEFAULT = 10000` (в него же влезает
   1 имп/л = 1000, 0.1 л/имп = 100).
2. **Расход (л/ч):** считается в устройстве — `имп/ч × ml_per_pulse/1000`
   (`meter_set_demand`); InstantaneousDemand уходит готовым, конвертер не
   пересчитывает.
3. **Дебаунс:** вернут на **50 мс** (импульс 0,6 с >> 50 мс; дребезг <2 мс).
4. **Ripple (task 22):** гейт «только при расходе» (`meter_flow_lph == 0`)
   убран — с 1 имп/10 л короткий поток невидим для геркона; индикатор —
   давление (меряется каждый цикл).
5. **Конвертер v18:** `liters_per_pulse_1/2` (ввод в литрах, устройству — мл);
   `water_1/2`/`current_1/2` — 4 знака (0.0001 м³); `pressure_bar_1/2` (бар) +
   калибровка `pressure_cal_1/2` в **барах** (внутри mbar).

**Статус (08.12): реализовано и принято на стенде.** Host 67/67
(lpc 14 + wake 32 + calib 12 + ripple 9), конвертер 31/31, сборка 3 вариантов
(devkitc1 / supermini / supermini-debug). Стенд: после factory reset
`liters_per_pulse_2` = 10 (дефолт 10000 мл), `z2m == счётчик` (65.841 м³) —
объём сошёлся с циферблатом; контрольный прогон 10 л → +1 импульс пропущен
(верим счётчику).

**Релиз 0.19.0 (09.12):** версия поднята до 0.19.0 (`0x13000000`, APP_VERSION
28). Ripple-эксперимент (task 22) закрыт — атрибуты 0x0100–0x0108 и
`ChannelStatus` bit4 удалены из прошивки и конвертера (v19). Release-сборки
обеих плат без эксперимента; debug-сборка по-прежнему несёт эксперимент за
`CONFIG_VEDGA_RIPPLE_EXPERIMENT`.


---

## 24. Удаление flow/leak, перенумерация 0xFC00, CheckMeter в Metering Status (0.20.0)

Дата: 2026-12-11. Конвертер **v20**, прошивка **0.20.0** (`0x14000000`,
APP_VERSION 29). **Причина:** после перехода на 1 импульс = 10 л (раздел 23)
обе функции потеряли практический смысл и в deep-sleep прошивке фактически не
работали:

- **Расход** (`InstantaneousDemand` + окно `FlowWindowSeconds`): корзина
  кольца — период пробуждения 60 с, квант — один импульс: **600 л/ч**;
  значение пересчитывалось только при приходе импульса (`apply_delta()` выходил
  при нулевой дельте), поэтому каждые 10 л давали фиктивную вспышку
  `flow_N: 0 → 600 → 0` независимо от реального расхода. Настройками не
  лечится: минимальное окно = период, максимум (3600 с) — среднее за час с
  квантом 10 л/ч, что HA считает по истории объёма лучше.
- **Протечка** (`LeakAfterMinutes`/`LeakAck`): защёлка требовала второй импульс
  не раньше чем через `leak_after_min` минут после первого **в одной загрузке**
  (`flow_start_us` — обычная RAM, обнуляется при каждом пробуждении), а
  бодрствующие сессии ≤ 5 мин (сервисное окно). При дефолте 120 мин — никогда;
  при пороге < 5 мин — ложные срабатывания от двух обычных водоразборов.
- Попутно: старый флаг протечки жил в bit0 `Status`, что по стандарту для воды
  означает «CheckMeter» (стандартный LeakDetect — bit5).

### Реализация

- Удалены на устройстве: Metering `InstantaneousDemand` (0x0400),
  `DemandFormatting` (0x0304); 0xFC00 `LeakAfterMinutes`/`LeakAck`/
  `FlowWindowSeconds` (0x0002–0x0004 старой нумерации); кольцо расхода в
  `wake_core` (−1 КБ RTC RAM); NVS-ключи `m{1,2}_leak/win/lflag` (на импульс —
  3 NVS-записи вместо 6); мёртвые константы `VEDGA_REPORT_MIN_S/MAX_S`,
  `VEDGA_SUMMATION_REPORT_DELTA_ML`, `VEDGA_DEMAND_REPORT_DELTA_LPH`.
- **Шумный геркон перенесён в стандартный `Status`**: bit0 CheckMeter
  (`EZB_ZCL_METERING_WATER_CHECK_METER`), значение считается живьём из
  `lpc_link_series_max() >= VEDGA_COUNTER_NOISY_SERIES`;
  `meter_report_ep()` записывает его в атрибут под уже взятым Zigbee-lock
  перед явными отчётами — иначе отчёт ушёл бы со значением, засеянным при
  загрузке, а тень запомнила бы новое, и изменение потерялось бы до
  следующего boot'а. `ChannelStatus` — только биты датчика, bit3
  зарезервирован. `DeviceStatus` — без изменений (состояние устройства на оба
  канала, а не одного счётчика).
- **0xFC00 перенумерован без дыр** (0x0000–0x0008) и заморожен снова,
  следующий свободный — 0x0009 (раздел 8.4). Конвертер **v20**:
  `check_meter_1/2` вместо `counter_noisy_*`, без flow/leak; configure без
  чтения/настройки удалённых атрибутов.
- **`WAKE_CORE_MAGIC`/`wake_core_state_ok()` удалены**: валидность
  RTC-состояния цикла определяется причиной сброса
  (`cold = reason != ESP_RST_DEEPSLEEP`), из сна другая прошивка стартовать не
  может; сторож-таймер LPC — обычный deep-sleep wake (тот же критерий, что в
  `lpc_link.c` для состояния LP, комментарий там прямо называет сторож).
- Отчёт группы счётчика — 3 кадра (объём, статус, импульсы) вместо 4.
- Тесты: host **51** (lpc 14 + wake 25 + calib 12), конвертер **28**; сборки
  обеих плат — OK.

### Переход

- Обновлять только парой «конвертер v20 + прошивка 0.20.0» (на объекте стоит
  0.13.0). Пока конвертер новый, а прошивка старая: `board`, `battery_mv`,
  `channel_status_*` — мусор, `current_*`/`pressure_cal_*`/`temp_cal_*` не
  применяются; `water_*`, `pulses_*`, давление и температура корректны. В этом
  окне устройство не калибровать.
- NVS-ключи `m*_leak/win/lflag` чистятся factory reset (пользователь делает
  после прошивки; заодно чистая пара с конвертером v20).
- Если когда-нибудь понадобится расход — считать по интервалу между импульсами
  (10 л / Δt), а не по окну; защита от протечек — сторона HA (ночной расход /
  непрерывное потребление), устройство отдаёт каждый импульс за секунды.

### Конвертер v21 (11.12): Home Assistant метаданные и один датчик давления

Без `state_class` HA не ведёт долгосрочную статистику
(`statistics_metadata_missing`), и водные датчики не попадали в дашборд
«Энергия». z2m берёт `device_class`/`state_class` из встроенной таблицы по
**имени expose** (`water_consumed` и т.п.); имена с суффиксом эндпоинта в неё
не попадают, а exposes API z2m 2.14 этих полей не имеет (`withHomeAssistant`
умеет только `deviceClass` и удаляет `name` сущности). Решение —
`meta.overrideHaDiscoveryPayload` (поддерживаемый API, используется
официальными конвертерами lumi/bosch): `water_1/2` → `water` /
`total_increasing`, `pressure_bar_1/2` → `pressure` / `measurement`,
`temperature_1/2` → `temperature` / `measurement`. `pressure_1/2` (кПа)
удалены — дубль `bar` (сырое значение 0,1 кПа = 0,0001 бар, потерь точности
нет). Нюансы: долгосрочная статистика начинается с момента обновления
(ретроактивно нет); синхронизация показаний вверх (`current_N`) засчитывается
как расход, вниз — как сброс счётчика. `pulses_1/2` и `battery_mv` метаданных
не получили (диагностика; `battery`/`voltage` уже отслеживаются стандартно).

### Конвертер v22 (11.12): правки HA discovery

Ошибки из HA-лога: (1) discovery `number.current_1/2` отклонялся —
`step: 0.0001` при `unit: m³` (HA требует ≥ 0.001), плюс дефолтный диапазон
HA 1…100 не вмещал показания счётчика; сущности не создавались вовсе.
(2) update-сущность показывала raw fileVersion (335544320 = 0x14000000) —
z2m пробрасывает `update.latest_version`/`installed_version` в шаблоне без
преобразований (raw — норма Zigbee OTA; `sw_version` в реестре при этом
верный, из SWBuildID). Исправления в конвертере v22: `current_1/2` —
0…99999.999, шаг 0.001 (0.001 м³ = 1 л); все `number`-сущности → `mode: box`;
в шаблоне update-сущности raw версии рендерятся как семантические «0.X.Y»
(схема [minor][patch]0000; −1 → unknown; surgical replace — при смене формы
шаблона z2m хук безопасно не срабатывает). Заодно `temp_cal_1/2` получили
диапазон датчика −40…150 °C (дефолт HA 1…100 блокировал 0.x и минус).
Прошивка не менялась (0.20.0, `0x14000000`; OTA-образы остаются без
пересборки).

### Конвертер v23 (11.12): фикс регрессии mode:box

Регрессия v22: `mode: box` ставился всем payload с командной темой, а
`text.location_1/2` — это text-сущности с `command_topic`; у платформы text
поля `mode` нет, HA отвергал payload целиком, локации уходили в
restored/unavailable (значения «Холодная»/«Горячая» сохранены в состоянии
z2m). Исправление: `mode: box` получают только number-свойства из явного
списка `NUMBER_BOX_MODE` (`current_*`, `pressure_cal_*`, `temp_cal_*`,
`liters_per_pulse_*`); `text.location_1/2` и update-сущность не трогаются.
После копирования v23 локации возвращаются сами (значение берётся из
состояния z2m при следующей публикации).

---

## 25. Задание: время устройства — ZCL Time, синхронизация от z2m, атрибут LocalTime (0.21.0)

Дата: 2026-12-12. Этап 1 из плана «расписание клапана антизакисания»
(обсуждение 12.12): сначала фактические дата/время на устройстве и их контроль
в z2m; расписание и клапан — следующие задачи (правила уже согласованы, см.
«Отложено»).

### Решения (согласованы 12.12)

- **Источник времени — координатор (z2m).** Сервер времени реализован в
  zigbee-herdsman (встроенный ответ на `genTime` read из `device.js` →
  `timeService.getTimeClusterAttributes()`), не в прошивке координатора —
  работает с любым адаптером. Эндпоинт сервера: EP 1 у Ember/deCONZ/ZBOSS/ZOH,
  EP 11 у TI Z-Stack — ищется через ZDO `Match_Desc_req`, НЕ кэшируется:
  устройство не может отличить потерю ответа от смены сервера, discovery —
  одна маленькая пара кадров на синхронизацию.
- **Тянет устройство, а не z2m.** herdsman ставит команды в очередь только для
  устройств с кластером Poll Control (endpoint.js: `pendingRequestTimeout` =
  checkinInterval; у нас его нет) — push-запись должна случайно попасть в
  окно бодрствования. Устройство само выбирает момент и ждёт ответ в том же
  окне.
- **Период — раз в час** (`VEDGA_TIME_SYNC_PERIOD_S` = 3600) плюс первый
  сетевой цикл после включения. Повторов внутри цикла нет: пока время
  недействительно — попытка в каждом сетевом цикле
  (`VEDGA_TIME_SYNC_RETRY_S`), иначе — следующий часовой слот.
- **Часовой пояс на устройстве отдельно не задаётся** — берётся с
  координатора. Требование к стенду/объекту: на хосте z2m корректные `TZ`
  (Москва) и время (NTP); иначе устройство покажет UTC — видно в том же
  атрибуте. Ручная запись пояса/времени в наш сервер перезаписывается на
  следующей синхронизации (≤ час).
- **Контроль в z2m:** `local_time` (`ГГГГ-ММ-ДД ЧЧ:ММ:СС`, сенсор timestamp в
  HA), `time_synced` (binary), `time_offset` (сек, устройство − z2m на момент
  приёма отчёта; положительное — устройство спешит). Отчёт `LocalTime` —
  каждый цикл (на этом этапе).
- Точность: секунды достаточны; погрешность синхронизации ≈ транзит кадра
  (≤0.5 с) + дискретность атрибута (1 с). Дрейф RC-генератора между
  синхронизациями измеряется (E2), период выбирается по нему.

### ZCL: сервер Time (0x000A) на EP1

| Атрибут | Значение на устройстве |
|---|---|
| Time `0x0000` | UTC, секунды с 2000-01-01 (обязательный; отдаётся интерфейсом из RTC-времени) |
| TimeStatus `0x0001` | 0 до первой синхронизации; после — bit1 Synchronized (`0x02`) |
| TimeZone `0x0002` | копия от z2m (сек) |
| DstStart/DstEnd/DstShift `0x0003`–`0x0005` | копии от z2m |
| LocalTime `0x0007` | локальные дата и время — контрольный атрибут (репортится каждый цикл) |
| LastSetTime `0x0008` | момент последней синхронизации |

Для отчётов access |= REPORTING по образцу `cluster_mark_reportable` (до
регистрации эндпоинта). Локальное время = Time + TimeZone (+ DstShift в
периоде перевода) — устройство хранит готовое смещение (LocalTime − Time с
координатора), перевод часов подхватывается на следующей синхронизации.

### Реализация

- `components/time_core` (pure, host-тесты): хранение смещения (RTC-время ↔
  UTC), utc/local секунды, шаг коррекции, валидность; ZCL UTCTime
  (`0xFFFFFFFF` = неизвестно). Без IDF-заголовков.
- `main/time_sync.c` (адаптер): сервер+клиент Time на EP1, состояние в
  RTC-памяти под коротким критическим счётчиком (64-битные записи не
  атомарны), `ezb_zcl_time_server_interface_register` (get/set через
  RTC-время и смещение), синхронизация: `ezb_zdo_match_desc_req` →
  `ezb_zcl_read_attr_cmd_req` (time, timeStatus, timeZone, dstStart, dstEnd,
  dstShift, localTime, lastSetTime) → приём в
  `EZB_ZCL_CORE_READ_ATTR_RSP_CB_ID` (Zigbee-контекст: только копия + флаг) →
  применение из задачи цикла (под Zigbee-локом для set_attr_value).
- Эксперимент E0 (`VEDGA_TIME_EXPERIMENT`, только debug-сборки): на каждой
  синхронизации дополнительно вызывается штатный
  `ezb_zcl_time_server_synchronize_time()` с логом статуса и длительности.
  По результату остаётся один путь; проигравший удаляется (правило 13.3).
- `wake_mgr`: `time_sync_reset(cold)` на шаге 0; `time_sync_poll()` в сетевом
  цикле до `ota_poll_upgrade()` (оба запроса и ожидания — в том же окне
  бодрствования; на цикл синхронизации ≤ ~2.5 с бодрствования, ≈ +0.01 мА
  среднего раз в час).
- Отчёт: группа `WAKE_GROUP_TIME` в wake_core/report_mgr (LocalTime каждый
  цикл, TimeStatus по изменению; перед отчётом LocalTime пересчитывается и
  записывается в атрибут).

### Конвертер v24

`genTime` fromZigbee (readResponse/attributeReport): `local_time` (формат из
localTime; `0xFFFFFFFF` → без значения), `time_synced` (TimeStatus bit1),
`time_offset` (localTime − локальные секунды хоста z2m на приём отчёта). HA:
`local_time` → `device_class: timestamp` (offset добавляет `value_template`
из `now()`), `time_offset` → `state_class: measurement`. configure читает
`genTime` (time/timeStatus/localTime) с EP1; configure-reporting для Time не
нужен (отчёты явные).

### Тесты и приёмка

- host: `time_core` (смещение, шаги вперёд/назад, валидность, перенос uint32)
  + тесты wake_core для группы TIME; конвертер: local_time/time_synced/
  time_offset, `0xFFFFFFFF`, HA-метаданные.
- Стенд (DevKitC-1, debug-сборка): **E1** — поведение сервера закрытой
  библиотеки: какие атрибуты заводятся по умолчанию (rc `desc_add_attr`),
  отдаётся ли `Time` из интерфейса, считается ли `LocalTime` сам, работает ли
  REPORTING access; **E0** — сравнение со штатным API; сквозное: после join и
  синхронизации `local_time` в z2m идёт с тактом цикла, `time_offset` после
  синхронизации ≈ 0 (±1–2 с транзита).
- **E2** (фон, не блокирует): дрейф RC-генератора по логу шагов синхронизации
  за ≥24 ч.
- Обе платы собираются, OTA-образы 0.21.0 (`0x15000000`, APP_VERSION 30).

### Отложено (задачи 26–27, правила согласованы 12.12)

- Проверка расписания — на каждом пробуждении (таймер/импульс/сторож):
  событие выполняется, если его время попало в интервал от предыдущей
  проверки до текущего пробуждения; опоздание ≤ периода пробуждения; сон не
  обрезается. После питания/сброса события до первой синхронизации
  пропускаются. В режиме «не в сети» — выполняется (проверка на пробуждениях
  сторожа и в циклах бодрствования).
- Расписание: раз в сутки в одно местное время; повторы и условие «нет
  расхода» (при 1 импульсе = 10 л виден только расход > 10 л / N мин) —
  обсуждение при задаче 26.
- Клапан: нужна вводная по железу (тип привода, пин, обратная связь,
  питание) — задача 27.

### Статус (12.12, стенд)

- **Принято сквозное:** прошивка 0.21.0 на DevKitC (debug), конвертер v24 в
  z2m: `local_time` (Москва), `time_synced` = истина, `time_offset` = 0 с;
  спокойный цикл репортит ровно группу TIME (`mask=0x40`), сон 60 с,
  бодрствование 3.1 с.
- **E1:** библиотека сама не заводит ни одного необязательного атрибута Time
  (все 7 добавлены прошивкой, rc=0); запись Time изнутри (set_attr_value)
  проходит через зарегистрированный интерфейс; отчёт LocalTime по
  REPORTING-доступу работает. Атрибуты сервера поддерживаются явно
  (`publish_server_attrs`), поэтому чтения корректны независимо от того,
  считает ли библиотека `LocalTime` сама.
- **E0 закрыт (2 замера):** штатный `ezb_zcl_time_server_synchronize_time()`
  оба раза занимал ВЕСЬ таймаут (3003/2996 мс при timeout=3 с) и выставлял
  только UTC через интерфейс. Явный путь (Match_Desc → Read) — ~0.5 с и
  полный набор (включая пояс). **Остался явный путь, эксперимент удалён**
  (правило 13.3).
- **E2 (первые замеры):** дрейф RC-генератора **−6 с/час** (устройство
  спешит, ≈0.17 %) на первом часовом интервале. Часовой троттлинг переживает
  deep sleep (второй слот через 3596 с). Наблюдение за сутками продолжается:
  точность ±6 с/час достаточна для суточного расписания с точностью до
  секунд при синхронизации раз в час.
- **Найдено и исправлено на стенде:** после `settle_with_polls` кадр опроса
  возвращается к keepalive 3 с, и ответ на Match_Desc (замер: ~1.6 с) не
  влезал в бюджет 1.5 с — попытка честно падала и ретраилась следующим
  циклом (защита работает). Фикс: быстрый poll на время синхронизации
  (`set_poll_fast` вокруг `time_sync_poll`) + бюджеты 3 с. Первая попытка
  после перепрошивки ушла в download mode по процессной причине: esptool
  конфликтовал с держателем UART-порта (логгером) — **перед прошивкой
  DevKitC останавливать UART-логгер**.
- Сборки 4 вариантов (2 платы × release/debug) без ошибок; OTA-образы
  `1234-0001/0002-15000000-ota-file.zigbee` проверены инспектором.
- **Статус: релиз 0.21.0** (`0x15000000`, APP_VERSION 30, конвертер v24) —
  задача принята на стенде и опубликована. E2-наблюдение дрейфа продолжается
  фоном (первый замер −6 с/час, устройство спешит); период синхронизации 1 ч
  покрывает его с запасом. Следующие задачи: 26 (упорядочивание атрибутов —
  выполнено), 27 (GitHub как источник OTA — выполнено), 28 (расписание
  клапана), 29 (клапан).
- **E2 итог (12.12):** дрейф RC-генератора — −6 с за первый час после каждой
  загрузки (прогрев платы), далее стабильно ±1–2 с/час; сбоев синхронизации
  нет за 330 циклов. Часовая синхронизация покрывает дрейф с запасом, задача
  закрыта.

---

## 26. Задание: упорядочивание атрибутов — Analog Input, стандартные статусы Metering, HWVersion (0.22.0)

Дата: 12.12. Следующая задача после 25. Причина: статусы датчиков и код платы
жили в кастомном кластере при наличии штатных мест (Analog Input (Basic) для
диагностики аналоговой точки, Basic HWVersion для варианта платы), а у Metering
Status для воды остались незадействованные стандартные биты. Цель — сократить
кастомный кластер с 9 до 7 атрибутов и выразить diagnostics стандартом.

### Решения (согласованы 12.12)

- **Analog Input (Basic) `0x000C` добавляется на оба канала ВМЕСТЕ с
  Pressure Measurement `0x0403`** (не вместо): универсальные шлюзы получают
  штатное давление, наш конвертер — диагностику. Оба кластера несёт
  устройство согласованно.
- **Reliability / StatusFlags / OutOfService** несут состояние датчика:
  - датчика нет → Reliability = NoSensor (1), StatusFlags = Fault|OutOfService,
    OutOfService = true;
  - ошибка шины → OpenLoop (4), Fault;
  - ошибка чтения → UnreliableOther (7), Fault;
  - исправен → NoFaultDetected (0), флаги 0.
  Приоритет: шина → чтение → отсутствие. **PresentValue при любой ошибке —
  NaN** (float-аналог 0x8000: шлюз без поддержки Reliability не примет ошибку
  за реальное значение); при исправном датчике — давление в кПа.
- **`EngineeringUnits` = килопаскали** (код 0x0103 — сверить на стенде),
  `ApplicationType` = Pressure, Min/MaxPresentValue = 0/1000 кПа (как в
  Pressure Measurement). `PresentValue` на нашей стороне read-only.
- **Metering Status (вода) — стандартные биты:**
  - bit0 CheckMeter = шумный геркон своего канала ИЛИ перезапуск LP
    (устройство в целом → оба канала). Конкретную причину определяет
    `device_lp_restarted`; отдельные биты шума в DeviceStatus НЕ добавлять:
    после перезапуска LP признак шума недостоверен (возможна наведённая
    ошибка);
  - bit3 PipeEmpty = датчик присутствует, чтение достоверно и |P| ≤
    `WAKE_PIPE_EMPTY_SET_MBAR` (50 мбар), сброс при |P| >
    `WAKE_PIPE_EMPTY_CLEAR_MBAR` (100 мбар). Гистерезис; при отсутствии
    датчика или ошибке чтения бит не ставится. Пороги предварительные —
    уточняются по графикам при снятом давлении на объекте (датчики с платы
    не переставляются);
  - bit4 LowPressure — отложено (настраиваемый порог, кастомный атрибут).
- **BoardType (`0xFC00/0x0003`) удаляется**, код платы остаётся в штатном
  Basic `HWVersion` (0x0003, то же число). Неиспользуемый макрос
  `VEDGA_BOARD_NAME` удаляется.
- **Дыры `0x0003` и `0x0007` объявлены свободными** (решение 12.12,
  отступление от заморозки 8.4): новые атрибуты могут занять их в релизе
  ПОСЛЕ обновления всех устройств на ≥ 0.22.0. Конвертер v25 эти ID не
  обрабатывает вовсе.
- **DeviceStatus** остаётся кастомным (bit0 — перезапуск LP): штатного
  «статуса устройства» в ZCL нет; отдельный endpoint под него не заводится.

### Кастомный кластер 0xFC00 после задачи (7 атрибутов)

`0x0000` PulseCount, `0x0001` MillilitersPerPulse, `0x0002` SetCurrentVolumeMl,
`0x0004` BatteryVoltageMv (EP1), `0x0005` PressureSetPointMbar,
`0x0006` TempSetPoint, `0x0008` DeviceStatus (EP1). Дыры: `0x0003`, `0x0007`.

### Реализация

- `wake_core` (pure, host-тесты): `wake_core_meter_status()` — сборка битов
  Metering Status (CheckMeter + PipeEmpty с гистерезисом),
  `wake_core_pipe_empty()` — логика гистерезиса, `wake_core_analog_input()` —
  маппинг статуса датчика на PresentValue/Reliability/StatusFlags/
  OutOfService; поле `board` уходит из `wake_cur_t`/`wake_state_t`.
- `meter.c`: `meter_calc_status()` через `wake_core_meter_status()`
  (noisy reed + `lpc_link_restart_count()`); состояние PipeEmpty —
  `RTC_DATA_ATTR` в meter.c, обновление `meter_update_pipe_empty(ch, ok, mbar)`
  из snapshot'а отчёта.
- `pressure.c`: публикация Analog Input (PresentValue/StatusFlags/Reliability/
  OutOfService) в путях успешного чтения и `publish_invalid`; отчёт
  `pressure_report_ep` добавляет PresentValue + StatusFlags (+ Reliability);
  публикация ChannelStatus удаляется вместе с атрибутом.
- `main.c`: `add_analog_input_cluster()` (оба endpoint'а), из кастомного
  кластера убраны BoardType и ChannelStatus.
- `report_mgr.c`: `report_board()` → `report_device_status()` (DeviceStatus
  вместо BoardType), snapshot принимает `wake_state_t`.
- Конвертер **v25**: `board` из `genBasic.hwVersion`; новый enum
  `sensor_reliability_1/2` (`ok`/`no_sensor`/`read_error`/`bus_error`) и
  binary `pipe_empty_1/2` из Metering Status bit3; `sensor_error_1/2`
  остаётся (binary `problem`); удаляются exposes `channel_status_1/2` и
  `sensor_present_1/2`; genAnalogInput обрабатывается, конфигурация читает
  его на обоих EP и `hwVersion` на EP1; ID `0x0003`/`0x0007` конвертером не
  обрабатываются.

### Переход

Конвертер v25 первым (работает и со старой прошивкой; окно до OTA:
статус-сущности датчиков не обновляются, pipe_empty отсутствует), затем OTA
0.22.0 **без factory reset**: NVS не менялся, ID заморожены.

### Проверки и приёмка

- host: `wake_core` — сборка Metering Status (обе причины CheckMeter,
  гистерезис PipeEmpty, отсутствие датчика) и маппинг Analog Input (4
  состояния, NaN); обновлённые тесты без `board`.
- конвертер: новые сущности, удаление `channel_status`/`sensor_present`,
  плату из `hwVersion`, обработку `pipe_empty`, и регресс «ID 0x0003/0x0007
  не обрабатываются».
- Стенд (DevKitC, датчиков нет): путь «датчика отсутствует» — NaN, NoSensor,
  OutOfService; набор атрибутов библиотеки и REPORTING-доступ; код
  EngineeringUnits; округление float в конвертере. Пути «ошибка чтения/
  шины» и PipeEmpty — на объекте.
- Обе платы собираются, OTA-образы 0.22.0 (`0x16000000`, APP_VERSION 31).

### Не входит в задачу

LowPressure с настраиваемым порогом (отложено), HighPressure (нет в
стандарте: ловится автоматизацией HA по `pressure_bar`), реструктуризация
endpoint'ов (вернуться при задаче клапана), пересмотр состава кастомных
атрибутов PulseCount/MlPerPulse/SetCurrentVolumeMl/BatteryMv/SetPoints
(нет штатных аналогов).

### Статус (13.12): реализовано, принято на стенде, релиз 0.22.0

- Прошивка 0.22.0 (`0x16000000`, APP_VERSION 31) на DevKitC (debug, UART):
  Analog Input создан на обоих endpoint'ах, все необязательные атрибуты
  добавлены прошивкой (rc=0 — библиотека сама не заводит ни одного, как и с
  Time); путь «датчика нет» — PresentValue NaN + NoSensor + OutOfService;
  16+ циклов без предупреждений, спокойный цикл `mask=0x40` (только время),
  бодрствование 3,15 с, часовой цикл синхронизации 5,8 с.
- Конвертер v25 в z2m. Тесты: host 69/69 (lpc 14 + wake 30 + calib 12 +
  time_core 13), конвертер 51/51.
- Сборки 4 вариантов (2 платы × release/debug) без ошибок; OTA-образы
  `1234-0001/0002-16000000-ota-file.zigbee` проверены инспектором; образы
  0.21.0 из `dist/` удалены по правилу релизных артефактов.
- Ограничение приёмки: датчики остаются на объекте, поэтому пути «ошибка
  чтения/шины» и PipeEmpty проверяются на объекте после OTA (пороги 50/100
  мбар — предварительные).
- **Процедура OTA для спящих устройств (12.12, объект):** «Update» с файлом
  для спящего устройства не работает — Notify не доставляется
  (`Device didn't respond to OTA request`), и файл при этом НЕ назначается:
  запросы устройства отвечаются `NO_IMAGE_AVAILABLE`. Правильный путь —
  **«Запланировать обновление» с загрузкой файла** (диалог планирования
  поддерживает файл) либо MQTT `bridge/request/device/ota_update/schedule`
  с `{"id": "...", "url": "<путь к образу внутри контейнера z2m>"}`; состояние
  устройства становится `scheduled`, при ближайшем пробуждении начинается
  загрузка. См. раздел 10.
- **Откат 0.22.0 на объекте (12.12→13.12) и фиксы 0.22.1/0.22.2:** канал OTA
  отработал полностью (назначение → загрузка → применение → перезагрузка;
  re-interview и `installed_version` 0x16000000 — от завершения потока), но
  устройство вернулось на 0.20.0: `sw_version` 0.20.0 после re-interview,
  чтения genTime/genAnalogInput — UNSUPPORTED_CLUSTER (на 0.20.0 кластеров
  нет), вода и батарея без искажений. Разбор 13.12:
  - гипотеза «мусорный спинлок в RTC после OTA» неверна дважды: `.rtc.data`
    перезагружается из образа при любом не-deepsleep старте
    (`esp_image_format.c:973`), а на одновыдерной цели спинлок — no-op
    (переменной `s_mux` даже нет в map-файле);
  - **реальный дефект №1:** FINISH снимал `ota_hold_awake` ДО 2-с паузы, цикл
    засыпал через ~0.4 с, `esp_restart()` не выполнялся — новый образ
    стартовал **как deep-sleep wake** через 60 с;
  - **реальный дефект №2:** на deep-sleep wake загрузчик НЕ перезагружает
    `.rtc.data` и НЕ чистит `.rtc.bss` (`cpu_start.c:467`), а `wake_mgr`
    считал `cold=false` — новый образ наследовал RTC-раскладку старого.
    Сдвиг раскладки 0.22.x относительно 0.20.x = 56 байт: часы получили
    `valid=true` + `sync_utc_s` = мл воды (на объекте часы показывали 2002-й,
    затем исправились по троттлингу; OTA-опрос был заблокирован на ~20 дней
    «временем из будущего»);
  - 0.22.1 на том же пути выжила (мусор оказался безвредным), 0.22.0 — нет:
    **первый старт после OTA был лотереей на чужих данных**; не исключена и
    потеря записи `otadata` на этом экземпляре (чтением по USB не проверено);
  - фиксы 0.22.2 (`0x16000002`, APP_VERSION 33): перезагрузка после OTA —
    `esp_restart()` с удержанным hold-awake; **первый старт нового образа
    всегда холодный** (признак — штатный `ESP_OTA_IMG_PENDING_VERIFY`;
    `wake_core_boot_is_cold`, `lpc_link_init(..., fw_changed)` перезагружает
    LP и сбрасывает базовые счётчики); подтверждение образа с read-back и
    восстановлением otadata (`ota_confirm_image`) в каждом цикле;
    `DeviceStatus` биты 1/2 (первый старт образа / образ не подтверждён);
    отчёт `TimeStatus` (z2m `time_synced` застревал в N/A — в кадр отчёта
    шёл только LocalTime); буферы результатов в time_sync/main.c
    увеличены и ограничены (переполнение при широких кодах ошибок);
    троттлинг OTA-опроса защищён от времени из будущего. Конвертер v26.
  - 13.12: 0.22.1 принята на объекте (после RESET — «холодное» состояние,
    вода/пульсы целы, время и offset 0 с; вода 83.5232/67.4519 = показания
    циферблата + импульсы сходятся без потерь).
  - Релиз v0.22.2 опубликован: push main (0.22.1 + 0.22.2), тег `v0.22.2`,
    GitHub release с образами 0001/0002 и `index.json` (URL проверены);
    v0.22.0 помечена «Superseded by v0.22.2», файлы из неё удалены по
    правилу релизных артефактов. OTA объекта на 0.22.2 запущена 13.12
    (ожидание: рестарт ~2 с после FINISH, `device_image_first_boot` ON→OFF,
    `device_image_unconfirmed` остаётся OFF, `time_synced` ON).

---

## 27. Задание: GitHub как источник OTA-обновлений (0.22.0+)

Дата: 13.12. Репозиторий публичный, z2m имеет доступ в интернет — образы и
индекс публикуются как артефакты релизов, z2m забирает их штатным механизмом
override-индекса (`ota.zigbee_ota_override_index_location`). Ручное
копирование образов в контейнер z2m больше не нужно.

### Решения (согласованы 13.12)

- Образы релиза = артефакты GitHub-релиза; **объединённый `dist/index.json`**
  (записи обеих плат, absolute urls) прикладывается к релизу как `index.json`.
- z2m: `ota.zigbee_ota_override_index_location =
  https://github.com/vedga/SmartMeter/releases/latest/download/index.json` —
  redirect `releases/latest/download` всегда указывает на индекс последнего
  релиза; новый релиз подхватывается без изменения z2m.
- URL образов внутри индекса — `releases/latest/download/<имя файла>`
  (самосогласуются с релизом; тег при генерации не нужен). База задаётся
  переменной `VEDGA_OTA_URL_BASE` (для форков).
- Авто-проверка — раз в сутки (`ota.update_check_interval`, default 1440 мин);
  она только помечает состояние `available`. Установка — «Запланировать
  обновление» (один клик; в 2.14.3 на запрос устройства в момент
  авто-проверки z2m отвечает NO_IMAGE_AVAILABLE). Ручная загрузка файла в
  диалоге планирования тоже поддержана.

### Реализация

- `make_ota_image.sh`: после сборки обеих плат генерирует объединённый
  `dist/index.json` (absolute urls; база — `VEDGA_OTA_URL_BASE`).
- `index.json` прикладывается к GitHub-релизу вместе с образами.
- README: секция «OTA update» (настройка z2m + порядок выпуска релиза).

### Статус (13.12): сделано

- `index.json` (0.22.0, 2 записи: imageType 1/2, fileVersion 0x16000000,
  absolute urls + sha512) прикреплён к релизу v0.22.0;
  `releases/latest/download/index.json` и URL образов проверены (200).
- Настройка z2m объекта выполняется вручную (одна строка в configuration.yaml).
- Проверка сквозного сценария (release → z2m авто-проверка → schedule →
  установка) — при следующем релизе.
