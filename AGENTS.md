# pm-miner-core agent notes

Rules for anyone (person or agent) changing this repository, and where the detail lives. This file states
rules; the documents below own the explanations.

| Topic | Owner |
|---|---|
| What it is, boards, REST overview | [README.md](README.md) |
| Build, flash, artefacts, updates, ESP-IDF upgrade | [BUILD.md](BUILD.md) |
| Architecture, OTA design, API contract, extension | [DEVELOPER.md](DEVELOPER.md) |
| Setup hotspot, BLE setup service | [docs/PROVISIONING.md](docs/PROVISIONING.md) |
| Testing | [docs/TEST_PLAN.md](docs/TEST_PLAN.md) |
| Every failure condition and its remedy | [docs/ERROR_HANDLING.md](docs/ERROR_HANDLING.md) |
| Approved MISRA deviations | [docs/MISRA_DEVIATIONS.md](docs/MISRA_DEVIATIONS.md) |
| Third-party software and references | [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) |
| Contribution terms | [CONTRIBUTING.md](CONTRIBUTING.md) |

## Environment

- ESP-IDF **v6.1**, on Linux and Windows. Activate it first and run every command from that shell
  (BUILD.md section 1). Build with `python tools/build_pipeline.py <board>`.
- Board selection precedence in CMake: `-DPM_BOARD`, then `PM_BOARD`, then `bitaxe_gamma`.
- After changing Kconfig defaults or the IDF version, delete stale `build_*/sdkconfig`.

## Engineering rules

- **MISRA by default.** No dynamic allocation in runtime paths (`malloc`/`new`, heap-backed STL), fixed
  buffers, bounded processing. A new deviation is approved by a maintainer and listed in
  `docs/MISRA_DEVIATIONS.md` before merge. `test/test_misra_compliance.py` must pass.
- **Formatting** (`FORMATTING.md`): Allman braces; types `UpperCamelCase`; variables, params and members
  `snake_case` (private/protected members end in `_`); `const`/`constexpr` constants `kCamelCase` or
  `UPPER_SNAKE_CASE`, matching the file; macros `UPPER_SNAKE_CASE`.
- **No `ESP_INTR_FLAG_IRAM` registrations**, and no non-zero flag mask to `gpio_install_isr_service()`. Task
  stacks live in PSRAM, and an ISR runs on the preempted task's stack, which is unreachable while the flash
  cache is off. `IRAM_ATTR` on an ISR body is fine. `PsramStackInvariantTests` enforces this.
- **Never spin on a flag shared with httpd**: back off with `vTaskDelay(1)`, not `taskYIELD()`.
- **FreeRTOS stack sizes are bytes** (`portSTACK_TYPE` is `uint8_t` on Xtensa), and so is
  `uxTaskGetStackHighWaterMark`. Measure before trimming a stack (`GET /api/diagnostics/stacks` after a run
  that exercised the deep paths) and keep at least 20 % headroom.
- **Object oriented and splittable.** New behaviour goes behind an interface plus a registry or an injected
  collaborator (`DriverRegistry<Traits>` with a static registrar, or `bind()` injection), never a direct
  call from shared code into board-specific code. Shared code names no board, chip, product or layout by
  string or `#include`; the board YAML and the manifests decide what is compiled and instantiated. A driver
  is a self-contained directory with its own `manifest.yaml` and sources, so it can live in any source root.
- **This repository names nothing outside it.** Products are laid over it with `--extra-root`; what they
  contain does not appear in code, comments, tests or documents here.
- **Every new `IAsicDriver` method is forwarded by `AsicCommandQueue`**, or callers that hold the queue
  silently get the base-class no-op.
- **Source of truth:** board hardware and defaults in `boards/*.yaml`; component capabilities in
  `components/**/manifest.yaml`. `components/core/generated/` is build output: regenerate, never hand-edit.
- **ASICs:** never use automatic hit reporting; always poll for hits. A periodic hard reset is declared per
  ASIC driver in its manifest (`periodic_reset_required`, `periodic_reset_interval_ms`).
- **Display:** render buffers in PSRAM; DMA for pixel transfer where the transport supports it.
- **Comments state the rule and its reason**, not its history: no dates, measurements or review notes.
- **Sources of others:** do not copy code from another project. A file that used one as a reference says so
  at the top (project, file, author, licence), and `THIRD_PARTY_NOTICES.md` lists it. Refer to a datasheet by
  part number; do not add the document.
- **New files** start with `SPDX-License-Identifier: GPL-3.0-only`.
- **Refactoring:** no backward compatibility unless it is asked for.
- **Do only what was asked**, no more and no less.

## Contracts that must not change

- **BLE setup service** (`components/bluetooth`): service `4fafc201-1fb5-459e-8fcc-c5c9c331914b`,
  characteristics `beb5483e-36e1-4688-b7f5-ea07361b26a8` + ordinal 0..7. UUIDs, properties, length limits,
  command verbs and status strings are an external contract (ESP-Miner PR #1827). Apps discover by service
  UUID; the advertised name is the SoftAP SSID.
- **Setup SSID:** `<wifi.ap_ssid_prefix>-XXXXXX` (last 3 STA MAC bytes). Settings URL
  `http://192.168.4.1/config`.
- **OTA board lock:** `esp_app_desc_t.version` = `<ota_id>@<git describe>`, board token first.
  `board.ota_id` is unique per board, `[a-z0-9_]`, at most 16 characters. Enforced on the device (the
  endpoint has no auth); no override flag.

## Runtime rules

- **Rollback confirmation is never gated on network state.** Gate it on `ESP_OTA_IMG_PENDING_VERIFY` only.
- **OTA bodies are bare app images** with `Content-Length` (no chunked transfer).
- **NVS wipes** use `ConfigManager::eraseAll()`, sequenced after the response and after
  `PMCore::runCoordinatedQuiesce()`. Never `nvs_flash_erase_partition`: it discards the `phy` RF-calibration
  namespace.
- **Raw `mining.voltage` / `mining.frequency` writes never rewrite a mode preset.** On a board with mining
  modes they are running-only; presets change through `mining.mode_presets`.
- **Provisioning is the tightest internal-DRAM case:** httpd needs one contiguous 10,240-byte block while
  the setup hotspot is up. Do not start `http_api` before `wifi` (Wi-Fi then fails a 752-byte beacon
  allocation and the device reset-loops). Do not trim `stratum_recv` (16,384) unless measured against a
  `stratum+ssl://` pool.
- **BLE alongside the setup hotspot.** Four things must hold at once:
  1. No BLE airtime while anyone is on the hotspot, and never NimBLE's default advertising interval (it
     starves the SoftAP link through coexistence).
  2. No custom active scan dwell times when BT is enabled (`applyScanTiming()`).
  3. No service that needs internet holds a stack during provisioning.
  4. httpd send/recv timeouts stay 15 s.

  A board that misbehaves in provisioning gets `bluetooth.enabled: false` with the reason recorded in its
  board file.

## Testing

`docs/TEST_PLAN.md` says what to run for each kind of change; `python tools/run_tests.py` runs the automated
tiers.
- Every bug fix comes with a test that fails without it.
- Any change to a networked subsystem (Wi-Fi, pool, HTTP/API, OTA, provisioning, BLE, TCP log) is validated
  on a device over the network from another host before it counts as done.
- A green host run proves little about `system_init.cpp`, `mining_coordinator.cpp` or
  `device_gateway.cpp`: build the firmware.

## Security

The API has no authentication: trusted LAN only. Be strict when OTA is enabled (`web.enable_ota`). A
`--debug-inject` image exposes `/api/debug/inject` and must never ship.
