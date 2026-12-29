# Test plan

| Tier | What | Command | Hardware |
|---|---|---|---|
| Static | Source checks, MISRA lexical subset, manifests, generators | `python tools/run_tests.py --tier static` | no |
| Host | Host C++ suites and every Python suite | `python tools/run_tests.py --tier host` | no |
| Firmware | `build_pipeline.py` for every board | `python tools/run_tests.py --tier firmware` | no |
| Device | Smoke, fault injection, network and setup checks | below | yes |

`python tools/run_tests.py` alone runs the host tier, which includes the static one. Add `--firmware` to
build the boards too.

## Environment

- Run everything from the activated ESP-IDF 6.1 shell ([BUILD.md](../BUILD.md) section 1).
- The host tier needs CMake, Ninja and a host compiler. For a fresh build tree the runner picks the first
  clang that targets this machine (`tools/host_toolchain.py`), passing over Espressif's cross-only one; with
  no clang CMake takes its default.
- The suites that parse JSON build only when cJSON is in `managed_components/`, which the first firmware
  build downloads. Without it CMake prints "Skipping ...": on a fresh clone build one board first.
- The host and firmware tiers each regenerate the shared `components/core/generated/` for their own board.
  After a host run, rebuild firmware with `build_pipeline.py`, never with a bare `idf.py build`.

## What to run for a change

| Change touches | Run |
|---|---|
| Documents only | static |
| Tools, build pipeline, manifests, board YAML | host, firmware for the affected boards |
| Driver, policy, pool, thermal, power code | host, firmware for all boards, device smoke |
| `system_init.cpp`, `components/boot`, `mining_coordinator.cpp`, `device_gateway.cpp`, `wifi_manager.cpp`, `http_server.cpp` | host, firmware for all boards, device smoke: host tests mostly do not execute these files |
| Networked code (Wi-Fi, pool, HTTP/API, OTA, provisioning, BLE, TCP log) | the above, plus the matching network check, from another host |
| A bug fix | a test that fails without the fix |

Prefer a behaviour test over a check of the source text: a rewrite that behaves the same breaks the text
check without anything being wrong. Pull logic into a pure unit when that makes it testable
(`frequency_governor`, `hash_gate_policy` and `wifi_recovery_policy` are examples).

## Host suites

`test/CMakeLists.txt` registers each executable with `pm_add_host_test(test_<stem> ...)`, whose ctest entry
is `<stem>_tests`; Python suites register with `pm_add_python_test`. Build the target name
(`test_tps536_driver`), not the ctest name, or you rerun a stale binary. Every suite uses the harness in
`test/host_test.h`. Stubs live in `test/stubs/`:

- `nvs.h`, `nvs_flash.h`: an in-memory typed NVS, so the real `ConfigManager` runs;
- `net_fake.h`, `lwip/*`, `esp_tls.h`, `fcntl.h`: scripted sockets and esp-tls that record call order;
- `freertos/*`: queues, semaphores, tasks, notify, and a `vTaskDelay` hook.

`python3 tools/llvm_coverage.py` reports coverage.

## Device

Flashing over USB has no board lock: read the boot log (`SystemInit: Board:`) before flashing whatever is on
a port.

### Smoke (every firmware change)

1. The boot log names the right version and `ESP-IDF: v6.1`, finds the PSRAM, and has no `E (` line during
   init.
2. The miner is online within about 20 s and hashing within about 25 s, with no fault in `GET /api/faults`.
3. `/api/status`, `/api/gateway`, `/api/metrics`, `/api/logs` and `/api/scoreboard` answer 200.
4. After `GET /api/diagnostics/stacks`, the `StackDiag` lines in `GET /api/logs` show every task with at
   least 20 % of its stack free.
5. On a board with mining modes, switch the mode: frequency and voltage follow the preset.

### Fault injection

Build with `--debug-inject` and post to `/api/debug/inject` (names and effects:
[ERROR_HANDLING.md](ERROR_HANDLING.md)). For each fault, check the hold and the recovery against that
document. Flash a normal image when you are done.

### Provisioning

Start factory-fresh. Do both ways of setting up:

- Hotspot: join it, post the settings, and see the miner test the network, leave the hotspot and mine. A
  wrong password brings the hotspot back with the reason in `status.wifi`.
- Bluetooth: set it up with an app that supports ESP-Miner. While a station is on the hotspot, the miner
  does not advertise and refuses `SCAN`.
- Throughout, `/api/gateway` keeps answering and the free internal memory in the log stays above 10 KB.

### Network

- **Wi-Fi:** an outage and return, a wrong password, a wrong name, and a change of network while connected.
- **Pool:** switch between plain, TLS and Stratum V2 pools; shares are accepted after each switch, with no
  reboot and no `CORRUPT HEAP` in the log.
- **OTA:** upload an image twice. The new version runs and `status.system.ota_state` becomes valid; an image
  for another board is refused.
- **Bad input:** a request that mixes a valid change with an invalid field returns 400 and changes nothing;
  a body of 300 nested `[` returns 400 without a reboot.

### Soak

A day of mining: no reboot, no growing memory use, and a cold start that reaches hashing every time.
