// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file fault_registry.h
 * @brief Process-wide registry of active and latched faults
 *
 * Producers call raise()/clear()/set() whenever they detect or stop detecting a
 * condition; consumers (gateway JSON, display, LEDs, web) read snapshots. Every
 * call is O(1) or O(kFaultCodeCount), never blocks and never allocates.
 *
 * Rules for producers:
 * - Task context only. An ISR must defer to a task first.
 * - raise() on an already-active fault only refreshes it; calling set() every
 *   poll cycle is cheap.
 * - The registry never touches NVS or flash, so it is safe from tasks whose
 *   stacks live in PSRAM. Persisting "last critical fault" is done by the stats
 *   task through takePendingPersist().
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_err.h"
#include "fault_codes.h"

namespace PMCore
{

/// Plain data (no member initialisers) so arrays of it can live in .ext_ram.bss.
struct FaultRecord
{
    FaultCode code;
    bool active;           ///< The producer still reports the condition
    bool latched;          ///< Outstanding after clearing until acknowledged
    bool acknowledged;     ///< The user has seen it (resets on a new episode)
    uint16_t count;        ///< Episodes (rising edges) this boot, saturating
    uint32_t first_raised_s; ///< Uptime of the first episode this boot
    uint32_t last_raised_s;  ///< Uptime of the last raise() or refresh
    uint32_t cleared_s;      ///< Uptime of the last clear; 0 while active
    char detail[kFaultDetailMaxChars];
};

struct FaultSummary
{
    FaultSeverity worst_severity = FaultSeverity::INFO;
    bool any_outstanding = false;
    uint8_t active_count = 0U;
    uint8_t outstanding_count = 0U;
    uint8_t unacknowledged_count = 0U;
    bool mining_halted = false;              ///< An active fault halts mining
    FaultCode halt_code = FaultCode::COUNT;  ///< The highest-priority halting fault
    FaultCode top_code = FaultCode::COUNT;   ///< Highest-priority unacknowledged fault
    uint32_t generation = 0U;
};

enum class FaultCollectFilter : uint8_t
{
    OUTSTANDING = 0U,           ///< Active or latched
    OUTSTANDING_UNACKNOWLEDGED, ///< ...and not acknowledged (only tests collect this)
    HISTORY                     ///< Seen at least once this boot
};

class FaultRegistry
{
  public:
    static FaultRegistry &instance();

    /// @return true on a rising edge (the fault was not active before)
    bool raise(FaultCode code, const char *detail = nullptr);

    /// @return true on a falling edge (the fault was active before)
    bool clear(FaultCode code);

    /// raise() when condition is true, clear() otherwise. For polled producers.
    void set(FaultCode code, bool condition, const char *detail = nullptr);

    /**
     * @brief Acknowledge a fault
     *
     * @return ESP_OK; ESP_ERR_NOT_FOUND when it is not outstanding;
     *         ESP_ERR_NOT_SUPPORTED when the catalogue forbids it;
     *         ESP_ERR_INVALID_STATE when it halts mining and is still active
     */
    esp_err_t acknowledge(FaultCode code);

    /// Acknowledge every fault that allows it. @return how many were acknowledged
    size_t acknowledgeAll();

    bool isActive(FaultCode code) const;
    bool isOutstanding(FaultCode code) const;
    bool getRecord(FaultCode code, FaultRecord *out_record) const;

    /**
     * @brief Copy records matching @p filter, highest priority first
     *
     * Priority: severity, then active before latched, then most recent.
     * @return number of records written (at most @p max_count)
     */
    size_t collect(FaultCollectFilter filter, FaultRecord *out_records, size_t max_count) const;

    FaultSummary getSummary() const;

    /// Bumps on every edge, acknowledgement or detail change. Test probe: firmware reads
    /// FaultSummary::generation from getSummary() instead.
    uint32_t generation() const;

    /**
     * @brief Hand the latest raised persist_last fault to the persisting task
     *
     * @return true once per raised persist_last fault; false when nothing is pending
     */
    bool takePendingPersist(FaultCode *out_code, char *out_detail, size_t detail_len);

#if defined(PM_HOST_TEST)
    void resetForTest();
#endif

  private:
    FaultRegistry() = default;
    FaultRegistry(const FaultRegistry &) = delete;
    FaultRegistry &operator=(const FaultRegistry &) = delete;
};

} // namespace PMCore
