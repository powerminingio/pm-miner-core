// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_asic_chip_count.cpp
 * @brief Host tests for the missing-chip report (asic_chip_count_mismatch)
 *
 * A chain with fewer chips than the board declares must raise asic_chip_count_mismatch.
 */

#include "asic/asic_chip_count.h"
#include "core/fault_registry.h"
#include "host_test.h"

#include <cstring>

namespace
{

class FakeAsicDriver : public PMAsic::IAsicDriver
{
  public:
    FakeAsicDriver(uint8_t answered, uint8_t declared) : answered_(answered), declared_(declared)
    {
    }
    const char *getName() const override
    {
        return "asic0";
    }
    esp_err_t initialize() override
    {
        return ESP_OK;
    }
    esp_err_t start() override
    {
        return ESP_OK;
    }
    esp_err_t stop() override
    {
        return ESP_OK;
    }
    bool isRunning() const override
    {
        return true;
    }
    esp_err_t setFrequency(uint32_t) override
    {
        return ESP_OK;
    }
    uint32_t getFrequency() const override
    {
        return 500U;
    }
    esp_err_t submitWork(const PMAsic::MiningWork *) override
    {
        return ESP_OK;
    }
    esp_err_t pollResults(PMAsic::MiningResult *, uint32_t) override
    {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t flushWork() override
    {
        return ESP_OK;
    }
    PMAsic::AsicStatus getStatus() const override
    {
        return PMAsic::AsicStatus::IDLE;
    }
    uint64_t getHashrate() const override
    {
        return 0U;
    }
    esp_err_t getStatistics(PMAsic::AsicStats *) const override
    {
        return ESP_OK;
    }
    float getChipTemperature(uint8_t) const override
    {
        return 55.0f;
    }
    uint8_t getChipCount() const override
    {
        return answered_;
    }
    uint8_t getDeclaredChipCount() const override
    {
        return declared_;
    }
    const char *getChipModel() const override
    {
        return "FAKE";
    }
    const char *getDriverVersion() const override
    {
        return "1.0";
    }
    const char *getHardwareRevision() const override
    {
        return "A";
    }
    esp_err_t selfTest() override
    {
        return ESP_OK;
    }
    esp_err_t reset() override
    {
        return ESP_OK;
    }

  private:
    uint8_t answered_;
    uint8_t declared_;
};

PMCore::FaultRegistry &reg()
{
    return PMCore::FaultRegistry::instance();
}

} // namespace

TEST(fewer_chips_than_declared_raises_the_mismatch)
{
    reg().resetForTest();
    const FakeAsicDriver asic(3U, 4U);
    ASSERT_TRUE(PMAsic::reportChipCountShortfall(asic));
    ASSERT_TRUE(reg().isActive(PMCore::FaultCode::ASIC_CHIP_COUNT_MISMATCH));
    PMCore::FaultRecord record = {};
    ASSERT_TRUE(reg().getRecord(PMCore::FaultCode::ASIC_CHIP_COUNT_MISMATCH, &record));
    ASSERT_EQ(std::strcmp(record.detail, "asic0: 3 of 4 chips"), 0);
}

TEST(full_chain_raises_nothing)
{
    reg().resetForTest();
    const FakeAsicDriver asic(4U, 4U);
    ASSERT_FALSE(PMAsic::reportChipCountShortfall(asic));
    ASSERT_FALSE(reg().isOutstanding(PMCore::FaultCode::ASIC_CHIP_COUNT_MISMATCH));
}

TEST(undeclared_count_is_never_reported)
{
    reg().resetForTest();
    const FakeAsicDriver asic(1U, 0U);
    ASSERT_FALSE(PMAsic::reportChipCountShortfall(asic));
    ASSERT_FALSE(reg().isOutstanding(PMCore::FaultCode::ASIC_CHIP_COUNT_MISMATCH));
}

TEST(a_later_full_count_does_not_clear_it)
{
    reg().resetForTest();
    const FakeAsicDriver short_chain(1U, 2U);
    const FakeAsicDriver full_chain(2U, 2U);
    ASSERT_TRUE(PMAsic::reportChipCountShortfall(short_chain));
    ASSERT_FALSE(PMAsic::reportChipCountShortfall(full_chain));
    ASSERT_TRUE(reg().isOutstanding(PMCore::FaultCode::ASIC_CHIP_COUNT_MISMATCH));
}

PM_HOST_TEST_MAIN()
