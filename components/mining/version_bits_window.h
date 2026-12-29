// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file version_bits_window.h
 * @brief Version-bits telemetry of the results in one 30 s window
 *
 * Owned by value by MiningCoordinator. Touched only by the poll task, with no lock, exactly as the
 * coordinator's members were. The coordinator logs the window and resets it.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstdint>

namespace PMMining
{

class VersionBitsWindow
{
  public:
    static constexpr uint8_t kMaxUniqueVbits = 128;

    /// One result's version bits. Poll task only.
    void record(uint16_t vb);

    /// Start a new window. Poll task only.
    void reset();

    /// Every result in the window had the same version bits, and there were more
    /// than five: version rolling is not expanding the search.
    bool rollingStuck() const
    {
        return (vbits_min_ == vbits_max_) && (vbits_total_ > 5U);
    }

    uint32_t total() const
    {
        return vbits_total_;
    }
    uint16_t minBits() const
    {
        return vbits_min_;
    }
    uint16_t maxBits() const
    {
        return vbits_max_;
    }
    /// Distinct values seen, capped at kMaxUniqueVbits.
    uint8_t uniqueCount() const
    {
        return vbits_unique_count_;
    }

  private:
    uint16_t vbits_seen_[kMaxUniqueVbits] = {};
    uint8_t vbits_unique_count_ = 0;
    uint16_t vbits_min_ = UINT16_MAX;
    uint16_t vbits_max_ = 0;
    uint32_t vbits_total_ = 0;
};

} // namespace PMMining
