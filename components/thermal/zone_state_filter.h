// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file zone_state_filter.h
 * @brief Confirms a thermal zone's escalation before the controller acts on it
 *
 * Each zone's state comes from one temperature reading per 1 Hz poll: an A3197 PVT conversion or a
 * SiC450 READ_TEMPERATURE. A single reading at or over the shutdown threshold must not hold hashing
 * for minutes and count toward the thermal latch, nor one over the warning threshold back the clock
 * off. So a hotter state is adopted only once it has been seen on ZONE_ESCALATE_SAMPLES polls in a
 * row; a cooler one is adopted at once.
 *
 * Works on state ranks (NORMAL 0 .. SHUTDOWN 3) so it carries no FreeRTOS or
 * ESP-IDF dependency and the host tests drive it directly.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstdint>

namespace PMThermal
{

/// Polls in a row a hotter state must be seen before it is adopted.
static constexpr uint8_t ZONE_ESCALATE_SAMPLES = 2U;

/// Escalation waiting for confirmation. Valid when zero-initialised.
struct ZoneEscalation
{
    uint8_t pending_rank; ///< Lowest hotter rank seen in the current run
    uint8_t count;        ///< Polls in a row that were hotter than the confirmed rank
};

/**
 * @brief The rank a zone takes this poll
 *
 * A @p candidate above @p confirmed is adopted only on the ZONE_ESCALATE_SAMPLES-th
 * hotter poll in a row, and then at the lowest rank those polls agreed on. A
 * candidate at or below @p confirmed is adopted at once and drops anything pending.
 */
uint8_t confirmZoneRank(uint8_t confirmed, uint8_t candidate, ZoneEscalation *escalation);

} // namespace PMThermal
