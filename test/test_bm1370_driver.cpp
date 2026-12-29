// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_bm1370_driver.cpp
 * @brief Host-based tests for BM1370 driver protocol and state behavior
 */

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "asic/bm1370/bm1370_driver.h"
#include "asic/bm1370/bm1370_algorithms.h"

#include "driver/uart.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host_test.h"
#include "fakes/uart_fixture.h"

using TestEnv = test_fixture::UartStubEnv;

namespace
{

BoardConfig::AsicConfig makeConfig()
{
    BoardConfig::AsicConfig cfg = {};
    cfg.platform = "bm1370";
    cfg.name = "asic0";
    cfg.uart_bus = "uart1";
    cfg.reset_pin = 5;
    cfg.chip_count = 1;
    cfg.default_frequency = 485;
    cfg.default_voltage = 1200;
    cfg.small_core_count = 2040; // real BM1370 figure; the ceiling depends on it
    cfg.min_frequency = 50;
    cfg.max_frequency = 1000;
    cfg.min_voltage = 800;
    cfg.max_voltage = 1400;
    cfg.startup_baud = 115200;
    cfg.work_baud = 1000000;
    return cfg;
}

void primeUartReady(PMAsic::BM1370Driver &driver)
{
    PMHAL::UartBusConfig bus_cfg = {};
    bus_cfg.tx_pin = 17;
    bus_cfg.rx_pin = 18;
    bus_cfg.baud_rate = 115200;
    bus_cfg.port = UART_NUM_1;
    PMHAL::UartBus *bus = PMHAL::UartBus::create("uart1", bus_cfg);
    ASSERT_TRUE(bus != nullptr);
    driver.uart_bus_ = bus;
}

std::vector<uint8_t> makeCommandResponse(uint32_t register_value_host, uint8_t asic_address,
                                         uint8_t register_address)
{
    // readRegister* performs bswap32(resp.cmd.value). To obtain the desired
    // host-side value, emit register bytes in big-endian order.
    std::vector<uint8_t> resp(11, 0);
    resp[0] = PMAsic::BM1370Proto::RESP_PREAMBLE_HI;
    resp[1] = PMAsic::BM1370Proto::RESP_PREAMBLE_LO;
    resp[2] = static_cast<uint8_t>((register_value_host >> 24) & 0xFFU);
    resp[3] = static_cast<uint8_t>((register_value_host >> 16) & 0xFFU);
    resp[4] = static_cast<uint8_t>((register_value_host >> 8) & 0xFFU);
    resp[5] = static_cast<uint8_t>(register_value_host & 0xFFU);
    resp[6] = asic_address;
    resp[7] = register_address;
    // Fill checksum bits in resp[10].
    for (uint8_t crc = 0; crc < 32U; crc++)
    {
        resp[10] = crc;
        if (PMAsic::BM1370Driver::crc5(resp.data() + 2, 9) == 0U)
        {
            break;
        }
    }
    return resp;
}

std::vector<uint8_t> makeRegisterResponse(uint32_t register_value_host)
{
    return makeCommandResponse(register_value_host, 0x00U, 0x00U);
}

void finalizeResponseFlags(std::vector<uint8_t> &resp, bool is_job)
{
    uint8_t base = is_job ? 0x80U : 0x00U;
    for (uint8_t crc = 0; crc < 32U; crc++)
    {
        resp[10] = static_cast<uint8_t>(base | crc);
        if (PMAsic::BM1370Driver::crc5(resp.data() + 2, 9) == 0U)
        {
            return;
        }
    }
}

} // namespace

TEST(send_frame_rejects_oversized_payload)
{
    TestEnv env;
    PMAsic::BM1370Driver driver(makeConfig());
    primeUartReady(driver);

    uint8_t payload[252] = {};
    const uint8_t header = PMAsic::BM1370Proto::TYPE_CMD | PMAsic::BM1370Proto::GROUP_ALL |
                           PMAsic::BM1370Proto::CMD_WRITE;
    ASSERT_EQ(driver.sendFrame(header, payload, sizeof(payload)), ESP_ERR_INVALID_SIZE);
    ASSERT_EQ(test_stubs::uart::state().writes.size(), 0U);
}

TEST(write_register_all_formats_command_frame_with_crc5)
{
    TestEnv env;
    PMAsic::BM1370Driver driver(makeConfig());
    primeUartReady(driver);

    ASSERT_EQ(driver.writeRegisterAll(PMAsic::BM1370Reg::TICKET_MASK, 0x000080FFU), ESP_OK);

    ASSERT_EQ(test_stubs::uart::state().writes.size(), 1U);
    const auto &tx = test_stubs::uart::state().writes[0].data;
    ASSERT_EQ(tx.size(), 11U);
    ASSERT_EQ(tx[0], PMAsic::BM1370Proto::PREAMBLE_HI);
    ASSERT_EQ(tx[1], PMAsic::BM1370Proto::PREAMBLE_LO);
    ASSERT_EQ(tx[2],
              static_cast<uint8_t>(PMAsic::BM1370Proto::TYPE_CMD | PMAsic::BM1370Proto::GROUP_ALL |
                                   PMAsic::BM1370Proto::CMD_WRITE));
    ASSERT_EQ(tx[3], 9U);
    ASSERT_EQ(tx[4], 0x00U);
    ASSERT_EQ(tx[5], PMAsic::BM1370Reg::TICKET_MASK);
    ASSERT_EQ(tx[6], 0x00U);
    ASSERT_EQ(tx[7], 0x00U);
    ASSERT_EQ(tx[8], 0x80U);
    ASSERT_EQ(tx[9], 0xFFU);

    const uint8_t expected_crc = PMAsic::BM1370Driver::crc5(tx.data() + 2, 8);
    ASSERT_EQ(tx[10], expected_crc);
}

TEST(set_difficulty_mask_writes_encoded_ticket_mask)
{
    TestEnv env;
    PMAsic::BM1370Driver driver(makeConfig());
    primeUartReady(driver);

    ASSERT_EQ(driver.setDifficultyMask(512), ESP_OK);
    ASSERT_EQ(test_stubs::uart::state().writes.size(), 1U);

    const auto &tx = test_stubs::uart::state().writes[0].data;
    const uint32_t wire_val = (static_cast<uint32_t>(tx[6]) << 24) |
                              (static_cast<uint32_t>(tx[7]) << 16) |
                              (static_cast<uint32_t>(tx[8]) << 8) | static_cast<uint32_t>(tx[9]);
    ASSERT_EQ(tx[5], PMAsic::BM1370Reg::TICKET_MASK);
    ASSERT_EQ(wire_val, PMAsic::BM1370Algo::encodeTicketMaskRegister(512));
}

TEST(set_version_mask_writes_encoded_register_value)
{
    TestEnv env;
    PMAsic::BM1370Driver driver(makeConfig());
    primeUartReady(driver);

    ASSERT_EQ(driver.setVersionMask(0x1FFFE000U), ESP_OK);
    ASSERT_EQ(test_stubs::uart::state().writes.size(), 1U);

    const auto &tx = test_stubs::uart::state().writes[0].data;
    const uint32_t wire_val = (static_cast<uint32_t>(tx[6]) << 24) |
                              (static_cast<uint32_t>(tx[7]) << 16) |
                              (static_cast<uint32_t>(tx[8]) << 8) | static_cast<uint32_t>(tx[9]);
    ASSERT_EQ(tx[5], PMAsic::BM1370Reg::VERSION_MASK);
    ASSERT_EQ(wire_val, PMAsic::BM1370Algo::encodeVersionMaskRegister(0x1FFFE000U));
}

TEST(submit_work_builds_job_payload_and_crc16)
{
    TestEnv env;
    PMAsic::BM1370Driver driver(makeConfig());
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
    ASSERT_EQ(tx[2], static_cast<uint8_t>(PMAsic::BM1370Proto::TYPE_JOB |
                                          PMAsic::BM1370Proto::GROUP_SINGLE |
                                          PMAsic::BM1370Proto::CMD_WRITE));
    ASSERT_EQ(tx[3], 86U);

    // job_id and num_midstates
    ASSERT_EQ(tx[4], 0U);
    ASSERT_EQ(tx[5], 0x01U);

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

    const uint16_t expected_crc = PMAsic::BM1370Driver::crc16(tx.data() + 2, 84);
    ASSERT_EQ(tx[86], static_cast<uint8_t>((expected_crc >> 8) & 0xFFU));
    ASSERT_EQ(tx[87], static_cast<uint8_t>(expected_crc & 0xFFU));
    ASSERT_EQ(driver.next_job_id_, 24U);
}

TEST(poll_results_parses_job_response_fields)
{
    TestEnv env;
    PMAsic::BM1370Driver driver(makeConfig());
    primeUartReady(driver);
    driver.status_ = PMAsic::AsicStatus::MINING;
    driver.address_interval_ = 16;
    driver.detected_chip_count_ = 8;
    driver.job_contexts_[24].valid = true;
    driver.job_contexts_[24].job_id = 0xAABBCCDDU;
    std::strncpy(driver.job_contexts_[24].job_id_str, "pool-job-1234",
                 sizeof(driver.job_contexts_[24].job_id_str) - 1);
    driver.job_contexts_[24].job_id_str[sizeof(driver.job_contexts_[24].job_id_str) - 1] = '\0';
    driver.job_contexts_[24].ntime = 0x55667788U;
    driver.job_contexts_[24].extranonce2_len = 4;
    driver.job_contexts_[24].extranonce2[0] = 0x10;
    driver.job_contexts_[24].extranonce2[1] = 0x20;
    driver.job_contexts_[24].extranonce2[2] = 0x30;
    driver.job_contexts_[24].extranonce2[3] = 0x40;
    test_stubs::timer::setTimeUs(12345000);

    std::vector<uint8_t> resp(11, 0);
    resp[0] = PMAsic::BM1370Proto::RESP_PREAMBLE_HI;
    resp[1] = PMAsic::BM1370Proto::RESP_PREAMBLE_LO;
    resp[2] = 0x11;
    resp[3] = 0x22;
    resp[4] = 0x33;
    resp[5] = 0x44;
    resp[6] = 0x00;
    // Response ID nibble encoding used by ESP-Miner path:
    // top nibble carries encoded job-id bits, low nibble small-core ID.
    resp[7] = 0x31U; // decodes to job_id=24, small_core=1
    resp[8] = 0x12;
    resp[9] = 0x34;
    finalizeResponseFlags(resp, true);
    test_stubs::uart::queueReadResult(11, resp);

    PMAsic::MiningResult result = {};
    ASSERT_EQ(driver.pollResults(&result, 100), ESP_OK);
    // Driver now returns nonce in wire byte order for share-submit path.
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

TEST(poll_results_returns_timeout_for_register_response)
{
    TestEnv env;
    PMAsic::BM1370Driver driver(makeConfig());
    primeUartReady(driver);
    driver.status_ = PMAsic::AsicStatus::MINING;

    std::vector<uint8_t> resp = makeRegisterResponse(0x13700000U);
    finalizeResponseFlags(resp, false);
    test_stubs::uart::queueReadResult(11, resp);

    PMAsic::MiningResult result = {};
    ASSERT_EQ(driver.pollResults(&result, 0), ESP_ERR_TIMEOUT);
}

TEST(poll_results_rejects_bad_crc_response)
{
    TestEnv env;
    PMAsic::BM1370Driver driver(makeConfig());
    primeUartReady(driver);
    driver.status_ = PMAsic::AsicStatus::MINING;

    std::vector<uint8_t> resp = makeRegisterResponse(0x13700000U);
    resp[10] ^= 0x01U; // Corrupt CRC bits
    test_stubs::uart::queueReadResult(11, resp);

    PMAsic::MiningResult result = {};
    ASSERT_EQ(driver.pollResults(&result, 0), ESP_ERR_TIMEOUT);
}

TEST(receive_frame_reassembles_fragmented_uart_reads)
{
    TestEnv env;
    PMAsic::BM1370Driver driver(makeConfig());
    primeUartReady(driver);

    std::vector<uint8_t> resp = makeRegisterResponse(0x13700000U);
    std::vector<uint8_t> first(resp.begin(), resp.begin() + 5);
    std::vector<uint8_t> second(resp.begin() + 5, resp.end());

    test_stubs::uart::queueReadResult(5, first);
    test_stubs::uart::queueReadResult(6, second);

    PMAsic::BM1370AsicResult parsed = {};
    ASSERT_EQ(driver.receiveFrame(&parsed, 100), ESP_OK);
    ASSERT_EQ(parsed.cmd.register_address, 0x00U);
    ASSERT_EQ(test_stubs::uart::state().read_requests.size(), 2U);
}

TEST(receive_frame_rejects_incomplete_fragmented_response)
{
    TestEnv env;
    PMAsic::BM1370Driver driver(makeConfig());
    primeUartReady(driver);

    std::vector<uint8_t> resp = makeRegisterResponse(0x13700000U);
    std::vector<uint8_t> first(resp.begin(), resp.begin() + 5);

    test_stubs::uart::queueReadResult(5, first);
    test_stubs::uart::queueReadResult(0, {});

    PMAsic::BM1370AsicResult parsed = {};
    ASSERT_EQ(driver.receiveFrame(&parsed, 100), ESP_ERR_INVALID_RESPONSE);
    ASSERT_EQ(test_stubs::uart::state().flush_inputs.size(), 1U);
}

TEST(send_bytes_timeout_when_mutex_take_fails)
{
    TestEnv env;
    PMAsic::BM1370Driver driver(makeConfig());
    primeUartReady(driver);
    test_stubs::semaphore::queueTakeResult(pdFALSE);

    const uint8_t data[2] = {0xAA, 0x55};
    ASSERT_EQ(driver.sendBytes(data, sizeof(data)), ESP_ERR_TIMEOUT);
}

TEST(send_bytes_fails_on_partial_uart_write)
{
    TestEnv env;
    PMAsic::BM1370Driver driver(makeConfig());
    primeUartReady(driver);
    test_stubs::uart::queueWriteResult(1);

    const uint8_t data[2] = {0xAA, 0x55};
    ASSERT_EQ(driver.sendBytes(data, sizeof(data)), ESP_FAIL);
}

TEST(set_frequency_validates_range_and_state)
{
    TestEnv env;
    PMAsic::BM1370Driver driver(makeConfig());
    ASSERT_EQ(driver.setFrequency(10), ESP_ERR_INVALID_ARG);
    ASSERT_EQ(driver.setFrequency(1100), ESP_ERR_INVALID_ARG);
    ASSERT_EQ(driver.setFrequency(100), ESP_ERR_INVALID_STATE);
}

TEST(get_hashrate_uses_counter_estimate)
{
    TestEnv env;
    PMAsic::BM1370Driver driver(makeConfig());
    driver.running_ = true;
    driver.has_counter_baseline_ = true;
    driver.last_counter_sample_ms_ = 1000;
    driver.estimated_hashrate_hps_ = 123456789ULL;

    ASSERT_EQ(driver.getHashrate(), 123456789ULL);
}

TEST(log_diagnostics_updates_hashrate_from_total_counter)
{
    TestEnv env;
    PMAsic::BM1370Driver driver(makeConfig());
    primeUartReady(driver);
    driver.status_ = PMAsic::AsicStatus::MINING;
    driver.running_ = true;
    driver.detected_chip_count_ = 1;
    driver.address_interval_ = 16;

    // First sample establishes baseline.
    test_stubs::timer::setTimeUs(1000000); // 1000 ms
    test_stubs::uart::queueReadResult(
        11, makeCommandResponse(100U, 0x00U, PMAsic::BM1370Reg::TOTAL_COUNT));
    test_stubs::uart::queueReadResult(
        11, makeCommandResponse(1U, 0x00U, PMAsic::BM1370Reg::ERROR_COUNT));
    driver.logDiagnostics();
    PMAsic::MiningResult dummy = {};
    ASSERT_EQ(driver.pollResults(&dummy, 0), ESP_ERR_TIMEOUT);
    ASSERT_EQ(driver.pollResults(&dummy, 0), ESP_ERR_TIMEOUT);

    // Second sample after 2 seconds: delta_total=200 -> 200 * 2^32 / 2 s.
    test_stubs::timer::setTimeUs(3000000); // 3000 ms
    test_stubs::uart::queueReadResult(
        11, makeCommandResponse(300U, 0x00U, PMAsic::BM1370Reg::TOTAL_COUNT));
    test_stubs::uart::queueReadResult(
        11, makeCommandResponse(2U, 0x00U, PMAsic::BM1370Reg::ERROR_COUNT));
    driver.logDiagnostics();
    ASSERT_EQ(driver.pollResults(&dummy, 0), ESP_ERR_TIMEOUT);
    ASSERT_EQ(driver.pollResults(&dummy, 0), ESP_ERR_TIMEOUT);

    ASSERT_EQ(driver.getHashrate(), 429496729600ULL);
    ASSERT_EQ(driver.hardware_errors_, 1U);
    ASSERT_EQ(driver.total_hashes_, 858993459200ULL);
}

TEST(log_diagnostics_keeps_requesting_later_registers_after_a_failed_send)
{
    TestEnv env;
    PMAsic::BM1370Driver driver(makeConfig());
    primeUartReady(driver);
    driver.status_ = PMAsic::AsicStatus::MINING;
    driver.running_ = true;
    driver.detected_chip_count_ = 1;

    // The first read request (ERROR_COUNT) goes out short; the other five must
    // still be sent, as on BM1373, or a single UART hiccup drops the whole set.
    test_stubs::uart::queueWriteResult(1);
    driver.logDiagnostics();

    static constexpr uint8_t K_EXPECTED[] = {
        PMAsic::BM1370Reg::ERROR_COUNT,    PMAsic::BM1370Reg::DOMAIN_0_COUNT,
        PMAsic::BM1370Reg::DOMAIN_1_COUNT, PMAsic::BM1370Reg::DOMAIN_2_COUNT,
        PMAsic::BM1370Reg::DOMAIN_3_COUNT, PMAsic::BM1370Reg::TOTAL_COUNT};
    const auto &writes = test_stubs::uart::state().writes;
    ASSERT_EQ(writes.size(), sizeof(K_EXPECTED));
    for (size_t i = 0U; i < sizeof(K_EXPECTED); i++)
    {
        ASSERT_EQ(writes[i].data.size(), 7U);
        ASSERT_EQ(writes[i].data[2],
                  static_cast<uint8_t>(PMAsic::BM1370Proto::TYPE_CMD |
                                       PMAsic::BM1370Proto::GROUP_ALL |
                                       PMAsic::BM1370Proto::CMD_READ));
        ASSERT_EQ(writes[i].data[5], K_EXPECTED[i]);
    }
}

TEST(get_chip_quality_returns_negative_when_unavailable)
{
    TestEnv env;
    PMAsic::BM1370Driver driver(makeConfig());
    driver.status_ = PMAsic::AsicStatus::MINING;
    driver.detected_chip_count_ = 1;

    ASSERT_TRUE(driver.getChipQuality(0) < 0.0f);
    ASSERT_TRUE(driver.getChipQuality(1) < 0.0f);
}

TEST(get_chip_quality_rejects_an_index_past_the_chip_table)
{
    TestEnv env;
    PMAsic::BM1370Driver driver(makeConfig());
    driver.status_ = PMAsic::AsicStatus::MINING;
    // A detected count above the table size must not let an index walk off the
    // end of chip_quality_ (BM1373 has the same kMaxChips bound).
    driver.detected_chip_count_ = 255U;

    ASSERT_TRUE(driver.getChipQuality(PMAsic::BM1370Driver::kMaxChips) < 0.0f);
    ASSERT_TRUE(driver.getChipQuality(254U) < 0.0f);
}

TEST(log_diagnostics_updates_chip_quality_from_error_vs_total_deltas)
{
    TestEnv env;
    PMAsic::BM1370Driver driver(makeConfig());
    primeUartReady(driver);
    driver.status_ = PMAsic::AsicStatus::MINING;
    driver.running_ = true;
    driver.detected_chip_count_ = 1;
    driver.address_interval_ = 16;

    // First sample establishes baseline for both counters.
    test_stubs::timer::setTimeUs(1000000); // 1000 ms
    test_stubs::uart::queueReadResult(
        11, makeCommandResponse(100U, 0x00U, PMAsic::BM1370Reg::TOTAL_COUNT));
    test_stubs::uart::queueReadResult(
        11, makeCommandResponse(10U, 0x00U, PMAsic::BM1370Reg::ERROR_COUNT));
    driver.logDiagnostics();
    PMAsic::MiningResult dummy = {};
    ASSERT_EQ(driver.pollResults(&dummy, 0), ESP_ERR_TIMEOUT);
    ASSERT_EQ(driver.pollResults(&dummy, 0), ESP_ERR_TIMEOUT);
    ASSERT_TRUE(driver.getChipQuality(0) < 0.0f);

    // Second sample: delta_total=200, delta_error=3 => quality = 1 - 3/200 = 0.985.
    test_stubs::timer::setTimeUs(3000000); // 3000 ms
    test_stubs::uart::queueReadResult(
        11, makeCommandResponse(300U, 0x00U, PMAsic::BM1370Reg::TOTAL_COUNT));
    test_stubs::uart::queueReadResult(
        11, makeCommandResponse(13U, 0x00U, PMAsic::BM1370Reg::ERROR_COUNT));
    driver.logDiagnostics();
    ASSERT_EQ(driver.pollResults(&dummy, 0), ESP_ERR_TIMEOUT);
    ASSERT_EQ(driver.pollResults(&dummy, 0), ESP_ERR_TIMEOUT);

    const float quality = driver.getChipQuality(0);
    ASSERT_TRUE(quality > 0.0f);
    ASSERT_TRUE(std::fabs(static_cast<double>(quality - 0.985f)) < 0.0001);
}

TEST(get_statistics_populates_runtime_fields)
{
    TestEnv env;
    PMAsic::BM1370Driver driver(makeConfig());
    driver.running_ = true;
    driver.has_counter_baseline_ = true;
    driver.last_counter_sample_ms_ = 1000;
    driver.estimated_hashrate_hps_ = 987654321ULL;
    driver.valid_nonces_ = 3;
    driver.total_hashes_ = 123456;
    driver.hardware_errors_ = 7;
    driver.start_time_ms_ = 1000;
    test_stubs::timer::setTimeUs(6000000); // 6000ms

    PMAsic::AsicStats stats = {};
    ASSERT_EQ(driver.getStatistics(&stats), ESP_OK);
    ASSERT_EQ(stats.total_hashes, 123456ULL);
    ASSERT_EQ(stats.valid_nonces, 3U);
    ASSERT_EQ(stats.hardware_errors, 7U);
    ASSERT_EQ(stats.uptime_sec, 5U);
    ASSERT_EQ(stats.hashrate, 987654321ULL);
}

TEST(upgrade_baud_rate_writes_fast_uart_and_verifies_comm)
{
    TestEnv env;
    PMAsic::BM1370Driver driver(makeConfig());
    primeUartReady(driver);

    // Verification read after baud switch returns valid chip ID.
    test_stubs::uart::queueReadResult(11, makeRegisterResponse(0x13700000U));

    ASSERT_EQ(driver.upgradeBaudRate(1000000), ESP_OK);
    ASSERT_TRUE(!test_stubs::uart::state().flushes.empty());
    ASSERT_EQ(test_stubs::uart::state().baud_updates.size(), 1U);
    ASSERT_EQ(test_stubs::uart::state().baud_updates[0].second, 1000000U);
}

TEST(upgrade_baud_rate_reverts_on_verification_failure)
{
    TestEnv env;
    PMAsic::BM1370Driver driver(makeConfig());
    primeUartReady(driver);

    // No response to chip-id read after baud update.
    test_stubs::uart::queueReadResult(0, {});

    ASSERT_EQ(driver.upgradeBaudRate(1000000), ESP_ERR_INVALID_RESPONSE);
    ASSERT_EQ(test_stubs::uart::state().baud_updates.size(), 2U);
    ASSERT_EQ(test_stubs::uart::state().baud_updates[0].second, 1000000U);
    ASSERT_EQ(test_stubs::uart::state().baud_updates[1].second, 115200U);
}

TEST(crc5_matches_known_command_frames)
{
    // Chip address read, chain inactive, and a register write, as they appear on the wire.
    const uint8_t read_address[] = {0x52, 0x05, 0x00, 0x00};
    const uint8_t chain_inactive[] = {0x53, 0x05, 0x00, 0x00};
    const uint8_t write_register[] = {0x51, 0x09, 0x00, 0x3C, 0x80, 0x00, 0x85, 0x40};
    ASSERT_EQ(PMAsic::BM1370Driver::crc5(read_address, sizeof(read_address)), 0x0A);
    ASSERT_EQ(PMAsic::BM1370Driver::crc5(chain_inactive, sizeof(chain_inactive)), 0x03);
    ASSERT_EQ(PMAsic::BM1370Driver::crc5(write_register, sizeof(write_register)), 0x0C);
}

// A queue stop waited out a whole PLL ramp (up to 120 steps of 100 ms) and then force-deleted the
// task in the middle of it.
TEST(pll_ramp_stops_between_steps_on_a_queue_stop_request)
{
    TestEnv env;
    PMAsic::BM1370Driver driver(makeConfig());
    primeUartReady(driver);
    driver.status_ = PMAsic::AsicStatus::IDLE;
    driver.pll_current_frequency_mhz_ = 400.0f;
    driver.current_frequency_mhz_ = 400U;

    std::atomic<bool> stop_requested{false};
    driver.bindStopRequest(&stop_requested);
    // The stop arrives while the first step settles.
    test_stubs::freertos::delayState().on_delay = [&stop_requested](TickType_t) {
        stop_requested.store(true);
    };
    ASSERT_EQ(driver.setFrequency(500U), ESP_ERR_INVALID_STATE);
    ASSERT_EQ(test_stubs::freertos::delayState().delays.size(), 1U); // one step of sixteen
    ASSERT_NEAR(driver.pll_current_frequency_mhz_, 406.25f, 0.01f);  // where the chip is
    ASSERT_TRUE(driver.getFrequency() < 500U);

    // Unbound (no queue task), the same ramp runs to the end.
    test_stubs::freertos::delayState().on_delay = nullptr;
    driver.bindStopRequest(nullptr);
    ASSERT_EQ(driver.setFrequency(500U), ESP_OK);
    ASSERT_NEAR(driver.pll_current_frequency_mhz_, 500.0f, 0.01f);
}

PM_HOST_TEST_MAIN()
