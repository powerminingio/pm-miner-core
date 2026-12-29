// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_known_work_probe.cpp
 * @brief Host tests for the known-work probe (asic/known_work_probe.h)
 *
 * The probe must not submit its work again every few milliseconds: each submit restarts the chip
 * before it has settled on the work, and the probe would see no hit at all.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "asic/known_work_probe.h"
#include "fakes/fake_asic_driver.h"
#include "freertos/task.h"
#include "host_test.h"

namespace
{

// A chip like the A3197 on the probe's work: the first submission is lost while it enters
// work mode, and after that it returns a hit only once it has had kSettleTicks without
// another submit (each one restarts it).
class SettlingChip : public PMTestFakes::FakeAsicDriver
{
  public:
    static constexpr TickType_t kSettleTicks = 50U;

    esp_err_t submitWork(const PMAsic::MiningWork *work) override
    {
        submits++;
        job_id = work->job_id;
        last_submit = xTaskGetTickCount();
        return ESP_OK;
    }
    esp_err_t pollResults(PMAsic::MiningResult *result, uint32_t) override
    {
        if ((submits < 2) || ((xTaskGetTickCount() - last_submit) < kSettleTicks))
        {
            return ESP_ERR_TIMEOUT;
        }
        *result = {};
        result->job_id = job_id;
        return ESP_OK;
    }

    uint32_t job_id = 0U;
    TickType_t last_submit = 0U;
};

} // namespace

TEST(a_chip_that_needs_time_to_settle_still_gives_the_probe_its_hit)
{
    resetHostTickCount();
    SettlingChip chip;
    PMAsic::KnownWorkProbeResult result = {};
    ASSERT_EQ(PMAsic::runKnownWorkProbe(&chip, PMAsic::kKnownWorkProbeWindowMs, false, &result), ESP_OK);
    ASSERT_TRUE(result.mapped);
    ASSERT_EQ(chip.submits, 2); // the lost first one, then the one it hashed
}

TEST(a_driver_that_drops_the_work_is_still_resubmitted_inside_the_window)
{
    resetHostTickCount();
    PMTestFakes::FakeAsicDriver chip; // never answers
    PMAsic::KnownWorkProbeResult result = {};
    ASSERT_EQ(PMAsic::runKnownWorkProbe(&chip, PMAsic::kKnownWorkProbeWindowMs, false, &result), ESP_OK);
    ASSERT_FALSE(result.mapped);
    ASSERT_TRUE(chip.submits >= 2);
}

// The probe must not leave its work running: nothing reads the chip's results afterwards, so every
// later hit would meet a full result queue and log a warning, hundreds of lines a second.
TEST(the_probe_leaves_no_work_behind)
{
    resetHostTickCount();
    SettlingChip chip;
    PMAsic::KnownWorkProbeResult result = {};
    ASSERT_EQ(PMAsic::runKnownWorkProbe(&chip, PMAsic::kKnownWorkProbeWindowMs, false, &result), ESP_OK);
    ASSERT_EQ(chip.flushes, 1);
}

PM_HOST_TEST_MAIN()
