// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file factory_reset.cpp
 * @brief Factory reset worker and the boot-time reseed of shipped NVS defaults
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "factory_reset.h"

#include <cstdint>

#include "boot_record.h"
#include "config_manager.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_system.h"
#include "fault_actions.h"
#include "nvs_defaults_apply.h"
#include "restart_sequence.h"

static const char *const TAG = "FactoryReset";

namespace PMCore
{

namespace
{

constexpr uint32_t kTaskStackWords = 4096U;
constexpr UBaseType_t kTaskPriority = tskIDLE_PRIORITY + 2U;

/// eraseAll() attempts before the factory reset gives up on erasing.
constexpr uint8_t kEraseAttempts = 3U;
constexpr uint32_t kEraseRetryMs = 100U;

// Internal BSS for the static task stack even on boards with allow_bss_external
// (DRAM_ATTR, which is what PMHelpers' INTERNAL_STACK_BSS_ATTR expands to).
DRAM_ATTR StackType_t s_task_stack[kTaskStackWords] = {};
StaticTask_t s_task_storage = {};

} // namespace

FactoryReset &FactoryReset::instance()
{
    static FactoryReset factory_reset;
    return factory_reset;
}

void FactoryReset::bind(const Deps &deps)
{
    deps_ = deps;
}

void FactoryReset::bindUploads(void (*forget_uploads)(void *ctx), void *ctx)
{
    forget_uploads_ctx_ = ctx;
    forget_uploads_ = forget_uploads;
}

void FactoryReset::reseedShippedNvsDefaultsIfEmpty(ConfigManager &cfg_mgr)
{
    size_t used_entries = 0U;
    const esp_err_t count_err = cfg_mgr.getUsedEntryCount(&used_entries);
    if (count_err != ESP_OK)
    {
        ESP_LOGW(TAG, "Unable to read NVS entry count (%s); skipping default reseed",
                 esp_err_to_name(count_err));
        return;
    }

    if (used_entries > 0U)
    {
        return;
    }

    ESP_LOGW(TAG, "NVS namespace is empty; applying shipped board defaults");
    const esp_err_t apply_err = applyShippedNvsDefaults(cfg_mgr);
    if (apply_err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to apply shipped NVS defaults: %s", esp_err_to_name(apply_err));
    }
}

esp_err_t FactoryReset::eraseSettings(ConfigManager &cfg_mgr, bool reseed_defaults)
{
    esp_err_t err = ESP_FAIL;
    for (uint8_t attempt = 1U; attempt <= kEraseAttempts; attempt++)
    {
        err = cfg_mgr.eraseAll();
        if (err == ESP_OK)
        {
            break;
        }
        ESP_LOGW(TAG, "Settings erase attempt %u/%u failed: %s",
                 static_cast<unsigned int>(attempt), static_cast<unsigned int>(kEraseAttempts),
                 esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(kEraseRetryMs));
    }

    if ((err == ESP_OK) && reseed_defaults)
    {
        const esp_err_t seed_err = applyShippedNvsDefaults(cfg_mgr);
        if (seed_err != ESP_OK)
        {
            // Half-written defaults must not survive: erase again. An empty
            // namespace is reseeded on the next boot (reseedShippedNvsDefaultsIfEmpty).
            ESP_LOGW(TAG, "Restoring shipped defaults failed (%s); erasing so the next boot seeds them",
                     esp_err_to_name(seed_err));
            err = cfg_mgr.eraseAll();
        }
    }

    if (err != ESP_OK)
    {
        bootRecordMarkFactoryResetFailed();
    }
    return err;
}

void FactoryReset::execute()
{
    auto &cfg_mgr = ConfigManager::instance();
    ESP_LOGW(TAG, "Factory reset requested");

    // The same quiesce as every deliberate restart: mining, then ASICs, then VRs.
    runCoordinatedQuiesce("factory reset", 0U);

    if (deps_.forget_network != nullptr)
    {
        deps_.forget_network(deps_.forget_network_ctx);
    }
    if (forget_uploads_ != nullptr)
    {
        forget_uploads_(forget_uploads_ctx_);
    }

    const esp_err_t err = eraseSettings(cfg_mgr, true);
    if (err != ESP_OK)
    {
        // Restart anyway: staying up offline helps nobody. The next boot reports it.
        ESP_LOGE(TAG, "Factory reset could not erase the settings (%s); restarting anyway",
                 esp_err_to_name(err));
    }
    else
    {
        ESP_LOGW(TAG, "NVS restored to shipped defaults, restarting");
    }
    ESP_LOGI(TAG, "factory_reset stack: %u bytes never used",
             static_cast<unsigned int>(uxTaskGetStackHighWaterMark(nullptr)));
    vTaskDelay(pdMS_TO_TICKS(250));
    esp_restart();
}

void FactoryReset::executeRestart()
{
    const char *reason = restart_reason_;
    runCoordinatedQuiesce((reason != nullptr) ? reason : "restart", 0U);
    esp_restart();
}

void FactoryReset::workerTask(void *arg)
{
    auto *self = static_cast<FactoryReset *>(arg);
    for (;;)
    {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        // A factory reset wins over a plain restart; both end in esp_restart().
        if (self->in_progress_)
        {
            self->execute(); // never returns
        }
        else
        {
            self->executeRestart(); // never returns
        }
    }
}

/// Factory reset remedy (POST /api/actions with confirm, fault banner).
esp_err_t FactoryReset::actionHandler(void *ctx)
{
    auto *self = static_cast<FactoryReset *>(ctx);
    return self->request() ? ESP_OK : ESP_ERR_INVALID_STATE;
}

void FactoryReset::startWorker()
{
    if (task_handle_ != nullptr)
    {
        return;
    }

    task_handle_ = xTaskCreateStatic(&FactoryReset::workerTask, "factory_reset", kTaskStackWords,
                                     this, kTaskPriority, s_task_stack, &s_task_storage);
    if (task_handle_ == nullptr)
    {
        ESP_LOGE(TAG, "Failed to create factory reset worker task");
        return;
    }
    (void)registerFaultActionHandler(FaultAction::FACTORY_RESET, &FactoryReset::actionHandler,
                                     this);
}

bool FactoryReset::request()
{
    if (task_handle_ == nullptr)
    {
        ESP_LOGE(TAG, "Factory reset unavailable: no worker task");
        return false;
    }
    if (in_progress_)
    {
        ESP_LOGW(TAG, "Factory reset already in progress");
        return true;
    }

    in_progress_ = true;
    xTaskNotifyGive(task_handle_);
    return true;
}

bool FactoryReset::requestRestart(const char *reason)
{
    if (task_handle_ == nullptr)
    {
        ESP_LOGE(TAG, "Restart worker unavailable: no worker task");
        return false;
    }
    if (in_progress_ || (restart_reason_ != nullptr))
    {
        return true; // a reset or a restart is already on its way
    }

    restart_reason_ = (reason != nullptr) ? reason : "restart";
    xTaskNotifyGive(task_handle_);
    return true;
}

} // namespace PMCore
