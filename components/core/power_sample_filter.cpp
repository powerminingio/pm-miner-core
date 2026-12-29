// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file power_sample_filter.cpp
 * @brief Running median of the last few input-power readings
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "power_sample_filter.h"

#include <cmath>

namespace PMCore
{

void powerMedianAdd(PowerSampleMedian *filter, float watts)
{
    if (filter == nullptr)
    {
        return;
    }
    if (std::isnan(static_cast<double>(watts)) || (watts <= 0.0F))
    {
        return;
    }

    filter->samples[filter->head] = watts;
    filter->head = static_cast<uint8_t>((filter->head + 1U) % kPowerMedianWindow);
    if (filter->count < kPowerMedianWindow)
    {
        filter->count = static_cast<uint8_t>(filter->count + 1U);
    }
}

bool powerMedianGet(const PowerSampleMedian &filter, float *out_watts)
{
    if ((out_watts == nullptr) || (filter.count < kPowerMedianMinSamples) ||
        (filter.count > kPowerMedianWindow))
    {
        return false;
    }

    // Order does not matter once sorted, so the ring is copied as stored.
    float sorted[kPowerMedianWindow] = {};
    for (uint8_t i = 0U; i < filter.count; i++)
    {
        sorted[i] = filter.samples[i];
    }
    for (uint8_t i = 1U; i < filter.count; i++)
    {
        const float value = sorted[i];
        uint8_t j = i;
        while ((j > 0U) && (sorted[j - 1U] > value))
        {
            sorted[j] = sorted[j - 1U];
            j = static_cast<uint8_t>(j - 1U);
        }
        sorted[j] = value;
    }

    *out_watts = sorted[(filter.count - 1U) / 2U];
    return true;
}

void powerMedianReset(PowerSampleMedian *filter)
{
    if (filter == nullptr)
    {
        return;
    }
    filter->head = 0U;
    filter->count = 0U;
}

} // namespace PMCore
