# Error handling catalogue

This page lists every condition we know of that stops a miner from mining
normally. For each one it gives:

- how the firmware detects it;
- what the firmware does about it on its own, and what the user sees;
- what the user can do about it.

Keep it current. When you add a failure path, a fault code or a recovery
action, add or update its entry in the same change.

Code references name the file and function rather than a line, because line
numbers move.

## How to read an entry

- **Code**: the fault code published by the fault registry
  (`components/core/fault_codes.h`), by its snake_case id, with its severity
  and policy. Three codes are reserved and never raised (`fan_not_detected`,
  `asic_pll_lock_failed`, `asic_thermal_trip`); their entries say so.
- **Detected**: where and how the firmware notices.
- **Reaction**: the automatic reaction, and what the user sees.
- **Remedy**: what the user can do.
- **Pinned by**: the host test, injection or device check that holds the
  behaviour in place, where there is one.
- **Open**: a known gap, with the reason it is still open.

## The fault registry

Every condition below is reported through one registry,
`PMCore::FaultRegistry` (`components/core/fault_registry.{h,cpp}`):

- **Catalogue** (`fault_catalog.cpp`): one row per `FaultCode` with the
  user-facing title, message and hint, severity (info / warning / error /
  critical), policy, whether it halts mining, and its remedies. It is the only
  place this copy lives; every user interface reads it from there.
- **Policy**:
  - auto-clear: gone when the producer clears it;
  - latched: stays outstanding after it clears, until acknowledged;
  - boot-scoped: reports something that already happened (a crash, a
    rollback); acknowledging it ends it.
- **Acknowledging**: allowed unless the catalogue forbids it, and refused while
  a fault that halts mining is still active.
- **Producers**: `raise(code, detail)`, `clear(code)` or `set(code, condition,
  detail)` from task context only, never from an ISR. The detail is up to 47
  characters. The registry never touches NVS or flash, so tasks with PSRAM
  stacks may call it.
- **Persistence** (`components/core/boot_record.{h,cpp}`):
  - an `RTC_NOINIT` record keeps the boot sequence and the run of consecutive
    abnormal resets (panic, watchdog, brownout) across software resets;
  - NVS keeps the lifetime boot count (`boot_cnt`) and the last critical fault
    marked "persist" (`flt_last`, by its id, so renumbered codes cannot rename
    it; a record of another layout is dropped), written by the stats task
    within 30 s. The next boot reports it once as `system_previous_critical`
    (warning, boot-scoped; detail = the fault); this is what survives the
    power-cycle that usually remedies such a fault;
  - `ota_rb_seen` remembers which rolled-back image was already reported.
- **Remedies** (`fault_actions.{h,cpp}`): the owning subsystem registers a
  handler per action, and an action is offered only while a handler is
  registered: `reboot`, `retry_pool`, `reconnect_wifi`, `wifi_setup`,
  `factory_reset`, and `restart_mining` on boards with a gateable hash rail.
  `open_wifi_settings` and `open_pool_settings` are navigation only.

## How the user is told

The firmware publishes faults through its API and its log. A dashboard or an
on-device UI built on it presents what the API says.

- **API**:
  - `status.health`: `state` (`ok` or the worst outstanding severity), counts,
    `mining_halted`, `halt_code`, `top_code`, `generation` and
    `available_actions`.
  - `status.faults[]`: the outstanding faults (active, or latched and not yet
    acknowledged), highest priority first, at most 12. Each has `code`,
    `title`, `message`, `hint`, `detail`, `severity`, `source`, `active`,
    `latched`, `acknowledged`, `acknowledgeable` (right now), `halts_mining`,
    `count`, `first_s`/`last_s`/`cleared_s` (uptime) and the `actions` this
    miner can perform for it.
  - `GET /api/faults`: the same plus `history` (every fault seen this boot,
    resolved ones included) and the boot record.
  - `status.system`: `reset_reason`, `reset_reason_code`, `boot_count`,
    `boot_seq`, `consecutive_abnormal_resets`, `safe_mode`, `ota_rolled_back`.
  - `ui.startup_phase`: `mining_halted`, `safe_mode`, and `thermal_cooldown`
    while an overheat hold waits to resume on its own.
    `mining.hash_power_gate_reason` reads `fault_hold` while a hold closes the
    gate.
  - `mining.hashing`: false while gated, in a re-init, or with no pool work
    before the gate closes. `mining.hashrate` (and per-ASIC `hashrate_hs`)
    read 0 when no work is out.
  - Per-subsystem fields: `mining.*`, `thermal.*`, `wifi.*`,
    `system.ota_state`; `pool.active`, `pool.next_retry_s`,
    `pool.consecutive_failures`, `pool.shares_stale`, and `pool.url` /
    `username` / `worker` for the pool in use; `wifi.ssid` (also offline),
    `wifi.credentials_verified`, `wifi.last_disconnect_reason` /
    `last_disconnect_code`, `wifi.provisioning_reason`, `wifi.setup_hotspot`.
- **Logs**:
  - Every fault edge is logged: `W Fault: RAISED <code> (<severity>): <detail>`
    and `I Fault: cleared <code>`.
  - UART at 115200; TCP mirror on port 2323 when `logging.tcp_mirror.enable` is
    set; `/api/logs` holds the last 32 lines, only when the mirror is on.
  - A stats line every 30 s. Core dumps are disabled.

## What the user can do

- **Remedies on a fault**: each fault lists the remedies the miner supports for
  it (`POST /api/actions`): Reboot, Retry pool, Reconnect Wi-Fi, Wi-Fi setup,
  Factory reset and Restart mining. The last two of the catalogue,
  `open_wifi_settings` and `open_pool_settings`, only tell a UI where to go.
- **Dismiss**: `POST /api/faults` `{"acknowledge": code | "all"}`. 409 when it
  cannot be dismissed yet.
- **Reboot**: `POST /api/reboot` or `POST /api/actions {"action":"reboot"}`. It
  quiesces mining, then the ASICs, then the VRs, then restarts.
- **Change settings**: `POST /api/gateway` with the `config` sections.
  - Invalid input anywhere in the request: 400, nothing saved.
  - A runtime failure after validation (a hook or the hardware refuses a
    value): 500 naming the sections already applied. No rollback; those
    sections' reconnects still run.
  - Saving the pool settings restarts the pool supervisor from the primary.
  - Saving Wi-Fi reconnects Wi-Fi. The new credentials are unverified until they
    get an address; after 4 failures the previous ones come back (see Wi-Fi).
- **Firmware update**: `POST /api/ota`, optionally `?factory_reset=1`.
- **Physical button** (GPIO0):
  - Released after 3 to 10 s (`long_press_action: WifiSetup`): opens the setup
    hotspot, online or offline. If the user had opened it, the press closes it.
  - Held for 10 s (`extra_long_press_action: FactoryReset`): factory reset,
    fired while still held.
- **Automatic rollback**: a new image is confirmed after 2 stats cycles (about
  60 s) of uptime. An image that never gets there is rolled back by the
  bootloader on the next reset, and the next boot reports
  `system_ota_rolled_back`.
- **USB reflash**: `<board>.bin` restores the shipped NVS defaults;
  `<board>_no_nvs.hex` keeps the current settings.
- **Retry pool**: `POST /api/actions {"action":"retry_pool"}`. See Pool.
- **Reconnect Wi-Fi, Wi-Fi setup, Factory reset**: `POST /api/actions` with
  `reconnect_wifi`, `wifi_setup` or `factory_reset` (`"confirm": true`
  required).
- **Restart mining**: `POST /api/actions {"action":"restart_mining"}`. It
  ends every thermal / regulator / fan hold and latch and dismisses their
  faults; with nothing held it re-initialises the ASICs (the PGOOD recovery reset; with a rail cycle on chips without a reset pin).
  Applied by `thermal_mon` within a second. It also ends an ASIC recovery
  latch, resets the recovery ladder and its reboot count, and dismisses
  `asic_recovery_exhausted` and `asic_maintenance_failed`.
- The USB serial console has only the demo commands `block_found` and
  `personal_best` (`CONFIG_PM_SERIAL_DEMO_COMMANDS`, off by default).

## Forcing a fault on a test unit

Most faults here cannot be produced on demand. Test images can fake them:

- Build: `python tools/build_pipeline.py <board> --debug-inject`. It sets
  `CONFIG_PM_DEBUG_FAULT_INJECTION` and builds into `build_<board>_inject`.
  Every other build forces the symbol off, even in a directory that once made a
  test image. **Never ship a test image**: the endpoint has no authentication.
- Use: `POST /api/debug/inject {"fault": "<name>", "duration_s": N}`
  (default 30 s, at most 600 s); `{"fault": "clear"}` disarms everything.
- The fault is folded in at the PMBus register level
  (`PMBusVRDriver::readRegister8/16`, registry in `core/fault_injection.*`). The
  chip driver's own STATUS decode, the transport counters and the hold policy
  run exactly as for the real fault. `vr_comm_lost` fails every transaction to
  every PMBus regulator without touching the bus, and skips the bus-reset ladder,
  so the touch controller and USB-PD sink on the same bus are not disturbed.

| Name | Effect |
|---|---|
| `vr_comm_lost` | every PMBus transaction fails (`ESP_ERR_TIMEOUT`) |
| `vr_pg_lost` | STATUS_WORD POWER_GOOD# |
| `vr_under_voltage` | STATUS_WORD VOUT + STATUS_VOUT VOUT_UV_FAULT |
| `vr_oc_warn` | STATUS_WORD IOUT + STATUS_IOUT IOUT_OC_WARNING |
| `vr_oc_fault` | STATUS_WORD IOUT + IOUT_OC_FAULT + STATUS_IOUT IOUT_OC_FAULT |
| `vr_input_uv_warn` | STATUS_WORD INPUT + STATUS_INPUT VIN_UV_WARNING |
| `vr_input_uv_fault` | STATUS_WORD INPUT + VIN_UV_FAULT + STATUS_INPUT VIN_UV_FAULT |
| `vr_input_ov` | STATUS_WORD INPUT + STATUS_INPUT VIN_OV_FAULT, and READ_VIN reads 20 V |
| `vr_enable_fail` | SiC450 `start()` fails as a power-good timeout, without turning the rail on |
| `asic_temp_invalid` | the ASIC temperature adapter reports no reading |
| `asic_freq_fail` | A3197 `setFrequency()` fails before touching the PLL |
| `asic_cmd_timeout` | every queued ASIC command times out without being sent |
| `asic_results_dropped` | every polled result is lost as a full queue would lose it |
| `thermal_stall` | parks `thermal_mon` between monitor cycles |
| `pd_soft_reset` | one USB-PD soft reset without re-selecting the PDO (contract drift) |

Four more switches, none a timed fault:
- `{"fault": "debug_boot_fail", "value": 1}` makes every following boot fail
  before the hash rail starts (safe mode), until it is set to 0 again; value 2
  fails the rail start (a degraded boot). Safe mode keeps the endpoint.
- `{"fault": "debug_panic"}` answers, then calls `abort()`: a genuine
  abnormal reset, for the boot-loop guard.
- `{"fault": "debug_factory_reset_failed"}` marks the last factory reset as not
  erased and restarts: the boot raises `system_factory_reset_failed`, whose
  remedy runs the factory reset again.
- `{"fault": "debug_peripheral_fail", "value": mask}` (persisted; 1 display,
  2 pixel_led, 4 physical_ui, 8 pixel_led_ui, 16 telemetry) fails those
  component types on the next boot.

`{"fault": "vr_current_limit_ma", "value": N}` is not a fault: it sets every
hash regulator's real over-current limit (0 = the board value) from the next
1 Hz pass, to provoke a real trip. The next re-arm replays the board config, so
a trip puts the board limit back by itself.

---

## Thermal

Holds are decided by one pure policy, `PMCore::PowerHoldPolicy`
(`components/core/power_hold_policy.*`, host-tested in
`test/test_power_hold_policy.cpp`), ticked by
`PowerSupervisor::updatePowerHold()` (`components/supervision/power_supervisor.cpp`)
at 1 Hz on `thermal_mon`. A hold closes the hash-power gate
(`MiningCoordinator::requestFaultHold()`, `HashGateReason::FAULT_HOLD`): hash
rails only, `vr_aux` stays on, and neither the network nor pool work can arm
it. Each cause (`HoldCause`) has its own resume rule and latch limit, below.
Boards without a gateable hash rail keep the legacy path: `stop()`, every VR
disabled, mining off until reboot (no board in `boards/` takes that path).

### Zone over shutdown threshold
- **Code**: `thermal_shutdown` (critical, latched, halts), then
  `thermal_shutdown_latched` once the restart limit is used up.
- **Detected**: `ThermalController::monitorCycle` (1 s) compares each zone
  with its `shutdown_temp_c`: default 95 °C, boards override it in YAML and
  users in NVS. A zone escalates to a hotter state only once two polls in a
  row read that hot (`components/thermal/zone_state_filter.*`); cooling is
  followed at once.
- **Reaction**:
  - `PowerSupervisor::onThermalShutdown()` raises the fault and requests the
    hold (`HoldCause::THERMAL`).
  - Resumes after at least 180 s held **and** 60 s with every zone at or below
    its warning − 10 °C (`ThermalController::allZonesBelowWarning`). A missing
    reading is never cool; a poll with no reading at all restarts the 60 s.
    The fault then clears and stays outstanding until dismissed.
  - The 4th trip within an hour latches: `thermal_shutdown_latched` replaces
    it and only "Restart mining" (or a reboot) ends it.
  - `startup_phase` reads `thermal_cooldown` during the hold, `mining_halted`
    once latched.
  - A trip with a real temperature holds even when the gate was already closed
    for the network, so a hot board does not re-arm when the network returns.
    A no-reading trip while gated is ignored (the ASIC zone has no readings
    then).
- **Remedy**: wait; "Restart mining" after a latch; reboot.
- **Pinned by**: `test/test_power_hold_policy.cpp`,
  `test/test_zone_state_filter.cpp`.

### Zone critical / warning
- **Code**: `thermal_critical` (error), `thermal_warning` (warning); both
  auto-clear, with the temperature as detail.
- **Detected**: `monitorCycle`. Defaults 85 °C and 75 °C, 3 °C hysteresis, two
  polls in a row to escalate.
- **Reaction**:
  - Fans go to max on CRITICAL. In a mining mode with a fan-speed cap
    (`max_fan_rpm`, pm_bitcube) the fan stays under that cap while every zone
    is NORMAL; WARNING lifts the cap and the PID may go to 100 %, and so does a
    poll with no reading. The cap returns 3 °C below the warning.
  - The governor steps frequency down 10 MHz every 5 s, to a floor of 60 % of
    base, and restores after 30 s clear. It counts monitor cycles; a cycle that
    holds the state (no reading yet, mutex timeout) repeats the last state and
    temperature, so the count does not pause.
- **Remedy**: improve airflow, or choose a lower mining mode.

### All temperature sensors invalid
- **Code**: `thermal_sensors_all_invalid` (critical, latched, halts).
- **Detected**: `monitorCycle` skips every sensor whose `isValid()` is false or
  whose reading is NaN; with none left it enters the "FAIL-SAFE" branch.
- **Reaction**:
  - Debounced: polls 1-4 with no reading only force max fan and log "No valid
    temperature reading (n/5)" (at boot the A3197 has no reading until mining
    first polls it). Those polls repeat the last state and temperature to the
    state callback (NORMAL with no temperature before the first reading), so
    PowerSupervisor's 1 Hz tick keeps running; the repeat is not a "no reading"
    report, so `thermal_warning`, `thermal_critical` and this fault stay as the
    last real report left them.
  - On the 5th consecutive poll: state CRITICAL, fans max, and the shutdown
    callback is called with `NAN` every cycle. Reported once, as this fault
    ("No temperature"); it does not also raise `thermal_shutdown`, which is for
    real heat only.
  - The hold has its own cause, `HoldCause::THERMAL_SENSORS`. It resumes once
    readings are back and every zone has been at or below warning − 10 °C for
    60 s, with no 180 s minimum. It **never latches** and does not count
    toward the overheat latch, so sensor drop-outs cannot stop mining for good.
    A real overheat seen while it holds still trips `thermal_shutdown`.
  - While hashing is held or gated, the ASIC zone's sensors count as offline:
    a no-reading trip is ignored and this fault is not raised (the rail is off,
    so there is no heat source).
- **Remedy**: wait; "Restart mining"; reboot.
- **Pinned by**: `power_hold_policy_tests::sensor_loss_*`.
- **Open**: no separate `SENSOR_FAULT` controller state (CRITICAL with a NaN
  temperature is already treated as "no reading" everywhere that matters, and
  a new `ThermalState` would touch the UI, the gateway and the governor); no
  blind cool-down for ASIC-only boards.

### Single sensor stops reporting
- **Code**: `thermal_sensor_failed` (warning, auto-clear; detail names the
  sensor).
- **Detected**:
  - TMP1075: one failed I²C read sets `sensor_valid_ = false`.
  - EMC2101: NaN for one cycle; a diode fault (0x7F) is a warning.
  - ASIC on-die adapter (`main/temp_sensor_adapters.cpp`): NaN before the
    first reading and after `stop()`; on A3197 the cache is −273 until the first
    read.
  - VR adapter: NaN on any PMBus read error.
- **Reaction**:
  - Every running sensor is re-read every poll whether or not `isValid()`, so
    the TMP1075 comes back after one bad read. A reading counts only if the
    sensor still reports itself valid afterwards, so an ASIC in ERROR cannot
    replay a cached value.
  - Health per sensor (`PMCore::SensorHealthPolicy`): WARMUP → FAILED after
    180 s without any reading; OK → DEGRADED → FAILED after 10 s without one;
    FAILED → OK as soon as it reads again; OFFLINE while its zone is expected to
    have no reading. The ASIC zone is offline whenever the chips are not
    hashing: held, gated, in a maintenance re-init, or without work (pool or
    network down, before the gate closes). The sensor is still read then: a
    reading is used, and only a missing one is offline. Coming back starts a
    fresh warm-up.
  - The A3197 keeps refreshing its temperature while it has no work: the
    command queue's idle refresh runs at the driver's 1 s cadence
    (`idleTemperatureRefreshIntervalMs()`). With the rail off its two PVT reads
    time out (100 ms each) and the sensor is offline. The current job is
    dispatched at the re-arm, so the chip does not idle until the pool's next
    job.
  - Any FAILED sensor raises the fault; it clears when none is. While every
    sensor is out, `thermal_sensors_all_invalid` reports it instead.
  - BM1370 and BM1373 register no ASIC sensor
    (`IAsicDriver::hasOnDieTemperatureSensor()` false: readout not implemented).
- **Remedy**: reboot if it does not come back on its own.
- **Pinned by**: `test/test_sensor_health_policy.cpp`.

### Thermal task stalls
- **Code**: `thermal_control_unavailable` (critical, latched, halts; detail
  `thermal_mon stalled`).
- **Detected**: a heartbeat. `ThermalController::getMonitorCycles()` counts
  completed monitor cycles, callbacks included;
  `PowerSupervisor::checkThermalMonLiveness()`, run by the stats task every
  30 s, compares it with the previous count. The first reading is only a
  baseline, so a slow start is not a stall.
- **Reaction**:
  - One stats cycle with no progress (30-60 s stalled): the fault plus a fault
    hold. Two (60-90 s): coordinated quiesce and `esp_restart()`.
  - The count moving again at the next stats check clears it, and the hold
    ends within a second unless a real hold still applies. Hashing stays off up
    to 30 s past the end of the stall, but the fault and the rail always
    agree. The fault stays latched until acknowledged.
- **Remedy**: reboot.
- **Pinned by**: `thermal_stall` injection.
- **Open**: no task-watchdog subscription. The 1 Hz loop runs PMBus and PD
  calls that may block for seconds, and panic-on-TWDT is off anyway.

### On-die thermal trip
- **Code**: `asic_thermal_trip`. **Reserved, never raised**: no driver reads a
  chip's own trip flag while mining, and `AsicStatus::OVERHEAT` is never set.
  The zone temperature path covers it.

## Fans

### Fan stalled
- **Code**: `fan_stalled` (error, auto-clear; detail names the fan),
  `fan_all_stalled` (critical, auto-clear, halts).
- **Detected**: EMC2101: stalled below 100 RPM while commanded, not present
  when the tach reads 0xFFFF. EMC2302 and PWM fans have equivalents.
- **Reaction** (`PowerSupervisor::updateFanStall()`):
  - Only fans that report present count. Any stalled for 5 s: `fan_stalled`.
  - All stalled for 5 s: `fan_all_stalled`, and the governor drops straight to
    its floor (60 % of base). Still all stalled 30 s later: fault hold
    (`HoldCause::FANS`).
  - Resumes as soon as one fan spins; never latches. No separate spin-up
    grace: the 5 s debounce covers it.
- **Remedy**: inspect the fan for a blockage or loose cable.
- **Pinned by**: `test/test_power_hold_policy.cpp`.

### Fan never detected
- **Code**: `fan_not_detected`. **Reserved, never raised**: a fan that never
  reports present is skipped by the stall check, not reported.

### Board without a tachometer
- **Boards**: none in `boards/`. `pm_bitcube` declares `tach_pin: GPIO39`; with a
  fan that has no tach output it reads 0 rpm, and since the stall check only
  trips on a tach that has produced pulses, it raises no fan fault either.
- **Reaction** (a board with `tach_pin: GPIO_NUM_NC`): `PWMFanDriver::isStalled()`
  is always false and `isPresent()` always true, so the board has **no
  fan-failure signal** and no fan faults. Protection relies entirely on the
  temperature path.

## Voltage regulator and power

`updatePowerHold()` reads `getFaults()` of every hash VR once a second
(`VRStatus::FAULTED` and the `VRFault` bits, decoded from STATUS_WORD on every
telemetry refresh by `updateFaultStatusLocked` in the TPS53679, TPS53647,
TPS546 and SiC450 drivers). Output faults are read only while the rail runs
(a disabled SiC450 counts its own 0 V as a fault); supply and communication
faults are tracked gated or not. The gate's enable callback clears the
regulator's latched faults before re-arming. A warning bit never makes a driver
FAULTED (`vrFlagsHaveFault`), because a FAULTED driver refuses `start()`.

### PMBus fault: over-voltage, over-current or over-temperature
- **Code**: `vr_over_voltage`, `vr_over_current`, `vr_over_temp` (critical,
  latched, halt; detail names the VR).
- **Detected**:
  - Over-voltage is the fault bit alone (STATUS_VOUT bit 7) in all four
    drivers; over-current is the fault bit alone (STATUS_IOUT bit 7) and trips
    with or without power-good.
  - Over-temperature and over-voltage count only together with power-good
    lost: the SiC450's OV warning latches on every voltage move. An OV bit seen
    while power-good holds is history: the pass logs "over-voltage latched with
    power-good held; cleared" and sends CLEAR_FAULTS (every A3197 reset makes
    the SiC450 latch a real OV fault and restart within ~13 ms).
- **Reaction**: a set bit raises the code and holds at once.
  - Over-temperature: resumes after 180 s and 60 s cool, like thermal; 2
    automatic restarts per hour, the 3rd trip latches.
  - Over-current and over-voltage: resume after 30 s; 1 automatic restart per
    24 h, the 2nd trip latches.
  - A latch ends with "Restart mining" or a reboot.
- **Remedy**: power-cycle; improve airflow over the regulator for over-temp;
  contact support if it repeats.
- **Pinned by**: `test/test_power_hold_policy.cpp`; `vr_oc_fault` injection.

### Over-current warning
- **Code**: `vr_over_current_warning` (warning, auto-clear).
- **Detected**: STATUS_IOUT bit 5, `VRFault::OVER_CURRENT_WARN` in all four
  PMBus drivers. The SiC450 programs IOUT_OC_WARN_LIMIT (0x4A) at 99 % of the
  fault limit (49.5 A on pm_bitcube, where turbo draws ~40 A).
- **Reaction**:
  - `updatePowerHold()` clears the latched bit once seen, so the next pass tells
    "still near the limit" from "was, once".
  - The governor backs off 10 MHz every 5 s while it is seen in 2 consecutive
    1 Hz samples, and unwinds as for thermal ("vr current" in the log). A single
    sample is a glitch: no back-off, no fault. The fault shows while it is
    sustained or while that back-off lasts. Never holds.
- **Remedy**: pick a lower mining mode if it keeps happening.
- **Pinned by**: `vr_oc_warn` injection.

### Under-voltage / power-good lost
- **Code**: `vr_under_voltage`, `vr_power_good_lost` (error, latched).
- **Detected**:
  - TPS53679 and SiC450 with a power-good GPIO (IO40 on every Bitcube):
    interrupt → task → `POWER_GOOD_LOST` and a status snapshot. Our own rail-off
    and the ramp back up are ignored (expected low from `disable()`/`enable()`
    until `waitForPowerGood()` succeeds). An injected `vr_pg_lost` on the
    SiC450 reads as a low pin and is handed to the monitor.
  - Every regulator, from the 1 Hz pass while the rail runs: POWER_GOOD_LOST or
    UNDER_VOLTAGE for 2 consecutive samples (POWER_GOOD_LOST: 10 with a
    power-good GPIO) with no OT / OV / OC bit set (a named cause is reported as
    itself). UNDER_VOLTAGE is the fault bit (STATUS_VOUT 0x10) only, in all
    four drivers; the UV warning can latch when a mode change lowers
    VOUT_COMMAND before the limits follow.
- **Reaction**:
  - With a power-good GPIO: when it returns, `requestPowerGoodRecoveryReset`
    resets and re-initialises the ASICs, with no fault. A hold or the gate
    switching the rail off meanwhile ends the wait without a reset (the re-arm
    does it). A rail that never comes back trips the generic check after 10
    samples.
  - Generic trip: the fault plus a `HoldCause::VR_POWER_GOOD` hold. The re-arm
    after 30 s re-initialises the chips, which is the recovery reset. The 4th
    trip in an hour latches.
- **Remedy**: check the power supply and cable; "Restart mining" after a latch.
- **Pinned by**: `test/test_power_hold_policy.cpp`; `vr_pg_lost` injection
  (3 s: one recovery reset, no fault; 15 s: the fault).
- **Open**: TPS53647 / TPS546 device-unverified.

### Input under-voltage / over-voltage / input power lost
- **Code**: `vr_input_under_voltage` (warning), `vr_input_power_lost`
  (critical, auto-clear, halts), `vr_input_over_voltage` (critical, latched,
  halts).
- **Detected**:
  - The SiC450 and TPS546 decode STATUS_INPUT into `VRFault::INPUT_UV_WARN` (bit 5),
    `INPUT_UV_FAULT` (bit 4, or bit 3 "off for low input") and `INPUT_OV`
    (bit 7). Supply bits never make the regulator FAULTED; they latch, so they
    are cleared once seen and the next sample is judged afresh.
  - `updatePowerHold()` also compares the live READ_VIN with
    min(regulator limit, negotiated PD voltage × 1.1), where the regulator
    limit is the tightest VIN_OV limit any regulator programmed
    (`PowerSupervisor::inputOverVoltageLimitV()`), or 13.0 V when none reports
    one. That catches a source that switched voltage behind the contract.
    READ_VIN is read whenever the regulator answers, even while the CML latch
    keeps COMMUNICATION set for 10 s after a drop-out.
  - The supply is checked gated or not.
- **Reaction**:
  - UV warning on 2 consecutive passes (the bit latches on a sub-second sag):
    the governor backs off ("input voltage"), and `vr_input_under_voltage`
    shows while seen or while that back-off lasts.
  - UV fault or over-voltage for 2 consecutive samples: `vr_input_power_lost`
    / `vr_input_over_voltage` and a `HoldCause::INPUT_POWER` hold, resuming
    after 30 s of good input, at least 30 s after the trip. It never latches:
    the cause is outside the miner.
  - For 30 s after a PD contract change (next entry), a high input is the
    drift, not `vr_input_over_voltage`.
  - Backup for sinks without a readable contract: while over-voltage holds and
    a contract exists, the configured PDO is re-selected at most every 30 s. A
    PDO select is a voltage step; VBUS stays up.
- **Remedy**: use the recommended adapter and cable; remove any USB meter or
  adapter in line.
- **Pinned by**: `vr_input_ov`, `vr_input_uv_warn` and `vr_input_uv_fault`
  injection.
- **Open**: the TPS53647 and TPS53679 do not decode STATUS_INPUT; the TPS546 decoding is
  device-unverified.

### USB-PD contract changed
- **Code**: `pd_contract_changed` (warning, auto-clear, halts while active).
- **Detected**: the source can renegotiate on its own, and the HUSB238A then
  answers with its factory default (the highest PDO up to 28 V), not the PDO
  selected over I²C at boot; under load the SiC450 drops off PMBus and the rail
  goes off within 5 s. HUSB238A register 0x67 (undocumented; bits 7:4 =
  contract voltage code, 0x30 = 12 V, 0x40 = 15 V) is read once the boot
  contract is confirmed and polled at 1 Hz (`IPowerDomain::checkContract()`);
  INT_N is not connected on the Bitcube. A mismatch is read again at once and
  counts only if the second read agrees.
- **Reaction**:
  - `HoldCause::PD_CONTRACT` and the fault hold at once, then `renegotiate()`
    for the boot contract, every 5 s while it differs. Resumes after 3 s with
    the contract back, the input in range and the regulator answering. No
    minimum hold, never latches.
  - For 30 s from that trip, regulator silence is not `vr_comm_lost` and the
    high input is not `vr_input_over_voltage`: both are the drift.
  - No fallback: never above the board yaml's voltage; a 12 V offer with less
    current than the boot contract is refused and the hold stays, retried
    every 5 s. More current than asked is accepted.
- **Remedy**: nothing; try another charger if it repeats.
- **Pinned by**: `pd_soft_reset` injection (work is dispatched again within
  about 10 s).

### VR communication failure
- **Code**: `vr_comm_lost` (error, auto-clear, halts).
- **Detected**: the PMBus transport retries 3 times (2/8/32 ms), then re-adds
  the device, then resets the I²C bus. The re-add counts as a recovery only if
  a register read works, not just an address probe. Every I²C bus is also
  cleared once at HAL init. Short gaps recover in the transport; the counters
  are in `mining.voltages[].bus.*` and the 30 s stats log.
- **Reaction**:
  - A regulator reporting COMMUNICATION for 10 consecutive 1 Hz samples raises
    the fault and holds (`HoldCause::VR_COMM`), gated or not, since the hold
    can only end once the regulator answers again.
  - Resumes after 10 s of answers, at least 30 s after the trip. The 4th trip
    in an hour latches.
  - A silent regulator takes its own temperature sensor with it and the hold
    stops the ASIC readings; a no-reading trip while held or gated is ignored,
    so no thermal fault stacks on top.
- **Remedy**: reboot.
- **Pinned by**: `vr_comm_lost` injection (no thermal fault stacks on top).

### Rail fails to enable or reach power-good
- **Code**: `vr_enable_failed` (error, latched, halts; detail: error and try
  number), `hash_rearm_failed` (critical, latched, halts).
- **Detected**: at boot, the driver's start (TPS53679, TPS53647, TPS546,
  SiC450 with a 5 s timeout and register dump, and `gpio_pgood`); at runtime,
  the hash-gate arm. Persisted voltage and DVFS changes are logged only.
- **Reaction**:
  - At boot, on a board with a gateable hash rail, a **degraded boot**
    (`degradeHashBoot()` in `main/system_init.cpp`): `vr_enable_failed`
    (detail `boot vr_start: <err>`), the chips stopped, the rail gated, and the
    boot goes on with fans, UI, network and web. The coordinator's first arm is
    the boot bring-up: rail start, chip init, the persisted frequency (handed
    over with `setIntendedFrequency()`). A regulator whose start failed counts
    as off even when it cannot be told so (a hung PMBus). Boards without a
    gate: `systemInit` fails into safe mode.
  - Before any arm the regulator's latched faults are cleared, including on a
    gateable regulator that is still FAULTED while it believes it is enabled
    (otherwise the SiC450 counts the 0 V of its own disabled output as
    under-voltage, refuses `start()`, and the rail never comes back).
  - A failed arm raises `vr_enable_failed`. Retries back off: 5 s, 30 s, then
    120 s. The 4th consecutive failure latches `hash_rearm_failed` and stops
    retrying until "Restart mining" (`restartAsicRecovery`), which also clears
    and dismisses both.
- **Remedy**: "Restart mining"; reboot if it repeats.
- **Pinned by**: `debug_boot_fail` 2 (boot); `vr_enable_fail` injection.

### USB-PD negotiation fails
- **Code**: `pd_negotiation_failed` (critical, auto-clear, halts; detail:
  error and stage).
- **Detected**: `husb238a_driver` `requestPower`. It waits up to 3.2 s for the
  source's capabilities and sends nothing before them. When none come, it gives
  up with no PD reset: a soft reset into a silent source escalates to a hard
  reset, which drops VBUS, this board's only supply. When the offer is visible
  but lacks the requested voltage or current, it fails fast, also with no
  reset. When an offered contract does not hold, it retries with **soft**
  resets. The one hard reset: the sink was found disabled on a boot that was
  not a power-up (a blank board flashed while powered) and the
  source stays silent. The source cycles VBUS and the board reboots from
  power-up, which negotiates normally.
- **Reaction**:
  - A supply without USB-PD is not a failure: when the sink saw no source PDO
    at all and READ_VIN is within 10 % of the requested contract voltage,
    `PowerSupervisor::acceptSupplyWithoutPd()` lets the board run normally (no
    fault, hold or boot gate). It is checked after Phase 4c, when READ_VIN is
    first readable, and on every supervisor pass while the failure stands.
  - Otherwise not fatal either. `systemInit()` records the failure after
    Phase 4c and raises the fault. The boot continues on whatever the source
    supplies, and hash power is gated at boot. Network, web, OTA and the
    display stay up.
  - `updatePdContract()` holds with `INPUT_POWER` and retries
    `IPowerDomain::renegotiate()` 3 times, 30 s apart. On success the hold ends
    after 30 s of good input and the normal re-arm brings hashing up. After the
    third failure, hashing stays off until reboot.
- **Remedy**: use a charger that offers the voltage, or a supply without PD at
  that voltage, then reboot.
- **Pinned by**: a device check with a charger that cannot give the requested
  voltage (reachable, gated, fault shown, three retries, then held).

### Power-budget throttling
- **Code**: `power_budget_throttled` (warning, auto-clear).
- **Detected**: the frequency governor (`PMCore::FrequencyGovernor`), stepped by
  `PowerSupervisor::governorStep()`. It acts on the median of the last 5
  READ_PIN readings (1 Hz) and backs off only when that median is over 100 %
  of the PD contract. The back-off aims at 95 %, skips the settle interval,
  and clears the readings after every step.
- **Reaction**: frequency is reduced and restored automatically; the fault
  shows while the governor's current back-off was taken for the USB-PD budget.
  A PD back-off unwinds when the draw projected one 10 MHz step up stays under
  95 % of the contract, any other back-off when it stays under 100 %.
- **Remedy**: use a stronger supply for full speed.

### Mode change while throttled
- **Detected**: the governor remembers what it last set. A live clock more
  than one step (10 MHz) away from it was moved by someone else (a mode change
  from the API or a UI, a manual frequency).
- **Reaction**: the back-off is dropped and the new clock becomes the base.
  Detected on the thermal task rather than signalled by the gateway, so no NVS
  read lands on `thermal_mon`.

## ASIC

One pure policy, `PMCore::AsicHealthPolicy`
(`components/core/asic_health_policy.{h,cpp}`, host-tested in
`test/test_asic_health_policy.cpp`), watches the hash engines and decides every
recovery step. How it is wired:

- **Tick:** `MiningCoordinator::runAsicHealthStep` every 5 s on `mine_results`,
  through `AsicHealthMonitor` (`components/mining/asic_health_monitor.{h,cpp}`,
  host-tested in `test/test_asic_health_monitor.cpp`), which reads the chain and
  writes the faults and the boot record. It passes the raw hashrate (not the
  post-maintenance hold), the nominal hashrate and a count of nonces whose hash
  checked out on the host (difficulty >= 1, whatever the pool target).
- **Nominal:** `IAsicDriver::getNominalHashrate()`: small cores × running MHz
  × chips (BM1370, BM1373, A3197). It is 0 where the board declares no
  `small_core_count`, and the low-hashrate check is then off.
- **Grace:** nothing is judged for 300 s after any arm (boot, hash gate,
  maintenance, PGOOD recovery, a recovery step), or while not mining (no work,
  gated, maintenance running).
- **Actions:** the re-inits run through `performPeriodicMaintenance` under the
  usual heavy-path claim (`MaintenanceState`). With no DVFS callbacks, the rail
  cycle uses the hash-gate callbacks. L3's reboot is requested by the poll task
  and done by the stats task (it cannot quiesce itself): coordinated quiesce,
  then `esp_restart()`, within 30 s. L4 is a gate hold of its own
  (`FAULT_HOLD` reason), separate from the thermal/VR/fan hold, which
  `updatePowerHold()` releases every second.
- **Reboot count:** an RTC field in the boot record (`recovery_reboots`). It
  clears after 6 h of healthy mining or on "Restart mining"; a power-on zeroes
  it.
- **Rail cycles and the A3197:** a chain whose chips have no reset pin
  (`hasHardwareReset()` false: the A3197 on pm_bitcube) cycles the rail on
  every re-init (L1, PGOOD recovery and Restart mining included), because
  stopping it on a live rail trips the regulator's OV protection. Every
  quiesce turns the rail off before it stops the chips; at boot the A3197's
  MODE pin is parked in config before the rail comes up; the SiC450 keeps its
  rail off at least 2 s before turning it back on. `configureDefaults()` resets
  the driver's TARGET and VERSION-lane write caches whenever it initialises
  the chip, so a chip back at its power-on values is fully rewritten (stale
  caches would leave it at a fraction of its rate).

### No chips found / chip count mismatch
- **Code**: `asic_no_chips` (critical, latched, halts),
  `asic_chip_count_mismatch` (error, latched; detail `asic0: 3 of 4 chips`).
- **Detected**: driver enumeration in BM1370, BM1373 (3 detect attempts)
  and A3197 (30 attempts). A shortfall is reported after every
  successful `initialize()` by `reportChipCountShortfall()`; the driver
  continues with the board count.
- **Reaction**:
  - No chips at boot (gated boards): a degraded boot. `asic_no_chips` (detail
    `boot asic_init: <err>` or `boot asic_start: <err>`), the rail switched
    off, and the bring-up handed to the coordinator's arm; a clean arm clears
    the fault, and if the rail comes up but the chips do not hash, the recovery
    ladder takes over. A rail that will not switch off still ends the boot in
    safe mode, as do boards without a gate.
  - No chips during a maintenance or recovery re-init: that re-init fails,
    which raises `asic_maintenance_failed` and walks its path below.
  - No chips during a hash-gate re-arm: retried every 5 s, log only.
  - Fewer chips than the board declares, at boot or in any re-init:
    `asic_chip_count_mismatch`. It latches; a later full count does not clear
    it. Only multi-chip boards can see it: on a one-chip board a missing chip
    is `asic_no_chips`.
- **Remedy**: power-cycle; contact support if it repeats.

### PLL / frequency failure
- **Code**: `asic_frequency_set_failed` (error, auto-clear; detail: MHz,
  error, try n). `asic_pll_lock_failed` is **reserved, never raised**: the
  A3197's PLLCNT1 check is a sanity log in the vendor sequence, and what a real
  lock failure reads like there is unknown.
- **Detected**: at boot, a BM13xx or A3197 PLL failure is fatal;
  `chips[].pll_match` is in the API,
  and a chain left slow by a bad clock is caught by the hashrate watchdog. At
  runtime `MiningCoordinator::adjustFrequency()` wraps the change
  (`applyFrequencyChange()`).
- **Reaction**: a failure raises the fault and the next success clears it. 3
  failures in a row request an L1 re-init, run by the next health tick while
  mining, outside the hashrate window, under the maintenance claim. A change
  refused because the rail is gated or maintenance is running does not count.
- **Remedy**: pick the mining mode again, or reboot.
- **Pinned by**: `asic_freq_fail` injection.

### Hashrate collapse / no nonces
- **Code**: `asic_no_nonces` (error, auto-clear), `asic_hashrate_degraded`
  (warning, auto-clear; detail `<measured> of <nominal> GH/s`),
  `asic_recovery_exhausted` (critical, latched, halts).
- **Detected**, over a 10 min window of mining after the grace:
  - no new verified nonce: `asic_no_nonces`. The chips report nonces only at
    the hit difficulty, which follows the pool, so the silence is judged only
    once 10 nonces were expected at that difficulty and the nominal (else
    measured) hashrate; until then it carries over to the next window. At a
    pool difficulty of a few thousand that is one window; on OCEAN (262,144) at
    540 GH/s it is about 5.8 h. The degraded check still runs every window;
  - mean hashrate below 70 % of nominal: `asic_hashrate_degraded`;
  - a healthy window clears both.
- **Detected sooner on the A3197**, by its own hash counters: work out and no
  passing hash for 30 s (`IAsicDriver::hasStoppedHashing()`), whether the chip is
  silent or returns only failed hashes. It is re-initialised at once, at most 3
  times in a row (each within 90 s of the last), then left to the ladder. No fault
  is raised; `/api/status` `mining.chip_restarts` counts them. A unit where it
  climbs has a faulty chip.
- **Reaction**: one rung of the ladder per bad window, each followed by its own
  grace and window (about 15 min per rung); the log reads
  `ASIC recovery L<n>: ...`:
  - L1: re-init with the rail left on (a rail cycle on chips without a reset
    pin, see above);
  - L2: re-init with a rail cycle. BM1373 starts here
    (`softResetRecoversDegradedState()` false): its 350 MHz low-rate state
    survives anything short of a power cycle;
  - L3: reboot;
  - L4, instead of L3 once 2 recovery reboots happened without 6 h of stable
    mining between them: hashing held, latched `asic_recovery_exhausted`.
    Only "Restart mining" or a reboot ends it.
  - 30 min healthy resets the ladder to L1.
- **Remedy**: wait; "Restart mining" after a latch; reboot.
- **Pinned by**: `test/test_asic_health_policy.cpp`,
  `test/test_asic_health_monitor.cpp`.
- **Open**: the ladder is host-tested only; it has not been forced on a device.

### Hardware / framing errors
- **Code**: `asic_hw_error_rate_high` (warning, auto-clear).
- **Detected**:
  - BM1370 counts UART framing and preamble errors in
    `AsicStats.hardware_errors` (it has no receive CRC check). A3197 counts
    dispatch failures, a full result buffer, short FIFO reads and protocol soft
    resets. BM13xx `ERROR_COUNT` deltas feed `chips[].quality` and `error_pct`.
  - The 5 s health tick sums every driver's counter (one `getStatistics()` per
    ASIC per tick) and caches it; `mining.hardware_errors`,
    `mining.hardware_error_pct` and, on single-ASIC boards,
    `asics[].stats.hardware_errors` read the cache, so a status poll costs no
    UART work.
- **Reaction**: `AsicHealthPolicy` judges errors / (errors + verified nonces)
  over 60 s windows of mining after the grace, with at least 20 events. It
  raises above 5 % and clears below 2 %. Report only: no ladder step. A
  counter that drops (driver re-init) counts as zero for that window.
- **Remedy**: pick a lower mode or improve cooling.
- **Open**: the A3197's CRC and preamble resyncs are not counted. They happen
  in the register-read path one shifted byte at a time, so naive counting
  would multiply one glitch.

### Maintenance or recovery re-init fails
- **Code**: `asic_maintenance_failed` (error, latched; detail names the step
  and the error).
- **Detected**: the result of `performPeriodicMaintenance` (stop → VR off →
  reset → VR on → init → start) after periodic maintenance, a PGOOD recovery
  or a recovery step. An ASIC driver declares periodic maintenance in its
  manifest (`periodic_reset_required`); it is off for BM1370, BM1373 and A3197.
- **Reaction**: the fault is raised and a re-init with a rail cycle is retried
  after 30 s; the 3rd failure in a row goes to L3 (or L4, as above). A success
  resets the count; the fault stays until dismissed.
- **Remedy**: "Restart mining".

### Command queue timeout / dropped results
- **Code**: `asic_command_timeouts` (error, auto-clear), `asic_results_dropped`
  (warning, auto-clear; detail: total since boot).
- **Detected**: `AsicCommandQueue` counts command timeouts (5 s; total and
  consecutive, a completed command resets the run) and dropped results (result
  queue full, logged as W "share dropped"), exposed through
  `IAsicDriver::getTransportHealth()`.
- **Reaction**, every 5 s health tick: 5 consecutive timeouts →
  `asic_command_timeouts` and one L1 re-init request, cleared on the next
  completed command; any new drop → `asic_results_dropped`, cleared after 60 s
  without one.
- **Remedy**: "Restart mining"; reboot if it repeats.
- **Pinned by**: `asic_cmd_timeout` and `asic_results_dropped` injection.
- **Open**: no retry of idempotent reads (a timed-out caller cannot tell whether
  the processor task is still running its command, so a retry could stack
  commands on a stuck chain); no automatic difficulty step-up on a drop (the
  hit-difficulty backpressure on result-queue occupancy is the mechanism, and
  changing difficulty discards spdlog windows; it wants a measured case first).

### Result polling task stalls
- **Code**: `system_task_stalled` (error, auto-clear; detail `mine_results`).
- **Detected**: `checkPollingLiveness` from the stats task. The task watchdog
  (5 s) only logs; panic is off.
- **Reaction**: the first stall report (60 s) raises the fault; recovery clears
  it; 300 s restarts (`esp_restart()`). Being auto-clear, it shows only while
  it lasts, and `flt_last` does not keep it across the restart.
- **Remedy**: none needed; the miner restarts itself.

## Boot and system

### Required component fails to initialise or start
- **Code**: `system_boot_failed` (critical, latched, not acknowledgeable),
  `system_safe_mode` (critical, boot-scoped); the detail names the stage
  (`s_boot_stage`: config, hal, power_domain, create_components, vr_aux,
  vr_asic, the type being brought up, boot_loop_guard) and the error.
- **Detected**: `ComponentRegistry` init or start returns an error, and
  `systemInit()` returns early. Examples: NVS (other than NO_FREE_PAGES or
  NEW_VERSION), HAL, Wi-Fi, httpd, `stratum_ctl`, VR, ASIC, thermal, telemetry.
  A failed hash bring-up on a gated board is a degraded boot instead (see
  "Rail fails to enable" and "No chips found"); a failed USB-PD negotiation is
  not a failed boot.
- **Reaction**: **safe mode** (`PMMain::enterSafeMode()`, called by `main.cpp`
  on a failed `systemInit()`).
  - It raises both faults and disables every gateable hash rail, best effort.
  - It initialises and starts Wi-Fi, the gateway and the web server, each only
    if not already running. Status, faults, OTA, reboot and factory reset are
    reachable. Hashing stays off.
  - No system tasks are created, so a pending OTA image is never confirmed from
    a failed boot (see "OTA image rolled back").
  - A failure before the components exist (config, HAL) still ends in the old
    wait loop.
- **Remedy**: reboot; if it repeats, reinstall the firmware.
- **Pinned by**: `debug_boot_fail` on a test image.
- **Open**:
  - No thermal control before hash bring-up. Both Bitcube sensors read nothing
    until the rail and mining are up, so the all-invalid fail-safe would hold
    every boot for 180 s; it needs a boot warm-up rule first. The rail is up
    for about 7 s with no control, while the chips have no pool work.
  - Fans are not driven to max in safe mode (the rails are off).

### Boot loop / crash / brownout
- **Code**: `system_crash_reset` (warning, boot-scoped),
  `system_brownout_reset` (error, boot-scoped), both with the reason and the
  streak as detail; `system_boot_loop` (critical, latched, halts).
- **Detected**: `PMCore::bootRecordBegin()`, first thing in `app_main`, reads
  `esp_reset_reason()`. The RTC record counts consecutive abnormal resets; a
  normal or software reset, or 120 s of uptime, marks the boot stable and
  resets the count.
- **Reaction**:
  - Panic, watchdog or CPU lock-up raises `system_crash_reset`; brownout or
    power glitch raises `system_brownout_reset`. `status.system.reset_reason`,
    `consecutive_abnormal_resets` and `boot_count` show them.
  - **Boot-loop guard** in `systemInit()`, after the components are created
    and before any hash rail comes up: 3 or more abnormal resets in a row raise
    `system_boot_loop` and hold hashing (gated at boot, `updatePowerHold()`
    keeps a fault hold); 5 or more go to safe mode (stage `boot_loop_guard`).
- **Remedy**: "Restart mining" ends the boot-loop hold; update the firmware if
  crashes repeat; use the recommended adapter for brownouts.
- **Pinned by**: `debug_panic` on a test image (3 panics in a row: gated;
  5: safe mode).

### Optional peripheral fails
- **Code**: `display_init_failed` (warning), `led_init_failed` (info),
  `touch_init_failed` (warning), `peripheral_init_failed` (warning; detail
  `type/name: error`). All boot-scoped.
- **Detected**: `bringUpOptionalType()` (`components/boot/optional_bringup.cpp`) initialises
  and starts `display`, `pixel_led`, `physical_ui`, `pixel_led_ui` and
  `telemetry` (the TCP log mirror); `runOptionalPhase()` does the same in two
  steps for buttons (`physical_ui_input`) and touch panels (`touch_input`).
- **Reaction**: every optional part is non-fatal.
  - A failed component raises `display_init_failed` (display),
    `led_init_failed` (pixel_led) or `peripheral_init_failed` (the rest), is
    left down, and the boot carries on. A failed button or touch `configure()`
    raises `touch_init_failed` or `peripheral_init_failed` and skips that
    input. With several failures the detail names the last one; the log names
    each.
  - A UI is only started over a running output: no display, no `physical_ui`;
    no LED string, no `pixel_led_ui`. The self-test skips a display that is not
    running. GPIO0 and the API action still open the setup hotspot.
- **Remedy**: mining continues; check the cable, reboot to retry.
- **Pinned by**: `debug_peripheral_fail` on a test image (mining goes on with
  every optional part failed).

### Low internal memory
- **Code**: `system_low_internal_memory` (warning, auto-clear).
- **Detected**: the stats task compares internal free heap with
  `PMHelpers::kInternalHeapWarnBytes` (10,240 B); `system.internal_free_min`
  is exposed.
- **Reaction**: raised below 10,240 B, cleared above 12,288 B. A failed
  allocation returns `ESP_ERR_NO_MEM`, fatal at init and varying at runtime;
  SoftAP provisioning is the tight case.
- **Remedy**: reboot if the web page or display misbehaves.

### NVS
- **Code**: `system_nvs_error` (error, latched; detail: key and error).
- **Detected**: `ConfigManager::init`: NO_FREE_PAGES or NEW_VERSION are erased
  and retried, which covers the usual causes; anything else is fatal. An
  oversized string falls back to the default; an integer read error leaves the
  value unchanged. A failed save returns "Failed to persist configuration" to
  the API.
- **Reaction**: a failed save through the API raises the fault; the next
  successful save clears it. An init failure enters safe mode, but it is the
  first boot stage: no component exists yet, so safe mode has no Wi-Fi or web
  ("no wifi component") and the board waits for a reboot with hash power never
  enabled. Wi-Fi needs NVS for its credentials, so there is no network to
  offer here (accepted).
- **Remedy**: try again; reboot if it repeats; reflash over USB if init fails.

### Self-test fails
- **Code**: `self_test_failed` (error, boot-scoped; detail names the first
  failed check).
- **Detected**: `main/self_test.cpp`, run once when `system.self_test` is set,
  before the UI task and the coordinator start, after thermal, on its own
  PSRAM-stack task.
- **Reaction**: log plus a 3 s red or green screen, and the fault. Boot
  continues.
- **Remedy**: see the detail and the log.
- **Pinned by**: `test/test_system_integration.py` (task placement).

## Wi-Fi and provisioning

One pure policy, `PMWifi::WifiRecoveryPolicy`
(`components/wifi/wifi_recovery_policy.{h,cpp}`, host-tested in
`test/test_wifi_recovery_policy.cpp`, which pins every rule below), decides
every retry, fallback, revert and hotspot timer. How it is wired:

- **Inputs:** `WiFiManager` feeds it disconnect reasons, association, IP events
  and hotspot changes.
- **Actions:** `WiFiManager` runs the action it returns on the reconnect timer.
- **Faults:** `WiFiManager` publishes its fault state to the registry.
- **Tick:** a 1 s supervision timer drives the deadlines: DHCP, the hotspot's
  retries and its timers, and recording that new credentials work.
- **Remedies:**
  - **Reconnect Wi-Fi** (`POST /api/actions {"action":"reconnect_wifi"}`): clears the counters and tries the saved network now. From
    the setup hotspot it tries the stored credentials. An on-request hotspot
    closes first.
  - **Wi-Fi setup** (`{"action":"wifi_setup"}`, the 3 s button press): opens the setup hotspot, **even while online**. The station
    leaves its network while the hotspot is up, and the reply leaves 1.5 s
    before that.
- **What the user sees** (`status.wifi`):
  - `ssid` (online or not) and `credentials_verified`;
  - `last_disconnect_reason` / `last_disconnect_code` (null since the last join);
  - `outage_count`: times the miner went offline since boot (a disconnect, a
    lost lease or a roam that failed, not its own leave), and `last_outage_reason` /
    `last_outage_code` for the last one (null after a lost lease or a roam that got no address). A rejoin
    keeps these, unlike `reconnect_count` and the two above.
  - `bssid` and `channel` of the access point while online; `roam_count`
    (since boot) and `last_roam` (`by`: `signal` / `access_point`, `from`,
    `from_rssi`, `to`, `to_rssi`), see "Roaming". `to` is null until the
    station has joined; `to_rssi` is null until that access point has confirmed
    the address, and stays null when it never does.
  - `provisioning_reason`: `no_credentials` / `auth_failed` /
    `security_mismatch` / `unverified_failed` / `on_request`, or null;
  - `setup_hotspot`: `active`, `on_request`, `clients`, `closes_in_s`.

### Verified credentials
- **Keys:** `wifi_unverif` (u8), `wifi_prev_ssid` and `wifi_prev_pass`, managed
  by `components/wifi/wifi_credential_store.{h,cpp}`.
- **Saved from the web in station mode:** saved at once but unverified. The set
  they replace is kept as the previous one, but only if it had worked.
- **Saved over BLE:** the same, through the same store. They are used after the
  BLE RESTART.
- **Typed into the setup portal:** kept in RAM only. They are saved, verified,
  only after the portal's test join with them gets an address. A failed test, or
  closing the hotspot, puts back what is saved.
- **Becoming verified:** the first address on unverified credentials marks them
  verified and drops the previous set. The supervision tick does the NVS write,
  so it never happens on the event task.
- **Upgrades:** an absent `wifi_unverif` key means verified. A unit updated from
  older firmware keeps the "retry forever" rule for the network it already uses.

### No SSID configured
- **Code**: `wifi_provisioning_active` (info, auto-clear; detail says why the
  hotspot is up). Raised and cleared by `WiFiManager` with the hotspot itself.
- **Reaction**: the provisioning SoftAP `Bitcube-XXXXXX` (`PMMiner-XXXXXX` on
  non-Bitcube boards) opens (open network, channel 1, up to 4 clients). No
  captive portal: the phone opens the page from a QR code on the miner's screen or
  the typed address. BLE setup advertises 5 s after the AP comes up.
- **Remedy**: join the AP and open `http://192.168.4.1/config`, or use a BLE
  provisioning app.

### Saved network not visible / out of range
- **Code**: `wifi_ssid_not_found` (error, auto-clear; detail: the SSID),
  `wifi_credentials_reverted` (warning, latched; detail: the SSID that never
  worked).
- **Detected**: disconnect reasons NO_AP_FOUND, NO_AP_FOUND_IN_RSSI_THRESHOLD,
  BEACON_TIMEOUT and TIMEOUT.
- **Reaction**:
  - Verified credentials: retried forever, 1 s doubling to 30 s. An outage
    never opens the open hotspot: anyone nearby could then change the settings.
  - Unverified credentials: the 4th failure of any kind reverts to the
    previous set and raises `wifi_credentials_reverted`. With no previous set
    it opens the setup hotspot (`unverified_failed`), which retries the stored
    credentials every 120 s.
  - The fault is reported from the 2nd consecutive failure and clears on the
    next address.
- **Remedy**: fix the router, Reconnect Wi-Fi, or open the setup hotspot (the
  3 s button, or the API action while still online).

### Wrong password / handshake timeout
- **Code**: `wifi_auth_failed` (error, auto-clear; detail: the SSID).
- **Detected**: AUTH_FAIL, 4WAY_HANDSHAKE_TIMEOUT, HANDSHAKE_TIMEOUT and
  ASSOC_FAIL. With `failure_retry_cnt` the driver reports only the last
  attempt's reason, and after a failed 4-way handshake some access points
  (RouterOS) refuse the next association, so a wrong password arrives as
  ASSOC_FAIL.
- **Reaction**:
  - Verified credentials: 3 retries with backoff, then the setup hotspot
    (`auth_failed`).
  - From the hotspot, while no phone is joined and no BLE central is connected,
    the stored credentials are retried every 120 s in APSTA, so a router that
    rebooted slowly or had its password changed back reconnects by itself.
  - Unverified credentials: the 4-failure revert rule above instead.
- **Remedy**: enter the right password in the portal, or Reconnect Wi-Fi.

### Security mismatch
- **Code**: `wifi_security_mismatch` (error, auto-clear).
- **Detected**: NO_AP_FOUND_W_COMPATIBLE_SECURITY,
  NO_AP_FOUND_IN_AUTHMODE_THRESHOLD.
- **Reaction**: one full station reconfigure, then the setup hotspot
  (`security_mismatch`) with the same 120 s retries. Unverified credentials
  follow the 4-failure rule. A password forces at least WPA2.
- **Remedy**: check the router's security setting.

### Unknown disconnect reasons and stack restart
- **Code**: `wifi_stack_failed` (error, auto-clear).
- **Detected**: 3 unexplained disconnects in a row. The leave we cause
  ourselves (`connectToConfiguredNetwork` disconnecting before a new join, a
  DHCP rejoin, a roam, the stack restart's own leave) is announced to the
  policy and not counted. ROAMING and BSS_TRANSITION_DISASSOC are not counted
  either and do not reconnect at once (see "Roaming"). A failed `esp_wifi_connect()` (or
  reconfigure) in a timer action counts as an unexplained failure and is
  re-armed with backoff; `ESP_ERR_WIFI_CONN` (a join already under way) is not
  a failure.
- **Reaction**: the Wi-Fi stack restarts after 2 s. If `esp_wifi_start` fails,
  the state is ERROR and the fault is raised. It is retried 3 times 10 s
  apart, then the device reboots after the coordinated quiesce.
- **Remedy**: reboot.

### DHCP never completes / IP lost
- **Code**: `wifi_dhcp_timeout` (warning, auto-clear).
- **Detected**: associated without an address for 30 s (10 s after a roam), or
  `IP_EVENT_STA_LOST_IP` (lease gone while still associated), which publishes
  network DOWN and restarts the same 30 s deadline.
- **Reaction**: the fault is raised, the access point goes on the avoid list
  (see "Roaming"), then the station scans, leaves and joins the strongest access
  point that is not on it, so DHCP starts over. It counts towards a stack restart, and towards the
  4-failure rule for unverified credentials. It clears on the next address.
- **Remedy**: check the router's DHCP settings; Reconnect Wi-Fi.

### Roaming (two or more access points on one network)
- **Code**: none; a roam is not a fault. Counted in `status.wifi.roam_count`,
  described in `last_roam`, logged with both access points' BSSID and signal.
- **Detected**:
  - **Weak link** (`WifiRoamPolicy`): the mean of the last 10 one-second signal
    samples is below -67 dBm. The station scans; when the network's strongest
    access point is another one at least 10 dB above that mean, it leaves and
    joins that one by BSSID and channel, without backoff (`by: signal`). A scan
    that found nothing better is not repeated for 5 min.
  - **Access point request** (802.11k/v): the supplicant answers radio
    measurements and follows BSS transition requests by itself; its disconnect
    (reason 12, `BSS_TRANSITION_DISASSOC`) is `by: access_point`.
- **Reaction**:
  - The address and every open socket survive a roam of either kind, so the pool
    session goes on (`sta_address_hold`). ESP-IDF's station handlers would clear
    the address on the disconnect; the linker's `--wrap` puts ours in front of
    them. The link stays up between the access points, because a write on a link
    that is down fails with "no route" and its owner closes the socket. After the
    join the link goes down and up in one step, which makes lwIP ask for the same
    lease again and announce the station to the new access point.
  - A roam that keeps its address is not an outage (`outage_count` stays) and does
    not count towards a stack restart. If the new access point hands out another
    address, the sockets are lost and the pool reconnects.
  - A roam that does not get its address confirmed within 10 s, or does not
    associate, is one outage: the address is released, the network goes DOWN, and
    the station joins the next strongest access point of the same scan.
  - **Avoid list**: an access point that gave no address is not joined for 30 min
    (4 entries, the oldest makes room). With every access point on the list, or no
    scan younger than 30 s, the station joins the strongest. Reconnect Wi-Fi and
    new credentials clear the list.
  - After a roam of either kind there is no new attempt for 1 min, so two
    access points of similar signal do not trade the miner back and forth.
  - A join that has not associated within 15 s gets a plain connect (the policy's
    safety net).
- **Remedy**: none needed. A miner that keeps roaming has two access points of
  similar, weak signal: move it or the access points. `to_rssi` null with a new
  outage: the access point in `to` gives no address, check that it is bridged to
  the network's DHCP server.
- **Pinned by**: `test/test_wifi_roam_policy.cpp`,
  `test/test_wifi_recovery_policy.cpp`, `test/test_wifi_disconnect.cpp`, static
  `test_a_roam_keeps_the_address_and_joins_its_target`.

### Offline for a minute, no better reason
- **Code**: `wifi_disconnected` (warning, auto-clear; detail: the last
  disconnect reason).
- **Reaction**: raised after 60 s without an address when none of the more
  specific Wi-Fi faults applies, and not while the setup hotspot is up. It
  clears on the next address.
- **Remedy**: check the router if it does not come back; Reconnect Wi-Fi.

### On-request setup hotspot
- **What it is**: the hotspot the user opens: a 3 s press of the GPIO0 button,
  online or offline, or the `wifi_setup` action while online.
- **Reaction**:
  - Closes on a second 3 s press, a portal test that
    succeeds, Reconnect Wi-Fi, 10 min with no phone joined, or 30 min in total.
    The timers live in the policy, so they hold on every board; the log names
    which timer fired.
  - Closing goes back to the saved network. Credentials typed into the portal
    but never shown to work are dropped.
  - Requests are not lost: every write of the pending timer action holds the
    lock, and a pending open/close is never overwritten by a retry or cleared by
    an association.
  - A SoftAP that fails to start is counted (`getSetupHotspotOpenFailures`);
    the miner stays on, or goes back to, its network.
  - Reported in `status.wifi.setup_hotspot` (`active`, `on_request`,
    `clients`, `closes_in_s`).

### BLE setup
- **Reaction**:
  - Starts 5 s after the provisioning AP comes up, and stops on the first IP.
    If NimBLE init fails, BLE is disabled for the rest of that boot.
  - APPLY validates every field before writing. Status strings are
    `ERROR_INVALID_*`, `ERROR_PERSIST_FAILED` and `APPLIED_RESTART_REQUIRED`.
    Wi-Fi credentials from BLE are saved unverified; RESTART reboots.
  - A connected central counts as someone using the hotspot: the 120 s retries
    wait for it. While anyone is on the hotspot, BLE does not advertise and
    drops a connected app: one person sets the miner up at a time.
  - The GATT contract is external and must not change.
  - BLE comes up for every setup hotspot, including a fallback or an
    on-request one on a miner that was online: the hotspot stops the services
    that need internet (`timezone_svc`), and BLE waits for their memory. If the radio still fails to start, BLE stays off
    until that hotspot closes and the portal still works.

### mDNS
- **Reaction**:
  - Init or hostname failure: a warning, and mDNS stays off.
  - Name conflict: the newcomer renames to `<name>-2`, whatever the IP order,
    and the owner defends the name (RFC 6762 §8.1, patched in the vendored
    copy, `components/vendor/mdns/VENDORED.md`). The name that resolves is
    shown in `wifi.mdns_hostname`.
  - Modem sleep drops multicast, so power save is off while mDNS runs. It is
    back on (MIN_MODEM) only while the setup BLE radio is up, because
    coexistence needs it.

## Pool

One owner, the **pool supervisor**, decides every connect, retry, failover and
switch-back:

- **Where**:
  - The policy is a pure state machine, `PMPool::PoolSupervisor`
    (`components/pool/pool_supervisor.{h,cpp}`), host-tested in
    `test/test_pool_supervisor.cpp`; every rule below has a test there.
  - The `stratum_ctl` task runs it (`PoolController::step()` in
    `components/pool/pool_controller.cpp`). It wakes on event bits (network
    change, pool settings saved, Retry pool, link down), never dropped, and
    every second for the deadlines. It runs the TLS handshake (mbedtls) on its
    7,168 B internal stack.
  - The transport never reconnects on its own. A dropped link tells the
    protocol, fires a hook and parks the receive task.
- **Backoff**: 2 s, doubling to 30 s, never giving up. A session that logs in and
  receives a job resets it.
- **Failover**: after 3 consecutive failures on one pool; at once on a refused
  login or unusable settings; with both pools down it keeps alternating every
  3 failures.
- **Deadlines**, from link up: login within 15 s; first job within 30 s; the
  session ends after 150 s with no bytes, or 300 s with no new job.
- **Switch-back**: while mining on the fallback, the primary is probed every
  300 s (DNS plus a TCP connect on its own socket, no login). After 2 good
  probes in a row the miner moves back; if the primary then fails, it returns
  to the fallback at once, with no backoff.
- **Faults**:
  - A connection fault is raised only once every configured pool has failed and
    at least 3 attempts in a row have. One reconnect blip, or a primary outage
    the fallback covers, raises nothing.
  - Only the latest reason's code is active, with the pool's text or the error
    as detail.
  - They clear when a session logs in and gets work, on network loss, or on new
    settings.
- **What the user sees**:
  - `status.pool.active` (`primary` / `fallback` / null), `next_retry_s` and
    `consecutive_failures`.
  - `url`, `username` and `worker` name the pool in use.
  - The log reads `Pool: connecting to the primary pool`, then
    `Pool: <kind> (<detail>); next attempt on the <pool> pool in N s`.
- **Remedies**:
  - **Retry pool** (`POST /api/actions {"action":"retry_pool"}`): resets the backoff and tries the primary now. On the fallback it
    tries the primary and comes straight back if that fails.
  - Saving the pool settings restarts the supervisor from the primary. Going
    online re-reads the settings too, so a save made offline or over BLE is
    picked up.

### First connection fails (DNS, TCP, TLS)
- **Code**: `pool_dns_failed`, `pool_connect_failed`, `pool_tls_failed` (error,
  auto-clear).
- **Detected**: `PoolTransport::open`.
  - Plain TCP: `getaddrinfo` failing is DNS. The connect is non-blocking with a
    10 s deadline; failing is CONNECT, with the errno text as detail.
  - TLS: esp-tls's last error. A host that does not resolve is DNS; socket,
    connect and timeout errors are CONNECT; the rest are TLS, with the
    certificate flags as detail when verification failed. Connect plus handshake
    are bounded by the same 10 s.
- **Reaction**: the supervisor retries with backoff and fails over after 3
  failures. After a power cut, when Wi-Fi returns before the internet, it keeps
  trying every 30 s and mines as soon as the pool answers.
- **Remedy**: Retry pool; check the URL, port and TLS setting.

### Connection drops mid-session
- **Code**: `pool_connect_failed` (cause `link_lost`).
- **Detected**: a receive error or the pool closing the connection, on the
  receive task; TCP keepalive 30/10/3, so a half-open link fails within about a
  minute; 150 s with no bytes at all.
- **Reaction**: the same pool is retried after 2 s, since the working session
  reset the backoff, then the backoff and failover rules apply. A single drop
  raises nothing.

### Subscribe or authorize rejected
- **Code**: `pool_auth_rejected` (error), `pool_handshake_timeout` (warning),
  `pool_protocol_error` (error); all auto-clear, with the pool's text as
  detail.
- **Detected**:
  - V1: error replies are parsed (`[code, "text", …]`, or the object, string
    and number forms). An authorize error, or `authorize=false`, is
    AUTH_REJECTED. A subscribe error, or an `extranonce2_size` outside 1..32,
    is PROTOCOL.
  - V2: SetupConnection.Error, a failed Noise handshake and a failed decrypt
    are PROTOCOL. OpenMiningChannel.Error, once the standard-channel retry is
    used up, is AUTH_REJECTED: the channel carries the worker identity.
  - No login within 15 s, or no job within 30 s, is HANDSHAKE_TIMEOUT.
- **Reaction**: the client records the reason, goes to ERROR and drops the
  link; no session is left half-open. A refused login fails over at once.
- **Remedy**: fix the worker name or password (pool settings), or Retry pool.

### Pool asks for a reconnect
- **Detected**: V1 `client.reconnect`, V2 `Reconnect`.
- **Reaction**: the client records the endpoint and the requested wait, and
  drops the link. The supervisor reconnects to that endpoint after the wait
  (at most 300 s), and does not count it as a failure. The endpoint is used for
  that one reconnect; if it fails, the configured URL is used again.

### No new jobs (stale)
- **Code**: `pool_stale_job`, `pool_no_work_hash_paused` (warning, auto-clear).
- **Detected**:
  - Supervisor: 300 s without a new job while logged in ends the session.
  - Mining coordinator (`evaluateHashPowerGateLocked`): with the network up and
    no current job for 120 s, the hash rail is gated, when every ASIC driver
    opts in (`no_work_hash_gate` in its manifest; every family does). It keys
    off the coordinator's own work, never `pool_connected_`, so an ordinary
    reconnect never cycles the chips.
- **Reaction**: `pool_stale_job` stays until a session gets work again.
  `pool_no_work_hash_paused` is raised while the gate is closed; the gate opens
  as soon as work arrives. A network-loss gate (boot included) still opens on
  the network alone, so the chips are ready when the pool answers.
- **Remedy**: Retry pool; check the pool connection.

### High reject rate
- **Code**: `pool_high_reject_rate` (warning, auto-clear; detail like
  `18/32 rejected: <pool's last reject text>`).
- **Detected**: a window of the last 32 share results. It raises at ≥ 50 %
  with at least 16 results and clears below 25 %. The window starts afresh
  when the pool changes. Stale shares (V1 error 21 or "stale" in the text, V2
  `stale-share`) count in `status.pool.shares_stale`, a subset of
  `shares_rejected`.
- **Remedy**: check the detail; try another pool.

### Fallback in use
- **Code**: `pool_on_fallback` (warning, auto-clear; detail: why the primary
  is not in use).
- **Reaction**: `status.pool.active` is `fallback`, `fallback_active` is true,
  and `url` / `username` / `worker` show the fallback. The supervisor probes
  the primary and switches back as described above.
- **Remedy**: none; Retry pool tries the primary now.
- **Open**: the switch-back probe checks reachability only. A primary that
  accepts TCP but refuses the login costs one failed switch-back attempt per
  two probes (about every 10 minutes); each returns to the fallback at once.

### No pool configured
- **Code**: `pool_not_configured` (warning, auto-clear).
- **Reaction**: raised when neither pool has a usable URL and worker. The
  supervisor stays idle until a save.
- **Remedy**: add a pool URL and worker name.

## Config, reset and OTA

### Factory reset
- **Code**: `system_factory_reset_failed` (error, boot-scoped).
- **Triggered by**: the 10 s button hold, or `POST /api/actions
  {"action":"factory_reset","confirm":true}`. Both notify the `factory_reset` worker, created at boot. A worker that could
  not be created shows in the boot log, and the action is then not offered.
- **Reaction** (`PMCore::FactoryReset::execute()` in
  `components/core/factory_reset.cpp`):
  - The coordinated quiesce (`PMCore::runCoordinatedQuiesce`,
    `components/core/restart_sequence.{h,cpp}`, shared with reboot and OTA):
    mining, then ASICs, then VRs.
  - Wi-Fi is stopped and its credentials cleared, together with the
    verified/previous record.
  - `eraseAll()` is tried up to 3 times. If reseeding the shipped defaults then
    fails, the namespace is erased again, so the next boot reseeds it.
  - **Always restarts.** If the erase never worked, an RTC flag makes the next
    boot raise the fault once. It logs the worker's unused stack before
    restarting.
- **Remedy**: run the factory reset again; reflash with `<board>.bin` over USB
  if it keeps failing.
- **Pinned by**: `debug_factory_reset_failed` on a test image.

### OTA upload rejected
- **Detected**: `http_server.cpp` OTA handler (transport) and `PMOta::OtaManager`
  (slot, image checks, flash writes).
- **Reaction**: errors come back as HTTP codes: 404 OTA disabled; 400 empty or too-small payload, too large, bad magic,
  board mismatch (with reason), or image validation failed; 409 the running
  image is still pending verification; 500 no update partition, write failed,
  or setting the boot partition failed. The upload aborts after 12 consecutive
  15 s receive timeouts.

### OTA image rolled back
- **Code**: `system_ota_rolled_back` (warning, boot-scoped; detail = the
  reverted version).
- **Detected**: an image is confirmed only by a boot that completes, after
  about 60 s of uptime, whatever the network state. Safe mode never starts the
  stats task, so it never confirms; `enterSafeMode()` rolls a `PENDING_VERIFY`
  image back at once (`OtaManager::rollBackUnconfirmedImage()`,
  `esp_ota_mark_app_invalid_rollback_and_reboot()`) when a previous image
  exists. A crash before that point is rolled back by the bootloader. Degraded
  boots still confirm after 60 s: a missing PD contract, a boot-loop hold or a
  dead display are hardware states, and reverting firmware does not fix them.
- **Reaction**: the first boot that sees a rolled-back image raises the fault
  and `status.system.ota_rolled_back`; `ota_rb_seen` in NVS stops it
  repeating.
- **Remedy**: try the update again or use a different build.
- **Pinned by**: `debug_boot_fail` on a test image, then an OTA update: the new
  image fails its first boot and the old one comes back with the fault.

### Time and timezone
- **Reaction**: SNTP has no failure detection; `time.local_valid` shows whether
  time is set, which only matters for SV2 certificate checks. The timezone
  service retries on its own timer.
