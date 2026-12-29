// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file fault_catalog.cpp
 * @brief The fault catalogue: ids, user-facing copy and policy per fault code
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "fault_codes.h"

#include <cstring>

namespace PMCore
{

namespace
{

using A = FaultAction;
using P = FaultPolicy;
using S = FaultSeverity;
using Src = FaultSource;

// clang-format off
constexpr FaultInfo kFaultCatalog[kFaultCodeCount] = {
    // ---- Thermal -------------------------------------------------------------------------
    {FaultCode::THERMAL_WARNING, "thermal_warning", "Running warm",
     "Temperature is above the warning limit", "Check airflow and the room temperature",
     Src::THERMAL, S::WARNING, P::AUTO_CLEAR, true, false, false, {A::NONE, A::NONE}},
    {FaultCode::THERMAL_CRITICAL, "thermal_critical", "Too hot",
     "Temperature is critical; fans are at full speed",
     "Improve airflow or pick a lower mining mode",
     Src::THERMAL, S::ERROR, P::AUTO_CLEAR, true, false, false, {A::NONE, A::NONE}},
    {FaultCode::THERMAL_SHUTDOWN, "thermal_shutdown", "Overheat shutdown",
     "Hashing stopped at the shutdown temperature",
     "Let it cool, check the fan, then restart mining",
     Src::THERMAL, S::CRITICAL, P::LATCHED, true, true, true, {A::RESTART_MINING, A::REBOOT}},
    {FaultCode::THERMAL_SHUTDOWN_LATCHED, "thermal_shutdown_latched", "Overheat lockout",
     "Overheated repeatedly; mining stays off",
     "Fix the cooling, then restart mining",
     Src::THERMAL, S::CRITICAL, P::LATCHED, true, true, true, {A::RESTART_MINING, A::REBOOT}},
    {FaultCode::THERMAL_SENSOR_FAILED, "thermal_sensor_failed", "Sensor fault",
     "A temperature sensor stopped reporting", "Reboot if it does not come back on its own",
     Src::THERMAL, S::WARNING, P::AUTO_CLEAR, true, false, false, {A::REBOOT, A::NONE}},
    {FaultCode::THERMAL_SENSORS_ALL_INVALID, "thermal_sensors_all_invalid", "No temperature",
     "No temperature reading; hashing stopped",
     "Reboot; if it repeats, the sensor needs service",
     Src::THERMAL, S::CRITICAL, P::LATCHED, true, true, true, {A::REBOOT, A::NONE}},
    {FaultCode::THERMAL_CONTROL_UNAVAILABLE, "thermal_control_unavailable", "Cooling offline",
     "Temperature control is not running; hashing is off", "Reboot the miner",
     Src::THERMAL, S::CRITICAL, P::LATCHED, true, true, true, {A::REBOOT, A::NONE}},
    // ---- Fans ----------------------------------------------------------------------------
    {FaultCode::FAN_STALLED, "fan_stalled", "Fan stalled",
     "A fan is commanded to spin but reports no speed",
     "Check the fan for a blockage or loose cable",
     Src::FAN, S::ERROR, P::AUTO_CLEAR, true, false, false, {A::NONE, A::NONE}},
    {FaultCode::FAN_NOT_DETECTED, "fan_not_detected", "Fan not detected",
     "An expected fan never reported a speed", "Check the fan connector",
     Src::FAN, S::WARNING, P::BOOT_SCOPED, true, false, false, {A::NONE, A::NONE}},
    {FaultCode::FAN_ALL_STALLED, "fan_all_stalled", "All fans stopped",
     "No fan is turning; hashing is paused",
     "Check the fans; mining resumes once they spin",
     Src::FAN, S::CRITICAL, P::AUTO_CLEAR, true, true, false, {A::NONE, A::NONE}},
    // ---- Voltage regulator and input power ------------------------------------------------
    {FaultCode::VR_COMM_LOST, "vr_comm_lost", "Regulator silent",
     "The voltage regulator stopped answering", "Reboot the miner",
     Src::VOLTAGE_REGULATOR, S::ERROR, P::AUTO_CLEAR, true, true, false, {A::REBOOT, A::NONE}},
    {FaultCode::VR_OVER_VOLTAGE, "vr_over_voltage", "Rail overvoltage",
     "The hash rail went over voltage and was shut off",
     "Power-cycle; contact support if it repeats",
     Src::VOLTAGE_REGULATOR, S::CRITICAL, P::LATCHED, true, true, true, {A::REBOOT, A::NONE}},
    {FaultCode::VR_UNDER_VOLTAGE, "vr_under_voltage", "Rail undervoltage",
     "The hash rail sagged below its limit", "Check the power supply and cable",
     Src::VOLTAGE_REGULATOR, S::ERROR, P::LATCHED, true, false, false,
     {A::RESTART_MINING, A::NONE}},
    {FaultCode::VR_OVER_CURRENT, "vr_over_current", "Rail overcurrent",
     "The hash rail tripped on overcurrent", "Power-cycle; contact support if it repeats",
     Src::VOLTAGE_REGULATOR, S::CRITICAL, P::LATCHED, true, true, true, {A::REBOOT, A::NONE}},
    {FaultCode::VR_OVER_TEMP, "vr_over_temp", "Regulator too hot",
     "The voltage regulator overheated and shut off", "Improve airflow over the regulator",
     Src::VOLTAGE_REGULATOR, S::CRITICAL, P::LATCHED, true, true, true,
     {A::RESTART_MINING, A::NONE}},
    {FaultCode::VR_POWER_GOOD_LOST, "vr_power_good_lost", "Rail dropped out",
     "The hash rail dropped out and was recovered", "Check the power supply if it repeats",
     Src::VOLTAGE_REGULATOR, S::ERROR, P::LATCHED, true, false, false,
     {A::RESTART_MINING, A::NONE}},
    {FaultCode::VR_INPUT_UNDER_VOLTAGE, "vr_input_under_voltage", "Low input voltage",
     "Supply voltage is below the recommended level",
     "Use the recommended power adapter and cable",
     Src::POWER, S::WARNING, P::AUTO_CLEAR, true, false, false, {A::NONE, A::NONE}},
    {FaultCode::VR_INPUT_POWER_LOST, "vr_input_power_lost", "Input power lost",
     "Supply voltage fell too low; hashing is paused",
     "Use the recommended power adapter and cable",
     Src::POWER, S::CRITICAL, P::AUTO_CLEAR, true, true, false, {A::NONE, A::NONE}},
    {FaultCode::VR_ENABLE_FAILED, "vr_enable_failed", "Rail won't start",
     "The hash rail did not come up", "Restart mining, or reboot if it repeats",
     Src::VOLTAGE_REGULATOR, S::ERROR, P::LATCHED, true, true, false,
     {A::RESTART_MINING, A::REBOOT}},
    {FaultCode::HASH_REARM_FAILED, "hash_rearm_failed", "Hashing won't start",
     "Hashing could not be restarted after several tries",
     "Restart mining, or reboot if it repeats",
     Src::VOLTAGE_REGULATOR, S::CRITICAL, P::LATCHED, true, true, true,
     {A::RESTART_MINING, A::REBOOT}},
    {FaultCode::PD_NEGOTIATION_FAILED, "pd_negotiation_failed", "Charger too weak",
     "The USB-C supply did not grant enough power",
     "Use a stronger USB-C PD charger, then reboot",
     Src::POWER, S::CRITICAL, P::AUTO_CLEAR, true, true, false, {A::REBOOT, A::NONE}},
    {FaultCode::POWER_BUDGET_THROTTLED, "power_budget_throttled", "Power limited",
     "Power supply limit reached; hashrate reduced",
     "Use a stronger supply for full speed",
     Src::POWER, S::WARNING, P::AUTO_CLEAR, true, false, false, {A::NONE, A::NONE}},
    // ---- ASIC ----------------------------------------------------------------------------
    {FaultCode::ASIC_NO_CHIPS, "asic_no_chips", "No ASIC found",
     "No hashing chip answered", "Power-cycle; contact support if it repeats",
     Src::ASIC, S::CRITICAL, P::LATCHED, true, true, true, {A::REBOOT, A::NONE}},
    {FaultCode::ASIC_CHIP_COUNT_MISMATCH, "asic_chip_count_mismatch", "Chips missing",
     "Fewer hashing chips answered than expected", "Reboot; hashrate will be lower meanwhile",
     Src::ASIC, S::ERROR, P::LATCHED, true, false, false, {A::REBOOT, A::NONE}},
    {FaultCode::ASIC_PLL_LOCK_FAILED, "asic_pll_lock_failed", "Clock setup failed",
     "A hashing chip did not lock to its frequency", "Restart mining, or reboot",
     Src::ASIC, S::ERROR, P::LATCHED, true, false, false, {A::RESTART_MINING, A::REBOOT}},
    {FaultCode::ASIC_FREQUENCY_SET_FAILED, "asic_frequency_set_failed", "Freq change failed",
     "Changing the chip frequency failed", "Pick the mining mode again, or reboot",
     Src::ASIC, S::ERROR, P::AUTO_CLEAR, true, false, false, {A::RESTART_MINING, A::NONE}},
    {FaultCode::ASIC_THERMAL_TRIP, "asic_thermal_trip", "Chip overheat trip",
     "A hashing chip tripped its own overheat protection",
     "Let it cool; mining resumes on its own",
     Src::ASIC, S::CRITICAL, P::AUTO_CLEAR, true, true, false, {A::NONE, A::NONE}},
    {FaultCode::ASIC_NO_NONCES, "asic_no_nonces", "No hashes",
     "The chips stopped returning results", "Restart mining; reboot if it repeats",
     Src::ASIC, S::ERROR, P::AUTO_CLEAR, true, false, false, {A::RESTART_MINING, A::REBOOT}},
    {FaultCode::ASIC_HASHRATE_DEGRADED, "asic_hashrate_degraded", "Hashrate low",
     "Hashrate is well below what this mode should give", "Restart mining",
     Src::ASIC, S::WARNING, P::AUTO_CLEAR, true, false, false, {A::RESTART_MINING, A::NONE}},
    {FaultCode::ASIC_HW_ERROR_RATE_HIGH, "asic_hw_error_rate_high", "Hash errors high",
     "Many results from the chips are corrupt", "Pick a lower mode or improve cooling",
     Src::ASIC, S::WARNING, P::AUTO_CLEAR, true, false, false, {A::NONE, A::NONE}},
    {FaultCode::ASIC_MAINTENANCE_FAILED, "asic_maintenance_failed", "Chip reset failed",
     "A scheduled chip reset did not complete", "Restart mining",
     Src::ASIC, S::ERROR, P::LATCHED, true, false, false, {A::RESTART_MINING, A::NONE}},
    {FaultCode::ASIC_COMMAND_TIMEOUTS, "asic_command_timeouts", "ASIC not answering",
     "Commands to the hashing chips are timing out", "Restart mining; reboot if it repeats",
     Src::ASIC, S::ERROR, P::AUTO_CLEAR, true, false, false, {A::RESTART_MINING, A::REBOOT}},
    {FaultCode::ASIC_RESULTS_DROPPED, "asic_results_dropped", "Results dropped",
     "Chip results came in faster than handled",
     "Nothing to do; difficulty was raised",
     Src::ASIC, S::WARNING, P::AUTO_CLEAR, true, false, false, {A::NONE, A::NONE}},
    {FaultCode::ASIC_RECOVERY_EXHAUSTED, "asic_recovery_exhausted", "Hashing stopped",
     "Automatic recovery of the hashing chips failed",
     "Restart mining; contact support if it repeats",
     Src::ASIC, S::CRITICAL, P::LATCHED, true, true, true, {A::RESTART_MINING, A::REBOOT}},
    // ---- System --------------------------------------------------------------------------
    {FaultCode::SYSTEM_BOOT_FAILED, "system_boot_failed", "Startup failed",
     "Part of the firmware failed to start; hashing is off",
     "Reboot; if it repeats, reinstall the firmware",
     Src::SYSTEM, S::CRITICAL, P::LATCHED, false, true, true, {A::REBOOT, A::NONE}},
    {FaultCode::SYSTEM_SAFE_MODE, "system_safe_mode", "Safe mode",
     "Safe mode after repeated failures; no hashing",
     "Update or reinstall the firmware, then reboot",
     Src::SYSTEM, S::CRITICAL, P::BOOT_SCOPED, false, true, false, {A::REBOOT, A::NONE}},
    {FaultCode::SYSTEM_BOOT_LOOP, "system_boot_loop", "Restart loop",
     "The miner kept crashing; hashing is held off",
     "Restart mining to retry, or update firmware",
     Src::SYSTEM, S::CRITICAL, P::LATCHED, true, true, false, {A::RESTART_MINING, A::REBOOT}},
    {FaultCode::SYSTEM_CRASH_RESET, "system_crash_reset", "Recovered from crash",
     "The firmware crashed and restarted itself", "Update the firmware if this repeats",
     Src::SYSTEM, S::WARNING, P::BOOT_SCOPED, true, false, false, {A::NONE, A::NONE}},
    {FaultCode::SYSTEM_BROWNOUT_RESET, "system_brownout_reset", "Power dip reset",
     "Supply voltage dropped and the miner restarted",
     "Use the recommended power adapter and cable",
     Src::SYSTEM, S::ERROR, P::BOOT_SCOPED, true, false, false, {A::NONE, A::NONE}},
    {FaultCode::SYSTEM_PREVIOUS_CRITICAL, "system_previous_critical", "Previous fault",
     "The last session ended with a critical fault", "See the detail; dismiss once checked",
     Src::SYSTEM, S::WARNING, P::BOOT_SCOPED, true, false, false, {A::NONE, A::NONE}},
    {FaultCode::SYSTEM_OTA_ROLLED_BACK, "system_ota_rolled_back", "Update reverted",
     "A firmware update failed to start and was reverted",
     "Try the update again or use a different build",
     Src::SYSTEM, S::WARNING, P::BOOT_SCOPED, true, false, false, {A::NONE, A::NONE}},
    {FaultCode::SYSTEM_LOW_INTERNAL_MEMORY, "system_low_internal_memory", "Low memory",
     "Internal memory is running low", "Reboot if the web page or display misbehaves",
     Src::SYSTEM, S::WARNING, P::AUTO_CLEAR, true, false, false, {A::REBOOT, A::NONE}},
    {FaultCode::SYSTEM_NVS_ERROR, "system_nvs_error", "Settings not saved",
     "A setting could not be written to storage", "Try again; reboot if it repeats",
     Src::SYSTEM, S::ERROR, P::LATCHED, true, false, false, {A::REBOOT, A::NONE}},
    {FaultCode::SYSTEM_FACTORY_RESET_FAILED, "system_factory_reset_failed", "Reset incomplete",
     "The last factory reset did not finish", "Run the factory reset again",
     Src::SYSTEM, S::ERROR, P::BOOT_SCOPED, true, false, false, {A::FACTORY_RESET, A::NONE}},
    {FaultCode::SYSTEM_TASK_STALLED, "system_task_stalled", "Task stalled",
     "A firmware task stopped making progress", "The miner restarts it automatically",
     Src::SYSTEM, S::ERROR, P::AUTO_CLEAR, true, false, false, {A::REBOOT, A::NONE}},
    {FaultCode::SELF_TEST_FAILED, "self_test_failed", "Self-test failed",
     "The hardware self-test reported a failure", "See the detail and the log",
     Src::SYSTEM, S::ERROR, P::BOOT_SCOPED, true, false, false, {A::NONE, A::NONE}},
    // ---- Peripherals ---------------------------------------------------------------------
    {FaultCode::DISPLAY_INIT_FAILED, "display_init_failed", "Display not found",
     "The display did not respond at startup", "Mining continues; check the display cable",
     Src::PERIPHERAL, S::WARNING, P::BOOT_SCOPED, true, false, false, {A::NONE, A::NONE}},
    {FaultCode::TOUCH_INIT_FAILED, "touch_init_failed", "Touch not found",
     "The touch panel did not respond at startup", "Mining continues; reboot to retry",
     Src::PERIPHERAL, S::WARNING, P::BOOT_SCOPED, true, false, false, {A::NONE, A::NONE}},
    {FaultCode::LED_INIT_FAILED, "led_init_failed", "LEDs not found",
     "The status LEDs did not start", "Mining continues; reboot to retry",
     Src::PERIPHERAL, S::INFO, P::BOOT_SCOPED, true, false, false, {A::NONE, A::NONE}},
    {FaultCode::PERIPHERAL_INIT_FAILED, "peripheral_init_failed", "Accessory failed",
     "An optional part did not start", "Mining continues; see the detail",
     Src::PERIPHERAL, S::WARNING, P::BOOT_SCOPED, true, false, false, {A::NONE, A::NONE}},
    // ---- Wi-Fi ---------------------------------------------------------------------------
    {FaultCode::WIFI_AUTH_FAILED, "wifi_auth_failed", "Wi-Fi refused",
     "The Wi-Fi network rejected the password", "Check the Wi-Fi password",
     Src::WIFI, S::ERROR, P::AUTO_CLEAR, true, false, false,
     {A::OPEN_WIFI_SETTINGS, A::RECONNECT_WIFI}},
    {FaultCode::WIFI_SSID_NOT_FOUND, "wifi_ssid_not_found", "Wi-Fi not found",
     "The saved Wi-Fi network is not in range",
     "Check the router, or set up a different network",
     Src::WIFI, S::ERROR, P::AUTO_CLEAR, true, false, false,
     {A::OPEN_WIFI_SETUP, A::RECONNECT_WIFI}},
    {FaultCode::WIFI_SECURITY_MISMATCH, "wifi_security_mismatch", "Wi-Fi security",
     "The network's security mode does not match", "Check the router's security setting",
     Src::WIFI, S::ERROR, P::AUTO_CLEAR, true, false, false,
     {A::OPEN_WIFI_SETTINGS, A::RECONNECT_WIFI}},
    {FaultCode::WIFI_DHCP_TIMEOUT, "wifi_dhcp_timeout", "No IP address",
     "Joined Wi-Fi but the router gave no address", "Check the router's DHCP settings",
     Src::WIFI, S::WARNING, P::AUTO_CLEAR, true, false, false, {A::RECONNECT_WIFI, A::NONE}},
    {FaultCode::WIFI_DISCONNECTED, "wifi_disconnected", "Wi-Fi lost",
     "Wi-Fi connection lost; reconnecting", "Check the router if it does not come back",
     Src::WIFI, S::WARNING, P::AUTO_CLEAR, true, false, false, {A::RECONNECT_WIFI, A::NONE}},
    {FaultCode::WIFI_STACK_FAILED, "wifi_stack_failed", "Wi-Fi failed",
     "The Wi-Fi radio could not be restarted", "Reboot the miner",
     Src::WIFI, S::ERROR, P::AUTO_CLEAR, true, false, false, {A::REBOOT, A::NONE}},
    {FaultCode::WIFI_CREDENTIALS_REVERTED, "wifi_credentials_reverted", "Wi-Fi reverted",
     "New Wi-Fi details never worked; reverted",
     "Check the new network name and password",
     Src::WIFI, S::WARNING, P::LATCHED, true, false, false, {A::OPEN_WIFI_SETTINGS, A::NONE}},
    {FaultCode::WIFI_PROVISIONING_ACTIVE, "wifi_provisioning_active", "Setup mode",
     "Waiting for Wi-Fi setup", "Join the miner's hotspot to set it up",
     Src::WIFI, S::INFO, P::AUTO_CLEAR, true, false, false, {A::NONE, A::NONE}},
    // ---- Pool ----------------------------------------------------------------------------
    {FaultCode::POOL_NOT_CONFIGURED, "pool_not_configured", "No pool set",
     "No mining pool is configured", "Add a pool URL and worker name",
     Src::POOL, S::WARNING, P::AUTO_CLEAR, true, false, false,
     {A::OPEN_POOL_SETTINGS, A::NONE}},
    {FaultCode::POOL_DNS_FAILED, "pool_dns_failed", "Pool name unknown",
     "The pool's host name could not be resolved", "Check the pool URL and your internet",
     Src::POOL, S::ERROR, P::AUTO_CLEAR, true, false, false,
     {A::RETRY_POOL, A::OPEN_POOL_SETTINGS}},
    {FaultCode::POOL_CONNECT_FAILED, "pool_connect_failed", "Pool unreachable",
     "Could not connect to the pool", "Check the pool URL, port and your internet",
     Src::POOL, S::ERROR, P::AUTO_CLEAR, true, false, false,
     {A::RETRY_POOL, A::OPEN_POOL_SETTINGS}},
    {FaultCode::POOL_TLS_FAILED, "pool_tls_failed", "Pool TLS failed",
     "The secure connection to the pool failed", "Check the port and the TLS setting",
     Src::POOL, S::ERROR, P::AUTO_CLEAR, true, false, false,
     {A::RETRY_POOL, A::OPEN_POOL_SETTINGS}},
    {FaultCode::POOL_AUTH_REJECTED, "pool_auth_rejected", "Pool login refused",
     "The pool rejected the worker login", "Check the worker name and password",
     Src::POOL, S::ERROR, P::AUTO_CLEAR, true, false, false,
     {A::OPEN_POOL_SETTINGS, A::RETRY_POOL}},
    {FaultCode::POOL_HANDSHAKE_TIMEOUT, "pool_handshake_timeout", "Pool not answering",
     "The pool did not finish the login", "Retry; check the pool status if it repeats",
     Src::POOL, S::WARNING, P::AUTO_CLEAR, true, false, false, {A::RETRY_POOL, A::NONE}},
    {FaultCode::POOL_PROTOCOL_ERROR, "pool_protocol_error", "Pool protocol error",
     "The pool sent something the miner cannot use", "Check the protocol and the pool URL",
     Src::POOL, S::ERROR, P::AUTO_CLEAR, true, false, false,
     {A::OPEN_POOL_SETTINGS, A::RETRY_POOL}},
    {FaultCode::POOL_STALE_JOB, "pool_stale_job", "No new work",
     "The pool stopped sending new work", "Retry; the miner reconnects on its own",
     Src::POOL, S::WARNING, P::AUTO_CLEAR, true, false, false, {A::RETRY_POOL, A::NONE}},
    {FaultCode::POOL_HIGH_REJECT_RATE, "pool_high_reject_rate", "Shares rejected",
     "Many shares are being rejected by the pool", "Check the detail; try another pool",
     Src::POOL, S::WARNING, P::AUTO_CLEAR, true, false, false, {A::NONE, A::NONE}},
    {FaultCode::POOL_ON_FALLBACK, "pool_on_fallback", "Using backup pool",
     "The main pool is down; mining on the backup pool",
     "It switches back when the main pool returns",
     Src::POOL, S::WARNING, P::AUTO_CLEAR, true, false, false, {A::RETRY_POOL, A::NONE}},
    {FaultCode::POOL_NO_WORK_HASH_PAUSED, "pool_no_work_hash_paused", "Paused: no work",
     "Hashing is paused until the pool sends work", "Check the pool connection",
     Src::POOL, S::WARNING, P::AUTO_CLEAR, true, false, false, {A::RETRY_POOL, A::NONE}},
    // ---- Voltage regulator, appended (the order follows fault_codes.h) -------------------
    {FaultCode::VR_OVER_CURRENT_WARNING, "vr_over_current_warning", "Near current limit",
     "Hash rail near its current limit; hashrate reduced",
     "Pick a lower mining mode if it keeps happening",
     Src::VOLTAGE_REGULATOR, S::WARNING, P::AUTO_CLEAR, true, false, false, {A::NONE, A::NONE}},
    {FaultCode::VR_INPUT_OVER_VOLTAGE, "vr_input_over_voltage", "Input voltage high",
     "Supply voltage too high; hashing is off",
     "Remove any USB meter or adapter in line",
     Src::POWER, S::CRITICAL, P::LATCHED, true, true, true, {A::RESTART_MINING, A::REBOOT}},
    {FaultCode::PD_CONTRACT_CHANGED, "pd_contract_changed", "Charger changed",
     "The USB-C charger renegotiated; hashing paused",
     "Nothing to do; if it repeats, try another charger",
     Src::POWER, S::WARNING, P::AUTO_CLEAR, true, true, false, {A::NONE, A::NONE}},
};
// clang-format on

constexpr size_t constLength(const char *text)
{
    size_t length = 0U;
    while ((text != nullptr) && (text[length] != '\0'))
    {
        length++;
    }
    return length;
}

constexpr bool isSnakeCaseId(const char *text)
{
    if ((text == nullptr) || (text[0] == '\0'))
    {
        return false;
    }
    for (size_t i = 0U; text[i] != '\0'; i++)
    {
        const char c = text[i];
        const bool ok = ((c >= 'a') && (c <= 'z')) || ((c >= '0') && (c <= '9')) || (c == '_');
        if (!ok)
        {
            return false;
        }
    }
    return true;
}

constexpr bool catalogIsConsistent()
{
    for (size_t i = 0U; i < kFaultCodeCount; i++)
    {
        const FaultInfo &info = kFaultCatalog[i];
        if (static_cast<size_t>(info.code) != i)
        {
            return false;
        }
        if (!isSnakeCaseId(info.id) || (constLength(info.id) >= 32U))
        {
            return false;
        }
        if ((constLength(info.title) == 0U) || (constLength(info.title) > kFaultTitleMaxChars))
        {
            return false;
        }
        if ((constLength(info.message) > kFaultTextMaxChars) ||
            (constLength(info.hint) > kFaultTextMaxChars))
        {
            return false;
        }
        // A fault that can never be acknowledged must never latch past its cause
        // without a way out: only boot-failure faults, which a reboot ends.
        if (!info.acknowledgeable && !info.halts_mining)
        {
            return false;
        }
    }
    return true;
}

static_assert(catalogIsConsistent(),
              "kFaultCatalog order, ids or string lengths do not match fault_codes.h");

constexpr FaultInfo kUnknownFault = {FaultCode::COUNT,
                                     "unknown",
                                     "Unknown fault",
                                     "",
                                     "",
                                     Src::SYSTEM,
                                     S::WARNING,
                                     P::AUTO_CLEAR,
                                     true,
                                     false,
                                     false,
                                     {A::NONE, A::NONE}};

constexpr const char *kActionIds[kFaultActionCount] = {
    "none",           "restart_mining",     "retry_pool",
    "reconnect_wifi", "wifi_setup",         "factory_reset",
    "reboot",         "open_wifi_settings", "open_pool_settings",
};

// esp_reset_reason_t values (esp_system.h, ESP-IDF 6.0; unchanged in 6.1).
constexpr int kResetUnknown = 0;
constexpr int kResetPowerOn = 1;
constexpr int kResetExternal = 2;
constexpr int kResetSoftware = 3;
constexpr int kResetPanic = 4;
constexpr int kResetIntWdt = 5;
constexpr int kResetTaskWdt = 6;
constexpr int kResetWdt = 7;
constexpr int kResetDeepSleep = 8;
constexpr int kResetBrownout = 9;
constexpr int kResetSdio = 10;
constexpr int kResetUsb = 11;
constexpr int kResetJtag = 12;
constexpr int kResetEfuse = 13;
constexpr int kResetPowerGlitch = 14;
constexpr int kResetCpuLockup = 15;

} // namespace

const FaultInfo &getFaultInfo(FaultCode code)
{
    const size_t index = static_cast<size_t>(code);
    if (index >= kFaultCodeCount)
    {
        return kUnknownFault;
    }
    return kFaultCatalog[index];
}

bool faultAcknowledgeableNow(FaultCode code, bool active)
{
    const FaultInfo &info = getFaultInfo(code);
    if (!info.acknowledgeable)
    {
        return false;
    }
    return !(active && info.halts_mining && (info.policy != FaultPolicy::BOOT_SCOPED));
}

bool faultCodeFromId(const char *id, FaultCode *out_code)
{
    if ((id == nullptr) || (out_code == nullptr))
    {
        return false;
    }
    for (size_t i = 0U; i < kFaultCodeCount; i++)
    {
        if (std::strcmp(kFaultCatalog[i].id, id) == 0)
        {
            *out_code = kFaultCatalog[i].code;
            return true;
        }
    }
    return false;
}

const char *faultSeverityId(FaultSeverity severity)
{
    switch (severity)
    {
    case FaultSeverity::INFO:
        return "info";
    case FaultSeverity::WARNING:
        return "warning";
    case FaultSeverity::ERROR:
        return "error";
    case FaultSeverity::CRITICAL:
        return "critical";
    default:
        return "warning";
    }
}

const char *faultSourceId(FaultSource source)
{
    switch (source)
    {
    case FaultSource::THERMAL:
        return "thermal";
    case FaultSource::FAN:
        return "fan";
    case FaultSource::VOLTAGE_REGULATOR:
        return "vr";
    case FaultSource::POWER:
        return "power";
    case FaultSource::ASIC:
        return "asic";
    case FaultSource::SYSTEM:
        return "system";
    case FaultSource::PERIPHERAL:
        return "peripheral";
    case FaultSource::WIFI:
        return "wifi";
    case FaultSource::POOL:
        return "pool";
    default:
        return "system";
    }
}

const char *faultActionId(FaultAction action)
{
    const size_t index = static_cast<size_t>(action);
    if (index >= kFaultActionCount)
    {
        return "none";
    }
    return kActionIds[index];
}

bool faultActionFromId(const char *id, FaultAction *out_action)
{
    if ((id == nullptr) || (out_action == nullptr))
    {
        return false;
    }
    // Index 0 is NONE: never a valid request.
    for (size_t i = 1U; i < kFaultActionCount; i++)
    {
        if (std::strcmp(kActionIds[i], id) == 0)
        {
            *out_action = static_cast<FaultAction>(i);
            return true;
        }
    }
    return false;
}

bool faultFromResetReason(int reset_reason, FaultCode *out_code)
{
    if (out_code == nullptr)
    {
        return false;
    }
    switch (reset_reason)
    {
    case kResetPanic:
    case kResetIntWdt:
    case kResetTaskWdt:
    case kResetWdt:
    case kResetCpuLockup:
        *out_code = FaultCode::SYSTEM_CRASH_RESET;
        return true;
    case kResetBrownout:
    case kResetPowerGlitch:
        *out_code = FaultCode::SYSTEM_BROWNOUT_RESET;
        return true;
    default:
        return false;
    }
}

const char *resetReasonName(int reset_reason)
{
    switch (reset_reason)
    {
    case kResetPowerOn:
        return "poweron";
    case kResetExternal:
        return "ext";
    case kResetSoftware:
        return "sw";
    case kResetPanic:
        return "panic";
    case kResetIntWdt:
        return "int_wdt";
    case kResetTaskWdt:
        return "task_wdt";
    case kResetWdt:
        return "wdt";
    case kResetDeepSleep:
        return "deepsleep";
    case kResetBrownout:
        return "brownout";
    case kResetSdio:
        return "sdio";
    case kResetUsb:
        return "usb";
    case kResetJtag:
        return "jtag";
    case kResetEfuse:
        return "efuse";
    case kResetPowerGlitch:
        return "power_glitch";
    case kResetCpuLockup:
        return "cpu_lockup";
    case kResetUnknown:
    default:
        return "unknown";
    }
}

} // namespace PMCore
