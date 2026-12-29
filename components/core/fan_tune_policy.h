// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file fan_tune_policy.h
 * @brief Run a capped mining mode at the most hashrate its fan-speed cap can cool
 *
 * Pure policy, one tick per second. The fan holds the mode's target temperature up to its RPM cap
 * (ThermalController::setFanCap()), so fan and temperature together say how much of the cooling is
 * in use:
 *
 * - over:  the fan is at its limit and the hottest zone is above the target
 * - under: the fan has room below its limit, or cannot run slow enough to let the zone
 *          reach its target
 * - in band: neither
 *
 * The best point under a heat limit is the lowest voltage that stays green at the highest
 * clock the fan can cool, so the policy moves both, both ways: voltage up when quality is
 * below green, down when it has margin; clock up with room, down without. Per move it
 * settles, then compares one-minute means and judges once they stop trending, or as soon as
 * the trend agrees with the verdict (a cold heatsink after boot must not read as room).
 * It never stops: a warmer room moves the point down, a cooler one up.
 *
 * The chip sorts its own core groups over its clock lanes underneath; this policy only sets
 * the base clock and the rail. MiningCoordinator (components/mining) reads the inputs on
 * mine_results and applies a move through DvfsController::applyTunePoint().
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstdint>

namespace PMCore
{

enum class FanTuneState : uint8_t
{
    IDLE,   ///< No capped mode, or not hashing
    TUNING, ///< Looking for the mode's point
    SETTLED ///< Found it once; small moves follow the room temperature
};

enum class HeatState : uint8_t
{
    UNKNOWN,
    UNDER,
    IN_BAND,
    OVER
};

/// "idle", "tuning", "settled"
const char *fanTuneStateName(FanTuneState state);
/// "unknown", "under", "in_band", "over"
const char *heatStateName(HeatState heat);

/// How hard the cooling works, once a second (PowerSupervisor publishes it).
struct HeatSample
{
    bool valid;          ///< a capped mode and a temperature reading
    float temperature_c; ///< the zone that controls the fan
    float target_c;
    uint8_t fan_pct;     ///< duty cooling asks for
    uint8_t limit_pct;   ///< highest duty the cap allows
    uint16_t rpm;
    uint16_t cap_rpm;
};

struct FanTuneLimits
{
    uint32_t clock_step_mhz;   ///< 0 disables the policy
    uint32_t voltage_step_mv;  ///< per-ASIC; 0 disables the policy
    uint32_t max_voltage_mv;   ///< per-ASIC ceiling
    float min_quality;         ///< green: a window mean at or above this
};

struct FanTuneInputs
{
    bool hashing;        ///< not held, gated, idle or in maintenance
    uint32_t mode_index; ///< a change of mode or preset starts over
    uint32_t preset_mhz;
    uint32_t preset_mv;
    uint32_t clock_mhz;  ///< the point's clock (saved asic_frequency)
    uint32_t voltage_mv; ///< the point's per-ASIC voltage
    uint32_t live_mhz;   ///< the chain's clock now: lower while the governor holds it down
    float quality;       ///< lowest chip quality; negative = no reading this second
    HeatSample heat;
};

struct FanTuneStep
{
    bool move;           ///< run the mode at clock_mhz / voltage_mv from now on
    bool save;           ///< store the present point as this unit's, then call saved()
    uint32_t clock_mhz;
    uint32_t voltage_mv;
};

/// What /api/status reports.
struct FanTuneStatus
{
    bool enabled;
    FanTuneState state;
    HeatState heat;      ///< last judged window
    uint32_t clock_mhz;
    uint32_t voltage_mv;
    float quality_mean;  ///< last judged window; negative = none yet
};

class FanTunePolicy
{
  public:
    /// After a move, before the first window: the chip re-sorts its core groups.
    static constexpr uint32_t kSettleS = 120U;
    static constexpr uint32_t kWindowS = 60U;
    /// Judge anyway after this many windows without a steady pair.
    static constexpr uint32_t kMaxWindows = 10U;
    /// Window-to-window change that still counts as steady.
    static constexpr float kSteadyTempC = 0.3f;
    static constexpr float kSteadyFanPct = 1.0f;
    /// Above the target by more than this, with the fan at its limit, is over.
    static constexpr float kOverC = 1.0f;
    /// The fan further than this below its limit is under...
    static constexpr float kBandPct = 3.0f;
    /// ...and so is a zone this far below its target: the fan is at its slowest.
    static constexpr float kUnderC = 2.0f;
    /// Quality this far above green has voltage to give.
    static constexpr float kTrimMargin = 0.004f;
    static constexpr uint32_t kMaxClockSteps = 4U;
    /// A step of voltage for every this much quality missing or spare, at most kMaxVoltageSteps.
    static constexpr float kQualityPerStep = 0.001f;
    static constexpr uint32_t kMaxVoltageSteps = 4U;
    /// Fewer on the way down: a good chip's quality falls off a knee.
    static constexpr uint32_t kMaxTrimSteps = 2U;
    /// Quality falling this much from one second to the next is a chip that failed, not a rail too
    /// low: a healthy chip moves by a few hundredths at most, even across a clock step. Not a
    /// floor: a chip that is steadily low needs its voltage.
    static constexpr float kQualityCollapse = 0.05f;
    /// Excess heat above which voltage and clock go down together.
    static constexpr float kBigExcess = 0.03f;
    static constexpr float kMinClockFraction = 0.6f;
    static constexpr uint32_t kMaxClockAbovePresetMhz = 150U;
    static constexpr uint32_t kMaxVoltageBelowPresetMv = 30U;
    /// In-band windows in a row that settle the point, and heat windows that move a settled one.
    static constexpr uint32_t kSettledWindows = 2U;
    static constexpr uint32_t kSettledHeatVotes = 5U;
    static constexpr uint32_t kSaveIntervalS = 3600U;
    /// A governor hold this long without a step is there to stay (the USB-PD budget restores
    /// only when the draw would fit): take a clock under it instead of waiting.
    static constexpr uint32_t kHoldAdoptS = 120U;
    /// What did not work (a red voltage, a clock ceiling) is tried again after a day.
    static constexpr uint32_t kForgetS = 86400U;

    void configure(const FanTuneLimits &limits);

    bool enabled() const
    {
        return (limits_.clock_step_mhz != 0U) && (limits_.voltage_step_mv != 0U);
    }

    /// One 1 Hz pass. A move that fails is simply asked for again by a later window.
    FanTuneStep tick(const FanTuneInputs &in);

    /// Whether the save from tick() took; a failed one is asked for again.
    void saved(bool ok);

    FanTuneStatus status() const;

  private:
    struct Means
    {
        float temperature_c;
        float fan_pct;
        float limit_pct;
        float target_c;
        float quality; ///< negative = no reading in the window
    };

    void startOver(const FanTuneInputs &in);
    void startWindows(uint32_t settle_s);
    void addSample(const FanTuneInputs &in);
    Means closeWindow();
    static HeatState classify(const Means &m);
    /// Whether this window can be judged: steady, agreeing with its trend, or overdue.
    bool judgeable(const Means &m, HeatState heat) const;
    FanTuneStep judge(const FanTuneInputs &in, const Means &m, HeatState heat);
    /// Millivolts quality can spare at this point; 0 = none.
    uint32_t spareVoltage(const FanTuneInputs &in, float quality) const;
    uint32_t clockDown(const FanTuneInputs &in, float excess) const;
    uint32_t clockUp(const FanTuneInputs &in, const Means &m) const;
    /// The governor has the clock: wait for it, or go under a hold that stays.
    void waitForGovernor(const FanTuneInputs &in, FanTuneStep *out);

    FanTuneLimits limits_ = {};
    FanTuneState state_ = FanTuneState::IDLE;
    HeatState heat_ = HeatState::UNKNOWN;
    bool have_mode_ = false;
    uint32_t mode_index_ = 0U;
    uint32_t preset_mhz_ = 0U;
    uint32_t preset_mv_ = 0U;
    uint32_t clock_mhz_ = 0U;
    uint32_t voltage_mv_ = 0U;

    uint32_t settle_left_s_ = 0U;
    uint32_t samples_ = 0U;
    uint32_t quality_samples_ = 0U;
    float temp_sum_ = 0.0f;
    float fan_sum_ = 0.0f;
    float limit_sum_ = 0.0f;
    float quality_sum_ = 0.0f;
    float target_c_ = 0.0f;
    bool have_previous_ = false;
    Means previous_ = {};
    uint32_t windows_ = 0U;

    bool held_down_ = false;       ///< the governor pulled the clock back since the last move
    uint32_t held_mhz_ = 0U;       ///< the clock it holds...
    uint32_t held_s_ = 0U;         ///< ...and for how long without a step
    uint32_t in_band_windows_ = 0U;
    uint32_t heat_votes_ = 0U;
    uint32_t red_mv_ = 0U;         ///< voltage last seen below green...
    uint32_t red_mhz_ = 0U;        ///< ...and the clock it was at
    uint32_t ceiling_mhz_ = 0U;    ///< clock that cannot be held: below green at the voltage
                                   ///< ceiling, or over the power budget; 0 = none
    uint32_t remembered_s_ = 0U;   ///< age of the two above
    float quality_mean_ = -1.0f;
    float last_quality_ = -1.0f;   ///< a second ago; negative = no reading

    bool save_pending_ = false;
    bool have_saved_ = false;
    uint32_t saved_mhz_ = 0U;
    uint32_t saved_mv_ = 0U;
    uint32_t since_save_s_ = 0U;
};

/// One publisher each (thermal_mon the heat, mine_results the status), readable from any task.
void publishHeatSample(const HeatSample &sample);
HeatSample heatSample();
void publishFanTuneStatus(const FanTuneStatus &status);
FanTuneStatus fanTuneStatus();

} // namespace PMCore
