// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file fault_injection.h
 * @brief Fault injection for tests: make a driver report a chosen fault for a while
 *
 * The registry is always compiled and costs one relaxed atomic load per check,
 * but nothing arms it in a release image: the only setter is
 * POST /api/debug/inject, which http_server.cpp registers only with
 * CONFIG_PM_DEBUG_FAULT_INJECTION (`tools/build_pipeline.py <board>
 * --debug-inject`). Drivers fold an armed fault into what they read from the
 * hardware, so the real decode and policy paths run on top of it.
 *
 * Safe from any task; never call it from an ISR.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstdint>

namespace PMCore
{

/// NVS keys of the test-image boot failures (never acted on in a release image):
/// 1 fails the next boot before the hash rail starts (safe mode), 2 fails the
/// rail's start (degraded boot); the peripheral key is a bitmask of optional
/// output types whose init fails. The inject endpoint sets and clears them;
/// system_init acts on them.
inline constexpr const char *NVS_KEY_DEBUG_BOOT_FAIL = "dbg_bootfail";
inline constexpr const char *NVS_KEY_DEBUG_PERIPHERAL_FAIL = "dbg_periphfail";

enum class InjectedFault : uint8_t
{
    VR_COMM_LOST = 0U,   ///< every PMBus transaction to a regulator fails
    VR_PG_LOST,          ///< STATUS_WORD POWER_GOOD# set
    VR_UNDER_VOLTAGE,    ///< STATUS_VOUT VOUT_UV_FAULT set
    VR_OC_WARN,          ///< STATUS_IOUT IOUT_OC_WARNING set
    VR_OC_FAULT,         ///< STATUS_IOUT IOUT_OC_FAULT set
    VR_INPUT_UV_WARN,    ///< STATUS_INPUT VIN_UV_WARNING set
    VR_INPUT_UV_FAULT,   ///< STATUS_INPUT VIN_UV_FAULT set
    VR_INPUT_OV,         ///< STATUS_INPUT VIN_OV_FAULT set and READ_VIN reads 20 V
    VR_ENABLE_FAIL,      ///< the regulator's start() fails as if power-good never came
    ASIC_TEMP_INVALID,   ///< the ASIC temperature adapter reports no reading
    ASIC_FREQ_FAIL,      ///< the A3197's setFrequency() fails before touching the PLL
    ASIC_CMD_TIMEOUT,    ///< every queued ASIC command times out without being sent
    ASIC_RESULTS_DROPPED, ///< every polled result is lost as a full queue would lose it
    THERMAL_STALL,       ///< thermal_mon parks before its next cycle until disarmed
    PD_SOFT_RESET,       ///< one USB-PD soft reset without re-selecting the contract
    COUNT
};

static constexpr uint32_t kInjectedFaultMaxDurationMs = 600000U;

/// Wire name of @p fault ("vr_comm_lost", ...), or nullptr for COUNT.
const char *injectedFaultName(InjectedFault fault);

/// Parse a wire name. Returns false for an unknown name.
bool injectedFaultFromName(const char *name, InjectedFault *out);

/// Arm @p fault for @p duration_ms (clamped to kInjectedFaultMaxDurationMs); 0 disarms it.
void injectFault(InjectedFault fault, uint32_t duration_ms);

/// Disarm everything.
void clearInjectedFaults();

/// True while @p fault is armed.
bool faultInjected(InjectedFault fault);

/// True while any fault is armed (one cheap check before the per-fault ones).
bool anyFaultInjected();

/// Tests only: ask the 1 Hz governor pass to set every hash regulator's over-current limit to @p
/// current_ma, or back to the board value with 0. Used to provoke a real over-current trip.
void requestInjectedCurrentLimit(uint32_t current_ma);

/// Take a pending current-limit request. True (and @p out_ma set) when one was pending.
bool takeInjectedCurrentLimit(uint32_t *out_ma);

} // namespace PMCore
