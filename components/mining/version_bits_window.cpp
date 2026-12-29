// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file version_bits_window.cpp
 * @brief Version-bits telemetry window
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "mining/version_bits_window.h"

namespace PMMining
{

void VersionBitsWindow::record(uint16_t vb)
{
    // Track version_bits for telemetry
    vbits_total_++;
    if (vb < vbits_min_)
    {
        vbits_min_ = vb;
    }
    if (vb > vbits_max_)
    {
        vbits_max_ = vb;
    }
    if (vbits_unique_count_ < kMaxUniqueVbits)
    {
        bool found = false;
        for (uint8_t i = 0; i < vbits_unique_count_; i++)
        {
            if (vbits_seen_[i] == vb)
            {
                found = true;
                break;
            }
        }
        if (!found)
        {
            vbits_seen_[vbits_unique_count_++] = vb;
        }
    }
}

void VersionBitsWindow::reset()
{
    vbits_min_ = UINT16_MAX;
    vbits_max_ = 0;
    vbits_unique_count_ = 0;
    vbits_total_ = 0;
}

} // namespace PMMining
