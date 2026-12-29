// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file dvfs_controller.h
 * @brief Single owner of voltage/frequency apply, its persistence and the rail topology math
 *
 * Every path that moves the hash rail or the ASIC clock runs here: mode presets,
 * the raw mining.* API writes (voltage, frequency, trim, VR switching frequency,
 * slew), boot and the hash-power re-arm. The class owns the NVS keys those
 * settings live in; the gateway only reads them back for GET.
 *
 * Each path keeps its own error policy: a preset stops at the first failing
 * regulator, a raw write succeeds when any regulator took it, boot logs and
 * carries on. Trim-only boards (a fixed rail with a trim DAC) skip direct
 * voltage writes on every path.
 *
 * Single instance, bound by the composition root before the regulators are
 * initialised. Not a task: it runs on whoever calls it (boot, the gateway's
 * HTTP handler, the coordinator's re-arm).
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "asic/asic_interface.h"
#include "core/generated/board_config.h"
#include "core/mining_mode_settings.h"
#include "mining/asic_frequency_applier.h"
#include "voltage_regulator/vr_interface.h"
#include "esp_err.h"
#include <cstddef>
#include <cstdint>

namespace PMMining
{

class DvfsController
{
  public:
    // ===== NVS keys owned here =====
    static constexpr const char *kNvsKeyAsicFrequency = "asic_frequency"; ///< MHz
    static constexpr const char *kNvsKeyAsicVoltage = "asic_voltage";     ///< rail mV
    static constexpr const char *kNvsKeyAsicTrimSteps = "asic_trim_steps";
    static constexpr const char *kNvsKeyVrFrequency = "vr_freq_khz";
    static constexpr const char *kNvsKeyVrSlewRate = "vr_slew_uvus"; ///< uV/us
    /// Set once the one-time reset of codegen-seeded trim values has landed.
    static constexpr const char *kNvsKeyTrimMigration = "trim_mig_v1";
    static constexpr int32_t kTrimStepsMin = -63;
    static constexpr int32_t kTrimStepsMax = 63;

    /// Starts the hash rails the way boot does (the composition root's startByType("vr")).
    using StartRailsFn = esp_err_t (*)(void *ctx);

    struct Deps
    {
        PMAsic::IAsicDriver *const *asics = nullptr;
        size_t asic_count = 0U;
        PMVoltageRegulator::IVoltageRegulator *const *vrs = nullptr; ///< hash-engine role
        size_t vr_count = 0U;
        /// The hash rail is fixed and only a trim DAC rides on it: direct
        /// voltage writes are skipped on every path.
        bool trim_only_rail = false;
        /// Used by rearmHashRail(); without it the re-arm answers ESP_ERR_INVALID_STATE.
        StartRailsFn start_hash_rails = nullptr;
        void *start_hash_rails_ctx = nullptr;
    };

    /// The mining settings boot and the re-arm apply (NVS, board defaults as fallback).
    struct PersistedSettings
    {
        char mining_mode[PMCore::kMiningModeIdMaxLength + 1U];
        uint32_t asic_frequency_mhz;
        uint32_t asic_voltage_mv; ///< rail mV
        int32_t asic_trim_steps;
        uint32_t vr_frequency_khz;
        uint32_t vr_slew_rate_uv_per_us;
    };

    /// Outcome of a raw mining.* write: applied first, then (where it persists) saved.
    struct RawResult
    {
        /// Not ESP_OK: nothing was applied and nothing was saved.
        esp_err_t apply_err = ESP_OK;
        const char *apply_detail = nullptr;
        /// Not ESP_OK: applied, but saving persist_key failed.
        esp_err_t persist_err = ESP_OK;
        const char *persist_key = nullptr;
    };

    static DvfsController &instance();

    /// Called once by the composition root before VR init; the arrays are copied.
    void bind(const Deps &deps);

    /// The coordinator (MiningCoordinator) exists only later in boot; until it is bound,
    /// presets and raw frequency writes are refused with ESP_ERR_INVALID_STATE.
    void setCoordinator(IAsicFrequencyApplier *coordinator);

    // ===== Series rail topology (BoardConfig::AsicPowerTopology::Series) =====

    /// A series chain divides the rail across its chips.
    static uint32_t railMvToPerAsicMv(uint32_t rail_mv);
    static uint32_t perAsicMvToRailMv(uint32_t per_asic_mv);
    static float railVoltsToPerAsicVolts(float rail_v);

    // ===== Boot and re-arm =====

    /**
     * @brief Load the persisted mining settings at boot (NVS first, board defaults when missing)
     *
     * Boot only. Also repairs NVS: an unknown saved mode falls back to the board
     * default, a codegen-seeded trim is reset once, an out-of-range trim is
     * replaced, and a missing asic_voltage is seeded from the default.
     */
    static PersistedSettings loadPersistedAtBoot();

    /**
     * @brief The same settings as loadPersistedAtBoot(), without touching NVS
     *
     * Resolves an unknown mode, an out-of-range trim and missing keys to the
     * values the boot repair would store, but writes and erases nothing (missing
     * keys' defaults are not stored either); the one-time trim migration is
     * boot's alone. Used by the hash-rail re-arm.
     */
    static PersistedSettings readPersisted();

    /**
     * @brief The voltage the hash rail is to run at, in rail mV
     *
     * The persisted asic_voltage; when NVS holds none, the first ASIC's
     * default_voltage (on a board without ASICs, the primary voltage-control
     * regulator's). Every re-enable of the rail and the gateway's report use it,
     * so none of them can ask for 0 mV while NVS is empty. Never writes NVS.
     */
    static uint32_t configuredRailMv();

    /// VR switching frequency and slew, before VR initialize() programs the part.
    void applyPersistedBeforeVrInit(const PersistedSettings &settings) const;

    /// Rail voltage (skipped on trim-only boards) and trim, after the rail is up.
    void applyPersistedVrRuntime(const PersistedSettings &settings) const;

    /// ASIC frequency, straight to the chips. Requires an initialised chain.
    void applyPersistedAsicFrequency(const PersistedSettings &settings) const;

    /**
     * @brief Bring the gated hash rails back the way boot does (hash-power re-arm)
     *
     * In order: clear the faults of every gateable rail that is off or FAULTED
     * (the gate caused them, and a FAULTED driver refuses start()), apply the
     * persisted switching frequency and slew, start the rails through
     * Deps::start_hash_rails, then apply the persisted voltage and trim (start()
     * programs the board default voltage, so NVS has to win again). Reads NVS
     * through readPersisted(): no writes. The ASIC frequency is left to the
     * coordinator's arm, as the chain is not initialised yet.
     */
    esp_err_t rearmHashRail() const;

    // ===== Raw mining.* writes (validated by the gateway) =====

    /// Trim on every regulator that has one; saves what the driver applied.
    RawResult setTrimSteps(int32_t trim_steps);
    /// VR switching frequency; saves what the driver applied.
    RawResult setVrSwitchingFrequencyKHz(uint32_t frequency_khz);
    /// VR slew rate; saves what the driver applied.
    RawResult setVrSlewRateMvPerUs(float slew_rate_mv_per_us);
    /// Per-ASIC millivolts. Informational on trim-only boards; saved only where
    /// raw settings persist (boards without mining modes).
    RawResult setRawVoltage(uint32_t per_asic_mv);
    /// Through the coordinator; saved only where raw settings persist.
    RawResult setRawFrequency(uint32_t frequency_mhz);

    /**
     * @brief Apply a mining mode preset: VR frequency, then voltage and ASIC
     *        frequency in the safe order, then persistence
     *
     * Raising the clock applies voltage first; lowering applies the clock
     * first. Persists the frequency, voltage and (optionally) mode id.
     * Without a bound coordinator nothing is applied or saved and the answer is
     * ESP_ERR_INVALID_STATE (the clock change goes through the coordinator only).
     */
    esp_err_t applyPreset(const PMCore::EffectiveMiningModePreset &requested, bool persist_mode_id);

    /**
     * @brief The voltage autotune's raise: set the rail, then save it as this unit's floor
     *
     * Applies @p per_asic_mv to every voltage-control regulator, then saves asic_voltage
     * and the unit floor for the mode (PMCore::persistUnitVoltageFloorMv(), kept across a
     * factory reset). ESP_ERR_NOT_SUPPORTED on a trim-only board or without a regulator
     * that took it. The caller (PowerSupervisor) checks that the chips are hashing.
     */
    esp_err_t raiseAutotunedVoltage(size_t mode_index, const char *mode_id, uint32_t per_asic_mv);

    /// The saved settings the voltage autotune judges against.
    struct AutotuneContext
    {
        bool valid;     ///< false: the active mode could not be resolved
        size_t mode_index;
        char mode_id[PMCore::kMiningModeIdMaxLength + 1U];
        uint32_t frequency_mhz; ///< saved asic_frequency; 0 = none
        uint32_t voltage_mv;    ///< configuredRailMv() as per-ASIC mV
        PMCore::EffectiveMiningModePreset preset; ///< the mode's preset; id null = none
        bool fan_capped;        ///< the mode has a fan-speed cap: the fan tune owns its point
    };

    /// Reads NVS, writes nothing (the coordinator's 1 Hz autotune pass).
    static AutotuneContext readAutotuneContext();

    /**
     * @brief Run the active mode at another clock and voltage (a fan tune move)
     *
     * Only what changes is written to the chip or the rail, in applyPreset()'s safe order.
     * Saves asic_frequency and asic_voltage, so a re-arm comes back to this point.
     * ESP_ERR_INVALID_STATE when the mode is no longer the active one.
     */
    esp_err_t applyTunePoint(size_t mode_index, const char *mode_id,
                             const PMCore::UnitTunePoint &point);

    /// The autotune's step: one code of the first voltage-control regulator, rounded up to
    /// whole per-ASIC mV (at least 1). 0 on a trim-only board or when no regulator knows it.
    uint32_t autotuneStepMv() const;

    // ===== ASIC clock change on a running chain =====

    /// Switches the hash rail off for a VR-cycled clock change (the coordinator's hook).
    using RailOffFn = esp_err_t (*)(void *ctx);
    /// Switches the hash rail back on at @p voltage_mv and waits for power-good.
    using RailOnFn = esp_err_t (*)(uint32_t voltage_mv, void *ctx);

    /**
     * @brief Move a running chain's PLLs to @p freq_mhz in the order the silicon needs
     *
     * Nothing happens when the first chip already runs @p freq_mhz. When any chip
     * requiresVrCycleOnFreqChange() and both hooks are set: rail off, every chip's
     * setFrequency(), rail back on at configuredRailMv(); a failed setFrequency()
     * still switches the rail back on so the cores are never left unpowered.
     * Otherwise only the PLLs change and the rail setpoint is left alone. Stops at
     * the first failure. The voltage is never recomputed from the clock.
     *
     * The caller (MiningCoordinator::applyFrequencyChange) enforces the hash-power
     * gate and the maintenance guard first: the rail-on hook would re-energise a
     * gated rail.
     *
     * @param asics The chain, snapshotted by the caller; at least one entry
     */
    static esp_err_t applyChainFrequency(PMAsic::IAsicDriver *const *asics, size_t asic_count,
                                         uint32_t freq_mhz, RailOffFn rail_off, RailOnFn rail_on,
                                         void *rail_ctx);

  private:
    /// Whether @p mode_id at @p mode_index is still the active mode.
    static bool isActiveMode(size_t mode_index, const char *mode_id);
    DvfsController() = default;
    DvfsController(const DvfsController &) = delete;
    DvfsController &operator=(const DvfsController &) = delete;

    /// What a pass over the voltage-control regulators did.
    struct VrOutcome
    {
        bool any_supported = false; ///< a regulator took part (did not answer NOT_SUPPORTED)
        bool any_ok = false;
        esp_err_t first_err = ESP_OK; ///< first failure; ESP_OK when none failed
    };

    /**
     * @brief Run @p op on every voltage-control regulator
     *
     * @param skip_not_supported An ESP_ERR_NOT_SUPPORTED answer means "this
     *        regulator has no such control" rather than a failure
     * @param abort_on_first_error Stop at the first failure
     * @param what Log label for failures
     */
    template <typename Op>
    VrOutcome forEachControlVr(Op op, bool skip_not_supported, bool abort_on_first_error,
                               const char *what) const;

    /**
     * @brief Set the hash rail voltage on every voltage-control regulator
     *
     * Waits for power-good after each successful write. Callers handle the
     * trim-only rule.
     *
     * @param rail_mv Rail millivolts (already converted for series chains)
     * @param abort_on_first_error Stop at the first failing regulator (presets)
     */
    VrOutcome applyVoltageToRail(uint32_t rail_mv, bool abort_on_first_error) const;

    /// loadPersistedAtBoot() with @p repair_nvs, readPersisted() without.
    static PersistedSettings loadPersistedSettings(bool repair_nvs);

    // +1: a board may declare no ASIC or no VR, and an array must not be empty.
    PMAsic::IAsicDriver *asics_[BoardConfig::kAsicConfigCount + 1U] = {};
    size_t asic_count_ = 0U;
    PMVoltageRegulator::IVoltageRegulator *vrs_[BoardConfig::kVRConfigCount + 1U] = {};
    size_t vr_count_ = 0U;
    IAsicFrequencyApplier *coordinator_ = nullptr;
    bool trim_only_rail_ = false;
    StartRailsFn start_hash_rails_ = nullptr;
    void *start_hash_rails_ctx_ = nullptr;
};

} // namespace PMMining
