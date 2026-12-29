// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_factory_reset.cpp
 * @brief Host tests for PMCore::FactoryReset (worker, request, the reset sequence)
 *
 * The factory reset sequence is pinned here: quiesce, then forget the network, then erase and
 * reseed; a failed reseed erases again; a failed erase is retried, recorded for the next boot, and
 * still restarts.
 */

#include "component_registry.h"
#include "config_manager.h"
#include "esp_system.h"
#include "factory_reset.h"
#include "fault_actions.h"
#include "freertos/task.h"
#include "host_test.h"
#include "nvs.h"
#include "nvs_defaults_apply.h"

#include <algorithm>
#include <string>
#include <vector>

using PMCore::ConfigManager;
using PMCore::FactoryReset;

namespace
{

std::vector<std::string> g_events;
esp_err_t g_seed_result = ESP_OK;
unsigned g_failed_marks = 0U;

class MiningRecorder : public PMCore::IComponent
{
  public:
    const char *getName() const override
    {
        return "mining";
    }
    esp_err_t initialize() override
    {
        return ESP_OK;
    }
    esp_err_t start() override
    {
        running = true;
        return ESP_OK;
    }
    esp_err_t stop() override
    {
        g_events.push_back("quiesce");
        running = false;
        return ESP_OK;
    }
    bool isRunning() const override
    {
        return running;
    }

    bool running = true;
};

MiningRecorder g_mining;

void forgetNetwork(void *ctx)
{
    g_events.push_back(static_cast<const char *>(ctx));
    // The erase has not run yet: the user's settings are still there.
    if (test_stubs::nvs::contains("user_key"))
    {
        g_events.push_back("settings still present");
    }
}

void setUp()
{
    static bool registered = false;
    if (!registered)
    {
        PMCore::ComponentRegistry::instance().registerComponent("mining", &g_mining);
        registered = true;
    }
    g_mining.running = true;
    g_events.clear();
    g_seed_result = ESP_OK;
    g_failed_marks = 0U;
    test_stubs::system::restartCount() = 0U;
    test_stubs::freertos::resetDelays();
}

} // namespace

// Test doubles for the two core functions the sequence calls (generated / boot record).
namespace PMCore
{

esp_err_t applyShippedNvsDefaults(ConfigManager &cfg_mgr)
{
    g_events.push_back("seed");
    (void)cfg_mgr.setUint8("shipped_key", 1U);
    return g_seed_result;
}

void bootRecordMarkFactoryResetFailed()
{
    ++g_failed_marks;
}

} // namespace PMCore

// Registered first: runs before anything initialises ConfigManager, so eraseAll() fails.
TEST(an_erase_that_keeps_failing_is_retried_recorded_and_still_restarts)
{
    setUp();
    FactoryReset::instance().execute();
    ASSERT_EQ(g_failed_marks, 1U);
    ASSERT_EQ(test_stubs::system::restartCount(), 1U);
    // Three attempts with a 100 ms pause after each, then the 250 ms before the restart.
    const auto &delays = test_stubs::freertos::delayState().delays;
    ASSERT_EQ(std::count(delays.begin(), delays.end(), static_cast<TickType_t>(100U)), 3);
    ASSERT_EQ(delays.back(), static_cast<TickType_t>(250U));
    // Nothing is seeded into a store that could not be erased.
    ASSERT_TRUE(std::find(g_events.begin(), g_events.end(), "seed") == g_events.end());
}

TEST(request_without_a_worker_is_refused_and_no_remedy_is_offered)
{
    setUp();
    ASSERT_FALSE(FactoryReset::instance().request());
    ASSERT_FALSE(FactoryReset::instance().requestRestart("wifi stack failed"));
    ASSERT_FALSE(PMCore::isFaultActionAvailable(PMCore::FaultAction::FACTORY_RESET));
}

TEST(the_worker_is_created_once_and_a_request_notifies_it_once)
{
    setUp();
    auto &tasks = test_stubs::freertos::taskState();
    tasks.created_tasks.clear();
    tasks.notified_tasks.clear();

    FactoryReset::instance().startWorker();
    FactoryReset::instance().startWorker();
    ASSERT_EQ(tasks.created_tasks.size(), 1U);
    ASSERT_STREQ(tasks.created_tasks[0].name, "factory_reset");
    ASSERT_EQ(tasks.created_tasks[0].stack_depth, 4096U);
    ASSERT_TRUE(tasks.created_tasks[0].arg == &FactoryReset::instance());
    ASSERT_TRUE(PMCore::isFaultActionAvailable(PMCore::FaultAction::FACTORY_RESET));

    // A plain restart (the Wi-Fi last resort, from a timer callback) is handed to the same worker,
    // once.
    ASSERT_TRUE(FactoryReset::instance().requestRestart("wifi stack failed"));
    ASSERT_TRUE(FactoryReset::instance().requestRestart("wifi stack failed"));
    ASSERT_EQ(tasks.notified_tasks.size(), 1U);
    ASSERT_TRUE(tasks.notified_tasks[0] == tasks.created_tasks[0].handle);

    // A factory reset requested after it still notifies; the worker runs it first.
    ASSERT_TRUE(FactoryReset::instance().request());
    ASSERT_EQ(tasks.notified_tasks.size(), 2U);
    ASSERT_TRUE(tasks.notified_tasks[1] == tasks.created_tasks[0].handle);

    // A second request while one is in progress is accepted without a second notify,
    // and the remedy goes through the same request.
    ASSERT_EQ(PMCore::runFaultAction(PMCore::FaultAction::FACTORY_RESET), ESP_OK);
    ASSERT_EQ(tasks.notified_tasks.size(), 2U);
}

TEST(a_plain_restart_quiesces_then_restarts_without_touching_settings)
{
    setUp();
    test_stubs::nvs::reset();
    ASSERT_EQ(ConfigManager::instance().initialize("pm_miner"), ESP_OK);
    ASSERT_EQ(ConfigManager::instance().setUint8("user_key", 7U), ESP_OK);

    FactoryReset::instance().executeRestart();

    const std::vector<std::string> expected = {"quiesce"};
    ASSERT_TRUE(g_events == expected);
    ASSERT_FALSE(g_mining.running);
    ASSERT_TRUE(test_stubs::nvs::contains("user_key"));
    ASSERT_EQ(test_stubs::system::restartCount(), 1U);
}

TEST(reset_quiesces_then_forgets_the_network_then_erases_and_reseeds)
{
    setUp();
    static char network[] = "forget network";
    FactoryReset::Deps deps;
    deps.forget_network = forgetNetwork;
    deps.forget_network_ctx = network;
    FactoryReset::instance().bind(deps);

    test_stubs::nvs::reset();
    ASSERT_EQ(ConfigManager::instance().initialize("pm_miner"), ESP_OK);
    ASSERT_EQ(ConfigManager::instance().setUint8("user_key", 7U), ESP_OK);

    FactoryReset::instance().execute();

    const std::vector<std::string> expected = {"quiesce", "forget network", "settings still present",
                                               "seed"};
    ASSERT_TRUE(g_events == expected);
    ASSERT_FALSE(g_mining.running);
    ASSERT_FALSE(test_stubs::nvs::contains("user_key"));
    ASSERT_TRUE(test_stubs::nvs::contains("shipped_key"));
    ASSERT_EQ(g_failed_marks, 0U);
    ASSERT_EQ(test_stubs::system::restartCount(), 1U);
}

TEST(a_failed_reseed_erases_again_so_the_next_boot_seeds)
{
    setUp();
    ASSERT_EQ(ConfigManager::instance().setUint8("user_key", 7U), ESP_OK);
    g_seed_result = ESP_FAIL;

    FactoryReset::instance().execute();

    ASSERT_FALSE(test_stubs::nvs::contains("user_key"));
    ASSERT_FALSE(test_stubs::nvs::contains("shipped_key"));
    ASSERT_EQ(g_failed_marks, 0U);
    ASSERT_EQ(test_stubs::system::restartCount(), 1U);
}

// ---- eraseSettings(): the one wipe, shared with POST /api/ota?factory_reset=1 ----

namespace
{

void freshStore()
{
    test_stubs::nvs::reset();
    if (ConfigManager::instance().initialize("pm_miner") != ESP_OK)
    {
        throw 1;
    }
    (void)ConfigManager::instance().setUint8("user_key", 7U);
}

} // namespace

TEST(ota_wipe_erases_without_reseeding_or_restarting)
{
    setUp();
    freshStore();
    ASSERT_EQ(FactoryReset::eraseSettings(ConfigManager::instance(), false), ESP_OK);
    ASSERT_FALSE(test_stubs::nvs::contains("user_key"));
    // The old image does not seed: the new one seeds its own defaults on first boot.
    ASSERT_TRUE(g_events.empty());
    ASSERT_FALSE(test_stubs::nvs::contains("shipped_key"));
    ASSERT_EQ(g_failed_marks, 0U);
    ASSERT_EQ(test_stubs::system::restartCount(), 0U);
}

TEST(wipe_keeps_the_unit_calibration_namespace)
{
    // The voltage autotune's per-unit floor lives in pm_calib: a factory reset erases the settings
    // namespace only.
    setUp();
    freshStore();
    nvs_handle_t calib = 0;
    ASSERT_EQ(nvs_open("pm_calib", NVS_READWRITE, &calib), ESP_OK);
    ASSERT_EQ(nvs_set_u32(calib, "vt1_vm", 342U), ESP_OK);
    nvs_close(calib);
    ASSERT_EQ(FactoryReset::eraseSettings(ConfigManager::instance(), true), ESP_OK);
    ASSERT_FALSE(test_stubs::nvs::contains("user_key"));
    ASSERT_TRUE(test_stubs::nvs::contains("vt1_vm"));
}

TEST(wipe_retries_a_failing_erase)
{
    setUp();
    freshStore();
    test_stubs::nvs::state().erase_all_failures = 2U;
    ASSERT_EQ(FactoryReset::eraseSettings(ConfigManager::instance(), false), ESP_OK);
    ASSERT_FALSE(test_stubs::nvs::contains("user_key"));
    const auto &delays = test_stubs::freertos::delayState().delays;
    ASSERT_EQ(std::count(delays.begin(), delays.end(), static_cast<TickType_t>(100U)), 2);
    ASSERT_EQ(g_failed_marks, 0U);
}

TEST(wipe_that_never_erases_is_recorded_for_the_next_boot)
{
    setUp();
    freshStore();
    test_stubs::nvs::state().erase_all_failures = 3U;
    ASSERT_TRUE(FactoryReset::eraseSettings(ConfigManager::instance(), false) != ESP_OK);
    ASSERT_TRUE(test_stubs::nvs::contains("user_key"));
    ASSERT_EQ(g_failed_marks, 1U);
    ASSERT_EQ(test_stubs::system::restartCount(), 0U);
}

TEST(boot_reseeds_only_an_empty_namespace)
{
    setUp();
    test_stubs::nvs::state().entries.clear();
    FactoryReset::reseedShippedNvsDefaultsIfEmpty(ConfigManager::instance());
    ASSERT_EQ(g_events.size(), 1U);
    ASSERT_TRUE(test_stubs::nvs::contains("shipped_key"));

    g_events.clear();
    FactoryReset::reseedShippedNvsDefaultsIfEmpty(ConfigManager::instance());
    ASSERT_TRUE(g_events.empty());
}

PM_HOST_TEST_MAIN()
