// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file zone_state_filter.cpp
 * @brief Confirms a thermal zone's escalation before the controller acts on it
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "zone_state_filter.h"

namespace PMThermal
{

uint8_t confirmZoneRank(uint8_t confirmed, uint8_t candidate, ZoneEscalation *escalation)
{
    if (escalation == nullptr)
    {
        return candidate;
    }

    if (candidate <= confirmed)
    {
        escalation->pending_rank = 0U;
        escalation->count = 0U;
        return candidate;
    }

    if ((escalation->count == 0U) || (candidate < escalation->pending_rank))
    {
        escalation->pending_rank = candidate;
    }
    if (escalation->count < UINT8_MAX)
    {
        escalation->count = static_cast<uint8_t>(escalation->count + 1U);
    }

    if (escalation->count < ZONE_ESCALATE_SAMPLES)
    {
        return confirmed;
    }

    const uint8_t adopted = escalation->pending_rank;
    escalation->pending_rank = 0U;
    escalation->count = 0U;
    return adopted;
}

} // namespace PMThermal
