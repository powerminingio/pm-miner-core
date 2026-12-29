# pm-miner-core developer manual

How the firmware is structured and extended. Each topic has one owner; this manual points to the
others instead of repeating them:

| Topic | Owner |
|---|---|
| Build and flash commands, artefacts | [BUILD.md](BUILD.md) |
| Setup hotspot (SoftAP), BLE setup service | [docs/PROVISIONING.md](docs/PROVISIONING.md) |
| Testing | [docs/TEST_PLAN.md](docs/TEST_PLAN.md) |
| Faults, holds, remedies, open gaps | [docs/ERROR_HANDLING.md](docs/ERROR_HANDLING.md) |
| MISRA deviations | [docs/MISRA_DEVIATIONS.md](docs/MISRA_DEVIATIONS.md) |

## 1. Project Overview

pm-miner-core is an ESP-IDF `v6.1` C++ firmware stack for ASIC Bitcoin miner control. Core responsibilities:
- hardware bring-up from board YAML definitions
- runtime component lifecycle management
- mining work flow (pool -> queue -> ASIC -> submit)
- thermal safety and fan control
- REST API for status and configuration
- persistent runtime settings in NVS

Targets are ESP32-family board profiles in `boards/*.yaml`; all current profiles are ESP32-S3.

Version policy: this repository tracks the current latest stable ESP-IDF release, currently `v6.1`.
Install locations and activation on Linux and Windows are in [BUILD.md](BUILD.md) section 1.

## 2. Repository Layout

- `main/`: boot entrypoint, the composition root (`system_init.cpp`), task manager,
  self-test
- `components/`: modular subsystems, one directory each:
  - `asic/`: ASIC drivers (`a3197`, `bm1370`, `bm1373`), registry, command queue
  - `bluetooth/`: BLE setup service (ESP-Miner-compatible GATT provisioning)
  - `boot/`: what the boot shares with product code: driver creation (`driver_bringup`), optional
    parts (`optional_bringup`) and the hook a product joins the boot through (`product_module.h`)
  - `core/`: component registry, driver-registry template, config manager (NVS), fault registry, mining modes, hold policy, generated board config
  - `gateway/`: `DeviceGateway` (unified status/config JSON; a product adds its own sections through
    `gateway_extension.h`), timezone service, metrics
  - `http_api/`: HTTP server, REST API, setup page routes; `addRoutes()` and `setPageHandler()` take a product's
    own routes and pages
  - `helpers/`: memory domains / heap helpers and other shared utilities
  - `logging/`: TCP log mirror
  - `mining/`: `MiningCoordinator`, `DvfsController`, hash gate policy, share scoreboard
  - `pm_hal/`: I2C/UART/GPIO hardware abstraction
  - `pool/`: Stratum V1/V2 client, pool transport, pool supervisor, work queue
  - `power_domain/`: USB-PD sink (`husb238a`)
  - `supervision/`: `PowerSupervisor`, the 1 Hz power, thermal-hold and USB-PD supervisor (§4.4)
  - `thermal/`: thermal controller, temperature sensors, fan drivers, registry
  - `ui_devices/`: display and pixel-LED interfaces and registries, the SSD1306, ST7789 and WS2812B
    drivers, the GPIO button and its router
  - `vendor/`: vendored third-party code (`secp256k1`; `mdns` with a local patch, see its `VENDORED.md`)
  - `voltage_regulator/`: VR drivers, registry, hash-rail resolver
  - `wifi/`: Wi-Fi manager, recovery policy, credential store; the manager's parts: setup name
    and QR (`provisioning_identity`), scan cache, mDNS announcer with the
    power-save arbiter, STA DNS fallback
- `boards/`: board profile YAML files (source of truth for hardware config defaults)
- `tools/`: `build_pipeline.py` (validation, code generation, merged images), test runner
- `test/`: host C++ tests, Python integration and schema tests
- `docs/`: topic documents (table above)

## 3. Build System And Code Generation

Build and flash commands are in [BUILD.md](BUILD.md). What matters for code:

Top-level `CMakeLists.txt` resolves `PM_BOARD` from `-DPM_BOARD=<name>`, then the `PM_BOARD`
environment variable, then the default `bitaxe_gamma`. During CMake configure the pipeline runs:

```bash
python3 tools/build_pipeline.py generate --board <PM_BOARD> --output components/core/generated
```

What can be built is found by scanning the source roots: this repository, plus every `--extra-root DIR`
(`-DPM_EXTRA_ROOTS` in CMake). A root may hold `boards/*.yaml`, `components/**/manifest.yaml` and
`product.yaml`. A board name, component name or driver name in two roots is an error. A display,
LED, input, on-device UI or dashboard that no root provides is left out of the build and named in
its output; every other missing driver stops it. `build_pipeline.py list` prints the result per board.

A manifest may also carry facts the pipeline acts on without knowing the component: `generators`
(a script and the generated header it writes), `rotations` of a display driver, and `dashboards` /
`dashboard_logos`.

Generated artifacts (`components/core/generated/`, gitignored, never hand-edited): `board_config.h/.cpp`,
`board_capacity.h`, `component_manifest.h`, `init_order.h`, `active_drivers.cmake`, `driver_params.h`, `nvs_defaults.csv`,
`nvs_defaults_apply.{h,cpp}`, `sdkconfig.generated.defaults`, `timezone_catalog_generated.h`,
`board_identity.cmake` (ota id, read by the root CMakeLists; dashboard switch, source and logo, for a
root that brings a dashboard), and whatever a manifest's `generators` add.
`board_config.h` is the same for every board: the pipeline copies `tools/templates/board_config.h.in`
(edit the types and accessor declarations there); `board_config.cpp` holds the board's data.
`nvs_defaults.csv` becomes `nvs.bin` in the flash flow, so runtime defaults
are seeded from board YAML.

`components/core/generated/` is a single shared output directory, and different trees write it for
different boards: a firmware build, and the host tests in `test/` (`bitaxe_gamma`). Whichever
configured last wins, so configure and build one tree at a time rather than interleaving them: a
build that picks up another tree's `board_config.cpp` compiles cleanly and behaves wrongly. Moving each tree to its own output directory
does not work, because `components/core/component_registry.h` includes
`"generated/board_capacity.h"` relative to its own directory and so always resolves the in-tree copy.

A build-directory `build_<board>/sdkconfig` wins over the generated defaults: delete it after changing
a board YAML flag or Kconfig default, or the old value silently stays.

## 4. Runtime Architecture

### 4.1 Component model

All managed modules implement `PMCore::IComponent` (`initialize()`, `start()`, `stop()`,
`isRunning()`). `ComponentRegistry` owns and organizes components by type (`asic`, `vr`, `thermal`, etc).
Drivers are created through their family's driver registry (§4.4).

### 4.2 Initialization sequence (`PMMain::systemInit`)

Phases: config manager init (NVS) → HAL init (I2C/UART/GPIO) → early power domain (USB-PD) →
component creation (VR, ASIC, thermal, mining, Wi-Fi, BLE, display, pixel LEDs, buttons, gateway,
product module, web server, telemetry) → display and UI started early for the splash → auxiliary rails →
hash-engine VR + ASIC power sequencing → gateway bind (`GatewayDeps`, §4.4) → remaining components
in topological order → optional single-shot self-test (NVS `self_test`).

- **The product joins through `boot/product_module.h`.** `IProductModule::create()` runs after the
  gateway exists and before the web server does, `bringUp()` in Phase 4a after displays, LEDs and
  buttons, `startDeferred()` after the self-test and in safe mode. A module registers itself from a static
  object (`ProductModuleRegistrar`) in a component linked with `WHOLE_ARCHIVE`. Without a module, as
  here, the firmware mines and serves the REST API.
- Driver creation is shared: `components/boot/driver_bringup.{h,cpp}` (`PMMain::DriverBringup`) turns the
  generated board configuration into driver instances through the registries, registers them
  and returns typed lists; it never initialises, starts or wires a driver into product policy.
  An image kind that selects `CONFIG_PM_BOOT_OVERRIDE` supplies `PMMain::bootOverride()`, which
  `app_main()` runs in place of `systemInit()`; it can create the same drivers this way.
- Self-test boot (NVS `self_test` set): Phase 4a starts the display but holds a
  product's UI task back. The self-test (Phase 5) runs inside the remaining-components step, after thermal and
  before `mining` (the coordinator), on its own 8 KB PSRAM-stack task. It owns the panel and the
  chain's results; then the UI task starts and boot continues. A normal boot keeps the order
  above.

- Mixed ASIC power sequencing is supported: initialize VR → initialize ASICs requiring
  `VR_AFTER_INIT` → start VR outputs → initialize ASICs requiring `VR_BEFORE_INIT` → start ASICs.
- `DvfsController` is bound before VR init and applies the persisted settings in steps: before VR
  init, then the VR runtime settings and the ASIC frequency after ASIC start.
- Generated `init_order.h` orders only the types brought up in the "remaining components" loop
  (thermal_sensor, thermal, mining, wifi, bluetooth, web_ui). `systemInit()` sequences power_domain,
  display, vr and asic itself and skips them in that loop, so their manifests declare no
  `init_after` (test_component_manifests checks this).

### 4.3 Connectivity pub/sub

`ConnectivityNotifier` decouples producers/consumers:
- Wi-Fi publishes network up/down
- Stratum client publishes pool connected/disconnected
- Mining coordinator subscribes to both and resets/pause logic accordingly

### 4.4 Who owns what

Callers are agnostic of implementations: each class is the one source of truth for its own behaviour, and shared code
(`system_init.cpp`, the coordinator, the supervisor, the gateway) names no chip, driver class or
platform string. Integration tests keep it that way.

- **Driver registries.** `PMCore::DriverRegistry<TTraits>` (`components/core/driver_registry.h`) is
  the one platform-name-keyed factory registry: fixed capacity, function-pointer factories, no
  allocation. Six families instantiate it through thin alias headers: `AsicRegistry`,
  `VRRegistry`, `PowerDomainRegistry`, `ThermalRegistry`, `DisplayRegistry` and `PixelLedRegistry`;
  another source root can add its own. Each driver registers its factory from a static
  initializer in its own translation unit (kept by `WHOLE_ARCHIVE`), and instances come from fixed
  static pools inside the factory. `system_init.cpp` only calls `createDriver(platform, config)`.
  `ThermalRegistry` returns `ThermalDeviceFacets` (component, sensor, fan): a combo chip hands out
  both facets, and the sensor/fan pairing is joined at generate time.
- **Capability queries.** What callers used to decide from a platform or chip name is a virtual
  query the driver answers, with a default equal to the common behaviour. Examples:
  `IAsicDriver` work dispatch (`wantsHostWorkQueue()`, `wantsFlushOnJobChange()`,
  `wantsPeriodicVersionMaskRefresh()`, `supportsHitDifficultyAutotune()`,
  `wantsHostWorkRotation()`, `getResultPollPeriodMs()`), `requiresVrCycleOnFreqChange()` and
  `requiresPeriodicMaintenanceReset()`; `IVoltageRegulator` (`supportsVoltageControl()`,
  `supportsOutputGating()`, `hasVoltageTrim()`, `hasSwitchingFrequencyControl()`, `hasSlewRateControl()`,
  `getDefaultSwitchingFrequencyKHz()`, `getInputOverVoltageLimitV()`, `getSupplyStepBusGraceMs()`);
  `IPowerDomain::revertsToDefaultOnSourceRenegotiation()`; `IDisplayDriver::supportsGammaCorrection()`.
- **Driver parameters.** A board field only one driver reads is declared in that driver's manifest
  under `driver_params:` (name, type `u32` / `f32` / `enum`, default, range or enum values; an `f32` may
  name another it must not exceed with `at_most`). The generator validates board
  YAML against it and emits `core/generated/driver_params.h`: one struct per driver, a table by
  instance name and a find function. The driver's registrar factory looks its block up and passes it
  to the constructor, so host tests inject parameters directly. Other per-platform facts the
  generator needs are manifest keys too: `voltage_interface`, `power_good`, `board_fields`, `bus`,
  `framebuffer_format`, `i80_capable`.
- **Hash rail.** `components/voltage_regulator/hash_rail_resolver.h` decides which regulator
  controls the hash rail and which one its readings are attributed to.
- **DVFS.** `PMMining::DvfsController` (`components/mining/dvfs_controller.h`) applies mining-mode
  presets (VR switching frequency, then voltage before frequency when raising and frequency first
  when lowering), the raw voltage, trim, VR frequency, slew and frequency writes, the series-rail
  conversions, and the boot load and apply of the persisted settings. Frequency changes go through
  `MiningCoordinator::adjustFrequency()`, which holds the hash-gate and maintenance guards.
  `system_init` binds it before VR init and gives it the coordinator once the gateway is bound.
- **Power supervision.** `PMSupervision::PowerSupervisor` (`components/supervision/`) is the 1 Hz
  power, thermal-hold and USB-PD supervisor: thermal faults and holds through `PowerHoldPolicy`,
  VR communication and power-good supervision, the PD contract check and re-request, input
  over-voltage, fan stall and the frequency governor.
  It runs on `thermal_mon` through two trampolines `createThermal()` registers on the thermal
  controller. It may depend on everything it supervises; nothing depends on it.
- **Buttons.** `PMDisplayUI::ButtonInputRouter` (`components/ui_devices/input/`) runs the action of
  each press length through a sink interface. The Wi-Fi setup and factory-reset actions are hooks.
- **OTA.** `PMOta::OtaManager` (`components/ota/ota_manager.h`) owns the OTA domain: the update
  slot, `esp_ota_begin/write/abort/end/set_boot_partition`, the header-magic check and the board
  lock (`OtaImagePrefixGate`, `ota_image_identity.h`), and the reboot into the new image with the
  optional settings wipe; then the rollback side: confirming a new image
  (`markImageValidIfPending()`, asked by the stats task), the boot log of the running slot and the
  once-per-rollback `system_ota_rolled_back` (`reportRollbackOnce()`, asked by `systemInit()`),
  and safe mode's immediate rollback of an image whose first boot failed
  (`rollBackUnconfirmedImage()`); and the OTA status (`status()`: running slot, `ota_state`, next
  slot) and `web.enable_ota` (`isEnabled()`), which the gateway turns into its JSON fields.
  `HttpServer::handlePostOta` keeps the transport: Content-Length, the receive loop and its stall
  bound, and the status codes. One instance, owned by `system_init.cpp` and bound where its users
  are created: the gateway (`DeviceGateway::bindOta()`), the web server (`HttpServerDeps::ota`) and
  the stats task (`TaskManagerDeps::ota`).
- **Composition root.** `system_init.cpp` creates the components and wires them once.
  `DeviceGateway::bind(GatewayDeps)` hands the gateway typed pointers (mining coordinator, thermal
  controller, Wi-Fi manager, the hash-engine ASIC and VR spans) instead of registry look-ups by
  name; `bindDvfsController()` and the supervisor's
  setters do the same for theirs.

## 5. Mining And Pool Data Flow

1. `StratumClient` connects and negotiates:
   - `mining.configure` (BIP310, with fallback path)
   - `mining.subscribe`
   - `mining.authorize`
   - optional `mining.suggest_difficulty`
2. New work (`mining.notify`) enters `MiningCoordinator::onNewWork`.
3. Work is buffered in `WorkQueue` (overflow policy discards oldest).
4. Mining coordinator polling task distributes work to all ASIC drivers.
5. ASIC results are matched against recent work context (job, extranonce2, ntime/version bits).
6. Nonce is validated against pool difficulty before submit callback invocation.
7. Share responses update accepted/rejected counters.

The pool runtime is `PMPool::PoolController` (`components/pool/pool_controller.*`), one
instance owned by `main/system_init.cpp` (`start()` at boot, `bind()` once the coordinator
exists). It reaches the coordinator through `PMPool::IPoolMiningPort`, implemented in
system_init over `MiningCoordinator`:
- coordinator -> pool share submit and work refresh callbacks (`routeSharesTo()`)
- pool -> coordinator work/difficulty/share response callbacks (through the controller)

Connecting, retrying, failover and switch-back belong to the pool supervisor alone
(`components/pool/pool_supervisor.*`, run by the `stratum_ctl` task through
`PoolController::step()`). The transport never reconnects; a dropped link fires its
link-down hook and parks. Network changes, pool saves and Retry pool only set
event bits on `stratum_ctl`. Policy and faults:
[docs/ERROR_HANDLING.md](docs/ERROR_HANDLING.md), Pool.

## 6. Wi-Fi, Provisioning, And HTTP

### Wi-Fi manager

- Loads credentials from NVS, falling back to board defaults.
- Recovery decisions belong to `WifiRecoveryPolicy` (`components/wifi/wifi_recovery_policy.*`,
  pure, host-tested); `WiFiManager` feeds it events and runs its actions on the reconnect timer.
  A 1 s supervision timer drives its deadlines. Rules: `docs/ERROR_HANDLING.md`, Wi-Fi.
- Enters provisioning SoftAP mode when no SSID is configured, after 3 auth/handshake failures,
  after a security-mode mismatch survives one full reconfigure, or when unverified credentials
  fail 4 times with no previous set. From that hotspot it retries the stored credentials every
  120 s while no phone or BLE central is connected.
- Credentials saved in station mode (web, BLE) are unverified until they get an address
  (`wifi_credential_store.*`: `wifi_unverif`, `wifi_prev_ssid`, `wifi_prev_pass`); after 4
  failures the previous set is restored. Portal credentials stay in RAM until the test join works.
- There is no boot-time visibility check: a missing network (`NO_AP_FOUND`) is retried with
  backoff indefinitely when its credentials are verified.
- Never write `reconnect_action_` directly: use `queueTimerAction`, `scheduleReconnect` or
  `cancelPendingReconnect`, which hold the lock and keep a pending hotspot open/close.
- Setup hotspot and BLE setup service: [docs/PROVISIONING.md](docs/PROVISIONING.md).
- Reconnect strategy: exponential backoff timer (non-blocking).

### HTTP server routes

A product joins the server at boot: `addRoutes()` adds its own `/api/` routes and `setPageHandler()`
takes every path outside `/api/` through the `/*` catch-all. Without a page handler that path answers
with the list of API routes. While the setup hotspot is up, `/` and `/settings[/]` redirect to
`/config` ([docs/PROVISIONING.md](docs/PROVISIONING.md)).

| Route | Methods | Notes |
|---|---|---|
| `/api/gateway` | GET, POST | unified `status` + `config` contract; the main API |
| `/api/config` | GET, POST | GET returns the `config` section; POST is the same handler as `POST /api/gateway` |
| `/api/status` | GET | |
| `/api/metrics`, `/api/metrics/history` | GET | 10 min ring; 24 h of one-minute hashrate means |
| `/api/logs`, `/api/scoreboard` | GET | |
| `/api/timezones`, `/api/timezone/suggest` | GET | |
| `/api/wifi/scan` | GET | cached; `?refresh=1` starts a background scan |
| `/api/faults` | GET, POST | see §7 Fault reporting |
| `/api/actions` | POST | remedies, `factory_reset`, `wifi_setup`, ... |
| `/api/reboot` | POST | |
| `/api/ota` | POST | only when `board.web.enable_ota` |
| `/api/ota/pull` | POST | only when `board.web.enable_ota`; 404 on a board that does not pull updates (`board.release` false); 202, then follow `status.system.update` |
| `/api/ota/check` | POST | as `/api/ota/pull`, but only reads the manifest; 202, then `status.system.update.checking` turns false and `check_error` says how it ended (`""`, `low_memory`, `unreachable`, `not_listed`) |
| `/api/diagnostics/stacks` | GET | logs every task's stack low-water mark once (§12) |
| `/api/debug/inject` | POST | only in `--debug-inject` builds (`CONFIG_PM_DEBUG_FAULT_INJECTION`); never ship |

`POST /api/gateway` (and `/api/config`) contract notes:
- send only the sections and fields to change; the whole request is validated before
  anything is saved, so any invalid field returns 400 and nothing changes
- 500 is a runtime failure (a hook or the hardware refused a valid value): it stops there,
  and its message names the sections already applied (`…; already applied: wifi, display`).
  There is no rollback. Their follow-ups (Wi-Fi or pool reconnect) still run
- max body length is 1024 bytes (`kMaxConfigPostBodyBytes`); `/api/faults`, `/api/actions` and
  `/api/debug/inject` take at most 256 (`kMaxSmallPostBodyBytes`)
- a body that stops arriving gets 408 after four 15 s socket timeouts in a row
  (`kBodyMaxConsecutiveRecvTimeouts`; OTA allows 12 per chunk); every body read goes through
  `request_body_reader.h`
- **Passwords are write-only.** GET has no `wifi.password`, `pool.password` or
  `pool.fallback.password`; each pool has a `password_set` bool instead. A POST without `password`
  keeps the stored one, so posting back what GET returned loses no password. A `wifi.ssid` other than
  the configured network without `password` means an open network, and so does `"password": ""`
- writes persist to NVS; relevant modules updated immediately when possible
- pool updates restart the pool supervisor from the primary (gateway hook)
- **Raw mining voltage/frequency.** On a board with mining modes, a raw
  `mining.voltage` / `mining.frequency` POST changes the running chip only: it is not saved and
  never rewrites a mode preset, and re-applying the mode or a reboot restores the preset. On boards
  without modes the raw value is the configuration and is saved. Presets change only
  through `mining.mode_presets` (`persistMiningModePresetFields()`). The switch is
  `PMCore::rawMiningSettingsPersist()` in `components/core/mining_mode_settings.cpp`, used by the
  gateway apply path in `gateway_config_applier.cpp`.
- **Fan keys are asymmetric.** POST takes `thermal.fan_min_speed` / `thermal.fan_max_speed`, the
  configured bounds. GET returns those plus `min_fan_speed` / `max_fan_speed`, which are the allowed
  range (0..100), not the configuration; a POST with the range keys is answered 200 and does
  nothing. Code: `components/gateway/gateway_thermal_config.h`. Scripts must use the `fan_*` pair and
  read the value back.
- **`status.mining.voltage_autotune`** is present only on boards with an adjustable hash rail: `state` (`idle`, `tuning`, `holding`, `settled`,
  `at_ceiling`), `voltage_mv` (per-ASIC setpoint; `null` before the first pass), `max_voltage_mv`
  (the ceiling), `min_quality` (green), `quality_mean` (the last judged window; `null` before
  one), `held_s` and `hold_s` (green time at this voltage, and the time that makes it settled).
  The voltage it reaches
  is the unit's floor for that mode (NVS namespace `pm_calib`), kept across a factory reset; the
  effective preset in `mining.mode_presets` reports at least that value. In a mode with a fan-speed
  cap the fan tune fills this block instead (`idle`, `tuning`, `settled` only) and there is no floor.
- **`status.mining.fan_tune`** is present only while the running mode has a fan-speed cap: `state` (`idle`, `tuning`, `settled`), `heat` (`unknown`, `under`,
  `in_band`, `over`: the last judged minute), `frequency_mhz` / `voltage_mv` (the point it runs at;
  `mining.mode_presets` keeps the preset), `fan_rpm` / `max_fan_rpm`, `fan_pct` / `fan_limit_pct`
  (cooling duty and the highest the cap allows), `temperature_c` / `target_c` (the zone that
  controls the fan).

Open API item: `hashrate_hs`, `accepted` and `rejected` of `status.mining.chips[]` are present but
always `null`, because per-chip share attribution is not tracked (`gateway_status_json.cpp`).

`POST /api/ota` contract notes:
- endpoint is registered only when `board.web.enable_ota` is true
- request body is a raw **application** image (`application/octet-stream`), never a merged
  full-flash container (§6b)
- optional `?factory_reset=1` erases NVS after the image is committed
- upload is streamed via `httpd_req_recv` into the inactive OTA partition
- the first 288 bytes are accumulated and validated before the rest is committed:
  `ESP_IMAGE_HEADER_MAGIC` at byte 24, then the board identity in `esp_app_desc_t` at byte 288
- a wrong-board image is rejected with HTTP 400; there is no override flag
- the upload is aborted after `kOtaMaxConsecutiveRecvTimeouts` (12) consecutive 15 s recv
  timeouts (~180 s) of silence, so a vanished client cannot hold the single-threaded HTTP
  server and an open OTA handle indefinitely
- `config.keep_alive_enable = true` turns a silently dropped peer into a hard recv error in ~20 s
- successful update calls `esp_ota_set_boot_partition()`, responds, quiesces components, optionally
  erases NVS, then reboots — in that order

## 6b. Firmware Update

### Why only an application image can be installed

A running app cannot install the merged images (`<board>.bin`, `<board>_no_nvs.hex`):
- they carry the app for **every** app partition, and a slot cannot be rewritten while executing from it;
- the bootloader and partition table need `CONFIG_SPI_FLASH_DANGEROUS_WRITE_ALLOWED`, where a power
  loss bricks the unit with no USB-free recovery.

So an update is `pm-miner.bin`, written into the inactive slot. A client that is given a merged image
extracts the application itself: it starts at `0x20000`, and its length comes from walking the segment
table as `esp_image_format.c` does:
`((24 + Σ(8 + data_len) + 1 + 15) & ~15) + (hash_appended ? 32 : 0)`. The 32-bit little-endian word at
file offset `0x20` tells the two apart: `0xABCD5432` (`esp_app_desc_t`) is a bare app, `0x00000050`
(`esp_bootloader_desc_t`) a full-flash image.

### Board-locked images

Every build stamps `esp_app_desc_t.version` as `<ota_id>@<git describe>` (top-level
`CMakeLists.txt`), where `ota_id` comes from `board.ota_id` in the board YAML, defaulting to
`board.name`. The board token is placed **first** because ESP-IDF silently truncates a `PROJECT_VER`
longer than 31 characters, so truncation can only ever damage the git suffix.

The guard is enforced on the device, by `OtaManager::writeChunk()` (fed by `handlePostOta`), because
the endpoint has no authentication. The parser and the chunk-wise
gate (`OtaImagePrefixGate`: header magic, then board identity) live in
`components/ota/ota_image_identity.{h,cpp}`, expressed over raw byte offsets so they are unit-tested
on the host (`test/test_ota_image_identity.cpp`); those offsets are `static_assert`-ed against the
real ESP-IDF structs in `components/ota/ota_manager.cpp`.

An image with no `@` token is refused.

A board sold under another board's name sets `board.public_name`. The API's `board` field and the mDNS TXT `board` record report that name, and the TXT
`version` record drops the `<ota_id>@` token. `board.name` and `board.ota_id` stay unique: builds,
flashing, the API's `board_ota_id`, `system.firmware_version` and this board lock still use them.

### Rollback protection

`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y` in `sdkconfig.defaults`. The bootloader marks a freshly
written slot `ESP_OTA_IMG_PENDING_VERIFY`; if the firmware does not confirm itself, the next boot
reverts to the previous slot.

Confirmation happens in `OtaManager::markImageValidIfPending()`, called from `TaskManager::statsTask` after
two clean 30 s cycles (~60 s). Two deliberate design points:

- **Not gated on network state.** A headless board, a powered-down AP or wrong credentials would
  otherwise never confirm, and then *any* reboot — including a routine user power-cycle — would
  silently revert after the update had been reported as a success. Rollback also buys nothing without a network,
  since the device is unreachable either way. Reaching `statsTask` at all already proves
  `systemInit()` returned `ESP_OK` (see `main.cpp`), which is the meaningful health signal.
- **Gated on `ESP_OTA_IMG_PENDING_VERIFY`.** `esp_ota_mark_app_valid_cancel_rollback()` rewrites
  otadata whenever the state is not `VALID`, so an unguarded call would erase and rewrite an otadata
  sector on every boot. The gate also makes every other case a no-op: blank otadata after a factory
  flash (`ESP_ERR_NOT_FOUND`), a `factory` partition layout (`ESP_ERR_NOT_SUPPORTED`), and
  pre-rollback images (`UNDEFINED`/`VALID`).

Caveats:
- **Back-to-back updates are refused for ~1 minute.** `esp_ota_begin()` returns
  `ESP_ERR_OTA_ROLLBACK_INVALID_STATE` while the running image is `PENDING_VERIFY`, deliberately, so
  an unconfirmed image cannot be chained over. `handlePostOta` maps this to **HTTP 409** rather than a
  generic failure; `status.system.ota_state` reads `pending_verify` meanwhile. Note the 409 *status* is delivered reliably but its body usually is not: the
  device answers while the client is still uploading, and only `httpd_resp_send_err()` gets ESP-IDF's
  TCP_NODELAY flush. Scripted callers must branch on the status code.
- The option lives in the **bootloader**, so it only takes effect after a USB flash. An
  app-only OTA to a device with a bootloader built without it leaves rollback inert (state parks at
  `ESP_OTA_IMG_NEW`, harmless).
- A build-directory `sdkconfig` overrides `sdkconfig.defaults`, so stale build trees would silently
  ship without it. A `#error` in `components/ota/ota_manager.cpp` makes that a build failure instead.
- A factory USB flash is unaffected: `merge_bin` leaves otadata as `0xFF`, and the bootloader then
  writes `ota_seq=1` with `ESP_OTA_IMG_VALID`, never `PENDING_VERIFY`.

### Optional factory reset

`POST /api/ota?factory_reset=1` makes `OtaManager::rebootIntoUpdate()` call
`PMCore::FactoryReset::eraseSettings()` after the image is committed and the response is sent — the
same namespace-scoped erase the physical-button path (`PMCore::FactoryReset::execute()`) uses.

**Do not widen this to a whole-partition erase.** The `pm_miner` namespace is what holds user
settings; the rest of the `nvs` partition belongs to ESP-IDF, notably the `phy` namespace
(`PHY_NAMESPACE`, `esp_phy/src/phy_init.c`) caching this unit's RF calibration.
`nvs_flash_erase_partition()` discards that too, and the next boot then logs
`phy_init: failed to load RF calibration data ... falling back to full calibration`. Calibration is
per-device hardware characterisation, not user configuration, so a settings reset should leave it
alone. The wider erase would not close a race either: every `ConfigManager` write is synchronous,
and the erase runs after `PMCore::runCoordinatedQuiesce()` and immediately before `esp_restart()`.

Defaults are then reseeded by the **new** firmware, not written from the container: on boot,
`reseedShippedNvsDefaultsIfEmpty()` in `main/system_init.cpp` calls
`PMCore::applyShippedNvsDefaults()` when `ConfigManager::getUsedEntryCount()` reports zero. Without
this step an erased NVS would fall back to per-call-site defaults instead of the board YAML values.

## 7. Thermal, Safety, And Reset Paths

Hold and fault policy in full (every trip, resume rule and latch):
[docs/ERROR_HANDLING.md](docs/ERROR_HANDLING.md) and
`components/core/power_hold_policy.h`.

### Thermal controller

- Per-zone thresholds (`warning`, `critical`, `shutdown`) with hysteresis.
- PID fan control bounded by configured min/max fan speeds.
- Tracks hottest zone and exposes fan status list.
- Fail-safe for invalid sensor readings: after `kAllInvalidTripCycles` polls with no valid reading
  it runs max fan and the shutdown callback with a NaN temperature.

### Shutdown callback wiring

`createThermal()` in `main/system_init.cpp` registers `PowerSupervisor`'s state and shutdown
trampolines on the thermal controller; the policy is `PowerSupervisor::onThermalShutdown()`
(`components/supervision/power_supervisor.cpp`, §4.4). On boards with a gateable hash rail (every
board in `boards/`), it holds hash power through the hash gate (auxiliary rails stay on) via
`PowerHoldPolicy` and `MiningCoordinator::requestFaultHold()`:

- **Overheat** holds on `HoldCause::THERMAL`: resume after at least 180 s held and 60 s cool;
  the 4th trip within an hour latches until "Restart mining".
- **No temperature reading at all** holds on its own cause,
  `HoldCause::THERMAL_SENSORS`, with fault `thermal_sensors_all_invalid`. It resumes once readings
  are back and cool for 60 s, never latches, and does not count toward the 4-trips-per-hour
  overheat latch: a lost sensor is not an overheat. A no-reading trip while the rail is already
  gated or held is ignored, since no reading is expected then.
- **No gateable hash rail** has a simpler path: stop the mining coordinator and disable all VR
  outputs until reboot. No board in `boards/` reaches it; a restart path needs a board to validate
  it on.

### Mining stall detection

`MiningCoordinator::runPollLoop()` (the `mine_results` task) subscribes to the ESP task WDT,
so a stalled `mine_results` logs
`Task watchdog got triggered ... mine_results`; `CONFIG_ESP_TASK_WDT_PANIC` stays off (a 5 s panic
risks reboot loops on legitimate flash/OTA blocking), and the task unsubscribes around
`performPeriodicMaintenance()`. `MiningCoordinator::checkPollingLiveness()` on the stats task watches
the polling loop's pass counter: 60 s frozen logs an error with a heap snapshot, 300 s frozen restarts
the board.

### Factory reset

Board-configured GPIO0 button (`physical_ui.inputs`, `extra_long_press_action: FactoryReset`,
`extra_long_press_ms: 10000`):
- active-low hold for 10 seconds, or `POST /api/actions {"action":"factory_reset","confirm":true}`
- notifies the `factory_reset` worker (created at boot, internal stack)
- quiesces mining, ASICs and VRs (`PMCore::runCoordinatedQuiesce`, shared with reboot and OTA)
- erases current NVS keys (3 attempts) and restores build-time defaults
- always reboots; a failed erase sets an RTC flag that raises `system_factory_reset_failed` on
  the next boot

A 3-10 s press (`long_press_action: WifiSetup`) toggles the on-request setup hotspot.

### Fault reporting

Every condition that stops or degrades mining is reported through `PMCore::FaultRegistry`
(`components/core/fault_registry.h`). The full inventory (detection, reaction, what the user sees,
remedies, open gaps) is [docs/ERROR_HANDLING.md](docs/ERROR_HANDLING.md); keep it current.

- **New fault**: add a `FaultCode` in `components/core/fault_codes.h` and its row in
  `fault_catalog.cpp`, in the same order (a `static_assert` checks it). The row is the only place
  the user-facing title, message and hint live; every user interface reads them from there.
- **Producing**: `raise(code, detail)` on the rising edge (or every poll; a repeat only refreshes
  it), `clear(code)` when the condition ends, or `set(code, condition, detail)` from a polled
  producer. Detail is at most 47 characters; say what the user cannot see (the temperature, the
  pool's reject text, the component and `esp_err_t`).
- **Task context only**, never from an ISR: defer to a task first. The registry does not touch NVS
  or flash, so tasks with PSRAM stacks may call it.
- **Severity decides how loud a UI is**: info is only listed, warning wants a mark, error and critical
  want the screen; a fault with `halts_mining` that is active makes `startup_phase` `mining_halted` and cannot be
  acknowledged until it clears.
- **Policy**: auto-clear for conditions that come and go; latched when the user should see it even
  after it cleared; boot-scoped for reports about the past (crash, rollback). `persist_last`
  critical faults are written to NVS (`flt_last`) by the stats task and reported once on the next
  boot.
- **Remedies**: `PMCore::registerFaultActionHandler(FaultAction, fn, ctx)` from the subsystem that
  owns it. Only registered actions are offered; handlers run on the httpd or UI task and must defer
  slow work (reboot and factory reset are answered before they run).
- **API**: `status.health`, `status.faults[]`, `GET/POST /api/faults`, `POST /api/actions` (see
  [README.md](README.md)).
- **Host tests**: `test/test_fault_registry.cpp` (registry, catalogue, actions, boot record);
  `test/test_pool_supervisor.cpp` (pool policy and pool faults);
  `test/test_stratum_client_errors.cpp` (why a V1 session ends).

## 8. Persistence Model

`ConfigManager` uses NVS namespace `pm_miner`.

Relevant persisted keys include:
- pool: `pool_url`, `pool_user`, `pool_pass`, fallback keys (`pool_fb_*`), suggest diff keys
- wifi: `wifi_ssid`, `wifi_pass`, `wifi_host`, plus the credential-store keys in §6
- mining: `asic_frequency`, `asic_voltage`, `asic_trim_steps`, `vr_freq_khz`; mode preset
  overrides `mmN_<field>` (written only through `mining.mode_presets`)
- cooling: `fan_min_spd`, `fan_max_spd`, `pid_*`
- thermal per-zone thresholds: hashed zone keys (`tzw_*`, `tzc_*`, `tzs_*`)
- time: `tz_iana`, `tz_posix`, `tz_has_dst`, `tz_std_ofs`, `tz_dst_ofs`, `tz_dst_from`, `tz_dst_until`, `tz_last_fetch`, `tz_guess_done`, `tz_source`
- system: `self_test`, `auto_update`, `update_rc`, `ota_avail` (the offer remembered across a restart)

Runtime precedence: read from NVS first, fall back to generated board defaults. Once NVS holds a
key, the board YAML value for it is inert.

Timezone behavior:
- Build embeds IANA catalog + POSIX TZ strings from `tools/generate_timezone_assets.py` (timeapi.io list + IANA POSIX mapping), with a `clock12` flag per zone from the tz database's `zone.tab` and links (`tools/data/tz/`).
- Default wall clock timezone is UTC until geo-guess or user configuration.
- On first network connect, device queries `ip-api.com` for a zone hint, validates against embedded catalog, then fetches DST metadata from `timeapi.io`.
- Monthly (and pre-DST weekly) refresh re-fetches active zone details from `timeapi.io`.
- SNTP runs on all boards when Wi-Fi is up; `setenv("TZ")` + `tzset()` apply persisted POSIX rules.

## 9. Boards And Manifests

### Board YAML

Boards in `boards/`: `bitaxe_gamma`, `nerdqaxe++`, `pm_bitcube`.

Board files define buses (I2C/UART), the ASIC chain, VR(s), thermal sensors/fans/thresholds/PID
defaults, display and other physical UI, pool defaults, Wi-Fi defaults, web/logging defaults,
`bluetooth.enabled`, PSRAM options and optional `mining_modes`. `pm_bitcube` declares two modes,
`quiet` and `turbo`. It also names a screen, a touch panel and an on-device UI no component here
provides; the build leaves them out and says so.

### Manifest system

Each component/driver has `manifest.yaml` describing:
- component metadata
- provided type and dependency ordering (`init_after`; only for types the generated order controls,
  §4.2)
- driver list and source mappings (framework sources and component/IDF dependencies are not
  repeated here: the component's `CMakeLists.txt` owns them)
- task resource metadata used for generated constants
- ASIC drivers: `periodic_reset_required` / `periodic_reset_interval_ms` (none of the drivers here needs it)
- `driver_params:`: the schema of board fields only that driver reads (generated into
  `driver_params.h`, §4.4)
- platform facts the generator needs: `voltage_interface`, `bus`, `framebuffer_format`, `i80_capable`,
  `default_resolution` (display `[width, height]` when the board yaml leaves them out);
  VR drivers also `board_fields` (board fields the driver requires, e.g. `power_good_pin` for
  `gpio_pgood`) and `power_good: unsupported` (refuses a `power_good_pin`; default `optional`);
  physical-UI inputs (`config_struct: PhysicalUiInputConfig`, no `init_phase`) `input_kind`
  (`button` / `touch`), `board_fields` and an optional `fixed_i2c_address`

Build pipeline validates board <-> manifest consistency: required fields, GPIO conflicts, I2C
conflicts, bus references, platform availability, topological init order cycles.

## 10. Driver Platforms

| Family | Platforms | Notes |
|---|---|---|
| ASIC | `a3197`, `bm1370`, `bm1373` | the two BM13xx drivers share `bm13xx_driver_base` |
| VR | `dumb`, `gpio_pgood`, `ds4412`, `sic450`, `tps546d24a`, `tps546d24s`, `tps53679`, `tps53647` | PMBus ones share transport and telemetry code |
| Thermal sensors/fans | `tmp1075`, `emc2101`, `emc2302`, `pwm` | |
| Display | `ssd1306`, `st7789` | §11 |
| Power domain | `husb238a` | |
| Pixel LED | `ws2812b` | |

Each family is a `DriverRegistry` instantiation and each platform registers itself (§4.4);
chip-specific behaviour is answered by the driver's capability queries, never by a platform check in
shared code.

Rules every driver change must respect:
- **Hashrate is never filtered.** The A3197 pass counter and the BM13xx nonce counter (`0x90`)
  integrate every hash across the window, so the raw per-window value already is the mean; to steady
  it, lengthen the window. Nothing downstream (gateway, display) may re-filter it.
- **Plausibility guards are disaster catches, not scale corrections**, so a wrong counter LSB stays
  visible.
- **BM1373 work rotation is scored on rejects/duplicates, never on hashrate**; a starved chip still
  reports full hashrate.
- **`CLEAR_FAULTS` is never issued as a side effect** on a PMBus part.
- **SiC450: program the volatile registers after EN rises** (EN low reloads NVM), and `VOUT_TRIM` is
  a delta on the factory value.

## 11. Display Memory And DMA Policy

- Display rendering buffers (framebuffers, draw scratch buffers, QR work buffers) must be allocated from PSRAM.
- For display interfaces that support DMA in ESP-IDF `v6.1`, render paths should use DMA transfer APIs.
- Current policy by driver:
  - `st7789`: use DMA-capable transfer path for pixel data (`SPI` and `i80` paths).
  - `ssd1306`: I2C command/data path only, no DMA transfer.
- New display drivers or refactors should preserve this rule: PSRAM-first rendering buffers and DMA for pixel transfer whenever the transport supports it.

## 12. Memory, PSRAM, And Task Policy

> **Rule: no `ESP_INTR_FLAG_IRAM` interrupts, and `gpio_install_isr_service()` takes `0`.**
> An ISR runs on the preempted task's stack; task stacks are in PSRAM; PSRAM is unreachable
> with the flash cache disabled. An IRAM-flagged handler stays enabled during flash writes and
> would fault on entry in an unrelated task. Enforced by
> `test_system_integration.py::PsramStackInvariantTests`. `IRAM_ATTR` on the handler body is
> fine — it is the registration flag that matters.

Boards with PSRAM (for example `pm_bitcube`) enable `psram.use_malloc`, `try_allocate_wifi_lwip`,
and `allow_bss_external` in board YAML. Prefer PSRAM for large or long-lived allocations so internal
DRAM remains available for Wi-Fi/lwIP, DMA and anything touched while the flash cache is disabled.

**Memory domains.** Task stacks follow `PMHelpers::TaskMemoryDomain` via `createTaskWithDomain()` /
`createPinnedTaskWithDomain()` in `heap_caps_helper.h`:
- **Ui (PSRAM first, internal fallback):** I2C/socket-only tasks with no flash/cache-disabled work in
  task context (GPIO button, TCP log mirror).
- **Mining (internal first, PSRAM fallback):** hot socket/ASIC paths that do not call flash APIs
  (mining results poll).
- **CacheSafe (internal only, no PSRAM fallback):** any task that runs while flash cache is disabled —
  httpd (the OTA handler writes flash on it), display SPI update,
  stratum receive (TLS/cert bundle), gateway HTTP/TLS polls. Use `PMHelpers::taskStackCapsCacheSafe()`
  for ESP-IDF task APIs such as `httpd_config.task_caps`. Large CacheSafe stacks (for example stratum
  recv at 16 KB) use `INTERNAL_STACK_BSS_ATTR` + `xTaskCreateStaticPinnedToCore` when the runtime
  heap cannot guarantee a contiguous block.

**Static stacks.**
- On boards with `allow_bss_external`, plain `static StackType_t` BSS may land in PSRAM, so CacheSafe
  static stacks must use `PMHelpers::INTERNAL_STACK_BSS_ATTR` (`DRAM_ATTR`), not plain static BSS and
  not `EXT_RAM_BSS_ATTR`.
- A static stack whose task makes **no** flash/NVS/OTA call anywhere in its call graph (not just its
  loop body) may use `EXT_RAM_BSS_ATTR` and live in PSRAM: `xPortcheckValidStackMem()` accepts
  external memory when `CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM` is set, which it is. The
  `StaticTask_t` TCB must stay internal. This holds **only while no interrupt is registered
  `ESP_INTR_FLAG_IRAM`** (rule above).
- **A task that cannot function in a given mode should not hold a static stack through it.** Deferring
  a static task's creation frees nothing. Where a task is useless in one mode (`timezone_svc`
  needs internet), give it a caps-allocated stack via `createTaskWithDomain()` **and**
  defer creation; both halves are needed. The size stays a compile-time constant; the deviation is in
  [docs/MISRA_DEVIATIONS.md](docs/MISRA_DEVIATIONS.md). A caps-allocated task must exit through
  `deleteTaskWithDomain()` (`vTaskDeleteWithCaps`) or leak its stack, and creation can fail at
  runtime, so check the handle. Counter-example: `stratum_recv` stays a static array because a 16 KB
  contiguous `CacheSafe` allocation has no fallback and losing it would stop mining silently.
- ESP-IDF APIs that spawn their own tasks follow the same domain rule: do not leave default
  internal-only caps on PSRAM boards without considering allocation timing, and do not put
  flash-touching tasks on PSRAM stacks.

**Allocation.**
- Long-lived mutexes/semaphores use `xSemaphoreCreateMutexStatic` (or equivalent static FreeRTOS
  primitives), not heap-backed create calls.
- Multi-kilobyte buffers (HTTP accumulators, scratch arrays) belong in file-scope static storage or
  `PMHelpers::heapCapsMallocPreferExternal()`, not on task stacks.
- Dynamic `xTaskCreate` / heap allocation in runtime paths requires explicit approval (MISRA policy:
  no silent heap use). Heap-backed runtime deviations are tracked in `docs/MISRA_DEVIATIONS.md`; do
  not add STL containers or dynamic FreeRTOS usage without updating that ledger.
- cJSON is routed to PSRAM (`routeCjsonToExternalRam()`, first thing in `systemInit()`); keep
  anything DMA-, ISR- or cache-disabled-facing off cJSON.

**Reporting.** Memory failure logs and periodic stats report **both** internal and PSRAM heap via
`PMHelpers::captureHeapSnapshot()` / `formatHeapSnapshot()`. Never rely on `esp_get_free_heap_size()`
on PSRAM boards — it is dominated by PSRAM and stays flat through an internal exhaustion. Thresholds
are `kInternalHeapWarnBytes` / `kInternalHeapCriticalBytes`; do not threshold on `internal_largest`.

**Stack sizes are bytes.** On Xtensa `portSTACK_TYPE` is `uint8_t`, so `sizeof(StackType_t) == 1` and
FreeRTOS's nominal "words" are bytes. That holds for `manifest.yaml` `resources.tasks[].stack_size`,
`GeneratedConfig::*StackSize`, `createTaskWithDomain(..., stack_bytes, ...)`,
`httpd_config.stack_size` (not an exception; `kHttpServerStackBytes = 10240U`) and
`xTaskCreate`/`xTaskCreateStatic`. `uxTaskGetStackHighWaterMark()` also returns bytes on ESP-IDF
(`FreeRTOS-Kernel/include/freertos/task.h`, "in bytes (as opposed to words in the standard FreeRTOS
documentation)"). Prefer a `*StackBytes` suffix on new constants.

**Measure before trimming a stack.** `GET /api/diagnostics/stacks` dumps every task's low-water mark
at `ESP_LOGI` in one table (read it from `GET /api/logs`); hit it at the end of a run that exercised
the deep paths (TLS, OTA, every HTTP handler, provisioning render, periodic reset), and keep ≥20%
headroom. A high headroom figure from a path that never ran is not evidence. Do not trim
`stratum_recv` without a measurement against a `stratum+ssl://` pool. Provisioning is the worst case:
httpd needs one contiguous 10240-byte internal block, and `HttpServer::start()` logs the pre-start
heap so you can see it. Do not start the HTTP server before `wifi` to make room: Wi-Fi then fails a
752-byte allocation and panics in a reset loop.

### Never spin on a lock shared with the HTTP server

A busy-wait lock must never be shared between tasks of different priority, and anything reachable
from an HTTP handler is high priority. Back off with `vTaskDelay(1)`, not `taskYIELD()`: `taskYIELD()`
only reschedules tasks of equal or higher priority on the current core, so a lower-priority holder
can never run to release the lock.

The failure is invisible to mining: hashing goes on, the API never answers again, and the task
watchdog reports the idle task starved by `httpd`. `SpinLockBackoffTests` checks for the pattern.

## 13. Extension Workflows

### Add a new board

1. Add `boards/<name>.yaml`.
2. Use existing platform IDs declared in manifests (or add driver support first).
3. Build with `python3 tools/build_pipeline.py <name>` (see [BUILD.md](BUILD.md)).
4. Fix any validation errors from pipeline.
5. Add/update tests when introducing new schema/platform behavior.

### Add a new driver platform

1. Implement interface:
   - ASIC: `IAsicDriver`
   - VR: `IVoltageRegulator` (PMBus parts: derive from `PMBusVRDriver`)
   - power domain: `IPowerDomain`
   - display: `IDisplayDriver`; pixel LED: `IPixelLedDriver`
   - thermal: the `ITemperatureSensor` / `IFanController` facets on an `IComponent` device
2. Register the factory from a static initializer in the driver's own translation unit:
   `<Family>Registry::instance().registerDriver("<platform>", factory)` (§4.4). Nothing in
   `main/` changes.
3. Answer the interface's capability queries where the part differs from the default, instead of
   adding a platform check to shared code.
4. Update the relevant `manifest.yaml` with the new platform key and sources; board fields only
   this driver reads go under its `driver_params:`.
5. Reference the platform in board YAML and run pipeline/tests.

### Add new user setting/API field

1. Add the key to the gateway `config` JSON (`DeviceGateway`, `populateConfigJson`).
2. Add validation + apply + persist in the `POST /api/gateway` path; validation must reject before
   anything is saved.
3. Add tests (see [docs/TEST_PLAN.md](docs/TEST_PLAN.md)).

A setting that belongs to a product goes into its `GatewayExtension`
(`components/gateway/gateway_extension.h`): it adds its own sections to the document and takes part in
validate and apply.

### Build a product on this repository

Keep it in a repository of its own and lay it over this one with `--extra-root DIR`. It may bring
boards, drivers, a `GatewayExtension`, routes and pages (`HttpServer::addRoutes()`,
`setPageHandler()`) and an `IProductModule`. Nothing here may name what such a root contains.

## 14. Testing

[docs/TEST_PLAN.md](docs/TEST_PLAN.md) owns testing: the tiers (static, host, firmware, device), the
commands and what to run for each kind of change. `python tools/run_tests.py` is the entry point.
`python3 tools/llvm_coverage.py` merges profdata and optionally writes an HTML coverage report under the
selected build directory.

## 15. Style And Conventions

- Formatting rules: [FORMATTING.md](FORMATTING.md)
- Tooling: `.clang-format`, `.clang-tidy`
- Allman braces + explicit naming conventions for types/variables/constants; MISRA policy as in
  [AGENTS.md](AGENTS.md), `test/test_misra_compliance.py`.

## 16. Known Constraints

- The API has no authentication, so treat miner access, and OTA in particular, as trusted-LAN
  only. The board lock and rollback protection limit the damage of a wrong or bad image, but do not
  replace authentication.
- `POST /api/gateway` / `/api/config` body size limit is 1024 bytes (`kMaxConfigPostBodyBytes`).
- OTA upload endpoint relies on `Content-Length`; chunked transfer encoding is not supported by `esp_http_server`.
- `esp_http_server` runs a single task, so nothing else is served while an OTA upload is in progress;
  there is deliberately no device-side progress endpoint because it would be unreachable exactly when
  it would be useful. A client takes progress from its own upload.
- The bootloader and partition table cannot be updated over the network; those require a USB reflash.
- Provisioning on `pm_bitcube` is tight on internal DRAM by design; re-test it after changing any task
  stack size or Wi-Fi buffer setting.
