// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_bm1373_driver.cpp
 * @brief Host-based tests for BM1373 driver protocol and state behavior
 *
 * The BM1373 shares the BM13xx wire protocol with the BM1370, so these tests
 * concentrate on the documented differences: chip ID 0x1372, the version-mask
 * enable-bit sequencing, MISC_CONTROL 0xFF00C100, the fixed address interval
 * of 16, register 0x10 = 0x15A4, and the BM1370-only writes that must NOT be
 * emitted.
 */

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "asic/bm1373/bm1373_driver.h"
#include "asic/bm1370/bm1370_algorithms.h"
#include "asic/asic_registry.h"

#include "driver/uart.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host_test.h"
#include "fakes/uart_fixture.h"

using TestEnv = test_fixture::UartStubEnv;
using test_fixture::createUartBus;

namespace
{

namespace Proto = PMAsic::BM1373Proto;
namespace Reg = PMAsic::BM1373Reg;

BoardConfig::AsicConfig makeConfig(uint8_t chip_count = 1)
{
    BoardConfig::AsicConfig cfg = {};
    cfg.platform = "bm1373";
    cfg.name = "asic0";
    cfg.uart_bus = "uart1";
    cfg.reset_pin = 5;
    cfg.chip_count = chip_count;
    cfg.default_frequency = 485;
    cfg.default_voltage = 1200;
    cfg.small_core_count = 6912;
    cfg.min_frequency = 50;
    cfg.max_frequency = 1000;
    cfg.min_voltage = 800;
    cfg.max_voltage = 1400;
    cfg.startup_baud = 115200;
    cfg.work_baud = 1000000;
    return cfg;
}

void primeUartReady(PMAsic::BM1373Driver &driver)
{
    PMHAL::UartBus *bus = createUartBus();
    ASSERT_TRUE(bus != nullptr);
    driver.uart_bus_ = bus;
}

/// Build an 11-byte command response frame with a valid CRC5.
std::vector<uint8_t> makeCommandResponse(uint32_t register_value_host, uint8_t asic_address,
                                         uint8_t register_address)
{
    std::vector<uint8_t> resp(11, 0);
    resp[0] = Proto::RESP_PREAMBLE_HI;
    resp[1] = Proto::RESP_PREAMBLE_LO;
    resp[2] = static_cast<uint8_t>((register_value_host >> 24) & 0xFFU);
    resp[3] = static_cast<uint8_t>((register_value_host >> 16) & 0xFFU);
    resp[4] = static_cast<uint8_t>((register_value_host >> 8) & 0xFFU);
    resp[5] = static_cast<uint8_t>(register_value_host & 0xFFU);
    resp[6] = asic_address;
    resp[7] = register_address;
    for (uint8_t crc = 0; crc < 32U; crc++)
    {
        resp[10] = crc;
        if (PMAsic::BM1373Driver::crc5(resp.data() + 2, 9) == 0U)
        {
            break;
        }
    }
    return resp;
}

/// Chip-ID response as emitted by BM1373 silicon (upper 16 bits = 0x1372).
std::vector<uint8_t> makeChipIdResponse(uint16_t chip_id = Proto::EXPECTED_CHIP_ID,
                                        uint8_t asic_address = 0x00U)
{
    return makeCommandResponse(static_cast<uint32_t>(chip_id) << 16, asic_address, Reg::CHIP_ID);
}

void finalizeResponseFlags(std::vector<uint8_t> &resp, bool is_job)
{
    uint8_t base = is_job ? 0x80U : 0x00U;
    for (uint8_t crc = 0; crc < 32U; crc++)
    {
        resp[10] = static_cast<uint8_t>(base | crc);
        if (PMAsic::BM1373Driver::crc5(resp.data() + 2, 9) == 0U)
        {
            return;
        }
    }
}

struct RegWrite
{
    uint8_t header;
    uint8_t chip_addr;
    uint8_t reg;
    uint32_t value;
};

/// Count broadcast register READ requests for `reg` in the UART write log.
/// A read frame is 7 bytes: preamble, header, length, {0x00, reg}, CRC5.
size_t countReadRequests(uint8_t reg)
{
    size_t count = 0;
    for (const auto &w : test_stubs::uart::state().writes)
    {
        const auto &d = w.data;
        if (d.size() != 7U)
        {
            continue;
        }
        if (d[2] != static_cast<uint8_t>(Proto::TYPE_CMD | Proto::GROUP_ALL | Proto::CMD_READ))
        {
            continue;
        }
        if (d[5] == reg)
        {
            count++;
        }
    }
    return count;
}

/// Decode every 6-byte-payload register WRITE frame from the UART write log.
std::vector<RegWrite> collectRegisterWrites()
{
    std::vector<RegWrite> out;
    for (const auto &w : test_stubs::uart::state().writes)
    {
        const auto &d = w.data;
        if (d.size() != 11U)
        {
            continue; // job frames and 2-byte-payload frames
        }
        if ((d[2] & 0x03U) != Proto::CMD_WRITE)
        {
            continue;
        }
        RegWrite rw = {};
        rw.header = d[2];
        rw.chip_addr = d[4];
        rw.reg = d[5];
        rw.value = (static_cast<uint32_t>(d[6]) << 24) | (static_cast<uint32_t>(d[7]) << 16) |
                   (static_cast<uint32_t>(d[8]) << 8) | static_cast<uint32_t>(d[9]);
        out.push_back(rw);
    }
    return out;
}

/// Decode every SETADDRESS frame (2-byte payload => 7-byte frame).
std::vector<uint8_t> collectAssignedAddresses()
{
    std::vector<uint8_t> out;
    for (const auto &w : test_stubs::uart::state().writes)
    {
        const auto &d = w.data;
        if (d.size() != 7U)
        {
            continue;
        }
        if ((d[2] & 0x03U) != Proto::CMD_SETADDRESS)
        {
            continue;
        }
        out.push_back(d[4]);
    }
    return out;
}

size_t countWrites(const std::vector<RegWrite> &writes, uint8_t reg, uint32_t value)
{
    size_t n = 0;
    for (const auto &w : writes)
    {
        if (w.reg == reg && w.value == value)
        {
            n++;
        }
    }
    return n;
}

size_t countWritesToReg(const std::vector<RegWrite> &writes, uint8_t reg)
{
    size_t n = 0;
    for (const auto &w : writes)
    {
        if (w.reg == reg)
        {
            n++;
        }
    }
    return n;
}

/// Drive enumerateChips() for `chip_count` chips, feeding the chip-ID probes.
void runEnumeration(PMAsic::BM1373Driver &driver, uint8_t chip_count)
{
    // autoDetectChipCount() stops once config_.chip_count responses are seen.
    for (uint8_t i = 0; i < chip_count; i++)
    {
        test_stubs::uart::queueReadResult(11, makeChipIdResponse());
    }
    // Address-verification loop reads CHIP_ID once per addressed chip.
    for (uint8_t i = 0; i < chip_count; i++)
    {
        test_stubs::uart::queueReadResult(
            11, makeChipIdResponse(Proto::EXPECTED_CHIP_ID,
                                   static_cast<uint8_t>(i * PMAsic::BM1373Driver::kAddressInterval)));
    }
    ASSERT_EQ(driver.enumerateChips(), ESP_OK);
}

} // namespace

// ===================================================================
// Framing
// ===================================================================

TEST(send_frame_rejects_oversized_payload)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeUartReady(driver);

    uint8_t payload[252] = {};
    const uint8_t header = Proto::TYPE_CMD | Proto::GROUP_ALL | Proto::CMD_WRITE;
    ASSERT_EQ(driver.sendFrame(header, payload, sizeof(payload)), ESP_ERR_INVALID_SIZE);
    ASSERT_EQ(test_stubs::uart::state().writes.size(), 0U);
}

TEST(write_register_all_formats_command_frame_with_crc5)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeUartReady(driver);

    ASSERT_EQ(driver.writeRegisterAll(Reg::TICKET_MASK, 0x000080FFU), ESP_OK);

    ASSERT_EQ(test_stubs::uart::state().writes.size(), 1U);
    const auto &tx = test_stubs::uart::state().writes[0].data;
    ASSERT_EQ(tx.size(), 11U);
    ASSERT_EQ(tx[0], Proto::PREAMBLE_HI);
    ASSERT_EQ(tx[1], Proto::PREAMBLE_LO);
    ASSERT_EQ(tx[2], static_cast<uint8_t>(Proto::TYPE_CMD | Proto::GROUP_ALL | Proto::CMD_WRITE));
    ASSERT_EQ(tx[3], 9U); // 6-byte payload + 3
    ASSERT_EQ(tx[4], 0x00U);
    ASSERT_EQ(tx[5], Reg::TICKET_MASK);
    ASSERT_EQ(tx[6], 0x00U);
    ASSERT_EQ(tx[7], 0x00U);
    ASSERT_EQ(tx[8], 0x80U);
    ASSERT_EQ(tx[9], 0xFFU);
    ASSERT_EQ(tx[10], PMAsic::BM1373Driver::crc5(tx.data() + 2, 8));
}

// ===================================================================
// BM1373-specific silicon constants
// ===================================================================

TEST(expected_chip_id_is_0x1372)
{
    // BM1373 silicon self-reports 0x1372, not 0x1373 and not BM1370's 0x1370.
    ASSERT_EQ(Proto::EXPECTED_CHIP_ID, 0x1372U);
}

TEST(fixed_constants_match_reference_drivers)
{
    ASSERT_EQ(PMAsic::BM1373Driver::kAddressInterval, 16U);
    ASSERT_EQ(PMAsic::BM1373Driver::kVersionRollFreqValue, 0x000015A4U);
    ASSERT_EQ(PMAsic::BM1373Driver::kSmallCoreCount, 6912U);
    ASSERT_EQ(Reg::VERSION_ROLL_FREQ, 0x10U);
}

TEST(work_rotation_interval_comes_from_board_config)
{
    // The chip rolls the version field at 196608000 / 0x15A4 = 35489 Hz, so a full 16-bit sweep
    // takes 65536 / 35489 = 1.85 s. Past that it re-walks ground already searched and stops
    // producing new nonce hits, so the host must rotate the job template well inside that window.
    // The manifest ships 500 ms; the driver only forwards it.
    BoardConfig::AsicConfig cfg = makeConfig();
    cfg.work_rotation_interval_ms = 500U;
    PMAsic::BM1373Driver driver(cfg);
    ASSERT_EQ(driver.getWorkRotationIntervalMs(), 500U);

    // Unset means "no preference" - MiningCoordinator keeps its shared default.
    BoardConfig::AsicConfig unset = makeConfig();
    unset.work_rotation_interval_ms = 0U;
    PMAsic::BM1373Driver unset_driver(unset);
    ASSERT_EQ(unset_driver.getWorkRotationIntervalMs(), 0U);
}

TEST(version_mask_zero_stops_the_chip_rolling)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeUartReady(driver);
    (void)collectRegisterWrites();

    // A pool that grants no version rolling must leave the chip NOT rolling:
    // validateNonce ignores version_bits and submitShare omits the 6th param
    // when the mask is 0, so a still-rolling chip would fail every nonce.
    // 0x90000000 is enable-set with no rollable bits, which is what that needs.
    ASSERT_EQ(driver.setVersionMask(0U), ESP_OK);
    ASSERT_EQ(countWrites(collectRegisterWrites(), Reg::VERSION_MASK, 0x90000000U), 1U);
}

TEST(version_mask_bip320_enables_full_rolling)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeUartReady(driver);
    (void)collectRegisterWrites();

    ASSERT_EQ(driver.setVersionMask(0x1FFFE000U), ESP_OK);
    ASSERT_EQ(countWrites(collectRegisterWrites(), Reg::VERSION_MASK, 0x9000FFFFU), 1U);
}

TEST(version_roll_freq_clears_the_measured_duty_knee)
{
    // Register 0x10 is a duty cycle: duty = min(1, reg / 2672). Both the shipped value and the
    // init-mask variant must sit above the knee or the chip idles a proportional share of the time.
    ASSERT_EQ(PMAsic::BM1373Driver::kVersionRollDutyKnee, 2672U);
    ASSERT_TRUE(PMAsic::BM1373Driver::kVersionRollFreqValue >
                PMAsic::BM1373Driver::kVersionRollDutyKnee);
    ASSERT_TRUE(0x1EB5U > PMAsic::BM1373Driver::kVersionRollDutyKnee);
}

TEST(chip_model_reports_bm1373)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    ASSERT_EQ(std::strcmp(driver.getChipModel(), "BM1373"), 0);
}

// ===================================================================
// Init sequence
// ===================================================================

TEST(send_init_sequence_primes_version_mask_with_enable_bit_clear)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeUartReady(driver);

    ASSERT_EQ(driver.sendInitSequence(), ESP_OK);

    const auto writes = collectRegisterWrites();
    // Four priming writes, all with the 0x80 control byte (enable bit clear).
    ASSERT_EQ(writes.size(), 4U);
    ASSERT_EQ(countWrites(writes, Reg::VERSION_MASK, 0x8000FFFFU), 4U);
    // The BM1370 priming value must never appear here.
    ASSERT_EQ(countWrites(writes, Reg::VERSION_MASK, 0x9000FFFFU), 0U);
}

TEST(enumerate_chips_assigns_addresses_at_fixed_interval_16)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig(4));
    primeUartReady(driver);

    runEnumeration(driver, 4);

    // Interval is fixed at 16 regardless of chip count; BM1370 would use 64.
    ASSERT_EQ(driver.address_interval_, 16U);

    const auto addrs = collectAssignedAddresses();
    ASSERT_EQ(addrs.size(), 4U);
    ASSERT_EQ(addrs[0], 0U);
    ASSERT_EQ(addrs[1], 16U);
    ASSERT_EQ(addrs[2], 32U);
    ASSERT_EQ(addrs[3], 48U);
}

TEST(enumerate_chips_uses_ff_misc_control)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeUartReady(driver);

    runEnumeration(driver, 1);

    const auto writes = collectRegisterWrites();
    // Broadcast + one per-chip write, both 0xFF00C100.
    ASSERT_EQ(countWrites(writes, Reg::MISC_CONTROL, 0xFF00C100U), 2U);
    // BM1370's 0xF000C100 must never be written.
    ASSERT_EQ(countWrites(writes, Reg::MISC_CONTROL, 0xF000C100U), 0U);
}

TEST(enumerate_chips_omits_bm1370_only_writes)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig(2));
    primeUartReady(driver);

    runEnumeration(driver, 2);

    const auto writes = collectRegisterWrites();

    // CORE_REGISTER 0x80008B00 is dropped globally and per-chip.
    ASSERT_EQ(countWrites(writes, Reg::CORE_REGISTER, 0x80008B00U), 0U);
    // The trailing CORE_REGISTER 0x80008DEE write is dropped.
    ASSERT_EQ(countWrites(writes, Reg::CORE_REGISTER, 0x80008DEEU), 0U);
    // REG_B9 (0xB9) is not part of the BM1373 sequence at all.
    ASSERT_EQ(countWritesToReg(writes, 0xB9U), 0U);

    // What remains: one broadcast 0x8000800C plus two per-chip writes each.
    ASSERT_EQ(countWrites(writes, Reg::CORE_REGISTER, 0x8000800CU), 3U);
    ASSERT_EQ(countWrites(writes, Reg::CORE_REGISTER, 0x800082AAU), 2U);

    // Registers that are unchanged from BM1370 are still present.
    ASSERT_EQ(countWrites(writes, Reg::REG_A8, 0x00070000U), 1U);
    // Fast reset carries the 0xF0 top byte, and the last chip of the voltage
    // domain gets the stronger drive strength. Without them the chip
    // sometimes boots into a degraded state.
    ASSERT_EQ(countWrites(writes, Reg::REG_A8, 0x000701F0U), 0U);
    ASSERT_EQ(countWrites(writes, Reg::REG_A8, 0xF00701F0U), 2U);
    ASSERT_EQ(countWrites(writes, Reg::IO_DRIVER_STRENGTH, 0x00011111U), 1U);
    ASSERT_EQ(countWrites(writes, Reg::IO_DRIVER_STRENGTH, 0x0001F111U), 1U);
    ASSERT_EQ(countWrites(writes, Reg::REG_68, 0x5AA55AA5U), 1U);
    ASSERT_EQ(countWrites(writes, Reg::ANALOG_MUX, 0x00000002U), 1U);
}

TEST(enumerate_chips_keeps_version_rolling_disabled)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeUartReady(driver);

    runEnumeration(driver, 1);

    const auto writes = collectRegisterWrites();
    // Enumeration re-primes once, still with the enable bit clear.
    ASSERT_EQ(countWrites(writes, Reg::VERSION_MASK, 0x8000FFFFU), 1U);
    ASSERT_EQ(countWrites(writes, Reg::VERSION_MASK, 0x9000FFFFU), 0U);
}

TEST(auto_detect_ignores_bm1370_chip_id)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig(2));
    primeUartReady(driver);

    // A BM1370 on the chain must not be counted as a BM1373.
    test_stubs::uart::queueReadResult(11, makeChipIdResponse(0x1370U));
    test_stubs::uart::queueReadResult(11, makeChipIdResponse(Proto::EXPECTED_CHIP_ID));

    ASSERT_EQ(driver.autoDetectChipCount(), 1U);
}

TEST(enumerate_chips_fails_when_no_chips_respond)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeUartReady(driver);

    // No queued responses => every probe times out.
    ASSERT_EQ(driver.enumerateChips(), ESP_ERR_NOT_FOUND);
    ASSERT_EQ(driver.detected_chip_count_, 0U);
}

// ===================================================================
// Difficulty / version rolling
// ===================================================================

TEST(set_difficulty_mask_matches_shared_bm13xx_encoding)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeUartReady(driver);

    ASSERT_EQ(driver.setDifficultyMask(512U), ESP_OK);
    ASSERT_EQ(driver.ticket_difficulty_, 512U);

    const auto writes = collectRegisterWrites();
    ASSERT_EQ(writes.size(), 1U);
    ASSERT_EQ(writes[0].reg, Reg::TICKET_MASK);
    // Guards against an accidental fork of the shared encoding.
    ASSERT_EQ(writes[0].value, PMAsic::BM1370Algo::encodeTicketMaskRegister(512U));
    ASSERT_EQ(writes[0].value, 0x000080FFU);
}

TEST(set_version_mask_sets_enable_bit)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeUartReady(driver);

    ASSERT_EQ(driver.setVersionMask(0x1FFFE000U), ESP_OK);

    const auto writes = collectRegisterWrites();
    ASSERT_EQ(writes.size(), 1U);
    ASSERT_EQ(writes[0].reg, Reg::VERSION_MASK);
    ASSERT_EQ(writes[0].value, 0x9000FFFFU);
    ASSERT_EQ(writes[0].value, PMAsic::BM1370Algo::encodeVersionMaskRegister(0x1FFFE000U));
}

TEST(prime_version_mask_clears_enable_bit)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeUartReady(driver);

    ASSERT_EQ(driver.primeVersionMask(), ESP_OK);

    const auto writes = collectRegisterWrites();
    ASSERT_EQ(writes.size(), 1U);
    ASSERT_EQ(writes[0].reg, Reg::VERSION_MASK);
    ASSERT_EQ(writes[0].value, 0x8000FFFFU);
    // Same low 16 bits as the enabled form, only the control byte differs.
    ASSERT_EQ(writes[0].value & 0xFFFFU,
              PMAsic::BM1370Algo::encodeVersionMaskRegister(0x1FFFE000U) & 0xFFFFU);
}

// ===================================================================
// Work submission and result parsing
// ===================================================================

TEST(submit_work_builds_job_payload_and_crc16)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeUartReady(driver);
    driver.status_ = PMAsic::AsicStatus::MINING;

    PMAsic::MiningWork work = {};
    work.version = 0x11223344U;
    work.nbits = 0x1D00FFFFU;
    work.ntime = 0x55667788U;
    for (uint8_t i = 0; i < 32; i++)
    {
        work.merkle_root[i] = i;
        work.prevhash[i] = static_cast<uint8_t>(0xA0U + i);
    }

    ASSERT_EQ(driver.submitWork(&work), ESP_OK);
    ASSERT_EQ(test_stubs::uart::state().writes.size(), 1U);

    const auto &tx = test_stubs::uart::state().writes[0].data;
    ASSERT_EQ(tx.size(), 88U);
    ASSERT_EQ(tx[2], static_cast<uint8_t>(Proto::TYPE_JOB | Proto::GROUP_SINGLE | Proto::CMD_WRITE));
    ASSERT_EQ(tx[3], 86U); // 82-byte payload + 4

    ASSERT_EQ(tx[4], 0U);    // job_id
    ASSERT_EQ(tx[5], 0x01U); // num_midstates

    // nbits and ntime are copied in native little-endian
    ASSERT_EQ(tx[10], 0xFFU);
    ASSERT_EQ(tx[11], 0xFFU);
    ASSERT_EQ(tx[12], 0x00U);
    ASSERT_EQ(tx[13], 0x1DU);
    ASSERT_EQ(tx[14], 0x88U);
    ASSERT_EQ(tx[15], 0x77U);
    ASSERT_EQ(tx[16], 0x66U);
    ASSERT_EQ(tx[17], 0x55U);

    // Merkle root and prevhash are reversed by 32-bit word order.
    ASSERT_EQ(tx[18], 28U);
    ASSERT_EQ(tx[19], 29U);
    ASSERT_EQ(tx[20], 30U);
    ASSERT_EQ(tx[21], 31U);
    ASSERT_EQ(tx[50], 0xBCU);
    ASSERT_EQ(tx[51], 0xBDU);
    ASSERT_EQ(tx[52], 0xBEU);
    ASSERT_EQ(tx[53], 0xBFU);

    // Version copy (little-endian)
    ASSERT_EQ(tx[82], 0x44U);
    ASSERT_EQ(tx[83], 0x33U);
    ASSERT_EQ(tx[84], 0x22U);
    ASSERT_EQ(tx[85], 0x11U);

    const uint16_t expected_crc = PMAsic::BM1373Driver::crc16(tx.data() + 2, 84);
    ASSERT_EQ(tx[86], static_cast<uint8_t>((expected_crc >> 8) & 0xFFU));
    ASSERT_EQ(tx[87], static_cast<uint8_t>(expected_crc & 0xFFU));

    // Job IDs step by 24 mod 128.
    ASSERT_EQ(driver.next_job_id_, 24U);
}

TEST(poll_results_parses_job_response_fields)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeUartReady(driver);
    driver.status_ = PMAsic::AsicStatus::MINING;
    driver.address_interval_ = PMAsic::BM1373Driver::kAddressInterval;
    driver.detected_chip_count_ = 4;
    driver.job_contexts_[24].valid = true;
    driver.job_contexts_[24].job_id = 0xAABBCCDDU;
    std::strncpy(driver.job_contexts_[24].job_id_str, "pool-job-1234",
                 sizeof(driver.job_contexts_[24].job_id_str) - 1);
    driver.job_contexts_[24].job_id_str[sizeof(driver.job_contexts_[24].job_id_str) - 1] = '\0';
    driver.job_contexts_[24].ntime = 0x55667788U;
    driver.job_contexts_[24].extranonce2_len = 4;
    driver.job_contexts_[24].extranonce2[0] = 0x10;
    driver.job_contexts_[24].extranonce2[3] = 0x40;
    test_stubs::timer::setTimeUs(12345000);

    std::vector<uint8_t> resp(11, 0);
    resp[0] = Proto::RESP_PREAMBLE_HI;
    resp[1] = Proto::RESP_PREAMBLE_LO;
    resp[2] = 0x11;
    resp[3] = 0x22;
    resp[4] = 0x33;
    resp[5] = 0x44;
    resp[6] = 0x00;
    // Top nibble carries encoded job-id bits, low nibble the small-core ID.
    resp[7] = 0x31U; // decodes to job_id=24, small_core=1
    resp[8] = 0x12;
    resp[9] = 0x34;
    finalizeResponseFlags(resp, true);
    test_stubs::uart::queueReadResult(11, resp);

    PMAsic::MiningResult result = {};
    ASSERT_EQ(driver.pollResults(&result, 100), ESP_OK);
    // Nonce is returned in wire byte order for the share-submit path.
    ASSERT_EQ(result.nonce, 0x44332211U);
    ASSERT_EQ(result.job_id, 0xAABBCCDDU);
    ASSERT_EQ(std::strcmp(result.job_id_str, "pool-job-1234"), 0);
    ASSERT_EQ(result.ntime, 0x55667788U);
    ASSERT_EQ(result.extranonce2_len, 4U);
    ASSERT_EQ(result.extranonce2[0], 0x10U);
    ASSERT_EQ(result.extranonce2[3], 0x40U);
    ASSERT_EQ(result.version_bits, 0x1234U);
    ASSERT_TRUE(result.difficulty >= 1U);
    ASSERT_EQ(result.timestamp_ms, 12345U);
    ASSERT_EQ(driver.valid_nonces_, 1U);
}

TEST(poll_results_decodes_chip_index_at_interval_16)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig(4));
    primeUartReady(driver);
    driver.status_ = PMAsic::AsicStatus::MINING;
    driver.address_interval_ = PMAsic::BM1373Driver::kAddressInterval;
    driver.detected_chip_count_ = 4;

    // Chip address is stamped into nonce bits [24:17] of the big-endian nonce.
    // Address 32 (chip index 2 at interval 16) => addr_field 32 => 32/16 = 2.
    const uint32_t nonce_be = (static_cast<uint32_t>(32U) << 17) | 0x55U;
    const uint32_t nonce_wire = __builtin_bswap32(nonce_be);

    std::vector<uint8_t> resp(11, 0);
    resp[0] = Proto::RESP_PREAMBLE_HI;
    resp[1] = Proto::RESP_PREAMBLE_LO;
    std::memcpy(resp.data() + 2, &nonce_wire, 4);
    resp[6] = 0x00;
    resp[7] = 0x00;
    resp[8] = 0x00;
    resp[9] = 0x01; // non-zero padding keeps this classified as a job response
    finalizeResponseFlags(resp, true);
    test_stubs::uart::queueReadResult(11, resp);

    PMAsic::MiningResult result = {};
    ASSERT_EQ(driver.pollResults(&result, 100), ESP_OK);
    ASSERT_EQ(result.chip_id, 2U);
}

TEST(poll_results_returns_timeout_for_register_response)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeUartReady(driver);
    driver.status_ = PMAsic::AsicStatus::MINING;

    std::vector<uint8_t> resp = makeChipIdResponse();
    finalizeResponseFlags(resp, false);
    test_stubs::uart::queueReadResult(11, resp);

    PMAsic::MiningResult result = {};
    ASSERT_EQ(driver.pollResults(&result, 0), ESP_ERR_TIMEOUT);
}

TEST(receive_frame_reassembles_fragmented_uart_reads)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeUartReady(driver);

    std::vector<uint8_t> resp = makeChipIdResponse();
    std::vector<uint8_t> first(resp.begin(), resp.begin() + 5);
    std::vector<uint8_t> second(resp.begin() + 5, resp.end());
    test_stubs::uart::queueReadResult(5, first);
    test_stubs::uart::queueReadResult(6, second);

    PMAsic::BM1373AsicResult out = {};
    ASSERT_EQ(driver.receiveFrame(&out, 100), ESP_OK);
    ASSERT_EQ(out.cmd.register_address, Reg::CHIP_ID);
}

TEST(receive_frame_rejects_incomplete_fragmented_response)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeUartReady(driver);

    std::vector<uint8_t> resp = makeChipIdResponse();
    std::vector<uint8_t> first(resp.begin(), resp.begin() + 5);
    test_stubs::uart::queueReadResult(5, first);
    // Second read returns nothing => incomplete frame.

    PMAsic::BM1373AsicResult out = {};
    ASSERT_EQ(driver.receiveFrame(&out, 100), ESP_ERR_INVALID_RESPONSE);
    ASSERT_TRUE(driver.hardware_errors_ > 0U);
}

// ===================================================================
// Frequency, baud, statistics
// ===================================================================

TEST(set_frequency_validates_range_and_state)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeUartReady(driver);

    ASSERT_EQ(driver.setFrequency(10U), ESP_ERR_INVALID_ARG);
    ASSERT_EQ(driver.setFrequency(5000U), ESP_ERR_INVALID_ARG);
    // In range but driver is UNINITIALIZED.
    ASSERT_EQ(driver.setFrequency(485U), ESP_ERR_INVALID_STATE);
}

TEST(apply_pll_frequency_reuses_shared_pll_encoding)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeUartReady(driver);

    uint32_t programmed = 0;
    ASSERT_EQ(driver.applyPllFrequency(485.0f, &programmed), ESP_OK);

    const auto writes = collectRegisterWrites();
    ASSERT_EQ(writes.size(), 1U);
    ASSERT_EQ(writes[0].reg, Reg::PLL_PARAM);
    ASSERT_EQ(writes[0].value, PMAsic::BM1370Algo::computePllConfig(485.0f).register_value);
    ASSERT_EQ(programmed, 485U);
}

TEST(upgrade_baud_rate_writes_fast_uart_and_verifies_comm)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeUartReady(driver);

    std::vector<uint8_t> resp = makeChipIdResponse();
    finalizeResponseFlags(resp, false);
    test_stubs::uart::queueReadResult(11, resp);

    ASSERT_EQ(driver.upgradeBaudRate(1000000U), ESP_OK);

    const auto writes = collectRegisterWrites();
    ASSERT_EQ(countWrites(writes, Reg::FAST_UART_CONFIG,
                          PMAsic::BM1370Algo::fastUartRegisterValue()),
              1U);
    ASSERT_EQ(driver.uart_bus_->getBaudRate(), 1000000U);

    // BM1373 needs a long settle after the FAST_UART_CONFIG write.
    ASSERT_TRUE(PMAsic::BM1373Driver::BAUD_SETTLE_MS >= 500U);
}

TEST(upgrade_baud_rate_reverts_on_verification_failure)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeUartReady(driver);

    // No response queued => the post-switch chip-ID read times out.
    ASSERT_EQ(driver.upgradeBaudRate(1000000U), ESP_ERR_INVALID_RESPONSE);
    ASSERT_EQ(driver.uart_bus_->getBaudRate(), 115200U);
}

TEST(upgrade_baud_rate_is_noop_when_not_faster)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeUartReady(driver);

    ASSERT_EQ(driver.upgradeBaudRate(115200U), ESP_OK);
    ASSERT_EQ(test_stubs::uart::state().writes.size(), 0U);
}

/// Drive a full counter sample pair through logDiagnostics -> pollResults.
/// `window_ms` is the gap between the two samples.
static void feedCounterPair(PMAsic::BM1373Driver &driver, uint32_t first, uint32_t second,
                            uint64_t first_ms, uint64_t second_ms)
{
    PMAsic::MiningResult dummy = {};
    test_stubs::timer::setTimeUs(first_ms * 1000ULL);
    test_stubs::uart::queueReadResult(
        11, makeCommandResponse(first, 0x00U, Reg::NONCE_TOTAL_COUNT));
    driver.logDiagnostics();
    (void)driver.pollResults(&dummy, 0);

    test_stubs::timer::setTimeUs(second_ms * 1000ULL);
    test_stubs::uart::queueReadResult(
        11, makeCommandResponse(second, 0x00U, Reg::NONCE_TOTAL_COUNT));
    driver.logDiagnostics();
    (void)driver.pollResults(&dummy, 0);
}

static void primeMiningDriver(PMAsic::BM1373Driver &driver)
{
    primeUartReady(driver);
    driver.status_ = PMAsic::AsicStatus::MINING;
    driver.running_ = true;
    driver.detected_chip_count_ = 1;
    driver.address_interval_ = 16;
    driver.current_frequency_mhz_ = 425U;
}

TEST(log_diagnostics_updates_hashrate_from_nonce_counter)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeMiningDriver(driver);

    // delta = 200 counts over 2 s -> 200 * 2^32 / 2 = 429496729600 H/s.
    feedCounterPair(driver, 100U, 300U, 1000U, 3000U);

    ASSERT_EQ(driver.getHashrate(), 429496729600ULL);
    ASSERT_EQ(driver.total_hashes_, 858993459200ULL);
    // Counter polling must not invent hardware errors: 0x4C is the domain-sum hash count on this
    // silicon, not an error count.
    ASSERT_EQ(driver.hardware_errors_, 0U);
}

TEST(counter_sample_within_min_window_is_ignored)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeMiningDriver(driver);

    // 50 ms apart: below kMinCounterWindowMs, so no sample is produced.
    feedCounterPair(driver, 100U, 300U, 1000U, 1050U);
    ASSERT_EQ(driver.getHashrate(), 0U);
    ASSERT_EQ(driver.total_hashes_, 0U);

    // The baseline must NOT have advanced to the truncated sample, so a later
    // read measures from the original 100 across the full 1000 ms window:
    // delta = 400 over 1 s -> 400 * 2^32 = 1717986918400 H/s.
    PMAsic::MiningResult dummy = {};
    test_stubs::timer::setTimeUs(2000000ULL);
    test_stubs::uart::queueReadResult(
        11, makeCommandResponse(500U, 0x00U, Reg::NONCE_TOTAL_COUNT));
    driver.logDiagnostics();
    (void)driver.pollResults(&dummy, 0);
    ASSERT_EQ(driver.getHashrate(), 1717986918400ULL);
}

TEST(counter_delta_above_plausible_ceiling_is_rejected)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeMiningDriver(driver);

    // A near-2^32 delta is the wrap/garbage signature that reported 402 TH/s
    // from register 0x8C on real silicon.
    feedCounterPair(driver, 100U, 0xF0000000U, 1000U, 3000U);
    ASSERT_EQ(driver.getHashrate(), 0U);
    ASSERT_EQ(driver.total_hashes_, 0U);

    // Rejection still re-baselines, so the NEXT good sample is correct:
    // delta = 200 over 2 s -> 429496729600 H/s.
    PMAsic::MiningResult dummy = {};
    test_stubs::timer::setTimeUs(5000000ULL);
    test_stubs::uart::queueReadResult(
        11, makeCommandResponse(0xF00000C8U, 0x00U, Reg::NONCE_TOTAL_COUNT));
    driver.logDiagnostics();
    (void)driver.pollResults(&dummy, 0);
    ASSERT_EQ(driver.getHashrate(), 429496729600ULL);
}

TEST(total_count_register_no_longer_drives_hashrate)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeMiningDriver(driver);

    // 0x8C is a fixed ~93.6 k/s time base on BM1373 silicon (the sum of the
    // DOMAIN_n counters), not a nonce counter. It must never reach the
    // hashrate estimate again.
    PMAsic::MiningResult dummy = {};
    test_stubs::timer::setTimeUs(1000000ULL);
    test_stubs::uart::queueReadResult(
        11, makeCommandResponse(1545973U, 0x00U, Reg::TOTAL_COUNT));
    (void)driver.pollResults(&dummy, 0);
    test_stubs::timer::setTimeUs(6000000ULL);
    test_stubs::uart::queueReadResult(
        11, makeCommandResponse(2014066U, 0x00U, Reg::TOTAL_COUNT));
    (void)driver.pollResults(&dummy, 0);

    ASSERT_EQ(driver.getHashrate(), 0U);
    ASSERT_EQ(driver.total_hashes_, 0U);
}

// ===================================================================
// Per-chip quality from host-validated nonce outcomes
// ===================================================================

// 0x4C counts in 0x8C's units (2^24 hashes/count), not 0x90's (2^32/nonce), so
// error_delta/total_delta would be off by 256x. Neither counter is polled while quality comes from
// nonce outcomes.
TEST(error_count_register_is_never_polled)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeMiningDriver(driver);

    test_stubs::uart::state().writes.clear();
    driver.logDiagnostics();

    ASSERT_EQ(countReadRequests(Reg::NONCE_TOTAL_COUNT), 1U);
    ASSERT_EQ(countReadRequests(Reg::ERROR_COUNT), 0U);
    ASSERT_EQ(countReadRequests(Reg::TOTAL_COUNT), 0U);
    ASSERT_EQ(countReadRequests(Reg::NONCE_OVERFLOW_COUNT), 0U);
    ASSERT_EQ(countReadRequests(Reg::ERROR_FLAG), 0U);
    ASSERT_EQ(countReadRequests(Reg::EXTERNAL_TEMP_SENSOR_READ), 0U);
    // Nothing is written either: 0x50 was tested for write-to-clear on real
    // silicon and ignored the write.
    ASSERT_EQ(countWritesToReg(collectRegisterWrites(), Reg::NONCE_OVERFLOW_COUNT), 0U);
}

// An unsolicited 0x4C response must not reach the statistics even if the chip
// or another firmware sends one.
TEST(error_count_register_response_is_ignored)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeMiningDriver(driver);

    PMAsic::MiningResult dummy = {};
    test_stubs::timer::setTimeUs(1000000ULL);
    test_stubs::uart::queueReadResult(11,
                                      makeCommandResponse(1545973U, 0x00U, Reg::ERROR_COUNT));
    ASSERT_EQ(driver.pollResults(&dummy, 0), ESP_ERR_TIMEOUT);
    test_stubs::timer::setTimeUs(6000000ULL);
    test_stubs::uart::queueReadResult(11,
                                      makeCommandResponse(2014066U, 0x00U, Reg::ERROR_COUNT));
    ASSERT_EQ(driver.pollResults(&dummy, 0), ESP_ERR_TIMEOUT);

    ASSERT_EQ(driver.hardware_errors_, 0U);
    ASSERT_TRUE(driver.getChipQuality(0) < 0.0f);
}

TEST(chip_quality_is_unavailable_below_minimum_samples)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeMiningDriver(driver);
    ASSERT_EQ(driver.setDifficultyMask(2048U), ESP_OK);

    // 15 clean nonces is one short of the reporting threshold.
    for (uint32_t i = 0; i < 15U; i++)
    {
        driver.recordNonceOutcome(0U, 4096U);
    }
    ASSERT_TRUE(driver.getChipQuality(0) < 0.0f);

    driver.recordNonceOutcome(0U, 4096U);
    ASSERT_TRUE(driver.getChipQuality(0) > 0.9999f);
}

TEST(chip_quality_tracks_nonce_outcome_ratio)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeMiningDriver(driver);
    ASSERT_EQ(driver.setDifficultyMask(2048U), ESP_OK);

    // 18 nonces clearing the ticket mask, 2 below it -> 0.9.
    for (uint32_t i = 0; i < 18U; i++)
    {
        driver.recordNonceOutcome(0U, 2048U);
    }
    driver.recordNonceOutcome(0U, 2047U);
    driver.recordNonceOutcome(0U, 0U);

    ASSERT_TRUE(std::fabs(driver.getChipQuality(0) - 0.9f) < 0.0001f);
    // A nonce below the mask the chip was told to filter on IS the hardware
    // error count now.
    ASSERT_EQ(driver.hardware_errors_, 2U);
    // Outcomes are attributed per chip, so an unreported chip stays unknown.
    ASSERT_TRUE(driver.getChipQuality(1) < 0.0f);
}

TEST(chip_quality_decays_old_outcomes)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeMiningDriver(driver);
    ASSERT_EQ(driver.setDifficultyMask(1024U), ESP_OK);

    // Fill past the decay threshold with failures, then recover: without decay
    // a chip that misbehaved once at boot would drag its quality down forever.
    for (uint32_t i = 0; i < 256U; i++)
    {
        driver.recordNonceOutcome(0U, 1U);
    }
    ASSERT_TRUE(driver.getChipQuality(0) < 0.0001f);

    for (uint32_t i = 0; i < 128U; i++)
    {
        driver.recordNonceOutcome(0U, 4096U);
    }
    ASSERT_TRUE(std::fabs(driver.getChipQuality(0) - 0.5f) < 0.0001f);
}

// Pools hand out difficulties that are not powers of two, and the ticket mask
// encoding floors to one. Comparing against the requested difficulty instead of
// the mask's real threshold would report every nonce in between as a hardware
// error - a chip mining perfectly at pool difficulty 3000 would read 0.000.
TEST(chip_quality_uses_the_effective_ticket_mask_threshold)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeMiningDriver(driver);

    ASSERT_EQ(driver.setDifficultyMask(3000U), ESP_OK);
    ASSERT_EQ(driver.ticket_difficulty_, 3000U);
    ASSERT_EQ(driver.ticket_filter_difficulty_, 2048U);

    for (uint32_t i = 0; i < 16U; i++)
    {
        driver.recordNonceOutcome(0U, 2048U); // clears the mask, below 3000
    }
    ASSERT_TRUE(driver.getChipQuality(0) > 0.9999f);
    ASSERT_EQ(driver.hardware_errors_, 0U);

    driver.recordNonceOutcome(0U, 2047U); // below the mask: a real error
    ASSERT_EQ(driver.hardware_errors_, 1U);
}

TEST(record_nonce_outcome_ignores_out_of_range_chip)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeMiningDriver(driver);

    // Must not write past the per-chip arrays when a driver reports a chip
    // index the host does not know about.
    driver.recordNonceOutcome(200U, 0U);
    ASSERT_EQ(driver.hardware_errors_, 0U);
}

TEST(power_sequence_requires_vr_before_init)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    ASSERT_TRUE(driver.getPowerSequence() == PMAsic::PowerSequence::VR_BEFORE_INIT);
}

TEST(get_hashrate_uses_counter_estimate)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());

    ASSERT_EQ(driver.getHashrate(), 0U);

    driver.running_ = true;
    driver.has_counter_baseline_ = true;
    driver.last_counter_sample_ms_ = 1000U;
    driver.estimated_hashrate_hps_ = 1234567U;
    ASSERT_EQ(driver.getHashrate(), 1234567U);
}

TEST(reset_clears_runtime_state)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeUartReady(driver);

    driver.detected_chip_count_ = 4;
    driver.address_interval_ = 16;
    driver.next_job_id_ = 48;
    driver.ticket_difficulty_ = 512;
    driver.valid_nonces_ = 9;
    driver.job_contexts_[0].valid = true;

    ASSERT_EQ(driver.reset(), ESP_OK);

    ASSERT_EQ(driver.detected_chip_count_, 0U);
    ASSERT_EQ(driver.address_interval_, 0U);
    ASSERT_EQ(driver.next_job_id_, 0U);
    ASSERT_EQ(driver.ticket_difficulty_, 1U);
    ASSERT_EQ(driver.valid_nonces_, 0U);
    ASSERT_TRUE(!driver.job_contexts_[0].valid);
}

// ===================================================================
// On-die temperature contract
// ===================================================================

// The BM1373 has no on-die temperature sensor: its die temperature is read by an external
// sensor wired to the TEMP_P/TEMP_N pins. The driver must therefore keep reporting the
// negative "no reading" sentinel rather than inventing a value. DeviceGateway relies on
// this to know when to fall back to the "asic" thermal zone.
TEST(chip_temperature_reports_no_on_die_sensor_sentinel)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig(2));
    primeUartReady(driver);
    runEnumeration(driver, 2);

    ASSERT_TRUE(driver.getChipTemperature(0) < 0.0f);
    ASSERT_TRUE(driver.getChipTemperature(1) < 0.0f);
    // Out-of-range index must also be negative, never a stale or garbage reading.
    ASSERT_TRUE(driver.getChipTemperature(9) < 0.0f);
}

TEST(temperature_cache_refresh_is_unsupported)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeUartReady(driver);

    // Not overridden, so the IAsicDriver default applies. MiningCoordinator treats
    // ESP_ERR_NOT_SUPPORTED as "no on-die sensor" and stays quiet about it.
    ASSERT_EQ(driver.readAndCacheTemperatures(), ESP_ERR_NOT_SUPPORTED);
}

TEST(statistics_report_zero_average_chip_temperature)
{
    TestEnv env;
    PMAsic::BM1373Driver driver(makeConfig());
    primeUartReady(driver);
    runEnumeration(driver, 1);

    PMAsic::AsicStats stats = {};
    ASSERT_EQ(driver.getStatistics(&stats), ESP_OK);
    ASSERT_TRUE(stats.avg_chip_temp == 0.0f);
}

// ===================================================================
// Registry integration
// ===================================================================

TEST(driver_is_registered_under_bm1373_platform)
{
    ASSERT_TRUE(PMAsic::AsicRegistry::instance().hasDriver("bm1373"));

    BoardConfig::AsicConfig cfg = makeConfig();
    PMAsic::IAsicDriver *driver = PMAsic::AsicRegistry::instance().createDriver("bm1373", cfg);
    ASSERT_TRUE(driver != nullptr);
    ASSERT_EQ(std::strcmp(driver->getChipModel(), "BM1373"), 0);
}

PM_HOST_TEST_MAIN()
