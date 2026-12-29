// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file factory_reset.h
 * @brief The factory reset worker: quiesce, forget the network, restore shipped defaults, restart
 *
 * The reset runs on its own task, created at boot, so a request from the httpd
 * task, the UI task or a button handler returns at once. NVS is wiped with
 * ConfigManager::eraseAll() after the coordinated quiesce (mining, then ASICs,
 * then VRs), never with nvs_flash_erase_partition (that discards the phy
 * RF-calibration namespace).
 *
 * The same parked worker also runs a plain coordinated restart for callers that
 * must not block (requestRestart(): the Wi-Fi stack's last resort, on a timer),
 * so that costs no task of its own.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace PMCore
{

class ConfigManager;

class FactoryReset
{
  public:
    struct Deps
    {
        /// Stops the network and clears its stored credentials before the erase;
        /// nullptr while there is no network (the reset then skips this step).
        void (*forget_network)(void *ctx) = nullptr;
        void *forget_network_ctx = nullptr;
    };

    static FactoryReset &instance();

    /// Bind the network once it exists (createWiFi()).
    void bind(const Deps &deps);
    /// What the owner uploaded outside NVS: erased before the settings.
    void bindUploads(void (*forget_uploads)(void *ctx), void *ctx);

    /**
     * @brief Create the worker at boot and offer the FACTORY_RESET remedy
     *
     * Created at boot rather than on first use, so a worker that cannot be
     * created shows up in the boot log instead of a reset that silently does
     * nothing years later.
     */
    void startWorker();

    /**
     * @brief Hand the reset to the worker
     *
     * @return false when there is no worker; true when the reset is queued or
     *         already in progress
     */
    bool request();

    /// The reset itself, on the worker. Ends in esp_restart().
    void execute();

    /**
     * @brief Hand a plain coordinated restart (quiesce, then esp_restart) to the worker
     *
     * For callers that must not block on the quiesce: a FreeRTOS timer callback
     * runs on the shared timer service task (restart_sequence.h). A factory reset
     * queued first wins; it restarts too.
     *
     * @param reason String literal logged with the quiesce
     * @return false when there is no worker; true when the restart is queued or a
     *         reset or restart is already on its way
     */
    bool requestRestart(const char *reason);

    /// The restart itself, on the worker. Ends in esp_restart().
    void executeRestart();

    /**
     * @brief Reseed shipped board defaults when the NVS namespace is empty
     *
     * An empty namespace means either a first boot or that NVS was erased — the
     * latter is what `POST /api/ota?factory_reset=1` does, deliberately leaving the
     * newly installed firmware to seed its own board defaults.
     *
     * Without this the device would fall back to whatever default each individual
     * call site passes to ConfigManager, which is not the same as the board YAML
     * values baked into nvs_defaults_apply.cpp.
     */
    static void reseedShippedNvsDefaultsIfEmpty(ConfigManager &cfg_mgr);

    /**
     * @brief Wipe the user settings: the one way every settings reset does it
     *
     * ConfigManager::eraseAll() (never nvs_flash_erase_partition: that discards
     * the phy RF-calibration namespace), up to three attempts 100 ms apart. With
     * @p reseed_defaults the shipped board defaults are written afterwards, and a
     * failed reseed erases again so the next boot seeds an empty namespace. An
     * erase that never succeeds is recorded in the boot record, so the next boot
     * raises system_factory_reset_failed. Blocks for up to ~300 ms; call after the
     * coordinated quiesce, from a task.
     *
     * @param reseed_defaults false on the OTA path: the new image seeds its own
     *        defaults on its first boot (reseedShippedNvsDefaultsIfEmpty())
     * @return ESP_OK when the namespace was erased (and reseeded or left empty)
     */
    static esp_err_t eraseSettings(ConfigManager &cfg_mgr, bool reseed_defaults);

  private:
    FactoryReset() = default;

    static void workerTask(void *arg);
    static esp_err_t actionHandler(void *ctx);

    Deps deps_{};
    TaskHandle_t task_handle_ = nullptr;
    volatile bool in_progress_ = false;
    void (*forget_uploads_)(void *ctx) = nullptr;
    void *forget_uploads_ctx_ = nullptr;
    /// Set by requestRestart(); nullptr while no plain restart is queued.
    const char *volatile restart_reason_ = nullptr;
};

} // namespace PMCore
