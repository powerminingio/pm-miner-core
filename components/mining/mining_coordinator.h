// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file mining_coordinator.h
 * @brief Mining Coordinator
 *
 * Orchestrates the mining pipeline: receives work from pool,
 * distributes to ASIC(s), and submits results back to pool.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "helpers/memory/stack_watch.h"
#include "core/component_registry.h"
#include "core/connectivity_notifier.h"
#include "core/fixed_storage.h"
#include "core/generated/component_manifest.h"
#include "core/generated/board_capacity.h"
#include "core/voltage_autotune_policy.h"
#include "core/fan_tune_policy.h"
#include "asic/asic_interface.h"
#include "pool/work_queue.h"
#include "mining/adaptive_work_rotation.h"
#include "mining/asic_frequency_applier.h"
#include "mining/asic_health_monitor.h"
#include "mining/hash_gate_state.h"
#include "mining/hit_difficulty_autotune.h"
#include "mining/maintenance_state.h"
#include "mining/poll_liveness.h"
#include "mining/pool_latency.h"
#include "mining/recent_work_ring.h"
#include "mining/celebration_latches.h"
#include "mining/share_scoreboard.h"
#include "mining/share_stats.h"
#include "mining/version_bits_window.h"
#include "mining/work_dispatch_state.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <array>
#include <atomic>

namespace PMPool
{
struct NonceValidationTrace;
} // namespace PMPool

namespace PMMining
{

/**
 * @brief Share submission callback
 *
 * Called when a valid nonce is found and needs to be submitted to the pool.
 */
using ShareSubmitCallback = void (*)(const PMAsic::MiningResult &result, void *ctx);

/**
 * @brief Work refresh callback
 *
 * Called when ASIC nonce space is exhausted and new work (with fresh
 * extranonce2) is needed. Typically wired to StratumClient::generateNextWork.
 */
using WorkRefreshCallback = esp_err_t (*)(PMAsic::MiningWork *out_work, void *ctx);

/**
 * @brief VR output disable callback
 *
 * Called to disable VR output before ASIC PLL reconfiguration.
 * Used by ASICs that require a full power cycle on frequency change.
 *
 * @param ctx User-provided context pointer
 * @return ESP_OK on success
 */
using VrDisableCallback = esp_err_t (*)(void *ctx);

/**
 * @brief VR output enable callback
 *
 * Called to re-enable VR output after ASIC PLL reconfiguration.
 * Sets target voltage, enables output, and waits for power good.
 *
 * @param voltage_mv Target voltage in millivolts
 * @param ctx User-provided context pointer
 * @return ESP_OK on success (output enabled and stable)
 */
using VrEnableCallback = esp_err_t (*)(uint32_t voltage_mv, void *ctx);

/**
 * @brief Mining Coordinator
 *
 * Coordinates between pool (work source) and ASIC(s) (work processors).
 * Manages work distribution, result collection, and share submission.
 */
class MiningCoordinator : public PMCore::IComponent, public IAsicFrequencyApplier
{
  public:
    MiningCoordinator();
    ~MiningCoordinator() override;

    // IComponent interface
    const char *getName() const override
    {
        return "mining_coordinator";
    }
    esp_err_t initialize() override;
    esp_err_t start() override;
    esp_err_t stop() override;
    bool isRunning() const override
    {
        return running_;
    }

    /**
     * @brief Register an ASIC driver for mining
     *
     * @param asic Pointer to ASIC driver
     * @return ESP_OK on success
     */
    esp_err_t addAsic(PMAsic::IAsicDriver *asic);

    /**
     * @brief Submit new work from pool
     *
     * Called by Stratum client when new work arrives.
     *
     * @param work Mining work to process
     * @return ESP_OK on success
     */
    esp_err_t onNewWork(const PMAsic::MiningWork &work);
    esp_err_t onNewWork(const PMAsic::MiningWork &work, bool clean_jobs);

    /**
     * @brief Update pool difficulty
     *
     * @param difficulty New difficulty value
     */
    void onDifficultyChange(double difficulty);

    /**
     * @brief Set ASIC-side hit filter difficulty
     *
     * Programs ASIC ticket mask / hit filter difficulty. This controls
     * how frequently ASICs report candidate nonces. Difficulty must be a
     * power-of-two within supported bounds; invalid values fall back to default.
     *
     * @param difficulty Desired ASIC hit-filter difficulty (0 = default)
     */
    void setAsicHitDifficulty(uint32_t difficulty);

    /**
     * @brief Work rotation cadence currently in force, in milliseconds
     */
    uint32_t getWorkRotationIntervalMs() const;

    /**
     * @brief Nonces the chip re-reported because it ran out of fresh work
     *
     * Non-zero means the host was not rotating job templates fast enough at
     * some point. Reported hashrate cannot show this - the chip's counter
     * tallies re-walked work - so this is the signal to watch.
     */
    uint64_t getDuplicateNonces() const;

    /**
     * @brief Set share submission callback
     *
     * @param callback Function called when shares need to be submitted
     */
    void setShareCallback(ShareSubmitCallback callback, void *ctx);

    /**
     * @brief Set work refresh callback for extranonce2 cycling
     *
     * @param callback Function that generates new MiningWork with fresh extranonce2
     */
    void setWorkRefreshCallback(WorkRefreshCallback callback, void *ctx);

    /**
     * @brief Set work queue for buffered work distribution
     *
     * Work is consumed from the queue by the polling loop and distributed
     * to ASICs. This decouples the pool callback from ASIC I/O and allows
     * pre-buffering of work items with different extranonce2 values.
     *
     * Must be set before start().
     *
     * @param queue Pointer to WorkQueue (not owned, caller manages lifetime)
     */
    void setWorkQueue(PMPool::WorkQueue *queue);

    /**
     * @brief Whether the host-side work queue should be fed for this chain
     *
     * Aggregated from IAsicDriver::wantsHostWorkQueue(): false only when
     * every registered ASIC pulls work itself at dispatch time (it then rolls
     * extranonce2 internally and host prefill/replenish must stay off).
     *
     * @return true when prefill/replenish applies, or no ASIC is registered
     */
    bool wantsHostWorkQueue() const;

    /**
     * @brief Check that the result-polling task is still making progress.
     *
     * Must be called from a task other than the polling task itself: a dead task cannot notice that
     * it is dead. It guards against the mining stack going silent while the display and stats tasks
     * keep running, the signature of one task dying under internal-DRAM pressure while the rest of
     * the system carries on.
     *
     * CONFIG_ESP_TASK_WDT_PANIC is deliberately off on this product, so
     * nothing else turns that state back into a working miner.
     *
     * Escalation is warn-then-restart with no maintenance step in between:
     * performPeriodicMaintenance() runs *on* the polling task, so it is
     * unreachable precisely when this trips.
     *
     * @return true if the polling loop is progressing or not expected to run
     */
    bool checkPollingLiveness();

    /**
     * @brief Get aggregate hashrate from all ASICs
     * @return Total hashrate in H/s: 0 while gated or with no work out, the held figure
     *         during and after a re-init (HashrateHold::report())
     */
    uint64_t getTotalHashrate() const;

    /**
     * @brief Get total shares found
     * @return Share count
     */
    uint32_t getSharesFound() const;

    /**
     * @brief Get current pool share difficulty
     * @return Current pool difficulty
     */
    double getCurrentDifficulty() const;

    /**
     * @brief Get highest pool-valid share difficulty in current pool session
     * @return Best session difficulty
     */
    uint64_t getBestDifficultySession() const;

    /**
     * @brief Get highest pool-valid share difficulty over device lifetime
     * @return Best lifetime difficulty (NVS-backed)
     */
    uint64_t getBestDifficultyLifetime() const;

    /**
     * @brief Copy the Top-N best pool-valid shares, highest difficulty first
     *
     * NVS-backed: survives reboots, OTA updates and pool changes.
     *
     * @param out       Destination for up to @p max_count entries
     * @param max_count Capacity of @p out
     * @return Number of entries written
     */
    size_t getTopShares(ShareScoreboardEntry *out, size_t max_count) const;

    /**
     * @brief Get total shares accepted by pool
     * @return Accepted share count
     */
    uint32_t getSharesAccepted() const;

    /**
     * @brief Get total shares rejected by pool
     * @return Rejected share count
     */
    uint32_t getSharesRejected() const;

    /**
     * @brief Get the rejected shares the pool called stale (a subset of rejected)
     * @return Stale share count
     */
    uint32_t getSharesStale() const;

    /**
     * @brief Get elapsed time since last share submission
     * @return Seconds since last share submit, UINT32_MAX if none yet
     */
    uint32_t getLastShareAgeSeconds() const;

    /**
     * @brief Get latest pool round-trip latency
     * @return Latency in milliseconds, UINT32_MAX if unknown
     */
    uint32_t getPoolLatencyMs() const;

    /**
     * @brief Return true when a block-found celebration is latched
     */
    bool isBlockFoundActive() const;

    /**
     * @brief Return block-found latch timestamp in milliseconds
     */
    uint64_t getBlockFoundLatchedMs() const;

    /**
     * @brief Clear block-found latch after UI dismissal
     */
    void clearBlockFoundLatch();

    /**
     * @brief Latch a block-found celebration without a block (demo and UI testing)
     *
     * Exactly what a real find latches, minus the share. Sent over USB serial;
     * mining is not touched.
     */
    void simulateBlockFound();

    /**
     * @brief When the lifetime best share was last beaten, and what it was before
     * @param latched_ms esp_timer ms of the new best; 0 if none this boot
     * @param previous   the lifetime best it replaced
     */
    void getPersonalBest(uint64_t *latched_ms, uint64_t *previous) const;

    /**
     * @brief Latch a personal-best moment without a share (demo and UI testing)
     */
    void simulatePersonalBest();

    /**
     * @brief Notify that a share was accepted
     */
    void onShareAccepted();

    /**
     * @brief Notify that a share was rejected
     * @param stale The pool rejected it because its job had been replaced
     */
    void onShareRejected(bool stale);

    /**
     * @brief Set VR power cycle callbacks for ASICs that need it
     *
     * @param disable_cb Function to disable VR output
     * @param enable_cb Function to enable VR output at target voltage
     * @param ctx User-provided context pointer
     */
    void setVrPowerCycleCallbacks(VrDisableCallback disable_cb, VrEnableCallback enable_cb,
                                  void *ctx);

    /**
     * @brief Set the network hash-power gate callbacks
     *
     * Deliberately a separate pair from setVrPowerCycleCallbacks(): that one
     * resolves the voltage-adjustable regulator, which on a trim-only board is
     * a feedback DAC rather than a power switch. This pair de-energises and
     * restores hash rails, so it is wired from whichever regulators report
     * IVoltageRegulator::supportsOutputGating().
     *
     * @param disable_cb Function to drop every gateable hash rail
     * @param enable_cb Function to restore the hash rails and persisted settings
     * @param ctx User-provided context pointer
     */
    void setHashPowerGateCallbacks(VrDisableCallback disable_cb, VrEnableCallback enable_cb,
                                   void *ctx);

    /**
     * @brief Adopt a gate that boot-time init already applied
     *
     * systemInit() drops hash power at the end of hardware bring-up, before
     * this coordinator's task exists. This tells the coordinator the rail is
     * already off so it owes an arm once the network appears.
     */
    void notifyHashPowerGatedAtBoot();

    /**
     * @brief Set the frequency the next arm or re-init restores
     *
     * For a degraded boot: the chips never came up, so no driver holds the
     * persisted frequency, and the first arm would otherwise use the default.
     */
    void setIntendedFrequency(uint32_t freq_mhz);

    /// True while hash rails are held off: no network, or no pool work for too long.
    bool isHashPowerGated() const;

    /// True while the gate is closed because the pool has sent no work (network up).
    bool isHashGatedForNoWork() const;

    /**
     * @brief Hold hashing off for a thermal, regulator or fan fault
     *
     * The poll task closes the hash-power gate (hash rails only; auxiliary
     * rails stay on) and keeps it closed, whatever the network or the pool
     * do, until releaseFaultHold(). Callable from any task.
     */
    void requestFaultHold();

    /// End a fault hold; the network and work rules decide when the rail arms again.
    void releaseFaultHold();

    /// True while a fault hold is requested.
    bool isFaultHeld() const;

    /// A maintenance or recovery re-init is running (the chips are stopped).
    bool isMaintenanceInProgress() const;

    /// The chips have work and power: not gated, not in maintenance, and a job is out.
    /// False while the pool or network is down, before the hash gate closes.
    bool isHashing() const;

    /// Sum of every ASIC driver's hardware-error counter, from the last health tick.
    uint32_t getHardwareErrorCount() const
    {
        return asic_health_.hardwareErrorCount();
    }
    uint32_t getStoppedChipRestarts() const
    {
        return asic_health_.stoppedChipRestarts();
    }

    /// Hardware errors / (errors + verified nonces) of the last judged window, %; -1 none yet.
    int32_t getHardwareErrorPct() const
    {
        return asic_health_.hardwareErrorPct();
    }

    /**
     * @brief "Restart mining": end an ASIC recovery latch and reset the ladder
     *
     * Applied by the poll task on its next health step. Callable from any task.
     */
    void restartAsicRecovery();

    /**
     * @brief The recovery ladder asked for a reboot (L3)
     *
     * The poll task cannot quiesce itself, so the stats task polls this and
     * runs the coordinated restart.
     */
    bool isAsicRecoveryRebootRequested() const;

    /// Milliseconds since boot when the gate closed; 0 when not gated.
    uint64_t getHashPowerGatedSinceMs() const;

    /**
     * @brief Notify coordinator about network reachability changes.
     */
    void onNetworkConnectivityChange(PMCore::NetworkConnectivityState state);

    /**
     * @brief Notify coordinator about pool connection changes.
     */
    void onPoolConnectivityChange(PMCore::PoolConnectivityState state);

    /**
     * @brief Set every ASIC's frequency; the voltage is never changed here
     *
     * Frequency only: there is no V/F model. When a chip requires it
     * (requiresVrCycleOnFreqChange()), the hash rail is cycled around the change
     * and comes back at the configured voltage (DvfsController::applyChainFrequency()
     * owns that order). Ordering against a voltage change belongs to the caller
     * (DvfsController::applyPreset()).
     *
     * @param freq_mhz Target frequency in MHz
     * @return ESP_OK on success; ESP_ERR_INVALID_STATE while hash power is gated
     *         or maintenance runs (not counted as a chip failure)
     */
    esp_err_t adjustFrequency(uint32_t freq_mhz) override;

    /**
     * @brief Request ASIC recovery reset after voltage regulator PGOOD recovers.
     *
     * The reset is executed by the mining polling task so ASIC UART access stays
     * serialized with normal mining traffic.
     *
     * @return ESP_OK when request is queued
     */
    esp_err_t requestPowerGoodRecoveryReset();

  private:
    static constexpr size_t kMaxAsicSnapshot = BoardConfig::kMiningCoordinatorMaxAsics;

    struct AsicSnapshot
    {
        std::array<PMAsic::IAsicDriver *, kMaxAsicSnapshot> items = {};
        size_t count = 0U;

        bool append(PMAsic::IAsicDriver *asic)
        {
            if (count >= items.size())
            {
                return false;
            }
            items[count] = asic;
            count++;
            return true;
        }

        bool empty() const
        {
            return count == 0U;
        }

        size_t size() const
        {
            return count;
        }

        PMAsic::IAsicDriver **begin()
        {
            return items.data();
        }

        PMAsic::IAsicDriver **end()
        {
            return items.data() + count;
        }

        PMAsic::IAsicDriver *const *begin() const
        {
            return items.data();
        }

        PMAsic::IAsicDriver *const *end() const
        {
            return items.data() + count;
        }

        PMAsic::IAsicDriver *operator[](size_t index) const
        {
            return items[index];
        }
    };

    /// FreeRTOS entry of mine_results: runs runPollLoop() on the instance.
    static void resultPollingTask(void *arg);

    // The mining loop. Everything from here to refreshAsicTelemetryIfDue() runs on the mine_results
    // task; a helper takes mutex_ itself unless its name ends in Locked (caller holds mutex_).

    /// What the loop keeps across passes, on the mine_results stack.
    struct PollLoopState
    {
        PMPool::WorkQueue *queue = nullptr;
        AsicSnapshot asics_snapshot = {};
        bool host_work_rotation = false;
        bool host_queue_replenish = false;
        uint32_t fixed_poll_period_ms = 0U; ///< 0 = default cadence
        bool wdt_subscribed = false;
        TickType_t fixed_poll_last_wake = 0;
        PMHelpers::StackWatch stack_watch;
        /// Reused for every pollResults(); kept across passes.
        PMAsic::MiningResult result = {};
    };

    /// Set-up, the pass loop until stop(), then finishPollTask().
    void runPollLoop();
    /// One pass: heavy paths first (each ends the pass), then dispatch, poll,
    /// rotation, replenish, auto-tune, telemetry and pacing.
    void runPollPass(PollLoopState *state);
    /// Copy asics_ into the snapshot, warning once if it does not fit; mutex_ held.
    void appendAsicsLocked(AsicSnapshot *asics_snapshot) const;
    /// isHashing() with mutex_ held.
    bool isHashingLocked() const;
    void captureAsicSnapshot(AsicSnapshot *asics_snapshot);
    /// Host rotation, queue replenish and fixed poll period for the whole chain.
    static void aggregateChainDispatchPolicy(PollLoopState *state);
    /// Claim the rail for a PGOOD recovery or a hash-gate transition, if one is
    /// due and nothing else holds it. Caller must hold mutex_.
    void claimHeavyPathLocked(uint64_t now_ms, bool *out_pgood_recovery, bool *out_gate_quiesce,
                              bool *out_gate_arm);
    void handleConnectivityReset(const AsicSnapshot &asics_snapshot, PMPool::WorkQueue *queue);
    void runHashGateTransition(bool quiesce_due, bool arm_due, const AsicSnapshot &asics_snapshot,
                               PMPool::WorkQueue *queue, bool wdt_subscribed);
    void runPgoodRecovery(const AsicSnapshot &asics_snapshot, PMPool::WorkQueue *queue,
                          bool wdt_subscribed);
    /// Claims maintenance_ when the periodic interval has elapsed.
    bool claimPeriodicMaintenance(uint64_t now_ms, uint64_t *out_last_ms,
                                  uint32_t *out_interval_ms);
    /// True when it ran periodic maintenance (the pass ends).
    bool runPeriodicMaintenanceIfDue(const AsicSnapshot &asics_snapshot, PMPool::WorkQueue *queue,
                                     bool wdt_subscribed);
    void dispatchNewPoolJob(const AsicSnapshot &asics_snapshot, PMPool::WorkQueue *queue);
    void pollAsicResults(const AsicSnapshot &asics_snapshot, PMAsic::MiningResult *result);
    /// Whether there is work, and its clock, in one mutex take; false on a timeout.
    bool readWorkClock(uint64_t *out_last_work_ms);
    void rotateWorkIfDue(uint64_t last_work_ms, const AsicSnapshot &asics_snapshot,
                         PMPool::WorkQueue *queue);
    void replenishWorkQueue(PMPool::WorkQueue *queue);
    /// Every 30 s: submit rate, cadence relax, version-bits window.
    void closeTelemetryWindowIfDue();
    void logAndResetVersionBitsWindow();
    void pollAsicDiagnosticsIfDue(const AsicSnapshot &asics_snapshot);
    void refreshAsicTelemetryIfDue(const AsicSnapshot &asics_snapshot);
    /**
     * @brief The voltage autotune's 1 Hz pass
     *
     * Here rather than on thermal_mon: a raise sets the rail and writes NVS, the calls the
     * re-arm already makes on this task, and maintenance (same task) cannot overlap it.
     */
    void runVoltageAutotuneIfDue(const AsicSnapshot &asics_snapshot);
    /**
     * @brief The fan tune's 1 Hz pass
     *
     * In a mode with a fan-speed cap, on a chip whose clock may be tuned, it moves clock and
     * voltage itself. On this task for the same reasons as the voltage autotune.
     *
     * @return false when it does not apply: the voltage autotune then runs instead
     */
    bool runFanTuneIfDue(const AsicSnapshot &asics_snapshot);
    /// Lowest chip quality across the chain; negative when any chip has no reading.
    static float lowestChipQuality(const AsicSnapshot &asics_snapshot);
    /// WDT unsubscribe, task handle release, then the task deletes itself.
    void finishPollTask(bool wdt_subscribed);

    /// Whether adopting work also marks it usable (rotation keeps the flag as it is)
    enum class WorkAdoption : uint8_t
    {
        MARK_HAS_WORK,
        KEEP_HAS_WORK,
    };
    /**
     * @brief Make work current (work_: the work, usable per @p adoption, the work
     *        clock) under the mutex, then distribute it outside the mutex
     *
     * A take that times out skips the bookkeeping, not the distribution.
     */
    void adoptAndDistributeWork(const PMAsic::MiningWork &work, const AsicSnapshot &asics,
                                TickType_t lock_timeout, WorkAdoption adoption);
    void distributeWork(const PMAsic::MiningWork &work, const AsicSnapshot &asics);
    /// One ASIC hit, once per result on the poll task. The steps below run in
    /// this order; each takes mutex_ itself unless its name ends in Locked.
    void handleResult(const PMAsic::MiningResult &result, PMAsic::IAsicDriver *asic);
    /// Count a matched hit for the adaptive cadence; true when it is a duplicate
    /// nonce. Caller must hold mutex_.
    bool checkDuplicateHitLocked(uint32_t matched_dispatch_seq, const PMAsic::MiningResult &result);
    /// Rate-limited warning for a dropped duplicate nonce. Poll task only.
    void logDuplicateHit(const PMAsic::MiningResult &result);
    /// Host re-hash of a hit: per-chip quality and the verified-nonce count.
    /// True when it meets the pool target. Poll task only, no mutex_.
    bool validateHit(const PMAsic::MiningResult &result, const PMAsic::MiningWork &work,
                     PMAsic::IAsicDriver *asic, uint32_t *out_share_difficulty,
                     PMPool::NonceValidationTrace *out_trace);
    /// Latch the block-found celebration when the hash meets the network target.
    void latchBlockFoundIfAny(const PMAsic::MiningWork &work,
                              const PMPool::NonceValidationTrace &validation_trace,
                              uint32_t share_difficulty, const char *job_id_str);
    /// Session and lifetime best, personal best and Top-N for a pool-valid share;
    /// NVS writes happen after mutex_ is released.
    void recordValidShare(const PMAsic::MiningWork &work,
                          const PMPool::NonceValidationTrace &validation_trace);
    /// Pool-latency timestamp, then the share callback.
    void submitShare(const PMAsic::MiningResult &result, uint32_t share_difficulty,
                     const PMAsic::MiningWork &work, ShareSubmitCallback cb, void *cb_ctx);
    /// A pool response (accept or reject): pair it with the oldest submit for the
    /// latency. Caller must hold mutex_.
    void notePoolResponseLocked();
    void applyAsicHitDifficulty(uint32_t target, const char *reason);
    void autoTuneAsicHitDifficulty(const AsicSnapshot &asics_snapshot, uint64_t now_ms,
                                   bool has_work);
    /// Shared state for the quiesce/arm sequence. Defined in the .cpp.
    struct MaintenanceContext;

    bool captureMaintenanceContext(const AsicSnapshot &asics_snapshot, MaintenanceContext *ctx);
    void recordMaintenanceFailure(MaintenanceContext *ctx, esp_err_t err, const char *stage,
                                  const char *asic_name, const char *what) const;
    void quiesceHashEngines(MaintenanceContext *ctx, PMPool::WorkQueue *queue,
                            VrDisableCallback disable_cb, void *cb_ctx, const char *what);
    void armHashEngines(MaintenanceContext *ctx, VrEnableCallback enable_cb, void *cb_ctx,
                        const char *what);
    void resumeWorkAfterMaintenance(MaintenanceContext *ctx, PMPool::WorkQueue *queue,
                                    const AsicSnapshot &asics_snapshot, const char *what);
    esp_err_t performPeriodicMaintenance(const AsicSnapshot &asics_snapshot,
                                         PMPool::WorkQueue *queue, bool cycle_vr);

    /// ASIC watchdog and recovery ladder, every AsicHealthMonitor::kTickMs. True when it
    /// ran a recovery (the pass should start over).
    bool runAsicHealthStep(const AsicSnapshot &asics_snapshot, PMPool::WorkQueue *queue,
                           bool wdt_subscribed);
    bool executeAsicHealthAction(PMCore::AsicHealthAction action,
                                 const AsicSnapshot &asics_snapshot, PMPool::WorkQueue *queue,
                                 bool wdt_subscribed);

    esp_err_t quiesceHashPowerForNetworkLoss(const AsicSnapshot &asics_snapshot,
                                             PMPool::WorkQueue *queue);
    esp_err_t armHashPowerAfterNetworkRestore(const AsicSnapshot &asics_snapshot,
                                              PMPool::WorkQueue *queue);
    /// Decide whether the gate must close or open (gate_ decides with this
    /// coordinator's network, work and rail facts). Caller must hold mutex_.
    bool evaluateHashPowerGateLocked(uint64_t now_ms, bool *out_quiesce, bool *out_arm);

    void resetWorkStateLocked();

    PMCore::FixedVector<PMAsic::IAsicDriver *, BoardConfig::kMiningCoordinatorMaxAsics> asics_;
    ShareSubmitCallback share_callback_;
    void *share_callback_ctx_;
    WorkRefreshCallback work_refresh_callback_;
    void *work_refresh_callback_ctx_;
    PMPool::WorkQueue *work_queue_ = nullptr;
    StaticSemaphore_t mutex_storage_ = {};
    SemaphoreHandle_t mutex_ = nullptr;

    /// The current work, whether it is usable, its clock, the version mask on the
    /// chips, the last dispatched job and the new-job flags (work_dispatch_state.h).
    /// Protected by mutex_, except the dispatch bookkeeping on the poll task and the
    /// atomic job flags.
    WorkDispatchState work_ = {};
    /// Written by the pool receive task; a plain double can tear on 32-bit Xtensa.
    std::atomic<double> current_difficulty_{1.0};

    // Hit-difficulty bounds and the auto-tune: hit_difficulty_autotune.h.
    /// Configured ASIC hit difficulty floor (from suggest_difficulty / settings).
    uint32_t configured_asic_hit_difficulty_ = kDefaultAsicHitDifficulty;
    /// Active ASIC chip-level difficulty for hit filtering.
    uint32_t asic_hit_difficulty_ = kDefaultAsicHitDifficulty;

    /// The last dispatched works and their dispatch sequence, for result matching
    /// (recent_work_ring.h; its ~45.8 KB store is in PSRAM). Protected by mutex_.
    RecentWorkRing work_ring_ = {};

    /// The poll loop's beat and checkPollingLiveness()'s bookkeeping
    /// (poll_liveness.h). beat() on the poll task, check() on the stats task; no lock.
    PollLivenessMonitor poll_liveness_;

    std::atomic<bool> running_{false};
    std::atomic<bool> stop_requested_{false};
    TaskHandle_t result_task_ = nullptr;
    bool network_connected_ = false;         ///< Protected by mutex_
    bool pool_connected_ = false;            ///< Protected by mutex_
    bool connectivity_reset_pending_ = true; ///< Protected by mutex_

    uint32_t work_submissions_ = 0;          ///< Telemetry: submissions since last log
    uint64_t last_submit_log_ms_ = 0;        ///< Telemetry: last rate log timestamp
    uint64_t last_diag_log_ms_ = 0;          ///< Last ASIC diagnostics register poll
    PMCore::VoltageAutotunePolicy voltage_autotune_ = {};
    bool voltage_autotune_configured_ = false;
    uint64_t last_autotune_ms_ = 0U; ///< Last voltage autotune pass
    static constexpr uint64_t kAutotuneTickMs = 1000U;
    PMCore::FanTunePolicy fan_tune_ = {};
    bool fan_tune_configured_ = false;
    uint64_t last_fan_tune_ms_ = 0U; ///< Last fan tune pass
    uint64_t last_dup_log_ms_ = 0;           ///< Last duplicate-nonce warning (result path only)
    uint64_t last_asic_telemetry_ms_ = 0;    ///< Last ASIC temp/voltage cache refresh
    bool telemetry_poll_voltage_next_ = false; ///< Alternate temperature and voltage reads each telemetry tick
    /// Hit-difficulty auto-tune state (hit_difficulty_autotune.h). Protected by mutex_
    /// in the poll loop and the work reset; start() and stop() reset it unlocked.
    HitDifficultyAutoTune autotune_ = {};
    static constexpr uint32_t kDiagnosticsIntervalMs = 5000; ///< Throttle register polling
    static constexpr uint32_t kAsicTelemetryIntervalMs = 10000; ///< Interleaved telemetry tick (temp/volt alternate)
    static constexpr uint32_t kMaintenanceSettleDelayMs = 100U;
    bool no_work_gate_allowed_ = false; ///< Every ASIC tolerates the no-pool-work hash gate
    /// Work rotation cadence, its duplicate-nonce adaptation and the nonce history
    /// (adaptive_work_rotation.h). Written under mutex_; the cadence and the
    /// duplicate count are read unlocked.
    AdaptiveWorkRotation work_rotation_{GeneratedConfig::Mining::kNonceExhaustionMs};
    /// Nonces whose hash checked out on the host (difficulty >= 1). Poll task only.
    uint32_t verified_nonces_ = 0U;
    /// Last frequency adjustFrequency() applied (or found already in place); 0 =
    /// none yet. What a re-init restores, since a failed one leaves the chip at
    /// its init default.
    std::atomic<uint32_t> intended_freq_mhz_{0U};
    /// The gate/maintenance guard and the chain snapshot; the order of the change is
    /// DvfsController::applyChainFrequency()'s. adjustFrequency() reports and counts.
    esp_err_t applyFrequencyChange(uint32_t freq_mhz);

    // ASIC health (docs/ERROR_HANDLING.md, ASIC). The tick, the ladder, the chain
    // readings and the fault reports are AsicHealthMonitor's (asic_health_monitor.h),
    // touched by the poll task only, except the frequency-change count and the
    // hardware-error reads (atomics). The flags cross tasks under mutex_.
    AsicHealthMonitor asic_health_;
    bool asic_recovery_restart_requested_ = false;  ///< Protected by mutex_
    bool asic_recovery_reboot_requested_ = false;   ///< Protected by mutex_

    /// The single heavy-path claim, the periodic maintenance clock and a queued PGOOD
    /// recovery (maintenance_state.h). Protected by mutex_; start() and stop() set it
    /// unlocked, and the claim is read unlocked where it was before.
    MaintenanceState maintenance_ = {};
    /// The post-maintenance hashrate hold (maintenance_state.h). Protected by mutex_;
    /// mutable because getTotalHashrate() records the live sample.
    mutable HashrateHold hashrate_hold_ = {};

    /// Version bits telemetry, 30 s window (version_bits_window.h). Poll task only.
    VersionBitsWindow version_bits_ = {};

    /// Share counters, session/lifetime best and Top-N (share_stats.h). Protected by mutex_.
    ShareStats share_stats_ = {};
    /// Submit timestamps and the pool round trip (pool_latency.h). Protected by mutex_.
    PoolLatencyTracker pool_latency_ = {};
    /// Block-found and personal-best moments (celebration_latches.h). Protected by mutex_.
    CelebrationLatches latches_ = {};

    // DVFS
    VrDisableCallback vr_disable_callback_ = nullptr;
    VrEnableCallback vr_enable_callback_ = nullptr;
    void *vr_cycle_ctx_ = nullptr;

    // Network hash-power gate
    VrDisableCallback hash_gate_disable_callback_ = nullptr;
    VrEnableCallback hash_gate_enable_callback_ = nullptr;
    void *hash_gate_ctx_ = nullptr;
    /// Rail off or on, why, the gate timers, the fault and recovery holds and the arm
    /// retry ladder (hash_gate_state.h). Protected by mutex_; the gated flag, its time,
    /// the reason and the fault hold are also read unlocked where they were before.
    HashGateState gate_ = {};

    /// A gate arm finished. Caller holds mutex_. gate_ schedules the retry or latches
    /// after HASH_GATE_ARM_MAX_FAILURES in a row; this reports and logs it.
    void noteGateArmResultLocked(bool rail_up, esp_err_t err, uint64_t end_ms);
};

} // namespace PMMining
