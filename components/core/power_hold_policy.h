// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file power_hold_policy.h
 * @brief Decides when a thermal, regulator or fan fault holds hashing, and when it may resume
 *
 * A pure state machine: no FreeRTOS, ESP-IDF or NVS calls, and time is passed
 * in (uptime seconds), so the host tests drive it directly. PowerSupervisor
 * (components/supervision) feeds it trips once a second and applies the hold it
 * reports through MiningCoordinator::requestFaultHold().
 *
 * Policy (docs/ERROR_HANDLING.md, Thermal / Fans / Voltage regulator):
 * - Thermal shutdown: resume after at least 180 s held and 60 s cool
 *   (every zone at or below its warning - 10 C). The 4th trip within an hour
 *   latches.
 * - Regulator over-temperature: the same cool-down; 2 automatic restarts per
 *   hour, then latched.
 * - Regulator over-current / over-voltage: resume after 30 s; 1 automatic
 *   restart per 24 h, then latched.
 * - Regulator power-good lost / under-voltage: resume after 30 s (the re-arm
 *   re-initialises the chips); 3 automatic restarts per hour, then latched.
 * - Regulator silent on PMBus: resume once it has answered for 10 s, at least
 *   30 s after the trip; 3 automatic restarts per hour, then latched.
 * - Input power (supply under- or over-voltage): resume once the input has been
 *   good for 30 s, at least 30 s after the trip; never latched, since the cause
 *   is outside the miner.
 * - USB-PD contract changed by the source: resume once the boot contract is
 *   back, the input is good and the regulators answer, for 3 s; no minimum
 *   hold, never latched.
 * - All fans stalled: held while it lasts, never latched.
 * - A latch ends only on restartMining() (the "Restart mining" remedy).
 *
 * Not thread-safe: the caller serialises access.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstdint>

namespace PMCore
{

/// Why hashing is held. FANS is level-triggered; the others are trips.
enum class HoldCause : uint8_t
{
    THERMAL = 0U,
    VR_OVER_TEMP,
    VR_OVER_CURRENT,
    VR_OVER_VOLTAGE,
    VR_POWER_GOOD,
    VR_COMM,
    INPUT_POWER,
    PD_CONTRACT,
    /// No temperature reading at all: resumes once readings are back and cool, never
    /// latches (a lost sensor is not an overheat). Kept just before FANS.
    THERMAL_SENSORS,
    FANS,
    COUNT
};

/// What the caller measured this second, for the conditions a hold waits on.
struct HoldInputs
{
    bool cool;             ///< Every zone has a reading at or below warning - 10 C
    bool fans_all_stalled; ///< Every tracked fan stalled long enough to hold
    bool vr_comm_ok;       ///< Every hash regulator answered this second
    bool input_ok;         ///< Supply voltage within limits this second
    bool pd_contract_ok;   ///< Boot PD contract live, input good, regulators answering
};

static constexpr uint32_t kHoldThermalMinS = 180U;
static constexpr uint32_t kHoldCoolS = 60U;
static constexpr uint32_t kHoldVrElectricalMinS = 30U;
static constexpr uint32_t kHoldVrCommGoodS = 10U;
static constexpr uint32_t kHoldInputGoodS = 30U;
static constexpr uint32_t kHoldPdContractGoodS = 3U;
static constexpr uint32_t kHoldHourS = 3600U;
static constexpr uint32_t kHoldDayS = 24U * 3600U;
/// Trips remembered per cause; one more than the largest restart budget.
static constexpr uint8_t kHoldTripHistory = 4U;

class PowerHoldPolicy
{
  public:
    PowerHoldPolicy();

    /// A trip of @p cause at @p now_s. Ignored while that cause already holds.
    void onTrip(HoldCause cause, uint32_t now_s);

    /// Once a second, with what was measured this second.
    void tick(uint32_t now_s, const HoldInputs &inputs);

    /// Clears every hold and latch, and forgets the trip history.
    void restartMining();

    bool holding() const;
    bool holding(HoldCause cause) const;
    bool latched(HoldCause cause) const;
    bool anyLatched() const;

  private:
    struct CauseState
    {
        uint32_t trips_s[kHoldTripHistory];
        uint8_t trip_count;
        bool holding;
        bool latched;
        uint32_t held_since_s;
        uint32_t good_since_s; ///< 0 while the cause's resume condition is not met
    };

    CauseState causes_[static_cast<uint8_t>(HoldCause::COUNT)];
};

} // namespace PMCore
