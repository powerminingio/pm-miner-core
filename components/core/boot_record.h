// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file boot_record.h
 * @brief What happened before this boot: reset reason, crash counters, last fault
 *
 * Two tiers:
 * - An RTC_NOINIT record that survives software resets, panics and watchdogs,
 *   but not a power-on. It holds the boot sequence number and the count of
 *   consecutive abnormal resets.
 * - NVS keys, written only from tasks with internal-RAM stacks: a lifetime boot
 *   count and the last critical fault, so a cause survives the power-cycle that
 *   usually remedies it.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace PMCore
{

class ConfigManager;

struct BootRecordInfo
{
    int reset_reason = 0;              ///< esp_reset_reason_t of this boot
    uint32_t boot_seq = 0U;            ///< Boots since power-on (RTC)
    uint32_t boot_count = 0U;          ///< Lifetime boots (NVS); 0 until config is ready
    uint8_t consecutive_abnormal = 0U; ///< Panics / watchdogs / brownouts in a row
    bool stable = false;               ///< This boot reached bootRecordMarkStable()
};

/**
 * @brief Read and update the RTC record, raise reset-reason faults
 *
 * Call first thing in app_main, before anything can crash.
 */
void bootRecordBegin();

/**
 * @brief Second half of boot bookkeeping, once ConfigManager is initialised
 *
 * Bumps the lifetime boot count and turns a persisted last-critical fault into
 * system_previous_critical for this boot.
 */
void bootRecordOnConfigReady(ConfigManager &cfg);

/// This boot has run long enough to count as healthy: reset the abnormal streak.
void bootRecordMarkStable();

/**
 * @brief The factory reset could not erase NVS and is about to restart anyway
 *
 * Kept in the RTC record, so the next boot raises system_factory_reset_failed
 * once. Safe from any task (no NVS, no flash).
 */
void bootRecordMarkFactoryResetFailed();

/**
 * @brief ASIC-recovery reboots in a row (RTC; a power-on zeroes it)
 *
 * The recovery ladder reboots at most twice before it latches; the count
 * clears once the hash engines have been stable for a while, or on
 * "Restart mining". Safe from any task (no NVS, no flash).
 */
uint8_t bootRecordRecoveryReboots();
void bootRecordNoteRecoveryReboot();
void bootRecordClearRecoveryReboots();

/**
 * @brief Persist work queued by the fault registry. Call from the stats task.
 *
 * Writes NVS, so it must run on a task whose stack is in internal RAM.
 */
void bootRecordServicePersist(ConfigManager &cfg);

BootRecordInfo bootRecordGetInfo();

/// Boot-loop guard: this many crash / watchdog / brownout resets in a row hold
/// hashing; kBootLoopSafeModeResets go to safe mode instead.
static constexpr uint8_t kBootLoopHoldResets = 3U;
static constexpr uint8_t kBootLoopSafeModeResets = 5U;

enum class BootLoopAction : uint8_t
{
    NONE,         ///< Boot normally
    HOLD_HASHING, ///< Raise SYSTEM_BOOT_LOOP and hold hashing until "Restart mining"
    SAFE_MODE     ///< Raise SYSTEM_BOOT_LOOP and stop the boot in safe mode
};

/// What the boot-loop guard does for a run of consecutive abnormal resets.
BootLoopAction bootLoopAction(uint8_t consecutive_abnormal);

#if defined(PM_HOST_TEST)
/// Make the next bootRecordBegin() see a fresh RTC record (simulates a power-on wipe).
void bootRecordInvalidateForTest();
#endif

} // namespace PMCore
