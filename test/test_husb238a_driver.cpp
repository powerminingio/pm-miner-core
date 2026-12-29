// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_husb238a_driver.cpp
 * @brief Host-based tests for HUSB238A USB PD driver
 */

#include "power_domain/husb238a/husb238a_driver.h"
#include "pm_hal/i2c_bus.h"
#include "esp_system.h"
#include "freertos/task.h"
#include <cstdint>
#include <cstdio>
#include "host_test.h"
#include "fakes/i2c_fixture.h"

using TestEnv = test_fixture::I2cStubEnv;
using test_fixture::createI2cBus;

namespace
{

BoardConfig::PowerDomainConfig makeConfig(const char *bus_id = "i2c0")
{
    BoardConfig::PowerDomainConfig cfg = {};
    cfg.name = "pd0";
    cfg.i2c_bus = bus_id;
    cfg.i2c_address = 0x42U;
    cfg.requested_voltage_mv = 0U;
    cfg.requested_current_ma = 0U;
    return cfg;
}

size_t goCommandCount(const PMHAL::I2CBus *bus, uint8_t command)
{
    size_t count = 0U;
    for (const auto &write : bus->writeHistory())
    {
        if (write.data.size() == 2U && write.data[0] == PMPowerDomain::HUSB238AReg::GO_COMMAND &&
            write.data[1] == command)
        {
            count++;
        }
    }
    return count;
}

bool hasGoCommand(const PMHAL::I2CBus *bus, uint8_t command)
{
    return goCommandCount(bus, command) != 0U;
}

/// The boot's reset reason for one test; back to a power-up afterwards.
class ResetReasonScope
{
  public:
    explicit ResetReasonScope(esp_reset_reason_t reason)
    {
        test_stubs::system::resetReason() = reason;
    }
    ~ResetReasonScope()
    {
        test_stubs::system::resetReason() = ESP_RST_POWERON;
    }
    ResetReasonScope(const ResetReasonScope &) = delete;
    ResetReasonScope &operator=(const ResetReasonScope &) = delete;
};

} // namespace

TEST(initialize_fails_when_bus_missing)
{
    TestEnv env;
    PMPowerDomain::HUSB238ADriver driver(makeConfig("missing"));
    ASSERT_EQ(driver.initialize(), ESP_ERR_NOT_FOUND);
}

TEST(declares_the_source_renegotiation_fallback_quirk)
{
    TestEnv env;
    PMPowerDomain::HUSB238ADriver driver(makeConfig());

    // A source renegotiation lands on the pin-strap default contract, so the
    // supervisor must re-select the configured PDO afterwards. PowerSupervisor
    // consults this instead of knowing the chip.
    ASSERT_TRUE(driver.revertsToDefaultOnSourceRenegotiation());
}

TEST(initialize_fails_with_invalid_config)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    BoardConfig::PowerDomainConfig null_bus = makeConfig();
    null_bus.i2c_bus = nullptr;
    PMPowerDomain::HUSB238ADriver null_bus_driver(null_bus);
    ASSERT_EQ(null_bus_driver.initialize(), ESP_ERR_INVALID_ARG);

    BoardConfig::PowerDomainConfig low_addr = makeConfig();
    low_addr.i2c_address = 0x07U;
    PMPowerDomain::HUSB238ADriver low_addr_driver(low_addr);
    ASSERT_EQ(low_addr_driver.initialize(), ESP_ERR_INVALID_ARG);

    BoardConfig::PowerDomainConfig high_addr = makeConfig();
    high_addr.i2c_address = 0x78U;
    PMPowerDomain::HUSB238ADriver high_addr_driver(high_addr);
    ASSERT_EQ(high_addr_driver.initialize(), ESP_ERR_INVALID_ARG);
}

TEST(initialize_fails_when_add_device_fails)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    bus->queueAddDeviceResult(ESP_ERR_TIMEOUT);

    PMPowerDomain::HUSB238ADriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_ERR_TIMEOUT);
}

TEST(initialize_sets_enable_bit)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    bus->queueWriteReadResult({0x00U}); // CONTROL1 default before enabling

    PMPowerDomain::HUSB238ADriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    const auto &writes = bus->writeHistory();
    ASSERT_EQ(writes.size(), 1U);
    ASSERT_EQ(writes[0].data.size(), 2U);
    ASSERT_EQ(writes[0].data[0], PMPowerDomain::HUSB238AReg::CONTROL1);
    ASSERT_EQ(writes[0].data[1], 0x08U);
}

TEST(initialize_retries_control1_read)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    test_stubs::freertos::resetDelays();

    bus->queueWriteReadResult({}, ESP_ERR_INVALID_RESPONSE);
    bus->queueWriteReadResult({0x00U});

    PMPowerDomain::HUSB238ADriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);

    ASSERT_EQ(bus->writeReadHistory().size(), 2U);
    const auto &delays = test_stubs::freertos::delayState().delays;
    ASSERT_EQ(delays.size(), 1U);
    ASSERT_EQ(delays[0], pdMS_TO_TICKS(5U));
}

TEST(start_requests_default_contract)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    BoardConfig::PowerDomainConfig cfg = makeConfig();
    cfg.requested_voltage_mv = 12000U;
    cfg.requested_current_ma = 2000U;

    // initialize(): read CONTROL1
    bus->queueWriteReadResult({0x00U});
    // requestPower(): capability log reads all fixed PDO registers (48,36,28,20,15,12,9,5)
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x99U});
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x00U});
    // exact selection reads target PDO register again (12V)
    bus->queueWriteReadResult({0x99U});
    // sendSourcePdoRequest(): read SRC_PDO register
    bus->queueWriteReadResult({0x03U});
    // post-contract settle confirmation reads target PDO register
    bus->queueWriteReadResult({0x99U});

    PMPowerDomain::HUSB238ADriver driver(cfg);
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);

    ASSERT_EQ(driver.getRequestedVoltageMv(), 12000U);
    ASSERT_EQ(driver.getRequestedCurrentMa(), 2000U);
    ASSERT_EQ(driver.getNegotiatedVoltageMv(), 12000U);
    ASSERT_EQ(driver.getNegotiatedCurrentMa(), 2000U);
    ASSERT_EQ(driver.getStatus(), PMPowerDomain::PowerDomainStatus::ACTIVE);

    const auto &writes = bus->writeHistory();
    ASSERT_EQ(writes.size(), 3U);

    // enable bit write
    ASSERT_EQ(writes[0].data[0], PMPowerDomain::HUSB238AReg::CONTROL1);
    ASSERT_EQ(writes[0].data[1], 0x08U);

    // PDO select write
    ASSERT_EQ(writes[1].data[0], PMPowerDomain::HUSB238AReg::SRC_PDO);
    ASSERT_EQ(writes[1].data[1], 0x1BU); // Preserve low bits=0x03, select code=0x03 in bits [7:3]

    // GO command write
    ASSERT_EQ(writes[2].data[0], PMPowerDomain::HUSB238AReg::GO_COMMAND);
    ASSERT_EQ(writes[2].data[1], 0x01U);
}

TEST(request_power_fails_when_exact_contract_not_available)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    bus->queueWriteReadResult({0x00U}); // initialize CONTROL1

    PMPowerDomain::HUSB238ADriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);

    // capability log reads all fixed PDO registers
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x92U}); // 20V detected, 1.8A
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x00U});
    // exact selection read for 20V
    bus->queueWriteReadResult({0x92U});

    ASSERT_EQ(driver.requestPower(20000U, 2500U), ESP_ERR_INVALID_SIZE);
    ASSERT_EQ(driver.getStatus(), PMPowerDomain::PowerDomainStatus::ERROR);
    ASSERT_TRUE(!driver.sourceWithoutPd()); // a PD source whose offer does not fit
    // The source said what it offers; resetting it cannot change that, and
    // each reset is a VBUS transition on the board's own supply.
    ASSERT_TRUE(!hasGoCommand(bus, 0x1DU));
    ASSERT_TRUE(!hasGoCommand(bus, 0x1EU));
}

TEST(request_power_fails_when_not_running)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    bus->queueWriteReadResult({0x00U});

    PMPowerDomain::HUSB238ADriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.requestPower(12000U, 2000U), ESP_ERR_INVALID_STATE);
}

TEST(request_power_rejects_non_standard_voltage)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    bus->queueWriteReadResult({0x00U});

    PMPowerDomain::HUSB238ADriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);

    // Capability log still reads all fixed PDO registers.
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x00U});

    ASSERT_EQ(driver.requestPower(14000U, 1000U), ESP_ERR_INVALID_ARG);
}

TEST(request_power_waits_for_source_capability_then_succeeds)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    test_stubs::freertos::resetDelays();

    bus->queueWriteReadResult({0x00U}); // initialize CONTROL1

    PMPowerDomain::HUSB238ADriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);

    // logSourceCapabilities() reads all fixed PDO registers; only a 9 V PDO so far.
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x8AU});
    bus->queueWriteReadResult({0x00U});

    // First two polls: 12V PDO not yet detected.
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x00U});
    // Third poll: 12V PDO detected at 2.5A.
    bus->queueWriteReadResult({0x99U});

    // sendSourcePdoRequest() reads current SRC_PDO register.
    bus->queueWriteReadResult({0x00U});
    // post-contract settle confirmation reads target PDO register.
    bus->queueWriteReadResult({0x99U});

    ASSERT_EQ(driver.requestPower(12000U, 2000U), ESP_OK);

    const auto &delays = test_stubs::freertos::delayState().delays;
    ASSERT_EQ(delays.size(), 3U);
    ASSERT_EQ(delays[0], pdMS_TO_TICKS(100U));
    ASSERT_EQ(delays[1], pdMS_TO_TICKS(100U));
    ASSERT_EQ(delays[2], pdMS_TO_TICKS(1000U));
}

TEST(request_power_waits_for_capabilities_without_a_reset)
{
    // Every power-up boot read SRC_PDO 1 ms after ENABLE, found nothing and soft-reset the source;
    // its capabilities were only on their way.
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    bus->queueWriteReadResult({0x00U}); // initialize CONTROL1

    PMPowerDomain::HUSB238ADriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);

    for (int i = 0; i < 8; ++i)
    {
        bus->queueWriteReadResult({0x00U}); // nothing yet
    }
    bus->queueWriteReadResult({0x00U}); // first poll
    bus->queueWriteReadResult({0x99U}); // the 12 V PDO arrives
    bus->queueWriteReadResult({0x00U}); // SRC_PDO
    bus->queueWriteReadResult({0x99U}); // settle confirmation

    ASSERT_EQ(driver.requestPower(12000U, 2000U), ESP_OK);
    ASSERT_EQ(driver.getNegotiatedVoltageMv(), 12000U);
    ASSERT_TRUE(!hasGoCommand(bus, 0x04U));
    ASSERT_TRUE(!hasGoCommand(bus, 0x1DU));
    ASSERT_TRUE(!hasGoCommand(bus, 0x1EU));
}

TEST(request_power_requests_again_until_the_contract_is_live)
{
    // Capabilities that have just arrived: a select that goes out while the sink's own default
    // request runs loses to it, and the source grants the default one.
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    bus->queueWriteReadResult({0x00U}); // initialize CONTROL1

    PMPowerDomain::HUSB238ADriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);

    for (const uint8_t live : {static_cast<uint8_t>(0x40U), static_cast<uint8_t>(0x30U)})
    {
        for (int i = 0; i < 5; ++i)
        {
            bus->queueWriteReadResult({0x00U}); // 48, 36, 28, 20, 15 V
        }
        bus->queueWriteReadResult({0x99U}); // 12 V
        bus->queueWriteReadResult({0x00U}); // 9 V
        bus->queueWriteReadResult({0x00U}); // 5 V
        bus->queueWriteReadResult({0x99U}); // exact selection
        bus->queueWriteReadResult({0x00U}); // SRC_PDO
        bus->queueWriteReadResult({0x99U}); // settle confirmation
        bus->queueWriteReadResult({live});  // PD_STATUS: 15 V first, then 12 V
    }

    ASSERT_EQ(driver.requestPower(12000U, 2000U), ESP_OK);
    ASSERT_EQ(goCommandCount(bus, 0x01U), 2U);
    ASSERT_TRUE(!hasGoCommand(bus, 0x1DU));
    ASSERT_TRUE(!hasGoCommand(bus, 0x1EU));

    // The 12 V code is the reference, so a later read of it is no change.
    bool changed = true;
    bus->queueWriteReadResult({0x30U});
    ASSERT_EQ(driver.checkContract(&changed), ESP_OK);
    ASSERT_TRUE(!changed);
}

TEST(request_power_soft_resets_when_an_offered_contract_does_not_hold)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    bus->queueWriteReadResult({0x00U}); // initialize CONTROL1

    PMPowerDomain::HUSB238ADriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);

    // Attempt 1: 12 V offered and requested, gone after the settle time.
    for (int i = 0; i < 5; ++i)
    {
        bus->queueWriteReadResult({0x00U}); // 48, 36, 28, 20, 15 V
    }
    bus->queueWriteReadResult({0x99U}); // 12 V
    bus->queueWriteReadResult({0x00U}); // 9 V
    bus->queueWriteReadResult({0x00U}); // 5 V
    bus->queueWriteReadResult({0x99U}); // exact selection
    bus->queueWriteReadResult({0x00U}); // SRC_PDO
    bus->queueWriteReadResult({0x00U}); // settle confirmation: not offered any more
    bus->queueWriteReadResult({0x08U}); // enableSink() after the soft reset
    // Attempt 2: offered again and held.
    for (int i = 0; i < 5; ++i)
    {
        bus->queueWriteReadResult({0x00U});
    }
    bus->queueWriteReadResult({0x99U});
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x99U}); // exact selection
    bus->queueWriteReadResult({0x03U}); // SRC_PDO
    bus->queueWriteReadResult({0x99U}); // settle confirmation
    bus->queueWriteReadResult({0x30U}); // PD_STATUS reference

    ASSERT_EQ(driver.requestPower(12000U, 2000U), ESP_OK);
    ASSERT_EQ(goCommandCount(bus, 0x1DU), 1U);
    ASSERT_TRUE(!hasGoCommand(bus, 0x1EU));
}

TEST(request_power_times_out_when_source_capability_never_appears)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    test_stubs::freertos::resetDelays();

    bus->queueWriteReadResult({0x00U}); // initialize CONTROL1

    PMPowerDomain::HUSB238ADriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);

    ASSERT_EQ(driver.requestPower(12000U, 2000U), ESP_ERR_INVALID_ARG);
    ASSERT_EQ(driver.getStatus(), PMPowerDomain::PowerDomainStatus::ERROR);
    // Never a PDO: a supply without PD, judged against what was asked for.
    ASSERT_TRUE(driver.sourceWithoutPd());
    ASSERT_EQ(driver.getRequestedVoltageMv(), 12000U);
    ASSERT_EQ(driver.getNegotiatedVoltageMv(), 0U);

    // One 3.2 s wait and nothing sent to a source that never spoke: an unanswered soft reset would
    // escalate to a VBUS cut.
    const auto &delays = test_stubs::freertos::delayState().delays;
    ASSERT_EQ(delays.size(), 32U);
    ASSERT_TRUE(!hasGoCommand(bus, 0x04U));
    ASSERT_TRUE(!hasGoCommand(bus, 0x1DU));
    // No hard reset on a power-up boot: it would cut the board's own supply and loop.
    ASSERT_TRUE(!hasGoCommand(bus, 0x1EU));
}

TEST(late_enabled_sink_without_capabilities_hard_resets_once)
{
    // A blank board sits on the station hub through flashing with the sink off, and the source
    // stops offering PD; only a VBUS cycle restarts it.
    TestEnv env;
    ResetReasonScope reason(ESP_RST_USB);
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    bus->queueWriteReadResult({0x00U}); // initialize CONTROL1: the sink is still off

    PMPowerDomain::HUSB238ADriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);

    ASSERT_EQ(driver.requestPower(12000U, 2000U), ESP_ERR_INVALID_ARG);
    ASSERT_EQ(goCommandCount(bus, 0x1EU), 1U);
    ASSERT_TRUE(!hasGoCommand(bus, 0x1DU));
    ASSERT_TRUE(driver.sourceWithoutPd());

    // The source kept VBUS up: later retries never send another.
    bus->reset();
    ASSERT_EQ(driver.requestPower(12000U, 2000U), ESP_ERR_INVALID_ARG);
    ASSERT_TRUE(!hasGoCommand(bus, 0x1EU));
}

TEST(hard_reset_needs_a_sink_found_off_on_a_boot_that_is_no_power_up)
{
    struct Case
    {
        esp_reset_reason_t reason;
        uint8_t control1;
    };
    // Power-up or brownout: the sink restarted with this boot and is enabled in
    // time. Already enabled: it was enabled in time on an earlier boot.
    const Case cases[] = {{ESP_RST_POWERON, 0x00U},
                          {ESP_RST_BROWNOUT, 0x00U},
                          {ESP_RST_USB, 0x08U},
                          {ESP_RST_SW, 0x08U}};
    for (const Case &c : cases)
    {
        TestEnv env;
        ResetReasonScope reason(c.reason);
        PMHAL::I2CBus *bus = createI2cBus();
        ASSERT_TRUE(bus != nullptr);
        bus->queueWriteReadResult({c.control1}); // initialize CONTROL1

        PMPowerDomain::HUSB238ADriver driver(makeConfig());
        ASSERT_EQ(driver.initialize(), ESP_OK);
        ASSERT_EQ(driver.start(), ESP_OK);
        ASSERT_EQ(driver.requestPower(12000U, 2000U), ESP_ERR_INVALID_ARG);
        ASSERT_TRUE(!hasGoCommand(bus, 0x1EU));
        ASSERT_TRUE(!hasGoCommand(bus, 0x1DU));
    }
}

TEST(initialize_twice_adds_the_device_once)
{
    // A caller may initialise again after boot (a production test does).
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    bus->queueWriteReadResult({0x00U}); // first: CONTROL1, sink off
    bus->queueWriteReadResult({0x08U}); // second: already enabled

    PMPowerDomain::HUSB238ADriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(bus->addDeviceHistory().size(), 1U);
}

namespace
{

/// Queues one successful 12 V request: capability log, exact selection,
/// SRC_PDO read, settle confirmation and the PD_STATUS reference read.
void queueContract12V(PMHAL::I2CBus *bus, uint8_t capability_12v, uint8_t pd_status)
{
    for (int i = 0; i < 5; i++)
    {
        bus->queueWriteReadResult({0x00U}); // 48, 36, 28, 20, 15 V
    }
    bus->queueWriteReadResult({capability_12v});
    bus->queueWriteReadResult({0x00U}); // 9 V
    bus->queueWriteReadResult({0x00U}); // 5 V
    bus->queueWriteReadResult({capability_12v}); // exact selection
    bus->queueWriteReadResult({0x03U});          // SRC_PDO
    bus->queueWriteReadResult({capability_12v}); // settle confirmation
    bus->queueWriteReadResult({pd_status});      // PD_STATUS reference
}

BoardConfig::PowerDomainConfig makeConfig12V2500()
{
    BoardConfig::PowerDomainConfig cfg = makeConfig();
    cfg.requested_voltage_mv = 12000U;
    cfg.requested_current_ma = 2500U;
    return cfg;
}

} // namespace

TEST(request_power_accepts_an_offer_with_more_current)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    bus->queueWriteReadResult({0x00U}); // initialize CONTROL1
    queueContract12V(bus, 0x9EU, 0x30U); // 12 V offered at 3.0 A, 2.5 A asked for

    PMPowerDomain::HUSB238ADriver driver(makeConfig12V2500());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);
    ASSERT_EQ(driver.getNegotiatedVoltageMv(), 12000U);
    ASSERT_EQ(driver.getNegotiatedCurrentMa(), 2500U);
}

TEST(check_contract_needs_a_contract_first)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);
    bus->queueWriteReadResult({0x00U}); // initialize CONTROL1

    PMPowerDomain::HUSB238ADriver driver(makeConfig());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    bool changed = false;
    ASSERT_EQ(driver.checkContract(&changed), ESP_ERR_INVALID_STATE);
    ASSERT_EQ(driver.checkContract(nullptr), ESP_ERR_INVALID_ARG);
}

TEST(check_contract_reports_a_source_renegotiation)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    bus->queueWriteReadResult({0x00U}); // initialize CONTROL1
    queueContract12V(bus, 0x99U, 0x30U);

    PMPowerDomain::HUSB238ADriver driver(makeConfig12V2500());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);

    bool changed = true;
    bus->queueWriteReadResult({0x3FU}); // same voltage code, other low bits
    ASSERT_EQ(driver.checkContract(&changed), ESP_OK);
    ASSERT_TRUE(!changed);

    // A charger that falls back to 15 V after a soft reset, seen on the confirming read too.
    bus->queueWriteReadResult({0x40U});
    bus->queueWriteReadResult({0x40U});
    ASSERT_EQ(driver.checkContract(&changed), ESP_OK);
    ASSERT_TRUE(changed);

    bus->queueWriteReadResult({}, ESP_ERR_TIMEOUT);
    bus->queueWriteReadResult({}, ESP_ERR_TIMEOUT);
    bus->queueWriteReadResult({}, ESP_ERR_TIMEOUT);
    ASSERT_EQ(driver.checkContract(&changed), ESP_ERR_TIMEOUT);
}

TEST(check_contract_ignores_a_single_mismatching_read)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    bus->queueWriteReadResult({0x00U}); // initialize CONTROL1
    queueContract12V(bus, 0x99U, 0x30U);

    PMPowerDomain::HUSB238ADriver driver(makeConfig12V2500());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);

    // One bad read, then the boot contract again: not a change.
    bool changed = true;
    bus->queueWriteReadResult({0x40U});
    bus->queueWriteReadResult({0x30U});
    ASSERT_EQ(driver.checkContract(&changed), ESP_OK);
    ASSERT_TRUE(!changed);

    // One bad read, then the confirming read fails: an error, not a change.
    changed = true;
    bus->queueWriteReadResult({0x40U});
    bus->queueWriteReadResult({}, ESP_ERR_TIMEOUT);
    bus->queueWriteReadResult({}, ESP_ERR_TIMEOUT);
    bus->queueWriteReadResult({}, ESP_ERR_TIMEOUT);
    ASSERT_EQ(driver.checkContract(&changed), ESP_ERR_TIMEOUT);
    ASSERT_TRUE(!changed);
}

TEST(renegotiate_refuses_a_lower_current_offer_without_a_reset)
{
    TestEnv env;
    PMHAL::I2CBus *bus = createI2cBus();
    ASSERT_TRUE(bus != nullptr);

    bus->queueWriteReadResult({0x00U}); // initialize CONTROL1
    queueContract12V(bus, 0x99U, 0x30U);

    PMPowerDomain::HUSB238ADriver driver(makeConfig12V2500());
    ASSERT_EQ(driver.initialize(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);
    bus->reset();

    // The source re-advertised 12 V at 2.0 A only.
    for (int i = 0; i < 4; i++)
    {
        bus->queueWriteReadResult({0x00U}); // 48, 36, 28, 20 V
    }
    bus->queueWriteReadResult({0x9EU}); // 15 V, 3.0 A: never taken
    bus->queueWriteReadResult({0x94U}); // 12 V, 2.0 A
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x00U});
    bus->queueWriteReadResult({0x94U}); // exact selection

    ASSERT_EQ(driver.renegotiate(), ESP_ERR_INVALID_SIZE);
    // Still the boot contract: nothing lower and nothing higher was agreed.
    ASSERT_EQ(driver.getNegotiatedVoltageMv(), 12000U);
    ASSERT_EQ(driver.getNegotiatedCurrentMa(), 2500U);
    ASSERT_TRUE(!hasGoCommand(bus, 0x01U));
    ASSERT_TRUE(!hasGoCommand(bus, 0x1DU));
    ASSERT_TRUE(!hasGoCommand(bus, 0x1EU));
}

PM_HOST_TEST_MAIN()

