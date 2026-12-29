// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file maintenance_state.cpp
 * @brief The heavy-path claim, the maintenance clock and the hashrate hold
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "mining/maintenance_state.h"

namespace PMMining
{

void MaintenanceState::start(bool enabled, uint32_t interval_ms, uint64_t now_ms)
{
    enabled_ = enabled;
    interval_ms_ = interval_ms;
    last_ms_ = enabled ? now_ms : 0U;
    in_progress_ = false;
}

void MaintenanceState::stop()
{
    enabled_ = false;
    interval_ms_ = 0U;
    last_ms_ = 0U;
    in_progress_ = false;
}

void MaintenanceState::claimLocked()
{
    in_progress_ = true;
}

bool MaintenanceState::tryClaimLocked()
{
    if (in_progress_)
    {
        return false;
    }
    in_progress_ = true;
    return true;
}

void MaintenanceState::releaseLocked()
{
    in_progress_ = false;
}

bool MaintenanceState::claimPeriodicIfDueLocked(uint64_t now_ms, uint64_t *out_last_ms,
                                                uint32_t *out_interval_ms)
{
    *out_last_ms = last_ms_;
    *out_interval_ms = interval_ms_;
    if (enabled_ && !in_progress_ && (last_ms_ != 0U) && (interval_ms_ > 0U) &&
        ((now_ms - last_ms_) >= static_cast<uint64_t>(interval_ms_)))
    {
        in_progress_ = true;
        return true;
    }
    return false;
}

void MaintenanceState::requestPgoodRecoveryLocked()
{
    pgood_recovery_pending_ = true;
}

void MaintenanceState::claimPgoodRecoveryLocked()
{
    pgood_recovery_pending_ = false;
    in_progress_ = true;
}

void MaintenanceState::dropPgoodRecoveryLocked()
{
    pgood_recovery_pending_ = false;
}

void MaintenanceState::noteReinitDoneLocked(uint64_t end_ms)
{
    last_ms_ = end_ms;
    pgood_recovery_pending_ = false;
}

uint64_t HashrateHold::select(uint64_t raw_hps, uint64_t hold_hps, bool hold_active)
{
    if (hold_active && (hold_hps > raw_hps))
    {
        return hold_hps;
    }
    return raw_hps;
}

uint64_t HashrateHold::report(uint64_t raw_hps, uint64_t hold_hps, bool hold_active, bool gated,
                              bool work_or_maintenance)
{
    if (gated || !work_or_maintenance)
    {
        return 0U;
    }
    return select(raw_hps, hold_hps, hold_active);
}

void HashrateHold::clear()
{
    value_hps_ = 0U;
    until_ms_ = 0U;
}

void HashrateHold::captureLocked(uint64_t pre_hps)
{
    if (pre_hps > 0U)
    {
        value_hps_ = pre_hps;
    }
}

void HashrateHold::noteLiveLocked(uint64_t raw_hps)
{
    value_hps_ = raw_hps;
}

void HashrateHold::holdAfterReinitLocked(uint64_t end_ms)
{
    until_ms_ = end_ms + static_cast<uint64_t>(kHoldAfterReinitMs);
}

} // namespace PMMining
