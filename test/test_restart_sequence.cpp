// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_restart_sequence.cpp
 * @brief Host tests for runCoordinatedQuiesce (stop order before a deliberate restart)
 *
 * The restart sequence: mining stops first, then ASIC I/O, then the rails; components of one type
 * stop in reverse registration order; a failure does not abort the sequence.
 */

#include "component_registry.h"
#include "freertos/task.h"
#include "host_test.h"
#include "restart_sequence.h"

#include <string>
#include <vector>

using namespace PMCore;

namespace
{

std::vector<std::string> g_stop_log;

class Recorder : public IComponent
{
  public:
    explicit Recorder(const char *name) : name_(name)
    {
    }
    const char *getName() const override
    {
        return name_;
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
        g_stop_log.push_back(name_);
        if (stop_result == ESP_OK)
        {
            running = false;
        }
        return stop_result;
    }
    bool isRunning() const override
    {
        return running;
    }

    bool running = true;
    esp_err_t stop_result = ESP_OK;

  private:
    const char *name_;
};

Recorder g_vr_a("vr_a");
Recorder g_asic_a("asic_a");
Recorder g_mining("mining");
Recorder g_asic_b("asic_b");
Recorder g_vr_b("vr_b");
Recorder g_display("display"); // a type the sequence does not touch

void setUp()
{
    static bool registered = false;
    if (!registered)
    {
        // Registered out of stage order on purpose.
        auto &registry = ComponentRegistry::instance();
        registry.registerComponent("vr", &g_vr_a);
        registry.registerComponent("asic", &g_asic_a);
        registry.registerComponent("mining", &g_mining);
        registry.registerComponent("asic", &g_asic_b);
        registry.registerComponent("vr", &g_vr_b);
        registry.registerComponent("display", &g_display);
        registered = true;
    }
    for (Recorder *component : {&g_vr_a, &g_asic_a, &g_mining, &g_asic_b, &g_vr_b, &g_display})
    {
        component->running = true;
        component->stop_result = ESP_OK;
    }
    g_stop_log.clear();
    test_stubs::freertos::resetDelays();
}

} // namespace

TEST(stops_mining_then_asic_then_vr_in_reverse_registration_order)
{
    setUp();
    runCoordinatedQuiesce("test", 0U);
    const std::vector<std::string> expected = {"mining", "asic_b", "asic_a", "vr_b", "vr_a"};
    ASSERT_TRUE(g_stop_log == expected);
    ASSERT_TRUE(g_display.running);
}

TEST(already_stopped_components_are_skipped)
{
    setUp();
    g_asic_b.running = false;
    runCoordinatedQuiesce(nullptr, 0U);
    const std::vector<std::string> expected = {"mining", "asic_a", "vr_b", "vr_a"};
    ASSERT_TRUE(g_stop_log == expected);
}

TEST(a_failed_stop_does_not_abort_the_sequence)
{
    setUp();
    g_asic_b.stop_result = ESP_FAIL;
    runCoordinatedQuiesce("test", 0U);
    const std::vector<std::string> expected = {"mining", "asic_b", "asic_a", "vr_b", "vr_a"};
    ASSERT_TRUE(g_stop_log == expected);
    ASSERT_FALSE(g_vr_a.running);
}

TEST(reply_grace_comes_first_then_fixed_stage_delays)
{
    setUp();
    runCoordinatedQuiesce("test", 400U);
    const auto &delays = test_stubs::freertos::delayState().delays;
    ASSERT_EQ(delays.size(), 4U);
    ASSERT_EQ(delays[0], 400U);
    ASSERT_EQ(delays[1], 75U);
    ASSERT_EQ(delays[2], 75U);
    ASSERT_EQ(delays[3], 125U);
}

TEST(zero_grace_skips_the_reply_delay)
{
    setUp();
    runCoordinatedQuiesce("test", 0U);
    ASSERT_EQ(test_stubs::freertos::delayState().delays.size(), 3U);
}

PM_HOST_TEST_MAIN()
