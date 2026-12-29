// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file celebration_latches.h
 * @brief The block-found and personal-best moments the display and LEDs celebrate
 *
 * Owned by value by MiningCoordinator. No lock of its own: every method runs with the coordinator's
 * mutex held, exactly where the coordinator ran the same assignments before (the Locked suffix).
 * Time is passed in, never read here.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstdint>

namespace PMMining
{

class CelebrationLatches
{
  public:
    /// A share met the network target (or the serial command simulated one).
    void latchBlockFoundLocked(uint64_t now_ms)
    {
        block_found_active_ = true;
        block_found_latched_ms_ = now_ms;
    }

    /// The UI dismissed the celebration; the latch time is kept.
    void clearBlockFoundLocked()
    {
        block_found_active_ = false;
    }

    bool blockFoundActiveLocked() const
    {
        return block_found_active_;
    }

    uint64_t blockFoundLatchedMsLocked() const
    {
        return block_found_latched_ms_;
    }

    /// The lifetime best was beaten; @p previous is the best it replaced.
    void latchPersonalBestLocked(uint64_t previous, uint64_t now_ms)
    {
        personal_best_prev_ = previous;
        personal_best_latched_ms_ = now_ms;
    }

    /// esp_timer ms of the last new personal best; 0 if none this boot.
    uint64_t personalBestLatchedMsLocked() const
    {
        return personal_best_latched_ms_;
    }

    uint64_t personalBestPreviousLocked() const
    {
        return personal_best_prev_;
    }

  private:
    uint64_t block_found_latched_ms_ = 0U;
    uint64_t personal_best_latched_ms_ = 0U;
    uint64_t personal_best_prev_ = 0U;
    bool block_found_active_ = false;
};

} // namespace PMMining
