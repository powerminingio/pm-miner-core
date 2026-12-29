// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file fan_tune_policy.cpp
 * @brief Tune a capped mining mode to its fan-speed cap (see the header)
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "fan_tune_policy.h"

#include "frequency_governor.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

namespace PMCore
{

namespace
{
/// Heat flows with the rise over the room. The room is not measured; a wrong guess only
/// sizes a step, the next window corrects it.
constexpr float kRoomC = 25.0f;
/// Cooling grows slower than fan speed: a tenth more air carries about 7 % more heat.
constexpr float kCoolingPerFan = 0.7f;
/// Take this much of the room found: overshooting costs a move back (bitcube.local bounced
/// 596 -> 620 -> 596 MHz at 0.8).
constexpr float kUpCaution = 0.5f;
} // namespace

const char *fanTuneStateName(FanTuneState state)
{
    switch (state)
    {
    case FanTuneState::TUNING:
        return "tuning";
    case FanTuneState::SETTLED:
        return "settled";
    case FanTuneState::IDLE:
    default:
        return "idle";
    }
}

const char *heatStateName(HeatState heat)
{
    switch (heat)
    {
    case HeatState::UNDER:
        return "under";
    case HeatState::IN_BAND:
        return "in_band";
    case HeatState::OVER:
        return "over";
    case HeatState::UNKNOWN:
    default:
        return "unknown";
    }
}

void FanTunePolicy::configure(const FanTuneLimits &limits)
{
    limits_ = limits;
    have_mode_ = false;
    state_ = FanTuneState::IDLE;
}

void FanTunePolicy::startWindows(uint32_t settle_s)
{
    settle_left_s_ = settle_s;
    samples_ = 0U;
    quality_samples_ = 0U;
    temp_sum_ = 0.0f;
    fan_sum_ = 0.0f;
    limit_sum_ = 0.0f;
    quality_sum_ = 0.0f;
    have_previous_ = false;
    windows_ = 0U;
}

void FanTunePolicy::startOver(const FanTuneInputs &in)
{
    have_mode_ = true;
    mode_index_ = in.mode_index;
    preset_mhz_ = in.preset_mhz;
    preset_mv_ = in.preset_mv;
    state_ = FanTuneState::TUNING;
    heat_ = HeatState::UNKNOWN;
    held_down_ = false;
    in_band_windows_ = 0U;
    heat_votes_ = 0U;
    red_mv_ = 0U;
    red_mhz_ = 0U;
    ceiling_mhz_ = 0U;
    remembered_s_ = 0U;
    quality_mean_ = -1.0f;
    save_pending_ = false;
    // A point other than the preset is the one saved for this mode.
    have_saved_ = (in.clock_mhz != in.preset_mhz) || (in.voltage_mv != in.preset_mv);
    saved_mhz_ = in.clock_mhz;
    saved_mv_ = in.voltage_mv;
    since_save_s_ = kSaveIntervalS;
    startWindows(kSettleS);
}

void FanTunePolicy::addSample(const FanTuneInputs &in)
{
    temp_sum_ += in.heat.temperature_c;
    fan_sum_ += static_cast<float>(in.heat.fan_pct);
    limit_sum_ += static_cast<float>(in.heat.limit_pct);
    target_c_ = in.heat.target_c;
    samples_++;
    if (in.quality >= 0.0f)
    {
        quality_sum_ += in.quality;
        quality_samples_++;
    }
}

FanTunePolicy::Means FanTunePolicy::closeWindow()
{
    const float n = static_cast<float>(samples_);
    Means m = {};
    m.temperature_c = temp_sum_ / n;
    m.fan_pct = fan_sum_ / n;
    m.limit_pct = limit_sum_ / n;
    m.target_c = target_c_;
    m.quality = (quality_samples_ > 0U) ? (quality_sum_ / static_cast<float>(quality_samples_))
                                        : -1.0f;
    samples_ = 0U;
    quality_samples_ = 0U;
    temp_sum_ = 0.0f;
    fan_sum_ = 0.0f;
    limit_sum_ = 0.0f;
    quality_sum_ = 0.0f;
    windows_++;
    return m;
}

HeatState FanTunePolicy::classify(const Means &m)
{
    const bool warm = m.temperature_c > (m.target_c + kOverC);
    if (warm && (m.fan_pct >= (m.limit_pct - 1.0f)))
    {
        return HeatState::OVER;
    }
    if (!warm && ((m.fan_pct < (m.limit_pct - kBandPct)) ||
                  (m.temperature_c < (m.target_c - kUnderC))))
    {
        return HeatState::UNDER;
    }
    return HeatState::IN_BAND;
}

bool FanTunePolicy::judgeable(const Means &m, HeatState heat) const
{
    if (m.quality < 0.0f)
    {
        return false; // the chip says nothing (it may have stopped): never move blind
    }
    if (m.quality < limits_.min_quality)
    {
        return true; // below green needs no steady heat
    }
    if (!have_previous_)
    {
        return false;
    }
    const float temp_change = m.temperature_c - previous_.temperature_c;
    const float fan_change = m.fan_pct - previous_.fan_pct;
    const bool rising = (temp_change > kSteadyTempC) || (fan_change > kSteadyFanPct);
    const bool falling = (temp_change < -kSteadyTempC) || (fan_change < -kSteadyFanPct);
    return (!rising && !falling) || ((heat == HeatState::OVER) && !falling) ||
           ((heat == HeatState::UNDER) && !rising) || (windows_ >= kMaxWindows);
}

uint32_t FanTunePolicy::spareVoltage(const FanTuneInputs &in, float quality) const
{
    const float spare = quality - (limits_.min_quality + kTrimMargin);
    if (spare < 0.0f)
    {
        return 0U;
    }
    uint32_t steps = std::min(kMaxTrimSteps, static_cast<uint32_t>(spare / kQualityPerStep) + 1U);
    // Not back to a voltage that was below green at about this clock.
    const bool red_near = (in.clock_mhz + limits_.clock_step_mhz) >= red_mhz_;
    const uint32_t red_floor = red_near ? (red_mv_ + limits_.voltage_step_mv) : 0U;
    const uint32_t preset_floor =
        (in.preset_mv > kMaxVoltageBelowPresetMv) ? (in.preset_mv - kMaxVoltageBelowPresetMv) : 0U;
    const uint32_t lowest = std::max(red_floor, preset_floor);
    while ((steps > 0U) && (in.voltage_mv < (lowest + (steps * limits_.voltage_step_mv))))
    {
        steps--;
    }
    return steps * limits_.voltage_step_mv;
}

uint32_t FanTunePolicy::clockDown(const FanTuneInputs &in, float excess) const
{
    const float step = static_cast<float>(limits_.clock_step_mhz);
    const float wanted = std::ceil((static_cast<float>(in.clock_mhz) * excess) / step);
    const uint32_t steps = static_cast<uint32_t>(
        std::min(static_cast<float>(kMaxClockSteps), std::max(1.0f, wanted)));
    const uint32_t floor_mhz =
        static_cast<uint32_t>(static_cast<float>(in.preset_mhz) * kMinClockFraction);
    const uint32_t drop = steps * limits_.clock_step_mhz;
    return (in.clock_mhz > (floor_mhz + drop)) ? (in.clock_mhz - drop)
                                               : std::min(in.clock_mhz, floor_mhz);
}

uint32_t FanTunePolicy::clockUp(const FanTuneInputs &in, const Means &m) const
{
    const float step = static_cast<float>(limits_.clock_step_mhz);
    const float fan_room = (m.limit_pct > 0.0f) ? ((m.limit_pct - m.fan_pct) / m.limit_pct) : 0.0f;
    const float temp_room = std::max(0.0f, m.target_c - m.temperature_c) /
                            std::max(1.0f, m.target_c - kRoomC);
    const float room = (kCoolingPerFan * fan_room) + temp_room;
    const float wanted = std::floor((static_cast<float>(in.clock_mhz) * room * kUpCaution) / step);
    const uint32_t steps = static_cast<uint32_t>(
        std::min(static_cast<float>(kMaxClockSteps), std::max(1.0f, wanted)));
    uint32_t highest = in.preset_mhz + kMaxClockAbovePresetMhz;
    if (ceiling_mhz_ != 0U)
    {
        highest = std::min(highest, ceiling_mhz_ - limits_.clock_step_mhz);
    }
    return std::max(in.clock_mhz, std::min(highest, in.clock_mhz + (steps * limits_.clock_step_mhz)));
}

FanTuneStep FanTunePolicy::judge(const FanTuneInputs &in, const Means &m, HeatState heat)
{
    FanTuneStep out = {};
    out.clock_mhz = in.clock_mhz;
    out.voltage_mv = in.voltage_mv;

    const bool red = (m.quality >= 0.0f) && (m.quality < limits_.min_quality);
    const float excess = std::max(0.0f, m.temperature_c - m.target_c) /
                         std::max(1.0f, m.temperature_c - kRoomC);

    heat_votes_ = ((heat == heat_) && (heat != HeatState::IN_BAND)) ? (heat_votes_ + 1U) : 1U;
    heat_ = heat;
    quality_mean_ = m.quality;

    if (red)
    {
        red_mv_ = in.voltage_mv;
        red_mhz_ = in.clock_mhz;
        if (heat == HeatState::OVER)
        {
            out.clock_mhz = clockDown(in, excess);
        }
        else if ((in.voltage_mv + limits_.voltage_step_mv) <= limits_.max_voltage_mv)
        {
            const float wanted = std::ceil((limits_.min_quality - m.quality) / kQualityPerStep);
            const uint32_t steps = static_cast<uint32_t>(
                std::min(static_cast<float>(kMaxVoltageSteps), std::max(1.0f, wanted)));
            const uint32_t room = (limits_.max_voltage_mv - in.voltage_mv) / limits_.voltage_step_mv;
            out.voltage_mv = in.voltage_mv + (std::min(steps, room) * limits_.voltage_step_mv);
        }
        else
        {
            ceiling_mhz_ = in.clock_mhz;
            out.clock_mhz = clockDown(in, 0.0f);
        }
    }
    else if ((heat != HeatState::IN_BAND) && (state_ == FanTuneState::SETTLED) &&
             (heat_votes_ < kSettledHeatVotes))
    {
        in_band_windows_ = 0U; // a settled point moves on a lasting change only
        return out;
    }
    else if (heat == HeatState::OVER)
    {
        const uint32_t spare_mv = spareVoltage(in, m.quality);
        out.voltage_mv = in.voltage_mv - spare_mv;
        if ((spare_mv == 0U) || (excess > kBigExcess))
        {
            out.clock_mhz = clockDown(in, excess);
        }
    }
    else if (heat == HeatState::UNDER)
    {
        out.clock_mhz = clockUp(in, m);
    }
    else if (state_ != FanTuneState::SETTLED)
    {
        out.voltage_mv = in.voltage_mv - spareVoltage(in, m.quality);
    }
    else
    {
        // Settled and in band: nothing to do.
    }

    out.move = (out.clock_mhz != in.clock_mhz) || (out.voltage_mv != in.voltage_mv);
    in_band_windows_ = out.move ? 0U : (in_band_windows_ + 1U);
    if (in_band_windows_ >= kSettledWindows)
    {
        state_ = FanTuneState::SETTLED;
        const bool changed = !have_saved_ || (in.clock_mhz != saved_mhz_) ||
                             (in.voltage_mv != saved_mv_);
        save_pending_ = changed && (since_save_s_ >= kSaveIntervalS);
    }
    return out;
}

void FanTunePolicy::waitForGovernor(const FanTuneInputs &in, FanTuneStep *out)
{
    if (!held_down_ || (in.live_mhz != held_mhz_))
    {
        held_mhz_ = in.live_mhz;
        held_s_ = 0U;
    }
    held_down_ = true;
    held_s_++;
    heat_ = HeatState::OVER;
    in_band_windows_ = 0U;
    save_pending_ = false;
    startWindows(kSettleS);
    if (held_s_ < kHoldAdoptS)
    {
        return; // a small change now would be undone by its restore
    }
    // More than one governor step away, the governor takes a clock as the new base.
    const uint32_t steps = (kGovernorStepMhz / limits_.clock_step_mhz) + 1U;
    const uint32_t under = steps * limits_.clock_step_mhz;
    if (in.live_mhz > under)
    {
        ceiling_mhz_ = in.live_mhz;
        out->clock_mhz = in.live_mhz - under;
        out->move = true;
        held_down_ = false;
    }
}

FanTuneStep FanTunePolicy::tick(const FanTuneInputs &in)
{
    FanTuneStep out = {};
    out.clock_mhz = in.clock_mhz;
    out.voltage_mv = in.voltage_mv;
    if (!enabled() || (in.preset_mhz == 0U) || (in.clock_mhz == 0U) || (in.voltage_mv == 0U))
    {
        state_ = FanTuneState::IDLE;
        have_mode_ = false;
        return out;
    }
    if (!have_mode_ || (in.mode_index != mode_index_) || (in.preset_mhz != preset_mhz_) ||
        (in.preset_mv != preset_mv_))
    {
        startOver(in);
    }
    clock_mhz_ = in.clock_mhz;
    voltage_mv_ = in.voltage_mv;
    if (since_save_s_ < kSaveIntervalS)
    {
        since_save_s_++;
    }
    remembered_s_++;
    if (remembered_s_ >= kForgetS)
    {
        remembered_s_ = 0U;
        red_mv_ = 0U;
        red_mhz_ = 0U;
        ceiling_mhz_ = 0U;
    }
    const bool collapsed =
        (in.quality >= 0.0f) && (in.quality < (last_quality_ - kQualityCollapse));
    last_quality_ = in.quality;
    if (!in.hashing || !in.heat.valid || collapsed)
    {
        startWindows(kSettleS); // a gap no window may span
        return out;
    }

    // The governor steps in whole kGovernorStepMhz; half a step tells its back-off apart.
    if ((in.live_mhz + (kGovernorStepMhz / 2U)) < in.clock_mhz)
    {
        waitForGovernor(in, &out);
        return out;
    }
    if (held_down_)
    {
        held_down_ = false;
        in_band_windows_ = 0U;
        out.clock_mhz = clockDown(in, 1.0f);
        out.move = out.clock_mhz != in.clock_mhz;
        save_pending_ = false;
        startWindows(kSettleS);
        return out;
    }

    out.save = save_pending_;
    if (settle_left_s_ > 0U)
    {
        settle_left_s_--;
        return out;
    }
    addSample(in);
    if (samples_ < kWindowS)
    {
        return out;
    }
    const Means m = closeWindow();
    const HeatState heat = classify(m);
    const bool ready = judgeable(m, heat);
    previous_ = m;
    have_previous_ = true;
    if (!ready)
    {
        return out;
    }
    const bool save = save_pending_;
    out = judge(in, m, heat);
    if (out.move)
    {
        save_pending_ = false; // only a settled point is worth keeping
        startWindows(kSettleS);
    }
    out.save = save && save_pending_;
    return out;
}

void FanTunePolicy::saved(bool ok)
{
    if (ok)
    {
        save_pending_ = false;
        have_saved_ = true;
        saved_mhz_ = clock_mhz_;
        saved_mv_ = voltage_mv_;
        since_save_s_ = 0U;
    }
}

FanTuneStatus FanTunePolicy::status() const
{
    return {enabled() && have_mode_, state_, heat_, clock_mhz_, voltage_mv_, quality_mean_};
}

namespace
{
uint32_t floatBits(float value)
{
    uint32_t bits = 0U;
    static_assert(sizeof(bits) == sizeof(value), "float is 32 bits");
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

float bitsFloat(uint32_t bits)
{
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

std::atomic<bool> s_heat_valid{false};
std::atomic<uint32_t> s_heat_temp{0U};
std::atomic<uint32_t> s_heat_target{0U};
std::atomic<uint32_t> s_heat_fan{0U}; ///< duty and limit, one word
std::atomic<uint32_t> s_heat_rpm{0U}; ///< rpm and cap, one word

std::atomic<uint32_t> s_tune_flags{0U}; ///< enabled, state, heat: one byte each
std::atomic<uint32_t> s_tune_clock{0U};
std::atomic<uint32_t> s_tune_voltage{0U};
std::atomic<uint32_t> s_tune_quality{0U};
} // namespace

void publishHeatSample(const HeatSample &sample)
{
    s_heat_temp.store(floatBits(sample.temperature_c), std::memory_order_relaxed);
    s_heat_target.store(floatBits(sample.target_c), std::memory_order_relaxed);
    s_heat_fan.store((static_cast<uint32_t>(sample.fan_pct) << 8U) | sample.limit_pct,
                     std::memory_order_relaxed);
    s_heat_rpm.store((static_cast<uint32_t>(sample.rpm) << 16U) | sample.cap_rpm,
                     std::memory_order_relaxed);
    s_heat_valid.store(sample.valid, std::memory_order_relaxed);
}

HeatSample heatSample()
{
    HeatSample sample = {};
    sample.valid = s_heat_valid.load(std::memory_order_relaxed);
    sample.temperature_c = bitsFloat(s_heat_temp.load(std::memory_order_relaxed));
    sample.target_c = bitsFloat(s_heat_target.load(std::memory_order_relaxed));
    const uint32_t fan = s_heat_fan.load(std::memory_order_relaxed);
    sample.fan_pct = static_cast<uint8_t>(fan >> 8U);
    sample.limit_pct = static_cast<uint8_t>(fan & 0xFFU);
    const uint32_t rpm = s_heat_rpm.load(std::memory_order_relaxed);
    sample.rpm = static_cast<uint16_t>(rpm >> 16U);
    sample.cap_rpm = static_cast<uint16_t>(rpm & 0xFFFFU);
    return sample;
}

void publishFanTuneStatus(const FanTuneStatus &status)
{
    s_tune_clock.store(status.clock_mhz, std::memory_order_relaxed);
    s_tune_voltage.store(status.voltage_mv, std::memory_order_relaxed);
    s_tune_quality.store(floatBits(status.quality_mean), std::memory_order_relaxed);
    s_tune_flags.store((status.enabled ? 0x10000U : 0U) |
                           (static_cast<uint32_t>(status.state) << 8U) |
                           static_cast<uint32_t>(status.heat),
                       std::memory_order_relaxed);
}

FanTuneStatus fanTuneStatus()
{
    const uint32_t flags = s_tune_flags.load(std::memory_order_relaxed);
    FanTuneStatus status = {};
    status.enabled = (flags & 0x10000U) != 0U;
    status.state = static_cast<FanTuneState>((flags >> 8U) & 0xFFU);
    status.heat = static_cast<HeatState>(flags & 0xFFU);
    status.clock_mhz = s_tune_clock.load(std::memory_order_relaxed);
    status.voltage_mv = s_tune_voltage.load(std::memory_order_relaxed);
    status.quality_mean = bitsFloat(s_tune_quality.load(std::memory_order_relaxed));
    return status;
}

} // namespace PMCore
