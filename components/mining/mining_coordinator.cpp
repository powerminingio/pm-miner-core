// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file mining_coordinator.cpp
 * @brief Mining Coordinator implementation
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "mining_coordinator.h"
#include "mining/dvfs_controller.h"
#include "core/fault_registry.h"
#include "core/frequency_governor.h"
#include "asic/asic_chip_count.h"
#include "core/generated/board_config.h"
#include "helpers/memory/heap_caps_helper.h"
#include "pool/stratum_work.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

static const char *TAG = "MiningCoordinator";
static constexpr BaseType_t kMiningTaskCore =
#if (portNUM_PROCESSORS > 1)
    1;
#else
    tskNO_AFFINITY;
#endif

namespace PMMining
{

MiningCoordinator::MiningCoordinator()
    : asics_(), share_callback_(nullptr), share_callback_ctx_(nullptr),
      work_refresh_callback_(nullptr), work_refresh_callback_ctx_(nullptr)
{
    mutex_ = xSemaphoreCreateMutexStatic(&mutex_storage_);
    if (mutex_ == nullptr)
    {
        ESP_LOGE(TAG, "Failed to create mutex");
    }
}

MiningCoordinator::~MiningCoordinator()
{
    stop();

    if (mutex_ != nullptr)
    {
        mutex_ = nullptr;
    }
}

esp_err_t MiningCoordinator::initialize()
{
    ESP_LOGI(TAG, "Initializing mining coordinator");

    const PersistedShareRecords persisted = ShareStats::loadPersisted();
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        share_stats_.restoreLocked(persisted);
        xSemaphoreGive(mutex_);
    }
    ShareStats::logLoaded(persisted);

    if (asics_.empty())
    {
        ESP_LOGW(TAG, "No ASICs registered");
    }

    return ESP_OK;
}

esp_err_t MiningCoordinator::start()
{
    if (running_)
    {
        return ESP_OK;
    }

    if (work_queue_ == nullptr)
    {
        ESP_LOGE(TAG, "WorkQueue must be set before start()");
        return ESP_ERR_INVALID_STATE;
    }

    stop_requested_ = false;

    // Set ASIC chip-level hit filter before mining begins.
    // This is separate from pool share difficulty.
    //
    // Skipped while gated: the boot gate closes at the end of hardware
    // bring-up, before Phase 4e starts this component, so these writes would
    // land on an unpowered chain. armHashEngines() re-applies the mask.
    if (isHashPowerGated())
    {
        ESP_LOGI(TAG, "Hash power gated: deferring ASIC hit difficulty until armed");
    }
    else
    {
        ESP_LOGI(TAG, "Applying ASIC hit difficulty: %lu",
                 static_cast<unsigned long>(asic_hit_difficulty_));
        for (auto *asic : asics_)
        {
            esp_err_t err = asic->setDifficultyMask(asic_hit_difficulty_);
            if (err != ESP_OK)
            {
                ESP_LOGW(TAG, "Failed to set ASIC hit difficulty on %s: %s", asic->getName(),
                         esp_err_to_name(err));
            }
        }
    }

    bool periodic_maintenance_enabled = false;
    uint32_t periodic_maintenance_interval_ms = 0U;
    for (auto *asic : asics_)
    {
        if (asic == nullptr || !asic->requiresPeriodicMaintenanceReset())
        {
            continue;
        }

        const uint32_t interval_ms = asic->getPeriodicMaintenanceIntervalMs();
        if (interval_ms == 0U)
        {
            ESP_LOGW(TAG,
                     "ASIC %s requests periodic maintenance but has zero interval, skipping",
                     asic->getName());
            continue;
        }

        periodic_maintenance_enabled = true;
        if (periodic_maintenance_interval_ms == 0U || interval_ms < periodic_maintenance_interval_ms)
        {
            periodic_maintenance_interval_ms = interval_ms;
        }

        ESP_LOGI(TAG, "ASIC %s periodic maintenance interval: %lu ms", asic->getName(),
                 static_cast<unsigned long>(interval_ms));
    }

    // The no-pool-work gate cycles the rail; only use it if every chip re-arms well.
    bool no_work_gate_allowed = !asics_.empty();
    for (auto *asic : asics_)
    {
        if ((asic == nullptr) || !asic->allowsNoWorkHashGate())
        {
            no_work_gate_allowed = false;
        }
    }
    ESP_LOGI(TAG, "No-pool-work hash gate: %s",
             no_work_gate_allowed ? "enabled" : "disabled for this ASIC");

    // Work rotation cadence: shared default unless an ASIC declares a tighter
    // bound. Same "minimum across ASICs" rule as periodic maintenance above --
    // the strictest requirement wins, because a chip starved of fresh work
    // keeps burning power while producing nothing.
    uint32_t work_rotation_interval_ms = GeneratedConfig::Mining::kNonceExhaustionMs;
    for (auto *asic : asics_)
    {
        if (asic == nullptr)
        {
            continue;
        }
        const uint32_t rotation_ms = asic->getWorkRotationIntervalMs();
        if (rotation_ms == 0U || rotation_ms >= work_rotation_interval_ms)
        {
            continue;
        }
        ESP_LOGI(TAG, "ASIC %s requires work rotation every %lu ms (default %lu ms)",
                 asic->getName(), static_cast<unsigned long>(rotation_ms),
                 static_cast<unsigned long>(GeneratedConfig::Mining::kNonceExhaustionMs));
        work_rotation_interval_ms = rotation_ms;
    }
    work_rotation_.setDefaultInterval(work_rotation_interval_ms);

    // Create result polling task
    esp_err_t task_err = ESP_OK;
    result_task_ = PMHelpers::createPinnedTaskWithDomain(
        resultPollingTask, GeneratedConfig::Mining::kMineResultsName,
        GeneratedConfig::Mining::kMineResultsStackSize, this,
        GeneratedConfig::Mining::kMineResultsPriority, kMiningTaskCore,
        PMHelpers::TaskMemoryDomain::Mining, &task_err);

    if (result_task_ == nullptr)
    {
        return task_err;
    }

    running_ = true;
    no_work_gate_allowed_ = no_work_gate_allowed;
    maintenance_.start(periodic_maintenance_enabled, periodic_maintenance_interval_ms,
                       periodic_maintenance_enabled
                           ? static_cast<uint64_t>(esp_timer_get_time() / 1000)
                           : 0U);
    if (maintenance_.enabled())
    {
        ESP_LOGI(TAG, "Periodic ASIC maintenance enabled (interval=%lu ms)",
                 static_cast<unsigned long>(maintenance_.intervalMs()));
    }
    else
    {
        ESP_LOGI(TAG, "Periodic ASIC maintenance disabled");
    }
    hashrate_hold_.clear();
    autotune_.reset();
    last_asic_telemetry_ms_ = 0;
    telemetry_poll_voltage_next_ = false;

    ESP_LOGI(TAG, "Mining coordinator started with %zu ASIC(s)", asics_.size());

    return ESP_OK;
}

esp_err_t MiningCoordinator::stop()
{
    if (!running_)
    {
        return ESP_OK;
    }

    stop_requested_ = true;

    TaskHandle_t result_task_snapshot = nullptr;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        result_task_snapshot = result_task_;
        xSemaphoreGive(mutex_);
    }
    else
    {
        result_task_snapshot = result_task_;
    }

    // Wait for polling task to clear result_task_ on self-exit.
    if (result_task_snapshot != nullptr)
    {
        for (int i = 0; i < 20; i++)
        {
            bool task_cleared = false;
            if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
            {
                task_cleared = (result_task_ == nullptr);
                xSemaphoreGive(mutex_);
            }
            else
            {
                task_cleared = (result_task_ == nullptr);
            }
            if (task_cleared)
            {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
        }

        bool force_delete = false;
        if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
        {
            force_delete = (result_task_ != nullptr);
            if (force_delete)
            {
                // Prevent concurrent paths from observing a stale handle.
                result_task_ = nullptr;
            }
            xSemaphoreGive(mutex_);
        }
        else
        {
            force_delete = (result_task_ != nullptr);
            if (force_delete)
            {
                result_task_ = nullptr;
            }
        }

        if (force_delete)
        {
            ESP_LOGW(TAG, "Result task did not exit gracefully, forcing delete");
            // It is subscribed to the task WDT: a deleted subscriber stays in the WDT's
            // list and trips it every period, naming freed memory.
            (void)esp_task_wdt_delete(result_task_snapshot);
            PMHelpers::deleteTaskWithDomain(result_task_snapshot);
        }
    }

    running_ = false;
    maintenance_.stop();
    hashrate_hold_.clear();
    autotune_.reset();
    last_asic_telemetry_ms_ = 0;

    ESP_LOGI(TAG, "Mining coordinator stopped");

    return ESP_OK;
}

esp_err_t MiningCoordinator::addAsic(PMAsic::IAsicDriver *asic)
{
    if (asic == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    if (running_)
    {
        ESP_LOGE(TAG,
                 "addAsic() called after start() — polling task "
                 "won't see newly added ASIC '%s'",
                 asic->getName());
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    if (!asics_.pushBack(asic))
    {
        ESP_LOGE(TAG, "ASIC list full: kMiningCoordinatorMaxAsics=%zu",
                 BoardConfig::kMiningCoordinatorMaxAsics);
        xSemaphoreGive(mutex_);
        return ESP_ERR_NO_MEM;
    }

    xSemaphoreGive(mutex_);

    ESP_LOGI(TAG, "Added ASIC: %s (%s, %u chips)", asic->getName(), asic->getChipModel(),
             asic->getChipCount());

    return ESP_OK;
}

void MiningCoordinator::resetWorkStateLocked()
{
    work_.resetLocked();
    work_ring_.clearLocked();
    autotune_.reset();
    last_asic_telemetry_ms_ = 0;
    pool_latency_.resetLocked();
}

esp_err_t MiningCoordinator::onNewWork(const PMAsic::MiningWork &work)
{
    return onNewWork(work, false);
}

esp_err_t MiningCoordinator::onNewWork(const PMAsic::MiningWork &work, bool clean_jobs)
{
    if (work_queue_ == nullptr)
    {
        ESP_LOGE(TAG, "onNewWork called with no WorkQueue");
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    if (!network_connected_ || !pool_connected_)
    {
        xSemaphoreGive(mutex_);
        ESP_LOGW(TAG, "Ignoring new work while connectivity is unavailable");
        return ESP_ERR_INVALID_STATE;
    }

    work_.adoptLocked(work, true, static_cast<uint64_t>(esp_timer_get_time() / 1000));

    xSemaphoreGive(mutex_);

    // Push to queue — polling loop will consume and distribute to ASICs
    esp_err_t push_err = work_queue_->pushWork(work);
    if (push_err != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to push work to queue: %s", esp_err_to_name(push_err));
        return push_err;
    }

    // Signal polling loop to distribute immediately (new pool job)
    work_.signalNewJob(clean_jobs);

    ESP_LOGD(TAG, "New work queued (job_id: %lu, difficulty: %.6f, en2_len: %u, depth: %lu)",
             static_cast<unsigned long>(work.job_id), work.pool_difficulty, work.extranonce2_len,
             static_cast<unsigned long>(work_queue_->getQueueDepth()));

    return ESP_OK;
}

void MiningCoordinator::onNetworkConnectivityChange(PMCore::NetworkConnectivityState state)
{
    PMPool::WorkQueue *queue = nullptr;
    bool changed = false;
    bool connected = (state == PMCore::NetworkConnectivityState::UP);

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        ESP_LOGW(TAG, "onNetworkConnectivityChange: mutex timeout");
        return;
    }

    changed = (network_connected_ != connected);
    network_connected_ = connected;
    if (changed && !connected)
    {
        connectivity_reset_pending_ = true;
    }
    queue = work_queue_;
    xSemaphoreGive(mutex_);

    if (changed && !connected && queue != nullptr)
    {
        queue->flush();
    }

    ESP_LOGI(TAG, "Network connectivity: %s", connected ? "up" : "down");
}

void MiningCoordinator::onPoolConnectivityChange(PMCore::PoolConnectivityState state)
{
    PMPool::WorkQueue *queue = nullptr;
    bool changed = false;
    bool connected = (state == PMCore::PoolConnectivityState::CONNECTED);
    bool reset_session_best = false;

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        ESP_LOGW(TAG, "onPoolConnectivityChange: mutex timeout");
        return;
    }

    changed = (pool_connected_ != connected);
    pool_connected_ = connected;
    if (changed && !connected)
    {
        connectivity_reset_pending_ = true;
    }
    if (changed && connected)
    {
        share_stats_.resetSessionBestLocked();
        reset_session_best = true;
    }
    queue = work_queue_;
    xSemaphoreGive(mutex_);

    if (changed && !connected && queue != nullptr)
    {
        queue->flush();
    }

    if (reset_session_best)
    {
        ESP_LOGI(TAG, "Pool session started: session best difficulty reset");
    }

    ESP_LOGI(TAG, "Pool connectivity: %s", connected ? "up" : "down");
}

void MiningCoordinator::onDifficultyChange(double difficulty)
{
    current_difficulty_.store(difficulty);
    ESP_LOGI(TAG, "Pool difficulty changed to %.6f", difficulty);

    // The ASIC hit filter follows the pool difficulty, floored to a power of
    // two: never stricter than the pool (valid shares would be dropped on the
    // chip), and never far below it (at high vardiff the result queue floods
    // with nonces software then discards). The configured value is only the
    // auto-tune floor. An invalid pool value leaves the configured one.
    uint32_t target = configured_asic_hit_difficulty_;
    if (std::isfinite(difficulty) && difficulty > 0.0)
    {
        target = poolSafeHitCap(difficulty);
        ESP_LOGI(TAG, "ASIC hit difficulty follows pool: %lu (pool=%.6f)",
                 static_cast<unsigned long>(target), difficulty);
    }

    applyAsicHitDifficulty(target, "pool update");
}

uint32_t MiningCoordinator::getWorkRotationIntervalMs() const
{
    return work_rotation_.intervalMs();
}

uint64_t MiningCoordinator::getDuplicateNonces() const
{
    return work_rotation_.duplicateNonces();
}

void MiningCoordinator::setAsicHitDifficulty(uint32_t difficulty)
{
    uint32_t target = difficulty;
    if (target == 0U)
    {
        target = kDefaultAsicHitDifficulty;
    }
    if (target < kMinAsicHitDifficulty || target > kMaxAsicHitDifficulty ||
        ((target & (target - 1U)) != 0U))
    {
        ESP_LOGW(TAG, "Invalid ASIC hit difficulty %lu (must be power-of-two), using default %lu",
                 static_cast<unsigned long>(target),
                 static_cast<unsigned long>(kDefaultAsicHitDifficulty));
        target = kDefaultAsicHitDifficulty;
    }

    configured_asic_hit_difficulty_ = target;
    applyAsicHitDifficulty(target, "configured");
}

void MiningCoordinator::applyAsicHitDifficulty(uint32_t target, const char *reason)
{
    AsicSnapshot asics_snapshot = {};
    bool running_snapshot = false;

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        ESP_LOGW(TAG, "applyAsicHitDifficulty: mutex timeout");
        return;
    }
    bool changed = (asic_hit_difficulty_ != target);
    asic_hit_difficulty_ = target;
    appendAsicsLocked(&asics_snapshot);
    running_snapshot = running_;
    xSemaphoreGive(mutex_);

    if (changed)
    {
        ESP_LOGI(TAG, "ASIC hit difficulty set to %lu (%s)", static_cast<unsigned long>(target),
                 (reason != nullptr) ? reason : "update");
    }
    else
    {
        ESP_LOGI(TAG, "ASIC hit difficulty remains %lu (%s)", static_cast<unsigned long>(target),
                 (reason != nullptr) ? reason : "update");
    }

    if (!running_snapshot)
    {
        return;
    }

    for (auto *asic : asics_snapshot)
    {
        esp_err_t err = asic->setDifficultyMask(target);
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "Failed to update ASIC hit difficulty on %s: %s", asic->getName(),
                     esp_err_to_name(err));
        }
    }
}

void MiningCoordinator::autoTuneAsicHitDifficulty(const AsicSnapshot &asics_snapshot,
                                                  uint64_t now_ms, bool has_work)
{
    if (!has_work || asics_snapshot.empty())
    {
        return;
    }
    // Tune only when some chip on the chain participates; a chain of drivers
    // that manage their own hit rate must not have its mask adjusted.
    bool any_autotune = false;
    for (auto *asic : asics_snapshot)
    {
        if (asic->supportsHitDifficultyAutotune())
        {
            any_autotune = true;
            break;
        }
    }
    if (!any_autotune)
    {
        return;
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) != pdTRUE)
    {
        return;
    }
    const bool sample_due = autotune_.takeSampleDueLocked(now_ms);
    xSemaphoreGive(mutex_);
    if (!sample_due)
    {
        return;
    }

    uint8_t max_occupancy_percent = 0U;
    for (auto *asic : asics_snapshot)
    {
        if (asic == nullptr)
        {
            continue;
        }
        const uint8_t occupancy = asic->getResultQueueOccupancyPercent();
        if (occupancy > max_occupancy_percent)
        {
            max_occupancy_percent = occupancy;
        }
    }

    uint32_t current_diff = kDefaultAsicHitDifficulty;
    uint32_t configured_floor = kDefaultAsicHitDifficulty;
    double pool_diff_snapshot = 0.0;
    AutoTuneStreaks streaks = {};

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) != pdTRUE)
    {
        return;
    }
    current_diff = asic_hit_difficulty_;
    configured_floor = configured_asic_hit_difficulty_;
    pool_diff_snapshot = current_difficulty_.load();
    streaks = autotune_.observeLocked(max_occupancy_percent, now_ms);
    xSemaphoreGive(mutex_);

    const AutoTuneDecision decision =
        HitDifficultyAutoTune::decide(current_diff, configured_floor, pool_diff_snapshot, streaks);
    if (decision.capped)
    {
        ESP_LOGW(TAG,
                 "Auto-tune cap: queue=%u%%, requested=%lu, capped=%lu (pool=%.6f)",
                 static_cast<unsigned>(max_occupancy_percent),
                 static_cast<unsigned long>(decision.requested),
                 static_cast<unsigned long>(decision.target), pool_diff_snapshot);
    }

    if (!decision.adjust || decision.target == current_diff)
    {
        return;
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        autotune_.noteAdjustedLocked(now_ms);
        xSemaphoreGive(mutex_);
    }

    ESP_LOGI(TAG, "Auto-tune ASIC hit diff: queue=%u%%, streak(H/L)=%u/%u, %lu -> %lu",
             static_cast<unsigned>(max_occupancy_percent),
             static_cast<unsigned>(streaks.high), static_cast<unsigned>(streaks.low),
             static_cast<unsigned long>(current_diff),
             static_cast<unsigned long>(decision.target));
    applyAsicHitDifficulty(decision.target, "auto-tune");
}

void MiningCoordinator::setShareCallback(ShareSubmitCallback callback, void *ctx)
{
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        share_callback_ = callback;
        share_callback_ctx_ = ctx;
        xSemaphoreGive(mutex_);
    }
}

void MiningCoordinator::setWorkRefreshCallback(WorkRefreshCallback callback, void *ctx)
{
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        work_refresh_callback_ = callback;
        work_refresh_callback_ctx_ = ctx;
        xSemaphoreGive(mutex_);
    }
}

void MiningCoordinator::setWorkQueue(PMPool::WorkQueue *queue)
{
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        work_queue_ = queue;
        xSemaphoreGive(mutex_);
    }
}

bool MiningCoordinator::wantsHostWorkQueue() const
{
    // False only when every registered ASIC declines the host queue; an
    // empty chain and a failed lock keep the host paths on.
    bool wants_host_queue = true;

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        wants_host_queue = asics_.empty();
        for (auto *asic : asics_)
        {
            if (asic->wantsHostWorkQueue())
            {
                wants_host_queue = true;
                break;
            }
        }
        xSemaphoreGive(mutex_);
    }

    return wants_host_queue;
}

uint32_t MiningCoordinator::getSharesFound() const
{
    uint32_t val = 0;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        val = share_stats_.sharesFoundLocked();
        xSemaphoreGive(mutex_);
    }
    return val;
}

double MiningCoordinator::getCurrentDifficulty() const
{
    return current_difficulty_.load();
}

uint64_t MiningCoordinator::getBestDifficultySession() const
{
    uint64_t val = 0U;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        val = share_stats_.bestDifficultySessionLocked();
        xSemaphoreGive(mutex_);
    }
    return val;
}

uint64_t MiningCoordinator::getBestDifficultyLifetime() const
{
    uint64_t val = 0U;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        val = share_stats_.bestDifficultyLifetimeLocked();
        xSemaphoreGive(mutex_);
    }
    return val;
}

size_t MiningCoordinator::getTopShares(ShareScoreboardEntry *out, size_t max_count) const
{
    if ((out == nullptr) || (max_count == 0U))
    {
        return 0U;
    }

    size_t count = 0U;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        count = share_stats_.copyTopSharesLocked(out, max_count);
        xSemaphoreGive(mutex_);
    }
    return count;
}

uint32_t MiningCoordinator::getSharesAccepted() const
{
    uint32_t val = 0;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        val = share_stats_.sharesAcceptedLocked();
        xSemaphoreGive(mutex_);
    }
    return val;
}

uint32_t MiningCoordinator::getSharesRejected() const
{
    uint32_t val = 0;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        val = share_stats_.sharesRejectedLocked();
        xSemaphoreGive(mutex_);
    }
    return val;
}

uint32_t MiningCoordinator::getSharesStale() const
{
    uint32_t val = 0;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        val = share_stats_.sharesStaleLocked();
        xSemaphoreGive(mutex_);
    }
    return val;
}

uint32_t MiningCoordinator::getLastShareAgeSeconds() const
{
    uint64_t last_submit_ms = 0U;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        last_submit_ms = pool_latency_.lastSubmitMsLocked();
        xSemaphoreGive(mutex_);
    }

    if (last_submit_ms == 0U)
    {
        return UINT32_MAX;
    }

    uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    if (now_ms <= last_submit_ms)
    {
        return 0U;
    }

    uint64_t age_s = (now_ms - last_submit_ms) / 1000U;
    if (age_s > static_cast<uint64_t>(UINT32_MAX))
    {
        age_s = static_cast<uint64_t>(UINT32_MAX);
    }
    return static_cast<uint32_t>(age_s);
}

uint32_t MiningCoordinator::getPoolLatencyMs() const
{
    uint32_t latency_ms = UINT32_MAX;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        latency_ms = pool_latency_.latencyMsLocked();
        xSemaphoreGive(mutex_);
    }
    return latency_ms;
}

bool MiningCoordinator::isBlockFoundActive() const
{
    bool active = false;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        active = latches_.blockFoundActiveLocked();
        xSemaphoreGive(mutex_);
    }
    return active;
}

uint64_t MiningCoordinator::getBlockFoundLatchedMs() const
{
    uint64_t latched_ms = 0U;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        latched_ms = latches_.blockFoundLatchedMsLocked();
        xSemaphoreGive(mutex_);
    }
    return latched_ms;
}

void MiningCoordinator::clearBlockFoundLatch()
{
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        latches_.clearBlockFoundLocked();
        xSemaphoreGive(mutex_);
    }
}

void MiningCoordinator::getPersonalBest(uint64_t *latched_ms, uint64_t *previous) const
{
    uint64_t at = 0U;
    uint64_t prev = 0U;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        at = latches_.personalBestLatchedMsLocked();
        prev = latches_.personalBestPreviousLocked();
        xSemaphoreGive(mutex_);
    }
    if (latched_ms != nullptr)
    {
        *latched_ms = at;
    }
    if (previous != nullptr)
    {
        *previous = prev;
    }
}

void MiningCoordinator::simulatePersonalBest()
{
    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        // Shown against the real lifetime best, as if it had just been beaten.
        latches_.latchPersonalBestLocked((share_stats_.bestDifficultyLifetimeLocked() * 2U) / 3U,
                                         now_ms);
        xSemaphoreGive(mutex_);
    }
    ESP_LOGI(TAG, "Personal-best moment latched by serial command (simulated)");
}

void MiningCoordinator::simulateBlockFound()
{
    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        latches_.latchBlockFoundLocked(now_ms);
        xSemaphoreGive(mutex_);
    }
    ESP_LOGI(TAG, "Block-found celebration latched by serial command (simulated)");
}

void MiningCoordinator::onShareAccepted()
{
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        share_stats_.noteAcceptedLocked();
        notePoolResponseLocked();
        xSemaphoreGive(mutex_);
    }
}

void MiningCoordinator::onShareRejected(bool stale)
{
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        share_stats_.noteRejectedLocked(stale);
        notePoolResponseLocked();
        xSemaphoreGive(mutex_);
    }
}

void MiningCoordinator::notePoolResponseLocked()
{
    uint64_t submit_ms = 0U;
    if (pool_latency_.popOldestSubmitLocked(&submit_ms))
    {
        pool_latency_.noteResponseLocked(submit_ms,
                                         static_cast<uint64_t>(esp_timer_get_time() / 1000));
    }
}

uint64_t MiningCoordinator::getTotalHashrate() const
{
    // Snapshot asics_ under mutex; may be called from any task.
    AsicSnapshot snapshot = {};
    bool maintenance_active = false;
    bool hash_gated = false;
    bool has_work = false;
    uint64_t hold_until_ms = 0U;
    uint64_t hold_value_hps = 0U;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        appendAsicsLocked(&snapshot);
        maintenance_active = maintenance_.inProgress();
        hash_gated = gate_.gated();
        has_work = work_.hasWork();
        hold_until_ms = hashrate_hold_.untilMs();
        hold_value_hps = hashrate_hold_.valueHps();
        xSemaphoreGive(mutex_);
    }

    if (hash_gated)
    {
        // The rail is off, so zero is the truth. Falling through would replay
        // the held pre-gate figure for the entire quiesce.
        return 0U;
    }

    uint64_t raw_total = 0U;
    for (const auto *asic : snapshot)
    {
        raw_total += asic->getHashrate();
    }

    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    const bool hold_active = maintenance_active || (hold_until_ms > now_ms);

    // No work out (pool or network down, before the gate closes): zero, not the drivers'
    // last estimate, which no longer refreshes.
    const uint64_t reported_total = HashrateHold::report(
        raw_total, hold_value_hps, hold_active, hash_gated, has_work || maintenance_active);

    // Track the last good sample, not the all-time maximum. A running max would ratchet upward
    // with every noise excursion (and permanently latch a torn 64-bit read), then report that
    // inflated figure for the whole post-maintenance hold window. A stale no-work figure is
    // not a sample.
    if (!hold_active && has_work)
    {
        if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
        {
            hashrate_hold_.noteLiveLocked(raw_total);
            xSemaphoreGive(mutex_);
        }
    }

    return reported_total;
}

void MiningCoordinator::adoptAndDistributeWork(const PMAsic::MiningWork &work,
                                               const AsicSnapshot &asics, TickType_t lock_timeout,
                                               WorkAdoption adoption)
{
    if (xSemaphoreTake(mutex_, lock_timeout) == pdTRUE)
    {
        work_.adoptLocked(work, adoption == WorkAdoption::MARK_HAS_WORK,
                          static_cast<uint64_t>(esp_timer_get_time() / 1000));
        xSemaphoreGive(mutex_);
    }
    distributeWork(work, asics);
}

void MiningCoordinator::distributeWork(const PMAsic::MiningWork &work,
                                       const AsicSnapshot &asics)
{
    // Refuse to send stub work (zeroed midstate) to ASICs
    if (WorkDispatchState::isStub(work))
    {
        ESP_LOGW(TAG, "Not distributing work: midstate is zeroed (stub)");
        return;
    }

    // The quiesce leaves drivers IDLE, which the submit loop below still
    // accepts, so this has to be refused explicitly rather than implicitly.
    if (isHashPowerGated())
    {
        ESP_LOGW(TAG, "Not distributing work: hash power is gated");
        return;
    }

    // Store in recent works ring buffer for result-to-job correlation
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        work_ring_.recordDispatchLocked(work);
        xSemaphoreGive(mutex_);
    }

    uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    // The mask becomes current when anything is owed.
    const VersionMaskPush mask_push = work_.planVersionMaskPush(work.version_mask, now_ms);

    // Propagate version mask to ASICs when it changes. The periodic refresh
    // goes only to drivers whose wantsPeriodicVersionMaskRefresh() is true;
    // the others write version lanes only when the work's mask changes.
    //
    if (mask_push.changed || mask_push.refresh_due)
    {
        bool pushed_mask = false;
        for (auto *asic : asics)
        {
            if (!mask_push.changed && !asic->wantsPeriodicVersionMaskRefresh())
            {
                continue;
            }
            // Zero is written deliberately when the pool grants no rolling: it
            // encodes 0xA4 = 0x90000000, which stops the chip rolling so
            // version_bits come back 0 -- exactly what validateNonce and
            // submitShare assume when version_mask is 0. Leaving the chip
            // rolling into a host that ignores the bits fails every nonce.
            asic->setVersionMask(work.version_mask);
            pushed_mask = true;
        }
        if (pushed_mask)
        {
            work_.noteVersionMaskPushed(now_ms);
        }
        if (pushed_mask && work.version_mask != 0)
        {
            ESP_LOGI(TAG, "Version mask updated on ASICs: 0x%08lx",
                     static_cast<unsigned long>(work.version_mask));
        }
    }

    // Only flush on job change (new pool job invalidates old results).
    // Nonce exhaustion rotations keep the same job template — no flush needed.
    const bool job_changed = work_.noteDispatchedJob(work.job_id);

    for (auto *asic : asics)
    {
        if (asic->getStatus() == PMAsic::AsicStatus::MINING ||
            asic->getStatus() == PMAsic::AsicStatus::IDLE)
        {
            if (job_changed && asic->wantsFlushOnJobChange())
            {
                asic->flushWork();
            }
            esp_err_t err = asic->submitWork(&work);
            if (err != ESP_OK)
            {
                ESP_LOGW(TAG, "Failed to submit work to %s: %s", asic->getName(),
                         esp_err_to_name(err));
            }
        }
    }

    work_submissions_++;
}

// ===== Result path: one ASIC hit (handleResult and its steps) =====

/// Use the result's ntime and extranonce2 as the authoritative share context.
static void applyResultContextToWork(PMAsic::MiningWork *work, const PMAsic::MiningResult &result)
{
    work->ntime = result.ntime;
    if (result.extranonce2_len <= sizeof(work->extranonce2))
    {
        if (result.extranonce2_len > 0U)
        {
            std::memcpy(work->extranonce2, result.extranonce2, result.extranonce2_len);
        }
        work->extranonce2_len = result.extranonce2_len;
    }
}

void MiningCoordinator::handleResult(const PMAsic::MiningResult &result,
                                    PMAsic::IAsicDriver *asic)
{
    // The result is pre-enriched by the ASIC driver (job_id, job_id_str,
    // ntime, extranonce2 are populated by driver context).
    // Find the matching work in our recent works buffer for validation.
    ShareSubmitCallback cb = nullptr;
    void *cb_ctx = nullptr;
    PMAsic::MiningWork work_snapshot = {};
    bool found_work = false;
    uint32_t matched_dispatch_seq = 0U;
    bool is_duplicate = false;

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        share_stats_.noteHitLocked();

        if (!work_.hasWork())
        {
            xSemaphoreGive(mutex_);
            ESP_LOGW(TAG, "Dropping result: no valid work available");
            return;
        }

        found_work =
            work_ring_.findRecentWorkLocked(result, &work_snapshot, &matched_dispatch_seq);

        // Duplicate check runs here, while mutex_ is still held and the
        // matched template is known.
        if (found_work)
        {
            is_duplicate = checkDuplicateHitLocked(matched_dispatch_seq, result);
        }

        cb = share_callback_;
        cb_ctx = share_callback_ctx_;
        xSemaphoreGive(mutex_);
    }
    else
    {
        ESP_LOGW(TAG, "Dropping result: mutex timeout");
        return;
    }

    if (!found_work)
    {
        ESP_LOGW(TAG, "Dropping stale result: job_id %lu not in recent works",
                 static_cast<unsigned long>(result.job_id));
        return;
    }

    if (is_duplicate)
    {
        // Drop it here, before validateHit() and before the share callback.
        // Submitting would earn a pool reject, and running the reject-path
        // diagnostics on every duplicate would swamp the mining task. Do not
        // call recordNonceOutcome either: the chip did its job, the host
        // failed to give it new work, and charging this to per-chip quality
        // would mislabel a scheduling fault as silicon error.
        logDuplicateHit(result);
        return;
    }

    // Validate nonce against pool difficulty target.
    // Use result.ntime as authoritative share timestamp.
    // All ASIC hits count toward hashrate estimation (ShareStats shares found),
    // but only shares meeting pool difficulty are submitted to the pool.
    applyResultContextToWork(&work_snapshot, result);
    uint32_t share_difficulty = 0U;
    bool is_valid_share = false;
    PMPool::NonceValidationTrace validation_trace = {};
    if (cb != nullptr)
    {
        is_valid_share =
            validateHit(result, work_snapshot, asic, &share_difficulty, &validation_trace);
    }

    if (is_valid_share)
    {
        latchBlockFoundIfAny(work_snapshot, validation_trace, share_difficulty,
                             result.job_id_str);
        recordValidShare(work_snapshot, validation_trace);
        submitShare(result, share_difficulty, work_snapshot, cb, cb_ctx);
    }

    version_bits_.record(result.version_bits);
}

bool MiningCoordinator::checkDuplicateHitLocked(uint32_t matched_dispatch_seq,
                                                const PMAsic::MiningResult &result)
{
    // A re-reported nonce means the chip has exhausted this template and is
    // re-walking it.
    return work_rotation_.recordHitLocked(matched_dispatch_seq, result.nonce,
                                          result.version_bits,
                                          static_cast<uint64_t>(esp_timer_get_time() / 1000));
}

void MiningCoordinator::logDuplicateHit(const PMAsic::MiningResult &result)
{
    const uint64_t dup_now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    if ((dup_now_ms - last_dup_log_ms_) >= 10000U)
    {
        last_dup_log_ms_ = dup_now_ms;
        ESP_LOGW(TAG, "Duplicate nonce from chip %u (job %lu): work rotation is too slow",
                 static_cast<unsigned int>(result.chip_id),
                 static_cast<unsigned long>(result.job_id));
    }
}

bool MiningCoordinator::validateHit(const PMAsic::MiningResult &result,
                                    const PMAsic::MiningWork &work, PMAsic::IAsicDriver *asic,
                                    uint32_t *out_share_difficulty,
                                    PMPool::NonceValidationTrace *out_trace)
{
    const bool is_valid_share =
        PMPool::validateNonce(work, result.nonce, result.version_bits, work.version_mask,
                              out_share_difficulty, out_trace);
    if (asic != nullptr)
    {
        // Per-chip quality lives in the driver: it is the only component
        // that knows the ticket difficulty the chip was told to filter on.
        asic->recordNonceOutcome(result.chip_id, *out_share_difficulty);
    }
    if (*out_share_difficulty >= 1U)
    {
        // A real hash, whatever the pool target: the chip is producing.
        verified_nonces_++;
    }
    return is_valid_share;
}

void MiningCoordinator::latchBlockFoundIfAny(const PMAsic::MiningWork &work,
                                             const PMPool::NonceValidationTrace &validation_trace,
                                             uint32_t share_difficulty, const char *job_id_str)
{
    uint8_t block_target[32] = {};
    PMPool::nbitsToTarget(work.nbits, block_target);
    if (PMPool::hashMeetsTarget(validation_trace.hash, block_target))
    {
        const uint64_t found_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
        if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
        {
            latches_.latchBlockFoundLocked(found_ms);
            xSemaphoreGive(mutex_);
        }
        ESP_LOGI(TAG, "Block-found candidate latched: diff=%lu job=%s",
                 static_cast<unsigned long>(share_difficulty), job_id_str);
    }
}

void MiningCoordinator::recordValidShare(const PMAsic::MiningWork &work,
                                         const PMPool::NonceValidationTrace &validation_trace)
{
    // share_difficulty saturates at UINT32_MAX; best-share tracking needs the exact value.
    const uint64_t share_difficulty_exact = PMPool::hashToDifficulty64(validation_trace.hash);
    ValidShareOutcome outcome = {};
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        outcome = share_stats_.recordValidShareLocked(share_difficulty_exact, work.ntime);
        if (outcome.new_lifetime_best && (outcome.previous_lifetime_best > 0U))
        {
            // A new personal best: the display and LEDs celebrate it briefly.
            // Not the very first share, which beats nothing.
            latches_.latchPersonalBestLocked(outcome.previous_lifetime_best,
                                             static_cast<uint64_t>(esp_timer_get_time() / 1000));
        }
        xSemaphoreGive(mutex_);
    }
    if (outcome.new_lifetime_best)
    {
        ShareStats::persistLifetimeBest(outcome.lifetime_best);
    }
    if (outcome.top_shares_changed)
    {
        ShareStats::persistTopShares(outcome.top_shares, share_difficulty_exact, work.ntime);
    }
}

void MiningCoordinator::submitShare(const PMAsic::MiningResult &result, uint32_t share_difficulty,
                                    const PMAsic::MiningWork &work, ShareSubmitCallback cb,
                                    void *cb_ctx)
{
    PMAsic::MiningResult enriched = result;
    enriched.difficulty = share_difficulty;
    // The pool client packs the rolled bits with this mask: the one the hit was validated
    // with, not whatever the pool has set since.
    enriched.version_mask = work.version_mask;

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        pool_latency_.recordSubmitLocked(static_cast<uint64_t>(esp_timer_get_time() / 1000));
        xSemaphoreGive(mutex_);
    }
    cb(enriched, cb_ctx);
    ESP_LOGD(TAG, "Share submitted: pool=%.6f", work.pool_difficulty);
}

struct MiningCoordinator::MaintenanceContext
{
    struct AsicRuntimeState
    {
        PMAsic::IAsicDriver *asic = nullptr;
        uint32_t frequency_mhz = 0U;
    };

    std::array<AsicRuntimeState, kMaxAsicSnapshot> runtime_states = {};
    size_t runtime_state_count = 0U;

    PMAsic::MiningWork resume_work = {};
    bool have_resume_work = false;
    WorkRefreshCallback refresh_callback = nullptr;
    void *refresh_callback_ctx = nullptr;
    uint32_t target_difficulty = kDefaultAsicHitDifficulty;
    uint32_t target_version_mask = 0U;

    /// True while the rail is down and owed a re-enable.
    bool vr_disabled = false;
    esp_err_t first_error = ESP_OK;
};

bool MiningCoordinator::captureMaintenanceContext(const AsicSnapshot &asics_snapshot,
                                                  MaintenanceContext *ctx)
{
    if (ctx == nullptr)
    {
        return false;
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(200)) == pdTRUE)
    {
        ctx->have_resume_work = work_.copyResumeWorkLocked(&ctx->resume_work);
        ctx->refresh_callback = work_refresh_callback_;
        ctx->refresh_callback_ctx = work_refresh_callback_ctx_;
        ctx->target_difficulty = asic_hit_difficulty_;
        ctx->target_version_mask = work_.versionMask();
        xSemaphoreGive(mutex_);
    }

    for (auto *asic : asics_snapshot)
    {
        if (asic == nullptr)
        {
            continue;
        }

        MaintenanceContext::AsicRuntimeState state = {};
        state.asic = asic;
        // The operating frequency, not config_.default_frequency: some drivers re-apply their board
        // default inside initialize(), so the arm path has to put the operating value back
        // afterwards. The last value applied on purpose wins over the live one: a re-init that
        // failed leaves the chip at its init default, which a retry must not capture and keep.
        const uint32_t intended_mhz = intended_freq_mhz_.load(std::memory_order_relaxed);
        state.frequency_mhz = (intended_mhz != 0U) ? intended_mhz : asic->getFrequency();
        if (ctx->runtime_state_count < ctx->runtime_states.size())
        {
            ctx->runtime_states[ctx->runtime_state_count] = state;
            ctx->runtime_state_count++;
        }
    }

    if (ctx->runtime_state_count == 0U)
    {
        return false;
    }

    uint64_t pre_hashrate_hps = 0U;
    for (size_t i = 0U; i < ctx->runtime_state_count; i++)
    {
        pre_hashrate_hps += ctx->runtime_states[i].asic->getHashrate();
    }
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        hashrate_hold_.captureLocked(pre_hashrate_hps);
        xSemaphoreGive(mutex_);
    }

    return true;
}

void MiningCoordinator::recordMaintenanceFailure(MaintenanceContext *ctx, esp_err_t err,
                                                 const char *stage, const char *asic_name,
                                                 const char *what) const
{
    if (err == ESP_OK || ctx == nullptr)
    {
        return;
    }
    ESP_LOGE(TAG, "%s %s failed on %s: %s", what, stage, asic_name, esp_err_to_name(err));
    if (ctx->first_error == ESP_OK)
    {
        ctx->first_error = err;
    }
}

void MiningCoordinator::quiesceHashEngines(MaintenanceContext *ctx, PMPool::WorkQueue *queue,
                                           VrDisableCallback disable_cb, void *cb_ctx,
                                           const char *what)
{
    queue->flush();
    for (size_t i = 0U; i < ctx->runtime_state_count; i++)
    {
        (void)ctx->runtime_states[i].asic->flushWork();
    }

    // Rail off before the chips stop: a stop on a live rail drops the chain's whole load at once,
    // and the overshoot can trip the regulator's over-voltage protection. Cut under load, the rail
    // just discharges.
    if (disable_cb != nullptr)
    {
        esp_err_t err = disable_cb(cb_ctx);
        if (err == ESP_OK)
        {
            ctx->vr_disabled = true;
            vTaskDelay(pdMS_TO_TICKS(kMaintenanceSettleDelayMs));
        }
        else
        {
            recordMaintenanceFailure(ctx, err, "vr_disable", "voltage_regulator", what);
        }
    }

    for (size_t i = 0U; i < ctx->runtime_state_count; i++)
    {
        MaintenanceContext::AsicRuntimeState &state = ctx->runtime_states[i];
        recordMaintenanceFailure(ctx, state.asic->stop(), "stop", state.asic->getName(), what);
    }

    // Hard reset ASICs while rails are dropped.
    for (size_t i = 0U; i < ctx->runtime_state_count; i++)
    {
        MaintenanceContext::AsicRuntimeState &state = ctx->runtime_states[i];
        recordMaintenanceFailure(ctx, state.asic->reset(), "reset", state.asic->getName(), what);
    }
}

void MiningCoordinator::armHashEngines(MaintenanceContext *ctx, VrEnableCallback enable_cb,
                                       void *cb_ctx, const char *what)
{
    if (ctx->vr_disabled)
    {
        if (enable_cb == nullptr)
        {
            recordMaintenanceFailure(ctx, ESP_ERR_INVALID_STATE, "vr_enable", "voltage_regulator",
                                     what);
            return;
        }

        // Voltage comes from configuration alone (no V/F model): the persisted
        // value, or the board default while NVS holds none.
        const uint32_t voltage_mv = DvfsController::configuredRailMv();

        esp_err_t err = enable_cb(voltage_mv, cb_ctx);
        if (err == ESP_OK)
        {
            ctx->vr_disabled = false;
        }
        else
        {
            // Without a live rail the chain cannot be enumerated, so there is
            // nothing to gain from pressing on into initialize().
            recordMaintenanceFailure(ctx, err, "vr_enable", "voltage_regulator", what);
            return;
        }
    }

    // Rail up before init (the order PowerSequence::VR_BEFORE_INIT drivers need):
    // initialize() hardware-resets and re-enumerates the chain over UART.
    // NOTE: a hypothetical mixed-PowerSequence board would get its
    // VR_AFTER_INIT chips re-initialised with the rail already hot. That is a
    // pre-existing property of this sequence, not something the gate added.
    for (size_t i = 0U; i < ctx->runtime_state_count; i++)
    {
        MaintenanceContext::AsicRuntimeState &state = ctx->runtime_states[i];
        const esp_err_t init_err = state.asic->initialize();
        if (init_err == ESP_OK)
        {
            (void)PMAsic::reportChipCountShortfall(*state.asic);
        }
        recordMaintenanceFailure(ctx, init_err, "initialize", state.asic->getName(), what);
    }

    for (size_t i = 0U; i < ctx->runtime_state_count; i++)
    {
        MaintenanceContext::AsicRuntimeState &state = ctx->runtime_states[i];
        recordMaintenanceFailure(ctx, state.asic->start(), "start", state.asic->getName(), what);
    }

    for (size_t i = 0U; i < ctx->runtime_state_count; i++)
    {
        MaintenanceContext::AsicRuntimeState &state = ctx->runtime_states[i];
        if (state.frequency_mhz > 0U)
        {
            recordMaintenanceFailure(ctx, state.asic->setFrequency(state.frequency_mhz),
                                     "set_frequency", state.asic->getName(), what);
        }
        recordMaintenanceFailure(ctx, state.asic->setDifficultyMask(ctx->target_difficulty),
                                 "set_difficulty", state.asic->getName(), what);
        if (ctx->target_version_mask != 0U)
        {
            recordMaintenanceFailure(ctx, state.asic->setVersionMask(ctx->target_version_mask),
                                     "set_version_mask", state.asic->getName(), what);
        }
        (void)state.asic->flushWork();
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(200)) == pdTRUE)
    {
        resetWorkStateLocked();
        work_.setVersionMaskLocked(ctx->target_version_mask);
        xSemaphoreGive(mutex_);
    }
}

void MiningCoordinator::resumeWorkAfterMaintenance(MaintenanceContext *ctx,
                                                   PMPool::WorkQueue *queue,
                                                   const AsicSnapshot &asics_snapshot,
                                                   const char *what)
{
    bool resumed = false;
    PMAsic::MiningWork next_work = {};
    uint32_t drained_items = 0U;
    while (queue->popWork(&next_work, 0) == ESP_OK)
    {
        resumed = true;
        drained_items++;
    }

    if (resumed)
    {
        if (drained_items > 1U)
        {
            ESP_LOGI(TAG, "%s: dropped %lu stale queued work items", what,
                     static_cast<unsigned long>(drained_items - 1U));
        }
    }
    else
    {
        // Fresh work (a new extranonce2) before the pre-maintenance work: a re-initialised chip
        // rolls from the start again, so replaying the same work re-finds the shares it already
        // submitted and the pool rejects them as duplicates.
        if (ctx->refresh_callback != nullptr)
        {
            const esp_err_t refresh_err =
                ctx->refresh_callback(&next_work, ctx->refresh_callback_ctx);
            resumed = (refresh_err == ESP_OK) && !WorkDispatchState::isStub(next_work);
        }
        if (!resumed && ctx->have_resume_work && !WorkDispatchState::isStub(ctx->resume_work))
        {
            next_work = ctx->resume_work;
            resumed = true;
        }
        if (!resumed)
        {
            ESP_LOGW(TAG, "%s: no fresh work available for immediate resume", what);
        }
    }

    if (resumed)
    {
        adoptAndDistributeWork(next_work, asics_snapshot, pdMS_TO_TICKS(200),
                               WorkAdoption::MARK_HAS_WORK);
        ESP_LOGW(TAG, "%s: mining resumed with job %lu", what,
                 static_cast<unsigned long>(next_work.job_id));
    }
    else
    {
        ESP_LOGW(TAG, "%s: waiting for next pool job", what);
    }
}

esp_err_t MiningCoordinator::performPeriodicMaintenance(const AsicSnapshot &asics_snapshot,
                                                        PMPool::WorkQueue *queue, bool cycle_vr)
{
    static constexpr const char *kWhat = "Periodic maintenance";

    if (queue == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    MaintenanceContext ctx = {};
    if (!captureMaintenanceContext(asics_snapshot, &ctx))
    {
        return ESP_ERR_INVALID_STATE;
    }

    // The DVFS callbacks cycle the rail; a board without them (trim-only) can
    // still cycle through the hash-power gate.
    VrDisableCallback disable_cb = vr_disable_callback_;
    VrEnableCallback enable_cb = vr_enable_callback_;
    void *cb_ctx = vr_cycle_ctx_;
    if ((disable_cb == nullptr) || (enable_cb == nullptr))
    {
        disable_cb = hash_gate_disable_callback_;
        enable_cb = hash_gate_enable_callback_;
        cb_ctx = hash_gate_ctx_;
    }
    // A chip without a reset pin is reset by power alone: stopping it on a live rail drops its
    // whole load at once and trips the regulator's over-voltage protection. Such chains always
    // cycle the rail.
    bool want_vr_cycle = cycle_vr;
    for (const auto *asic : asics_snapshot)
    {
        if ((asic != nullptr) && !asic->hasHardwareReset())
        {
            want_vr_cycle = true;
        }
    }
    const bool can_cycle_vr = want_vr_cycle && (disable_cb != nullptr) && (enable_cb != nullptr);
    if (want_vr_cycle && !can_cycle_vr)
    {
        ESP_LOGW(TAG, "%s: VR callbacks unavailable, continuing without VR cycle", kWhat);
    }

    ESP_LOGW(TAG, "%s: pausing mining (%zu ASICs)", kWhat, ctx.runtime_state_count);

    quiesceHashEngines(&ctx, queue, can_cycle_vr ? disable_cb : nullptr, cb_ctx, kWhat);
    armHashEngines(&ctx, enable_cb, cb_ctx, kWhat);
    resumeWorkAfterMaintenance(&ctx, queue, asics_snapshot, kWhat);

    if (ctx.vr_disabled && enable_cb != nullptr)
    {
        // The same source as armHashEngines(): NVS alone may hold no voltage, which would ask for 0
        // mV.
        const uint32_t voltage_mv = DvfsController::configuredRailMv();
        esp_err_t recover_err = enable_cb(voltage_mv, cb_ctx);
        if (recover_err == ESP_OK)
        {
            ctx.vr_disabled = false;
        }
        else
        {
            recordMaintenanceFailure(&ctx, recover_err, "vr_enable_recovery", "voltage_regulator",
                                     kWhat);
        }
    }

    return ctx.first_error;
}

esp_err_t MiningCoordinator::quiesceHashPowerForNetworkLoss(const AsicSnapshot &asics_snapshot,
                                                            PMPool::WorkQueue *queue)
{
    static constexpr const char *kWhat = "Hash-power gate";

    if (queue == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    MaintenanceContext ctx = {};
    if (!captureMaintenanceContext(asics_snapshot, &ctx))
    {
        return ESP_ERR_INVALID_STATE;
    }

    // Only this task writes the reason, just before calling here.
    const HashGateReason reason = gate_.reason();
    ESP_LOGW(TAG, "%s: %s, dropping hash power (%zu ASICs)", kWhat,
             (reason == HashGateReason::FAULT_HOLD) ? "fault hold"
             : (reason == HashGateReason::NO_WORK)  ? "no pool work"
                                                    : "network unavailable",
             ctx.runtime_state_count);

    // The same quiesce the periodic path uses, and it stops there: no arm.
    quiesceHashEngines(&ctx, queue, hash_gate_disable_callback_, hash_gate_ctx_, kWhat);

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(200)) == pdTRUE)
    {
        gate_.noteQuiescedLocked(ctx.vr_disabled,
                                 ctx.vr_disabled
                                     ? static_cast<uint64_t>(esp_timer_get_time() / 1000)
                                     : 0U);
        // Nothing is hashing, so nothing may be held: getTotalHashrate() would
        // otherwise replay the pre-gate figure for the whole quiesce.
        hashrate_hold_.clear();
        // A power-good drop we caused ourselves is not a fault to recover from.
        maintenance_.dropPgoodRecoveryLocked();
        resetWorkStateLocked();
        xSemaphoreGive(mutex_);
    }

    return ctx.first_error;
}

esp_err_t MiningCoordinator::armHashPowerAfterNetworkRestore(const AsicSnapshot &asics_snapshot,
                                                             PMPool::WorkQueue *queue)
{
    static constexpr const char *kWhat = "Hash-power gate";

    if (queue == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    MaintenanceContext ctx = {};
    if (!captureMaintenanceContext(asics_snapshot, &ctx))
    {
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGW(TAG, "%s: %s, arming hash power (%zu ASICs)", kWhat,
             (gate_.reason() == HashGateReason::NO_WORK) ? "pool work arrived"
                                                         : "network restored",
             ctx.runtime_state_count);

    // The rail is down and owed a re-enable, so drive the arm half directly.
    ctx.vr_disabled = true;
    armHashEngines(&ctx, hash_gate_enable_callback_, hash_gate_ctx_, kWhat);

    // Open the gate before resuming: distributeWork() refuses while gated, and
    // the chain then idled until the pool's next notify (15-22 s, up to 44 s).
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(200)) == pdTRUE)
    {
        gate_.noteArmedLocked(ctx.vr_disabled);
        xSemaphoreGive(mutex_);
    }

    resumeWorkAfterMaintenance(&ctx, queue, asics_snapshot, kWhat);

    return ctx.first_error;
}

bool MiningCoordinator::evaluateHashPowerGateLocked(uint64_t now_ms, bool *out_quiesce,
                                                    bool *out_arm)
{
    HashGateEnvironment env = {};
    env.rail_gateable =
        (hash_gate_disable_callback_ != nullptr) && (hash_gate_enable_callback_ != nullptr);
    env.network_connected = network_connected_;
    env.has_work = work_.hasWork();
    env.no_work_gate_allowed = no_work_gate_allowed_;

    const HashGateDecision decision = gate_.evaluateLocked(env, now_ms);

    *out_quiesce = decision.quiesce;
    *out_arm = decision.arm;
    return decision.quiesce || decision.arm;
}

bool MiningCoordinator::checkPollingLiveness()
{
    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);

    // Nothing to police before start() or after stop() — a stopped coordinator
    // is not a stalled one.
    const PollLivenessVerdict verdict =
        poll_liveness_.check(running_ && !stop_requested_, now_ms);

    if (verdict.recovered)
    {
        ESP_LOGW(TAG, "Result polling task recovered after %llu ms stalled",
                 static_cast<unsigned long long>(verdict.recovered_after_ms));
        PMCore::FaultRegistry::instance().set(PMCore::FaultCode::SYSTEM_TASK_STALLED, false);
    }
    if (!verdict.stalled)
    {
        return true;
    }

    char heap_msg[128] = {};
    PMHelpers::formatHeapSnapshot(PMHelpers::captureHeapSnapshot(), heap_msg, sizeof(heap_msg));
    ESP_LOGE(TAG, "Result polling task has not advanced in %llu ms — mining is stopped (%s)",
             static_cast<unsigned long long>(verdict.stalled_ms), heap_msg);
    if (verdict.first_report)
    {
        // Shown before the restart below, so the user can see why it happened.
        (void)PMCore::FaultRegistry::instance().raise(PMCore::FaultCode::SYSTEM_TASK_STALLED,
                                                      "mine_results");
    }

    if (verdict.restart)
    {
        ESP_LOGE(TAG, "Restarting: mining dead for %llu ms and unrecoverable in place",
                 static_cast<unsigned long long>(verdict.stalled_ms));
        esp_restart();
    }

    return false;
}

// ===== The mining loop (mine_results task) =====

void MiningCoordinator::resultPollingTask(void *arg)
{
    static_cast<MiningCoordinator *>(arg)->runPollLoop();
}

void MiningCoordinator::runPollLoop()
{
    PollLoopState state = {};

    // Cache queue pointer — set before start(), stable for task lifetime.
    state.queue = work_queue_;
    if (state.queue == nullptr)
    {
        ESP_LOGE(TAG, "Result polling task: no WorkQueue, exiting");
        PMHelpers::deleteTaskWithDomain(xTaskGetCurrentTaskHandle());
        return;
    }

    captureAsicSnapshot(&state.asics_snapshot);
    aggregateChainDispatchPolicy(&state);
    state.fixed_poll_last_wake = xTaskGetTickCount();
    state.stack_watch = PMHelpers::StackWatch{};

    // Subscribe to the task watchdog.
    //
    // checkPollingLiveness() alone is not enough: it runs on the stats task, so it dies alongside
    // whatever kills the stats task and cannot report the one failure it exists for: mining silent
    // while the display keeps running. The task WDT is independent of every task in this firmware,
    // so it survives that.
    //
    // CONFIG_ESP_TASK_WDT_PANIC is off by deliberate decision, so a trip logs
    // "Task watchdog got triggered ... mine_results" and keeps running rather
    // than rebooting. That log line is exactly the signal that was missing.
    state.wdt_subscribed = (esp_task_wdt_add(nullptr) == ESP_OK);
    if (!state.wdt_subscribed)
    {
        ESP_LOGW(TAG, "Result polling task could not subscribe to the task WDT");
    }

    ESP_LOGI(TAG, "Result polling task started");

    while (!stop_requested_)
    {
        runPollPass(&state);
    }

    finishPollTask(state.wdt_subscribed);
}

void MiningCoordinator::runPollPass(PollLoopState *state)
{
    const AsicSnapshot &asics_snapshot = state->asics_snapshot;
    PMPool::WorkQueue *queue = state->queue;
    const bool wdt_subscribed = state->wdt_subscribed;

    if (wdt_subscribed)
    {
        (void)esp_task_wdt_reset();
    }

    // Liveness beat for checkPollingLiveness(). Must be the first thing in
    // the pass so a hang anywhere below is visible from outside this task.
    poll_liveness_.beat();

    bool connectivity_ready = false;
    bool reset_pending = false;
    bool pgood_recovery_reset_due = false;
    bool hash_gate_quiesce_due = false;
    bool hash_gate_arm_due = false;
    const uint64_t gate_now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        connectivity_ready = (network_connected_ && pool_connected_);
        reset_pending = connectivity_reset_pending_;
        claimHeavyPathLocked(gate_now_ms, &pgood_recovery_reset_due, &hash_gate_quiesce_due,
                             &hash_gate_arm_due);
        xSemaphoreGive(mutex_);
    }

    if (reset_pending)
    {
        handleConnectivityReset(asics_snapshot, queue);
    }

    if (hash_gate_quiesce_due || hash_gate_arm_due)
    {
        runHashGateTransition(hash_gate_quiesce_due, hash_gate_arm_due, asics_snapshot, queue,
                              wdt_subscribed);
        return;
    }

    if (pgood_recovery_reset_due)
    {
        runPgoodRecovery(asics_snapshot, queue, wdt_subscribed);
        return;
    }

    if (!connectivity_ready)
    {
        vTaskDelay(pdMS_TO_TICKS(100));
        return;
    }

    if (runPeriodicMaintenanceIfDue(asics_snapshot, queue, wdt_subscribed))
    {
        return;
    }

    if (runAsicHealthStep(asics_snapshot, queue, wdt_subscribed))
    {
        return;
    }

    // --- 1. New pool job: flush stale work, dispatch newest ---
    if (work_.newJobPending())
    {
        dispatchNewPoolJob(asics_snapshot, queue);
    }

    // --- 2. Poll each ASIC for results ---
    pollAsicResults(asics_snapshot, &state->result);

    // --- 3. Nonce exhaustion: rotate to next work item ---
    uint64_t last_work_ms = 0;
    const bool has_work = readWorkClock(&last_work_ms);
    if (has_work && state->host_work_rotation)
    {
        rotateWorkIfDue(last_work_ms, asics_snapshot, queue);
    }

    // --- 4. Queue replenishment: keep queue topped up ---
    if (state->host_queue_replenish && work_refresh_callback_ != nullptr)
    {
        replenishWorkQueue(queue);
    }

    // --- 5. ASIC hit-difficulty auto-tune from result queue backpressure ---
    autoTuneAsicHitDifficulty(asics_snapshot, static_cast<uint64_t>(esp_timer_get_time() / 1000),
                              has_work);

    // --- 6. Work submission rate telemetry (every 30s) ---
    closeTelemetryWindowIfDue();

    // --- 6b. ASIC diagnostic counters (every kDiagnosticsIntervalMs) ---
    pollAsicDiagnosticsIfDue(asics_snapshot);

    // --- 7. ASIC telemetry refresh (interleaved temp/volt) ---
    refreshAsicTelemetryIfDue(asics_snapshot);

    // --- 8. Fan tune in a mode with a fan-speed cap, else the voltage autotune (1 Hz) ---
    if (!runFanTuneIfDue(asics_snapshot))
    {
        runVoltageAutotuneIfDue(asics_snapshot);
    }

    PMHelpers::logCurrentTaskStackWatermark(TAG, "mine_results",
                                            GeneratedConfig::Mining::kMineResultsStackSize,
                                            &state->stack_watch);

    if (has_work && state->fixed_poll_period_ms != 0U)
    {
        vTaskDelayUntil(&state->fixed_poll_last_wake, pdMS_TO_TICKS(state->fixed_poll_period_ms));
    }
    else if (!has_work)
    {
        state->fixed_poll_last_wake = xTaskGetTickCount();
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

void MiningCoordinator::appendAsicsLocked(AsicSnapshot *asics_snapshot) const
{
    for (auto *asic : asics_)
    {
        if (!asics_snapshot->append(asic))
        {
            ESP_LOGW(TAG, "ASIC snapshot truncated at %u entries",
                     static_cast<unsigned int>(kMaxAsicSnapshot));
            break;
        }
    }
}

void MiningCoordinator::captureAsicSnapshot(AsicSnapshot *asics_snapshot)
{
    // Snapshot ASIC list — addAsic() is called during init (before start()),
    // so the snapshot captures all registered ASICs.  Avoids iterator
    // invalidation if addAsic() were ever called at runtime.
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        appendAsicsLocked(asics_snapshot);
        xSemaphoreGive(mutex_);
    }
}

void MiningCoordinator::aggregateChainDispatchPolicy(PollLoopState *state)
{
    // Chain-wide dispatch aggregates. A host behaviour stays on unless every
    // chip declines it, and a fixed poll period applies only when every chip
    // asks for the same one; a mixed chain keeps the default cadence. An
    // empty snapshot keeps every host behaviour on.
    state->host_work_rotation = state->asics_snapshot.empty();
    state->host_queue_replenish = state->asics_snapshot.empty();
    state->fixed_poll_period_ms = 0U;
    bool first_poll_period = true;
    for (auto *asic : state->asics_snapshot)
    {
        if (asic->wantsHostWorkRotation())
        {
            state->host_work_rotation = true;
        }
        if (asic->wantsHostWorkQueue())
        {
            state->host_queue_replenish = true;
        }
        const uint32_t period_ms = asic->getResultPollPeriodMs();
        if (first_poll_period)
        {
            state->fixed_poll_period_ms = period_ms;
            first_poll_period = false;
        }
        else if (state->fixed_poll_period_ms != period_ms)
        {
            state->fixed_poll_period_ms = 0U;
        }
    }
}

void MiningCoordinator::claimHeavyPathLocked(uint64_t now_ms, bool *out_pgood_recovery,
                                             bool *out_gate_quiesce, bool *out_gate_arm)
{
    // A single claim covers every heavy path: whoever wins owns the
    // rail for the duration, so nothing can cycle it underneath.
    if (!maintenance_.inProgress())
    {
        if (maintenance_.pgoodRecoveryPending() && !gate_.gated())
        {
            maintenance_.claimPgoodRecoveryLocked();
            *out_pgood_recovery = true;
        }
        else if (evaluateHashPowerGateLocked(now_ms, out_gate_quiesce, out_gate_arm))
        {
            maintenance_.claimLocked();
        }
    }
}

void MiningCoordinator::handleConnectivityReset(const AsicSnapshot &asics_snapshot,
                                                PMPool::WorkQueue *queue)
{
    queue->flush();
    for (auto *asic : asics_snapshot)
    {
        asic->flushWork();
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        resetWorkStateLocked();
        connectivity_reset_pending_ = false;
        xSemaphoreGive(mutex_);
    }
    ESP_LOGI(TAG, "Connectivity transition handled: active work reset");
}

void MiningCoordinator::runHashGateTransition(bool quiesce_due, bool arm_due,
                                              const AsicSnapshot &asics_snapshot,
                                              PMPool::WorkQueue *queue, bool wdt_subscribed)
{
    // Same reasoning as the maintenance paths: a rail cycle plus a full
    // chip re-init legitimately outruns the 5 s WDT window.
    if (wdt_subscribed)
    {
        (void)esp_task_wdt_delete(nullptr);
    }
    const esp_err_t gate_err = quiesce_due
                                   ? quiesceHashPowerForNetworkLoss(asics_snapshot, queue)
                                   : armHashPowerAfterNetworkRestore(asics_snapshot, queue);
    if (wdt_subscribed)
    {
        (void)esp_task_wdt_add(nullptr);
        (void)esp_task_wdt_reset();
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        const uint64_t gate_end_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
        maintenance_.releaseLocked();
        if (arm_due)
        {
            noteGateArmResultLocked(!gate_.gated(), gate_err, gate_end_ms);
        }
        if (arm_due && !gate_.gated())
        {
            // The arm *is* a full re-init, so restart the periodic clock
            // rather than letting maintenance fire again seconds later.
            maintenance_.noteReinitDoneLocked(gate_end_ms);
            hashrate_hold_.holdAfterReinitLocked(gate_end_ms);
            asic_health_.noteArmed(static_cast<uint32_t>(gate_end_ms / 1000ULL));
        }
        xSemaphoreGive(mutex_);
    }

    if (gate_err != ESP_OK)
    {
        ESP_LOGE(TAG, "Hash-power gate transition finished with errors: %s",
                 esp_err_to_name(gate_err));
    }
}

void MiningCoordinator::runPgoodRecovery(const AsicSnapshot &asics_snapshot,
                                         PMPool::WorkQueue *queue, bool wdt_subscribed)
{
    ESP_LOGW(TAG, "PGOOD recovery: resetting ASICs");
    // ASIC reset plus an optional VR cycle legitimately exceeds the 5 s
    // WDT timeout. Unsubscribe rather than let a known-good operation
    // cry wolf — a warning nobody trusts is worse than no warning.
    if (wdt_subscribed)
    {
        (void)esp_task_wdt_delete(nullptr);
    }
    esp_err_t recovery_err = performPeriodicMaintenance(asics_snapshot, queue, false);
    if (wdt_subscribed)
    {
        (void)esp_task_wdt_add(nullptr);
        (void)esp_task_wdt_reset();
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        const uint64_t recovery_end_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
        maintenance_.releaseLocked();
        // Every chip was just re-initialised, as in the recovery and
        // maintenance paths: restart the periodic clock, and drop a PGOOD
        // loss the reset itself caused rather than run a second reset.
        maintenance_.noteReinitDoneLocked(recovery_end_ms);
        hashrate_hold_.holdAfterReinitLocked(recovery_end_ms);
        xSemaphoreGive(mutex_);
    }

    if (recovery_err != ESP_OK)
    {
        ESP_LOGE(TAG, "PGOOD recovery ASIC reset finished with errors: %s",
                 esp_err_to_name(recovery_err));
    }
    asic_health_.noteReinitResult(recovery_err, "PGOOD recovery",
                     static_cast<uint64_t>(esp_timer_get_time() / 1000));
}

bool MiningCoordinator::claimPeriodicMaintenance(uint64_t now_ms, uint64_t *out_last_ms,
                                                 uint32_t *out_interval_ms)
{
    bool maintenance_due = false;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        maintenance_due = maintenance_.claimPeriodicIfDueLocked(now_ms, out_last_ms,
                                                                  out_interval_ms);
        xSemaphoreGive(mutex_);
    }
    return maintenance_due;
}

bool MiningCoordinator::runPeriodicMaintenanceIfDue(const AsicSnapshot &asics_snapshot,
                                                    PMPool::WorkQueue *queue,
                                                    bool wdt_subscribed)
{
    uint64_t maintenance_last_ms = 0U;
    uint32_t maintenance_interval_ms = 0U;
    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    if (!claimPeriodicMaintenance(now_ms, &maintenance_last_ms, &maintenance_interval_ms))
    {
        return false;
    }

    const uint64_t elapsed_ms = now_ms - maintenance_last_ms;
    ESP_LOGW(TAG, "Periodic maintenance due (%lu s elapsed, interval=%lu s)",
             static_cast<unsigned long>(elapsed_ms / 1000ULL),
             static_cast<unsigned long>(maintenance_interval_ms / 1000U));

    // Same reasoning as the PGOOD path: a full ASIC reset plus VR cycle
    // outruns the 5 s WDT window by design.
    if (wdt_subscribed)
    {
        (void)esp_task_wdt_delete(nullptr);
    }
    esp_err_t maintenance_err = performPeriodicMaintenance(asics_snapshot, queue, true);
    if (wdt_subscribed)
    {
        (void)esp_task_wdt_add(nullptr);
        (void)esp_task_wdt_reset();
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        const uint64_t maintenance_end_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
        // Maintenance just cycled the rail and re-initialised every chip,
        // so a PGOOD recovery queued while it ran (its own rail-off, or a
        // real drop) has already been served. Consuming it would run a
        // second full reset straight after this one.
        maintenance_.noteReinitDoneLocked(maintenance_end_ms);
        maintenance_.releaseLocked();
        hashrate_hold_.holdAfterReinitLocked(maintenance_end_ms);
        xSemaphoreGive(mutex_);
    }

    if (maintenance_err != ESP_OK)
    {
        ESP_LOGE(TAG, "Periodic maintenance finished with errors: %s",
                 esp_err_to_name(maintenance_err));
    }
    asic_health_.noteReinitResult(maintenance_err, "maintenance",
                     static_cast<uint64_t>(esp_timer_get_time() / 1000));
    return true;
}

void MiningCoordinator::dispatchNewPoolJob(const AsicSnapshot &asics_snapshot,
                                           PMPool::WorkQueue *queue)
{
    const bool clean_job = work_.takeNewJob();
    PMAsic::MiningWork newest_work = {};
    bool got_work = false;
    uint32_t drained = 0;
    // Drain queue to get the newest work item
    while (queue->popWork(&newest_work, 0) == ESP_OK)
    {
        got_work = true;
        drained++;
    }
    if (!got_work)
    {
        return;
    }
    if (drained > 1)
    {
        ESP_LOGI(TAG, "New job: flushed %lu stale queued items",
                 static_cast<unsigned long>(drained - 1));
    }
    ESP_LOGD(TAG, "Dispatch: job_id=%lu queue_depth=%lu drained=%lu",
             static_cast<unsigned long>(newest_work.job_id),
             static_cast<unsigned long>(queue->getQueueDepth()),
             static_cast<unsigned long>(drained));
    if (clean_job)
    {
        if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
        {
            work_ring_.clearLocked();
            xSemaphoreGive(mutex_);
        }

        for (auto *asic : asics_snapshot)
        {
            if (asic->getStatus() == PMAsic::AsicStatus::MINING ||
                asic->getStatus() == PMAsic::AsicStatus::IDLE)
            {
                (void)asic->flushWork();
            }
        }
        ESP_LOGI(TAG, "Clean job: cleared recent works and ASIC buffers");
    }
    adoptAndDistributeWork(newest_work, asics_snapshot, pdMS_TO_TICKS(100),
                           WorkAdoption::MARK_HAS_WORK);
}

void MiningCoordinator::pollAsicResults(const AsicSnapshot &asics_snapshot,
                                        PMAsic::MiningResult *result)
{
    for (auto *asic : asics_snapshot)
    {
        esp_err_t err = asic->pollResults(result, 10);
        if (err == ESP_OK)
        {
            handleResult(*result, asic);
        }
        // ESP_ERR_TIMEOUT is expected (no result available)
    }
}

bool MiningCoordinator::readWorkClock(uint64_t *out_last_work_ms)
{
    // Snapshot whether there is work and its clock under mutex
    // (uint64_t not atomic on 32-bit ESP32; the flag is mutex-protected too)
    bool has_work = false;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(10)) == pdTRUE)
    {
        has_work = work_.hasWork();
        *out_last_work_ms = work_.lastWorkMs();
        xSemaphoreGive(mutex_);
    }
    return has_work;
}

void MiningCoordinator::rotateWorkIfDue(uint64_t last_work_ms, const AsicSnapshot &asics_snapshot,
                                        PMPool::WorkQueue *queue)
{
    uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    if ((now_ms - last_work_ms) >= work_rotation_.intervalMs())
    {
        PMAsic::MiningWork next_work = {};
        if (queue->popWork(&next_work, 0) == ESP_OK)
        {
            ESP_LOGD(TAG, "Nonce rotation: job_id=%lu queue_depth=%lu",
                     static_cast<unsigned long>(next_work.job_id),
                     static_cast<unsigned long>(queue->getQueueDepth()));
            adoptAndDistributeWork(next_work, asics_snapshot, pdMS_TO_TICKS(100),
                                   WorkAdoption::KEEP_HAS_WORK);
        }
        else if (work_refresh_callback_ != nullptr)
        {
            PMAsic::MiningWork fresh_work = {};
            esp_err_t err = work_refresh_callback_(&fresh_work, work_refresh_callback_ctx_);
            if (err == ESP_OK)
            {
                adoptAndDistributeWork(fresh_work, asics_snapshot, pdMS_TO_TICKS(100),
                                       WorkAdoption::KEEP_HAS_WORK);
                ESP_LOGD(TAG, "Nonce exhausted, generated fresh work");
            }
            else
            {
                ESP_LOGW(TAG, "Work refresh failed: %s", esp_err_to_name(err));
            }
        }
    }
}

void MiningCoordinator::replenishWorkQueue(PMPool::WorkQueue *queue)
{
    while (queue->getQueueDepth() <= 1)
    {
        PMAsic::MiningWork replenish_work = {};
        esp_err_t err = work_refresh_callback_(&replenish_work, work_refresh_callback_ctx_);
        if (err != ESP_OK)
        {
            break;
        }
        if (queue->pushWork(replenish_work) != ESP_OK)
        {
            ESP_LOGW(TAG, "Queue replenishment push failed");
            break;
        }
        if (queue->getQueueDepth() >= GeneratedConfig::Mining::kPrefillCount)
        {
            break;
        }
    }
}

void MiningCoordinator::closeTelemetryWindowIfDue()
{
    uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    if ((now_ms - last_submit_log_ms_) >= 30000)
    {
        if (last_submit_log_ms_ > 0)
        {
            float elapsed_s = static_cast<float>(now_ms - last_submit_log_ms_) / 1000.0f;
            float rate = static_cast<float>(work_submissions_) / elapsed_s;
            ESP_LOGD(TAG, "Work submit rate: %.2f/s (%lu in %.0fs)", rate,
                     static_cast<unsigned long>(work_submissions_), elapsed_s);
        }
        work_submissions_ = 0;
        last_submit_log_ms_ = now_ms;

        // Tightening happens the moment duplicates appear, in
        // handleResult. Only the slow direction is checked here.
        if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
        {
            work_rotation_.relaxWorkRotationLocked();
            xSemaphoreGive(mutex_);
        }

        logAndResetVersionBitsWindow();
    }
}

void MiningCoordinator::logAndResetVersionBitsWindow()
{
    // Version bits distribution telemetry
    if (version_bits_.total() > 0)
    {
        ESP_LOGD(TAG,
                 "Version bits: min=%u max=%u unique=%u/%lu "
                 "(mask=0x%08lx)",
                 version_bits_.minBits(), version_bits_.maxBits(), version_bits_.uniqueCount(),
                 static_cast<unsigned long>(version_bits_.total()),
                 static_cast<unsigned long>(work_.versionMask()));
        if (version_bits_.rollingStuck())
        {
            ESP_LOGW(TAG,
                     "Version rolling NOT expanding search — "
                     "all %lu results have version_bits=%u",
                     static_cast<unsigned long>(version_bits_.total()), version_bits_.minBits());
        }
    }
    else
    {
        ESP_LOGI(TAG, "Version bits: no results in window");
    }
    // Reset window
    version_bits_.reset();
}

void MiningCoordinator::pollAsicDiagnosticsIfDue(const AsicSnapshot &asics_snapshot)
{
    // Deliberately outside the 30 s work-submit window. Nested there, the
    // outer >= 30000 gate made kDiagnosticsIntervalMs unreachable, so
    // a hashrate derived from the counter registers that logDiagnostics()
    // reads updated once per 30 s and read 0 for the first ~60 s of mining.
    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    // Register polling is throttled to reduce interference with
    // nonce/hit traffic on the shared UART.
    if ((last_diag_log_ms_ == 0U) ||
        ((now_ms - last_diag_log_ms_) >= static_cast<uint64_t>(kDiagnosticsIntervalMs)))
    {
        last_diag_log_ms_ = now_ms;
        for (auto *asic : asics_snapshot)
        {
            asic->logDiagnostics();
        }
    }
}

float MiningCoordinator::lowestChipQuality(const AsicSnapshot &asics_snapshot)
{
    // Any chip without a reading leaves this second without a sample.
    float quality = 2.0f;
    for (auto *asic : asics_snapshot)
    {
        const uint8_t chips = asic->getChipCount();
        for (uint8_t chip = 0U; chip < chips; chip++)
        {
            const float q = asic->getChipQuality(chip);
            if (std::isnan(q) || (q < 0.0f))
            {
                return -1.0f;
            }
            quality = (quality < q) ? quality : q;
        }
    }
    return (quality > 1.0f) ? -1.0f : quality; // above 1: no chip at all
}

bool MiningCoordinator::runFanTuneIfDue(const AsicSnapshot &asics_snapshot)
{
    const BoardConfig::VoltageAutotuneConfig *cfg = BoardConfig::getVoltageAutotuneConfig();
    if ((cfg == nullptr) || asics_snapshot.empty() || (PMCore::activeModeFanCap().max_rpm == 0U))
    {
        return false;
    }
    DvfsController &dvfs = DvfsController::instance();
    if (!fan_tune_configured_)
    {
        fan_tune_.configure({asics_snapshot[0]->getClockTuneStepMhz(), dvfs.autotuneStepMv(),
                             cfg->max_voltage_mv, cfg->min_quality});
        fan_tune_configured_ = true;
    }
    if (!fan_tune_.enabled())
    {
        return false;
    }
    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    if ((last_fan_tune_ms_ != 0U) && ((now_ms - last_fan_tune_ms_) < kAutotuneTickMs))
    {
        return true;
    }
    // A skipped pass (gate, maintenance, no network) is a gap no window may span.
    const bool gap =
        (last_fan_tune_ms_ != 0U) && ((now_ms - last_fan_tune_ms_) > (2U * kAutotuneTickMs));
    last_fan_tune_ms_ = now_ms;

    const DvfsController::AutotuneContext saved = DvfsController::readAutotuneContext();
    PMCore::FanTuneInputs in = {};
    in.hashing = !gap && saved.valid && isHashing() && !isFaultHeld();
    in.mode_index = static_cast<uint32_t>(saved.mode_index);
    in.preset_mhz = saved.preset.frequency_mhz;
    in.preset_mv = saved.preset.voltage_mv;
    in.clock_mhz = saved.frequency_mhz;
    in.voltage_mv = saved.voltage_mv;
    in.live_mhz = asics_snapshot[0]->getFrequency();
    in.quality = lowestChipQuality(asics_snapshot);
    in.heat = PMCore::heatSample();

    const PMCore::FanTuneStep step = fan_tune_.tick(in);
    const PMCore::FanTuneStatus tune = fan_tune_.status();
    if (step.move)
    {
        const esp_err_t err = dvfs.applyTunePoint(saved.mode_index, saved.mode_id,
                                                  {step.clock_mhz, step.voltage_mv});
        ESP_LOGI(TAG,
                 "Fan tune: %s (%.1f C, fan %u of %u %%, %u RPM, quality %.4f): "
                 "%lu MHz %lu mV -> %lu MHz %lu mV%s%s",
                 PMCore::heatStateName(tune.heat), static_cast<double>(in.heat.temperature_c),
                 static_cast<unsigned>(in.heat.fan_pct), static_cast<unsigned>(in.heat.limit_pct),
                 static_cast<unsigned>(in.heat.rpm), static_cast<double>(tune.quality_mean),
                 static_cast<unsigned long>(in.clock_mhz), static_cast<unsigned long>(in.voltage_mv),
                 static_cast<unsigned long>(step.clock_mhz),
                 static_cast<unsigned long>(step.voltage_mv), (err == ESP_OK) ? "" : " failed: ",
                 (err == ESP_OK) ? "" : esp_err_to_name(err));
    }
    if (step.save)
    {
        const esp_err_t err =
            PMCore::persistUnitTunePoint(saved.preset, {in.clock_mhz, in.voltage_mv});
        fan_tune_.saved(err == ESP_OK);
        ESP_LOGI(TAG, "Fan tune: %lu MHz %lu mV saved for '%s'%s%s",
                 static_cast<unsigned long>(in.clock_mhz), static_cast<unsigned long>(in.voltage_mv),
                 saved.mode_id, (err == ESP_OK) ? "" : " failed: ",
                 (err == ESP_OK) ? "" : esp_err_to_name(err));
    }
    PMCore::publishFanTuneStatus(tune);

    // The autotune's block keeps its meaning for whoever waits for "settled".
    PMCore::AutotuneStatus autotune = {};
    autotune.state = !in.hashing ? PMCore::AutotuneState::IDLE
                     : (tune.state == PMCore::FanTuneState::SETTLED)
                         ? PMCore::AutotuneState::SETTLED
                         : PMCore::AutotuneState::TUNING;
    autotune.voltage_mv = in.voltage_mv;
    autotune.max_voltage_mv = cfg->max_voltage_mv;
    autotune.quality_mean = tune.quality_mean;
    autotune.held_s = (autotune.state == PMCore::AutotuneState::SETTLED) ? cfg->hold_s : 0U;
    PMCore::publishAutotuneStatus(autotune);
    return true;
}

void MiningCoordinator::runVoltageAutotuneIfDue(const AsicSnapshot &asics_snapshot)
{
    const BoardConfig::VoltageAutotuneConfig *cfg = BoardConfig::getVoltageAutotuneConfig();
    if ((cfg == nullptr) || asics_snapshot.empty())
    {
        return;
    }
    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    if ((last_autotune_ms_ != 0U) && ((now_ms - last_autotune_ms_) < kAutotuneTickMs))
    {
        return;
    }
    // A skipped pass (gate, maintenance, no network) is a gap no window or hold may span.
    const bool gap =
        (last_autotune_ms_ != 0U) && ((now_ms - last_autotune_ms_) > (2U * kAutotuneTickMs));
    last_autotune_ms_ = now_ms;

    DvfsController &dvfs = DvfsController::instance();
    if (!voltage_autotune_configured_)
    {
        const PMCore::AutotuneLimits limits = {cfg->max_voltage_mv, cfg->min_quality,
                                               cfg->settle_s,       cfg->judge_s,
                                               cfg->hold_s,         dvfs.autotuneStepMv()};
        voltage_autotune_.configure(limits);
        voltage_autotune_configured_ = true;
    }

    // The weakest chip decides: every chip shares the rail.
    const float quality = lowestChipQuality(asics_snapshot);

    const DvfsController::AutotuneContext saved = DvfsController::readAutotuneContext();
    // Only a chain hashing at its own clock tests the voltage: a governor back-off (whole
    // steps of kGovernorStepMhz) or a held, gated or idle chain does not.
    const bool at_own_clock = (saved.frequency_mhz != 0U) &&
                              ((asics_snapshot[0]->getFrequency() +
                                (PMCore::kGovernorStepMhz / 2U)) >= saved.frequency_mhz);
    PMCore::AutotuneInputs in = {};
    in.eligible = !gap && saved.valid && at_own_clock && isHashing() && !isFaultHeld();
    in.mode_index = static_cast<uint32_t>(saved.mode_index);
    in.quality = quality;
    in.voltage_mv = saved.voltage_mv;

    const PMCore::AutotuneState before = voltage_autotune_.state();
    const PMCore::AutotuneStep step = voltage_autotune_.tick(in);
    uint32_t voltage_mv = in.voltage_mv;
    if ((voltage_autotune_.state() == PMCore::AutotuneState::AT_CEILING) &&
        (before != PMCore::AutotuneState::AT_CEILING))
    {
        ESP_LOGW(TAG, "Voltage autotune: quality %.4f below %.4f at the %lu mV ceiling",
                 static_cast<double>(voltage_autotune_.lastWindowMean()),
                 static_cast<double>(cfg->min_quality),
                 static_cast<unsigned long>(cfg->max_voltage_mv));
    }
    if (step.raise)
    {
        ESP_LOGW(TAG, "Voltage autotune: quality %.4f below %.4f, raising %lu -> %lu mV",
                 static_cast<double>(step.window_mean), static_cast<double>(cfg->min_quality),
                 static_cast<unsigned long>(in.voltage_mv),
                 static_cast<unsigned long>(step.target_mv));
        const esp_err_t err =
            dvfs.raiseAutotunedVoltage(saved.mode_index, saved.mode_id, step.target_mv);
        if (err == ESP_OK)
        {
            voltage_mv = step.target_mv;
        }
        else
        {
            ESP_LOGW(TAG, "Voltage autotune: raise to %lu mV failed: %s",
                     static_cast<unsigned long>(step.target_mv), esp_err_to_name(err));
        }
        voltage_autotune_.applied(err == ESP_OK);
    }
    const PMCore::AutotuneStatus status = {voltage_autotune_.state(), voltage_mv,
                                           cfg->max_voltage_mv,
                                           voltage_autotune_.lastWindowMean(),
                                           voltage_autotune_.heldS()};
    PMCore::publishAutotuneStatus(status);
}

void MiningCoordinator::refreshAsicTelemetryIfDue(const AsicSnapshot &asics_snapshot)
{
    // Gated (fault hold, no work, network): the rail is off and the chips are stopped, so a driver
    // answers ESP_ERR_INVALID_STATE, which would be logged as a warning every 10 s through a hold.
    // The timer is left alone: the first pass after the re-arm refreshes.
    if (isHashPowerGated())
    {
        return;
    }
    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    if ((last_asic_telemetry_ms_ == 0U) ||
        ((now_ms - last_asic_telemetry_ms_) >= static_cast<uint64_t>(kAsicTelemetryIntervalMs)))
    {
        last_asic_telemetry_ms_ = now_ms;
        const bool poll_voltage = telemetry_poll_voltage_next_;
        telemetry_poll_voltage_next_ = !telemetry_poll_voltage_next_;
        for (auto *asic : asics_snapshot)
        {
            if (asic == nullptr)
            {
                continue;
            }
            if (poll_voltage)
            {
                const esp_err_t volt_err = asic->readAndCacheVoltages();
                if (volt_err != ESP_OK && volt_err != ESP_ERR_NOT_SUPPORTED)
                {
                    ESP_LOGW(TAG, "ASIC %s voltage telemetry refresh failed: %s",
                             asic->getName(), esp_err_to_name(volt_err));
                }
            }
            else
            {
                const esp_err_t temp_err = asic->readAndCacheTemperatures();
                if (temp_err != ESP_OK && temp_err != ESP_ERR_NOT_SUPPORTED)
                {
                    ESP_LOGW(TAG, "ASIC %s temperature telemetry refresh failed: %s",
                             asic->getName(), esp_err_to_name(temp_err));
                }
            }
        }
    }
}

void MiningCoordinator::finishPollTask(bool wdt_subscribed)
{
    // Unsubscribe before exiting, or the WDT keeps watching a task that no
    // longer exists and trips on a clean shutdown.
    if (wdt_subscribed)
    {
        (void)esp_task_wdt_delete(nullptr);
    }

    if (mutex_ != nullptr && xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) == pdTRUE)
    {
        if (result_task_ == xTaskGetCurrentTaskHandle())
        {
            result_task_ = nullptr;
        }
        xSemaphoreGive(mutex_);
    }
    else
    {
        result_task_ = nullptr;
    }

    running_ = false;
    ESP_LOGI(TAG, "Result polling task exiting");
    PMHelpers::deleteTaskWithDomain(xTaskGetCurrentTaskHandle());
}

// ===== DVFS =====

void MiningCoordinator::setVrPowerCycleCallbacks(VrDisableCallback disable_cb,
                                                 VrEnableCallback enable_cb, void *ctx)
{
    vr_disable_callback_ = disable_cb;
    vr_enable_callback_ = enable_cb;
    vr_cycle_ctx_ = ctx;
}

void MiningCoordinator::setHashPowerGateCallbacks(VrDisableCallback disable_cb,
                                                  VrEnableCallback enable_cb, void *ctx)
{
    hash_gate_disable_callback_ = disable_cb;
    hash_gate_enable_callback_ = enable_cb;
    hash_gate_ctx_ = ctx;
}

void MiningCoordinator::notifyHashPowerGatedAtBoot()
{
    if (mutex_ == nullptr || xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) != pdTRUE)
    {
        // Still record it: a gate the coordinator does not know about would
        // never be armed, leaving the rail off for good.
        gate_.markGated(static_cast<uint64_t>(esp_timer_get_time() / 1000));
        return;
    }
    gate_.markGatedAtBootLocked(static_cast<uint64_t>(esp_timer_get_time() / 1000));
    xSemaphoreGive(mutex_);
}

void MiningCoordinator::setIntendedFrequency(uint32_t freq_mhz)
{
    intended_freq_mhz_.store(freq_mhz, std::memory_order_relaxed);
}

bool MiningCoordinator::isHashGatedForNoWork() const
{
    if (mutex_ == nullptr || xSemaphoreTake(mutex_, pdMS_TO_TICKS(50)) != pdTRUE)
    {
        return false;
    }
    const bool gated = gate_.gatedForNoWork();
    xSemaphoreGive(mutex_);
    return gated;
}

void MiningCoordinator::requestFaultHold()
{
    if (mutex_ == nullptr || xSemaphoreTake(mutex_, pdMS_TO_TICKS(200)) != pdTRUE)
    {
        return;
    }
    if (gate_.requestFaultHoldLocked())
    {
        ESP_LOGW(TAG, "Fault hold requested");
    }
    xSemaphoreGive(mutex_);
}

void MiningCoordinator::noteGateArmResultLocked(bool rail_up, esp_err_t err, uint64_t end_ms)
{
    auto &faults = PMCore::FaultRegistry::instance();
    const GateArmNote note = gate_.noteArmResultLocked(rail_up, end_ms);
    if (rail_up)
    {
        if (note.failures > 0U)
        {
            ESP_LOGW(TAG, "Hash-power gate: rail up after %u failed arm(s)",
                     static_cast<unsigned int>(note.failures));
        }
        (void)faults.clear(PMCore::FaultCode::VR_ENABLE_FAILED);
        if (err == ESP_OK)
        {
            // A degraded boot raises this when the chain did not come up; a
            // clean arm is a full re-init that found the chips.
            (void)faults.clear(PMCore::FaultCode::ASIC_NO_CHIPS);
        }
        return;
    }

    char detail[PMCore::kFaultDetailMaxChars] = {};
    (void)std::snprintf(detail, sizeof(detail), "%s, try %u", esp_err_to_name(err),
                        static_cast<unsigned int>(note.failures));
    if (!faults.isActive(PMCore::FaultCode::VR_ENABLE_FAILED))
    {
        (void)faults.raise(PMCore::FaultCode::VR_ENABLE_FAILED, detail);
    }

    if (note.latched)
    {
        ESP_LOGE(TAG, "Hash-power gate: %u arms failed in a row, giving up until restart",
                 static_cast<unsigned int>(note.failures));
        (void)faults.raise(PMCore::FaultCode::HASH_REARM_FAILED, detail);
        return;
    }

    ESP_LOGW(TAG, "Hash-power gate: arm failed (%s), retrying in %lu ms", detail,
             static_cast<unsigned long>(note.wait_ms));
}

void MiningCoordinator::releaseFaultHold()
{
    if (mutex_ == nullptr || xSemaphoreTake(mutex_, pdMS_TO_TICKS(200)) != pdTRUE)
    {
        return;
    }
    // A released hold arms on the next pass rather than after a stale retry delay.
    if (gate_.releaseFaultHoldLocked())
    {
        ESP_LOGW(TAG, "Fault hold released");
    }
    xSemaphoreGive(mutex_);
}

bool MiningCoordinator::isMaintenanceInProgress() const
{
    if (mutex_ == nullptr || xSemaphoreTake(mutex_, pdMS_TO_TICKS(50)) != pdTRUE)
    {
        return maintenance_.inProgress();
    }
    const bool running = maintenance_.inProgress();
    xSemaphoreGive(mutex_);
    return running;
}

bool MiningCoordinator::isHashingLocked() const
{
    return work_.hasWork() && !gate_.gated() && !maintenance_.inProgress();
}

bool MiningCoordinator::isHashing() const
{
    if (mutex_ == nullptr || xSemaphoreTake(mutex_, pdMS_TO_TICKS(50)) != pdTRUE)
    {
        return isHashingLocked();
    }
    const bool hashing = isHashingLocked();
    xSemaphoreGive(mutex_);
    return hashing;
}

bool MiningCoordinator::isFaultHeld() const
{
    if (mutex_ == nullptr || xSemaphoreTake(mutex_, pdMS_TO_TICKS(50)) != pdTRUE)
    {
        return gate_.faultHoldRequested();
    }
    const bool held = gate_.faultHoldRequested();
    xSemaphoreGive(mutex_);
    return held;
}

void MiningCoordinator::restartAsicRecovery()
{
    if (mutex_ == nullptr || xSemaphoreTake(mutex_, pdMS_TO_TICKS(200)) != pdTRUE)
    {
        return;
    }
    asic_recovery_restart_requested_ = true;
    if (gate_.releaseRecoveryHoldLocked())
    {
        ESP_LOGW(TAG, "ASIC recovery latch released");
    }
    // "Restart mining" also ends a re-arm that gave up.
    if (gate_.resetArmRetriesLocked())
    {
        ESP_LOGW(TAG, "Hash-power gate: re-arm retries reset");
    }
    (void)PMCore::FaultRegistry::instance().clear(PMCore::FaultCode::HASH_REARM_FAILED);
    (void)PMCore::FaultRegistry::instance().acknowledge(PMCore::FaultCode::HASH_REARM_FAILED);
    (void)PMCore::FaultRegistry::instance().clear(PMCore::FaultCode::VR_ENABLE_FAILED);
    (void)PMCore::FaultRegistry::instance().acknowledge(PMCore::FaultCode::VR_ENABLE_FAILED);
    xSemaphoreGive(mutex_);
}

bool MiningCoordinator::isAsicRecoveryRebootRequested() const
{
    if (mutex_ == nullptr || xSemaphoreTake(mutex_, pdMS_TO_TICKS(50)) != pdTRUE)
    {
        return false;
    }
    const bool requested = asic_recovery_reboot_requested_;
    xSemaphoreGive(mutex_);
    return requested;
}

bool MiningCoordinator::runAsicHealthStep(const AsicSnapshot &asics_snapshot,
                                          PMPool::WorkQueue *queue, bool wdt_subscribed)
{
    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    if (!asic_health_.tickDue(now_ms))
    {
        return false;
    }
    const uint32_t now_s = static_cast<uint32_t>(now_ms / 1000ULL);

    PMCore::AsicHealthSample sample = {};
    sample.now_s = now_s;
    bool restart_requested = false;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) != pdTRUE)
    {
        return false;
    }
    restart_requested = asic_recovery_restart_requested_;
    asic_recovery_restart_requested_ = false;
    sample.mining = isHashingLocked();
    sample.hit_difficulty = asic_hit_difficulty_;
    xSemaphoreGive(mutex_);
    sample.valid_nonces = verified_nonces_;

    const PMCore::AsicHealthAction action = asic_health_.evaluate(
        sample, restart_requested, asics_snapshot.items.data(), asics_snapshot.size());
    if (action == PMCore::AsicHealthAction::NONE)
    {
        return false;
    }
    return executeAsicHealthAction(action, asics_snapshot, queue, wdt_subscribed);
}

bool MiningCoordinator::executeAsicHealthAction(PMCore::AsicHealthAction action,
                                                const AsicSnapshot &asics_snapshot,
                                                PMPool::WorkQueue *queue, bool wdt_subscribed)
{
    if (action == PMCore::AsicHealthAction::REBOOT)
    {
        asic_health_.reportRebootRequest();
        if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
        {
            asic_recovery_reboot_requested_ = true;
            xSemaphoreGive(mutex_);
        }
        return false;
    }
    if (action == PMCore::AsicHealthAction::LATCH)
    {
        asic_health_.reportLatch();
        if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
        {
            gate_.latchRecoveryHoldLocked();
            xSemaphoreGive(mutex_);
        }
        return false;
    }

    const bool cycle_vr = (action == PMCore::AsicHealthAction::REINIT_VR);
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) != pdTRUE)
    {
        return false;
    }
    const bool claimed = maintenance_.tryClaimLocked();
    xSemaphoreGive(mutex_);
    if (!claimed)
    {
        return false;
    }

    const unsigned int level = asic_health_.reinitLevel(cycle_vr);
    ESP_LOGW(TAG, "ASIC recovery L%u: %s", level,
             cycle_vr ? "re-init with a rail cycle" : "re-init");
    if (wdt_subscribed)
    {
        (void)esp_task_wdt_delete(nullptr);
    }
    const esp_err_t err = performPeriodicMaintenance(asics_snapshot, queue, cycle_vr);
    if (wdt_subscribed)
    {
        (void)esp_task_wdt_add(nullptr);
        (void)esp_task_wdt_reset();
    }

    const uint64_t end_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        maintenance_.releaseLocked();
        maintenance_.noteReinitDoneLocked(end_ms);
        hashrate_hold_.holdAfterReinitLocked(end_ms);
        xSemaphoreGive(mutex_);
    }
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "ASIC recovery finished with errors: %s", esp_err_to_name(err));
    }
    asic_health_.noteReinitResult(err, "recovery", end_ms);
    return true;
}

bool MiningCoordinator::isHashPowerGated() const
{
    if (mutex_ == nullptr || xSemaphoreTake(mutex_, pdMS_TO_TICKS(50)) != pdTRUE)
    {
        return gate_.gated();
    }
    const bool gated = gate_.gated();
    xSemaphoreGive(mutex_);
    return gated;
}

uint64_t MiningCoordinator::getHashPowerGatedSinceMs() const
{
    if (mutex_ == nullptr || xSemaphoreTake(mutex_, pdMS_TO_TICKS(50)) != pdTRUE)
    {
        return gate_.gatedSinceMs();
    }
    const uint64_t since_ms = gate_.gatedSinceMs();
    xSemaphoreGive(mutex_);
    return since_ms;
}

esp_err_t MiningCoordinator::requestPowerGoodRecoveryReset()
{
    if (mutex_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }
    if (gate_.gated())
    {
        // We dropped this rail ourselves, so the power-good loss is expected.
        // Recovering from it would re-init an unpowered chain.
        xSemaphoreGive(mutex_);
        return ESP_OK;
    }
    maintenance_.requestPgoodRecoveryLocked();
    xSemaphoreGive(mutex_);
    return ESP_OK;
}

esp_err_t MiningCoordinator::adjustFrequency(uint32_t freq_mhz)
{
    const esp_err_t err = applyFrequencyChange(freq_mhz);
    // A change refused because the rail is gated or maintenance runs is not a
    // failure of the chips.
    if (err == ESP_ERR_INVALID_STATE)
    {
        return err;
    }

    if (err == ESP_OK)
    {
        intended_freq_mhz_.store(freq_mhz, std::memory_order_relaxed);
    }
    // Counts the failures; AsicHealthMonitor::kFreqFailuresBeforeReinit in a row ask the
    // health tick for an L1 re-init.
    asic_health_.noteFrequencyChange(freq_mhz, err);
    return err;
}

esp_err_t MiningCoordinator::applyFrequencyChange(uint32_t freq_mhz)
{
    // Snapshot all ASICs under mutex
    AsicSnapshot snapshot = {};
    bool maintenance_active = false;
    bool hash_gated = false;
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        appendAsicsLocked(&snapshot);
        maintenance_active = maintenance_.inProgress();
        hash_gated = gate_.gated();
        xSemaphoreGive(mutex_);
    }
    if (maintenance_active || hash_gated)
    {
        // Mandatory, not cosmetic: the VR power-cycle branch below reaches
        // vr_enable_callback_, which would bring the rail back up behind the
        // gate and leave a clocked chip with no network.
        ESP_LOGW(TAG, "Frequency change denied: %s",
                 hash_gated ? "hash power is gated (no network or no pool work)"
                            : "periodic ASIC maintenance is in progress");
        return ESP_ERR_INVALID_STATE;
    }
    if (snapshot.empty())
    {
        return ESP_ERR_INVALID_STATE;
    }

    // DvfsController owns the order (VR cycle or PLL only); this function owns
    // the snapshot and the gate/maintenance guard above.
    return DvfsController::applyChainFrequency(snapshot.items.data(), snapshot.size(), freq_mhz,
                                               vr_disable_callback_, vr_enable_callback_,
                                               vr_cycle_ctx_);
}

} // namespace PMMining
