// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file recent_work_ring.h
 * @brief The last dispatched works, for matching an ASIC result to the work it was found on
 *
 * Owned by value by MiningCoordinator. No lock of its own: every method runs with the coordinator's
 * mutex held, where the coordinator ran the same code before (the Locked suffix).
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "asic/asic_interface.h"
#include <cstdint>

namespace PMMining
{

class RecentWorkRing
{
  public:
    static constexpr uint8_t kRecentWorksSize = 32;

    /// Store one dispatched work in the next slot and give it the next dispatch
    /// sequence. Caller holds the lock.
    void recordDispatchLocked(const PMAsic::MiningWork &work);

    /// Newest-first scan for the work a result was found on; copies it to
    /// @p out_work with its dispatch sequence. Caller holds the lock.
    bool findRecentWorkLocked(const PMAsic::MiningResult &result, PMAsic::MiningWork *out_work,
                              uint32_t *out_dispatch_seq) const;

    /// Clean job, connectivity or maintenance reset: forget every stored work. The
    /// dispatch sequence keeps counting. Caller holds the lock.
    void clearLocked();

  private:
    /// Recent works ring buffer for result-to-job correlation.
    /// Normal results match by (job_id, extranonce2). Results with a driver
    /// dispatch header may match by job_id and use the driver snapshot.
    ///
    /// The cache is about 45 KB, the largest static object in the firmware, so it is placed in
    /// PSRAM.
    ///
    /// A **static** data member because EXT_RAM_BSS_ATTR cannot attach to an
    /// instance member; the attribute lives on the out-of-line definition in
    /// recent_work_ring.cpp. The indices below stay per-instance, so this only
    /// holds because there is exactly one MiningCoordinator (createMining()'s
    /// function-local static, registered once as component "mining") and so one
    /// of these. A second instance would index shared storage.
    static PMAsic::MiningWork recent_works_[kRecentWorksSize];
    uint8_t recent_works_idx_ = 0;
    uint8_t recent_works_count_ = 0;
    /// Monotonic per-dispatch id, paired with recent_works_ by slot. Duplicate
    /// identity keys on it rather than the ring slot (adaptive_work_rotation.h).
    uint32_t work_dispatch_seq_ = 0U;
    uint32_t recent_work_seq_[kRecentWorksSize] = {};
};

} // namespace PMMining
