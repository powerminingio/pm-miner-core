// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file fault_codes.h
 * @brief Fault codes, their catalogue entries and the related enums
 *
 * Pure data: no FreeRTOS, no ESP-IDF calls, so the display layer, the UI preview
 * harness and host tests can include it. The catalogue is the single source of
 * the user-facing copy (title, message, hint) for every fault; keep the strings
 * short enough for the Bitcube nameplate (title) and the web banner (message,
 * hint). docs/ERROR_HANDLING.md describes each condition in full.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace PMCore
{

enum class FaultSeverity : uint8_t
{
    INFO = 0U,
    WARNING = 1U,
    ERROR = 2U,
    CRITICAL = 3U
};

enum class FaultSource : uint8_t
{
    THERMAL = 0U,
    FAN,
    VOLTAGE_REGULATOR,
    POWER,
    ASIC,
    SYSTEM,
    PERIPHERAL,
    WIFI,
    POOL
};

/**
 * How a fault leaves the outstanding list.
 * - AUTO_CLEAR: gone as soon as the producer clears it.
 * - LATCHED: stays outstanding after it clears, until the user acknowledges it.
 * - BOOT_SCOPED: raised once at boot about something that already happened;
 *   acknowledging it ends it.
 */
enum class FaultPolicy : uint8_t
{
    AUTO_CLEAR = 0U,
    LATCHED,
    BOOT_SCOPED
};

/**
 * Remedies a fault can offer. OPEN_WIFI_SETTINGS and OPEN_POOL_SETTINGS are web
 * navigation only and have no device-side handler; the rest, OPEN_WIFI_SETUP
 * included (it opens the setup hotspot, wire id "wifi_setup"), are dispatched by
 * fault_actions.h and are only offered while a handler is registered.
 */
enum class FaultAction : uint8_t
{
    NONE = 0U,
    RESTART_MINING,
    RETRY_POOL,
    RECONNECT_WIFI,
    OPEN_WIFI_SETUP,
    FACTORY_RESET,
    REBOOT,
    OPEN_WIFI_SETTINGS,
    OPEN_POOL_SETTINGS,
    COUNT
};

static constexpr size_t kFaultActionCount = static_cast<size_t>(FaultAction::COUNT);

/// Order is the catalogue order; kFaultCatalog in fault_catalog.cpp must match it.
enum class FaultCode : uint8_t
{
    // Thermal
    THERMAL_WARNING = 0U,
    THERMAL_CRITICAL,
    THERMAL_SHUTDOWN,
    THERMAL_SHUTDOWN_LATCHED,
    THERMAL_SENSOR_FAILED,
    THERMAL_SENSORS_ALL_INVALID,
    THERMAL_CONTROL_UNAVAILABLE,
    // Fans
    FAN_STALLED,
    // Reserved, never raised: a fan that never reports present is skipped (ERROR_HANDLING).
    FAN_NOT_DETECTED,
    FAN_ALL_STALLED,
    // Voltage regulator and input power
    VR_COMM_LOST,
    VR_OVER_VOLTAGE,
    VR_UNDER_VOLTAGE,
    VR_OVER_CURRENT,
    VR_OVER_TEMP,
    VR_POWER_GOOD_LOST,
    VR_INPUT_UNDER_VOLTAGE,
    VR_INPUT_POWER_LOST,
    VR_ENABLE_FAILED,
    HASH_REARM_FAILED,
    PD_NEGOTIATION_FAILED,
    POWER_BUDGET_THROTTLED,
    // ASIC
    ASIC_NO_CHIPS,
    ASIC_CHIP_COUNT_MISMATCH,
    // Reserved, never raised: what an A3197 lock failure reads like is unknown.
    ASIC_PLL_LOCK_FAILED,
    ASIC_FREQUENCY_SET_FAILED,
    // Reserved, never raised: no driver reads its chip's trip bit while mining.
    ASIC_THERMAL_TRIP,
    ASIC_NO_NONCES,
    ASIC_HASHRATE_DEGRADED,
    ASIC_HW_ERROR_RATE_HIGH,
    ASIC_MAINTENANCE_FAILED,
    ASIC_COMMAND_TIMEOUTS,
    ASIC_RESULTS_DROPPED,
    ASIC_RECOVERY_EXHAUSTED,
    // System
    SYSTEM_BOOT_FAILED,
    SYSTEM_SAFE_MODE,
    SYSTEM_BOOT_LOOP,
    SYSTEM_CRASH_RESET,
    SYSTEM_BROWNOUT_RESET,
    SYSTEM_PREVIOUS_CRITICAL,
    SYSTEM_OTA_ROLLED_BACK,
    SYSTEM_LOW_INTERNAL_MEMORY,
    SYSTEM_NVS_ERROR,
    SYSTEM_FACTORY_RESET_FAILED,
    SYSTEM_TASK_STALLED,
    SELF_TEST_FAILED,
    // Peripherals
    DISPLAY_INIT_FAILED,
    TOUCH_INIT_FAILED,
    LED_INIT_FAILED,
    PERIPHERAL_INIT_FAILED,
    // Wi-Fi
    WIFI_AUTH_FAILED,
    WIFI_SSID_NOT_FOUND,
    WIFI_SECURITY_MISMATCH,
    WIFI_DHCP_TIMEOUT,
    WIFI_DISCONNECTED,
    WIFI_STACK_FAILED,
    WIFI_CREDENTIALS_REVERTED,
    WIFI_PROVISIONING_ACTIVE,
    // Pool
    POOL_NOT_CONFIGURED,
    POOL_DNS_FAILED,
    POOL_CONNECT_FAILED,
    POOL_TLS_FAILED,
    POOL_AUTH_REJECTED,
    POOL_HANDSHAKE_TIMEOUT,
    POOL_PROTOCOL_ERROR,
    POOL_STALE_JOB,
    POOL_HIGH_REJECT_RATE,
    POOL_ON_FALLBACK,
    POOL_NO_WORK_HASH_PAUSED,
    // Appended rather than grouped: the boot record persists the last critical
    // code by number (flt_last), so inserting would renumber everything after.
    VR_OVER_CURRENT_WARNING,
    VR_INPUT_OVER_VOLTAGE,
    PD_CONTRACT_CHANGED,
    COUNT
};

static constexpr size_t kFaultCodeCount = static_cast<size_t>(FaultCode::COUNT);
static constexpr size_t kFaultMaskWords = (kFaultCodeCount + 63U) / 64U;

static constexpr size_t kFaultDetailMaxChars = 48U;  ///< Including the terminator
static constexpr size_t kFaultIdMaxChars = 32U;      ///< A catalog id, including the terminator
static constexpr size_t kFaultTitleMaxChars = 20U;   ///< Visible characters
static constexpr size_t kFaultTextMaxChars = 96U;    ///< Visible characters (message, hint)
static constexpr size_t kFaultMaxActions = 2U;

struct FaultInfo
{
    FaultCode code;
    const char *id;      ///< Stable snake_case id used in JSON and the API
    const char *title;   ///< Short name for nameplates and banners
    const char *message; ///< What happened
    const char *hint;    ///< What to do
    FaultSource source;
    FaultSeverity severity;
    FaultPolicy policy;
    bool acknowledgeable; ///< Halting faults are refused while still active
    bool halts_mining;    ///< While active, hashing is stopped by this fault
    bool persist_last;    ///< Remembered across a power cycle as "previous critical"
    FaultAction actions[kFaultMaxActions];
};

/**
 * @brief Catalogue entry for a code
 *
 * Out-of-range codes return a safe placeholder entry, never nullptr.
 */
const FaultInfo &getFaultInfo(FaultCode code);

/**
 * @brief Whether the user may acknowledge an outstanding fault right now
 *
 * Refused when the catalogue forbids it, or while a fault that halts mining is
 * still active (a boot-scoped fault reports the past, so it is always allowed).
 */
bool faultAcknowledgeableNow(FaultCode code, bool active);

/// Bounded linear scan of the catalogue ids. Returns false when unknown.
bool faultCodeFromId(const char *id, FaultCode *out_code);

const char *faultSeverityId(FaultSeverity severity);
const char *faultSourceId(FaultSource source);
const char *faultActionId(FaultAction action);

/// Inverse of faultActionId(). Returns false for unknown ids and for NONE/COUNT.
bool faultActionFromId(const char *id, FaultAction *out_action);

/**
 * @brief Map an esp_reset_reason_t value to a boot-scoped fault
 *
 * Takes the reason as a plain int so it stays host-testable.
 *
 * @param reset_reason  esp_reset_reason_t value
 * @param out_code      Fault to raise, set only when the function returns true
 * @return true when the reset was abnormal (panic, watchdog, brownout)
 */
bool faultFromResetReason(int reset_reason, FaultCode *out_code);

/// Short lowercase name for an esp_reset_reason_t value ("panic", "brownout", ...)
const char *resetReasonName(int reset_reason);

} // namespace PMCore
