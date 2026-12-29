// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_a3197_driver.cpp
 * @brief Host-based tests for A3197 protocol behavior
 */

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "asic/a3197/a3197_driver.h"
#include "helpers/crypto/sha256d.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_timer.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"
#include "host_test.h"
#include "fakes/uart_fixture.h"

using TestEnv = test_fixture::UartStubEnv;
using test_fixture::createUartBus;

namespace
{

BoardConfig::AsicConfig makeConfig()
{
    BoardConfig::AsicConfig cfg = {};
    cfg.platform = "a3197";
    cfg.name = "asic_a3197";
    cfg.uart_bus = "uart1";
    cfg.reset_pin = GPIO_NUM_NC;
    cfg.mode_pin = GPIO_NUM_NC;
    cfg.chip_count = 1U;
    cfg.default_frequency = 99U;
    cfg.default_voltage = 300U;
    cfg.min_frequency = 99U;
    cfg.max_frequency = 600U;
    cfg.startup_baud = 115200U;
    cfg.work_baud = 4800000U;
    return cfg;
}

BoardConfig::A3197Params makeParams()
{
    BoardConfig::A3197Params params = {};
    params.instance_name = "asic_a3197";
    params.ss_th0 = 0x00AA2710U;
    params.ss_th1 = 0x00007FFFU;
    params.ss_th2 = 1300000U;
    params.ss_th3 = 8U;
    params.ss_th4 = 0U;
    params.spdlog_window_lsb = 114U;
    params.ss_ctrl = 0xFFFF0C2AU; // every group pinned to PLL1 (SmartSpeed off)
    params.core_mask_difficulty = 0U;
    return params;
}

void writeLe32(std::vector<uint8_t> *buf, size_t off, uint32_t value)
{
    (*buf)[off] = static_cast<uint8_t>(value & 0xFFU);
    (*buf)[off + 1U] = static_cast<uint8_t>((value >> 8U) & 0xFFU);
    (*buf)[off + 2U] = static_cast<uint8_t>((value >> 16U) & 0xFFU);
    (*buf)[off + 3U] = static_cast<uint8_t>((value >> 24U) & 0xFFU);
}

std::vector<uint8_t> makeReadResponseWords(uint16_t chip_id, uint32_t reg_addr,
                                           const std::vector<uint32_t> &words)
{
    const uint8_t word_count = static_cast<uint8_t>(words.size());
    std::vector<uint8_t> frame(10U + (static_cast<size_t>(word_count) * 5U), 0U);
    for (uint8_t i = 0U; i < 5U; i++)
    {
        frame[i] = 0x5AU;
    }
    frame[5] = static_cast<uint8_t>(chip_id & 0xFFU);
    frame[6] = static_cast<uint8_t>(((reg_addr & 0x3CU) << 2U) |
                                    ((PMAsic::A3197Proto::MODE_READ & 0x03U) << 2U) |
                                    ((chip_id >> 8U) & 0x03U));
    frame[7] = static_cast<uint8_t>((reg_addr >> 6U) & 0xFFU);
    frame[8] = word_count;
    frame[9] = PMAsic::A3197Driver::crc8Reverse(&frame[5], 4U);

    size_t off = 10U;
    for (uint8_t i = 0U; i < word_count; i++)
    {
        writeLe32(&frame, off, words[i]);
        frame[off + 4U] = PMAsic::A3197Driver::crc8Reverse(&frame[off], 4U);
        off += 5U;
    }
    return frame;
}

std::vector<uint8_t> makeInitResponse(uint32_t value)
{
    std::vector<uint8_t> frame(15U, 0U);
    for (uint8_t i = 0U; i < 5U; i++)
    {
        frame[i] = 0x5AU;
    }
    frame[5] = 0xFFU;
    frame[6] = 0xFFU;
    frame[7] = 0xFFU;
    frame[8] = 0xFFU;
    frame[9] = PMAsic::A3197Driver::crc8Reverse(&frame[5], 4U);
    writeLe32(&frame, 10U, value);
    frame[14] = PMAsic::A3197Driver::crc8Reverse(&frame[10], 4U);
    return frame;
}

uint32_t decodeLe32(const std::vector<uint8_t> &buf, size_t off)
{
    return static_cast<uint32_t>(buf[off]) | (static_cast<uint32_t>(buf[off + 1U]) << 8U) |
           (static_cast<uint32_t>(buf[off + 2U]) << 16U) |
           (static_cast<uint32_t>(buf[off + 3U]) << 24U);
}

bool sawRegisterWrite(uint32_t reg_addr, uint32_t value)
{
    const auto &writes = test_stubs::uart::state().writes;
    for (const auto &op : writes)
    {
        if (op.data.size() != 15U)
        {
            continue;
        }
        const uint8_t mode = static_cast<uint8_t>((op.data[6] >> 2U) & 0x03U);
        if (mode != PMAsic::A3197Proto::MODE_WRITE)
        {
            continue;
        }
        const uint32_t op_reg_addr = (static_cast<uint32_t>(op.data[7]) << 6U) |
                                     ((static_cast<uint32_t>(op.data[6]) & 0xF0U) >> 2U);
        const uint32_t op_value = decodeLe32(op.data, 10U);
        if ((op_reg_addr == reg_addr) && (op_value == value))
        {
            return true;
        }
    }
    return false;
}

bool sawRegisterRead(uint32_t reg_addr)
{
    const auto &writes = test_stubs::uart::state().writes;
    for (const auto &op : writes)
    {
        if (op.data.size() < 10U)
        {
            continue;
        }
        const uint8_t mode = static_cast<uint8_t>((op.data[6] >> 2U) & 0x03U);
        if (mode != PMAsic::A3197Proto::MODE_READ)
        {
            continue;
        }
        const uint32_t op_reg_addr = (static_cast<uint32_t>(op.data[7]) << 6U) |
                                     ((static_cast<uint32_t>(op.data[6]) & 0xF0U) >> 2U);
        if (op_reg_addr == reg_addr)
        {
            return true;
        }
    }
    return false;
}

void queueRegisterReadResponse(uint16_t chip_id, uint32_t reg_addr, uint32_t value)
{
    const std::vector<uint32_t> words = {value};
    const std::vector<uint8_t> response = makeReadResponseWords(chip_id, reg_addr, words);
    test_stubs::uart::queueReadResult(static_cast<int>(response.size()), response);
}

PMAsic::MiningWork makeWork()
{
    PMAsic::MiningWork work = {};
    work.version = 0x20000000U;
    work.job_id = 0xAABBCCDDU;
    work.ntime = 0x66554400U;
    work.nbits = 0x1705AE3AU;
    std::snprintf(work.job_id_str, sizeof(work.job_id_str), "job-test");
    for (uint8_t i = 0U; i < 32U; i++)
    {
        work.prevhash[i] = static_cast<uint8_t>(i);
        work.merkle_root[i] = static_cast<uint8_t>(0x80U + i);
        work.target[i] = static_cast<uint8_t>(i + 1U);
    }
    work.extranonce2_len = 4U;
    work.extranonce2[0] = 0x11U;
    work.extranonce2[1] = 0x22U;
    work.extranonce2[2] = 0x33U;
    work.extranonce2[3] = 0x44U;
    return work;
}

} // namespace

TEST(crc8_matches_source_truth_vector)
{
    const uint8_t bytes[4] = {0xFFU, 0x07U, 0x08U, 0x01U};
    ASSERT_EQ(PMAsic::A3197Driver::crc8Reverse(bytes, sizeof(bytes)), 0x6BU);
}

TEST(work_packet_matches_avalon_layout)
{
    const PMAsic::MiningWork work = makeWork();
    PMAsic::A3197Driver::A3197WorkPacket packet = {};

    ASSERT_TRUE(PMAsic::A3197Driver::buildWorkPacketFromWork(&work, 0x11223344U, &packet));

    ASSERT_EQ(packet.init, 0U);
    ASSERT_EQ(packet.data[0], 0x9C9D9E9FU);
    ASSERT_EQ(packet.data[1], 0x00445566U);
    ASSERT_EQ(packet.data[2], 0x3AAE0517U);
    ASSERT_EQ(packet.work[0], 0x98999A9BU);
    ASSERT_EQ(packet.work[14], 0x00010203U);
    ASSERT_EQ(packet.note[0], 0x44332211U);
    ASSERT_EQ(packet.note[1], 0xDDCCBBAAU);
    ASSERT_EQ(packet.note[2], 0U);
    ASSERT_EQ(packet.note[3], 0U);
}

// The merkle root rebuilt from the coinbase context (with the nonce2 token written into
// extranonce2) must be dSHA256(coinbase) folded over the branches, exactly as the pool computes it.
TEST(work_packet_rebuilds_the_merkle_root_from_the_coinbase_context)
{
    PMAsic::MiningWork work = makeWork();
    work.rebuild_context_valid = true;
    work.coinbase_prefix_len = 41U;
    work.coinbase_suffix_len = 67U;
    for (uint16_t i = 0U; i < work.coinbase_prefix_len; i++)
    {
        work.coinbase_prefix[i] = static_cast<uint8_t>(0x10U + i);
    }
    for (uint16_t i = 0U; i < work.coinbase_suffix_len; i++)
    {
        work.coinbase_suffix[i] = static_cast<uint8_t>(0xF0U - i);
    }
    work.merkle_branch_count = 2U;
    for (uint8_t i = 0U; i < 32U; i++)
    {
        work.merkle_branches[0][i] = static_cast<uint8_t>(0x40U + i);
        work.merkle_branches[1][i] = static_cast<uint8_t>(0xA0U ^ i);
    }
    const uint32_t token = 0x11223344U;

    // Independent computation: coinbase = prefix || en2 (token, LE, zero-padded) || suffix.
    PMAsic::MiningWork tokened = work;
    PMAsic::A3197Driver::applyNonce2TokenToWork(&tokened, token);
    std::vector<uint8_t> coinbase(work.coinbase_prefix, work.coinbase_prefix + work.coinbase_prefix_len);
    coinbase.insert(coinbase.end(), tokened.extranonce2, tokened.extranonce2 + tokened.extranonce2_len);
    coinbase.insert(coinbase.end(), work.coinbase_suffix, work.coinbase_suffix + work.coinbase_suffix_len);
    auto dsha = [](const uint8_t *data, size_t len, uint8_t out[32])
    {
        uint8_t first[32] = {};
        (void)mbedtls_sha256(data, len, first, 0);
        (void)mbedtls_sha256(first, sizeof(first), out, 0);
    };
    uint8_t root[32] = {};
    dsha(coinbase.data(), coinbase.size(), root);
    for (uint8_t b = 0U; b < work.merkle_branch_count; b++)
    {
        uint8_t concat[64] = {};
        std::memcpy(concat, root, 32U);
        std::memcpy(concat + 32U, work.merkle_branches[b], 32U);
        dsha(concat, sizeof(concat), root);
    }

    PMAsic::MiningWork reference = work;
    reference.rebuild_context_valid = false;
    std::memcpy(reference.merkle_root, root, sizeof(root));

    PMAsic::A3197Driver::A3197WorkPacket rebuilt = {};
    PMAsic::A3197Driver::A3197WorkPacket expected = {};
    ASSERT_TRUE(PMAsic::A3197Driver::buildWorkPacketFromWork(&work, token, &rebuilt));
    ASSERT_TRUE(PMAsic::A3197Driver::buildWorkPacketFromWork(&reference, token, &expected));
    for (size_t i = 0U; i < 15U; i++)
    {
        ASSERT_EQ(rebuilt.work[i], expected.work[i]);
    }
    for (size_t i = 0U; i < 3U; i++)
    {
        ASSERT_EQ(rebuilt.data[i], expected.data[i]);
    }
    // ... and the merkle root really is in the packet (not a constant).
    ASSERT_TRUE(rebuilt.work[0] != PMAsic::A3197Driver::A3197WorkPacket{}.work[0]);

    // A context that cannot be rebuilt is refused rather than hashed.
    work.coinbase_prefix_len = static_cast<uint16_t>(PMAsic::kWorkCoinbasePrefixMax + 1U);
    ASSERT_TRUE(!PMAsic::A3197Driver::buildWorkPacketFromWork(&work, token, &rebuilt));
}

TEST(nonce2_token_matches_avalon_le_submission_layout)
{
    PMAsic::MiningWork work = makeWork();
    work.extranonce2_len = 8U;
    work.extranonce2[0] = 0x00U;
    work.extranonce2[1] = 0x00U;
    work.extranonce2[2] = 0x00U;
    work.extranonce2[3] = 0x00U;
    work.extranonce2[4] = 0x00U;
    work.extranonce2[5] = 0x00U;
    work.extranonce2[6] = 0x00U;
    work.extranonce2[7] = 0x02U;

    ASSERT_EQ(PMAsic::A3197Driver::extractNonce2Token(&work), 2U);

    PMAsic::A3197Driver::applyNonce2TokenToWork(&work, 2U);
    ASSERT_EQ(work.extranonce2[0], 0x02U);
    ASSERT_EQ(work.extranonce2[1], 0x00U);
    ASSERT_EQ(work.extranonce2[2], 0x00U);
    ASSERT_EQ(work.extranonce2[3], 0x00U);
    ASSERT_EQ(work.extranonce2[4], 0x00U);
    ASSERT_EQ(work.extranonce2[5], 0x00U);
    ASSERT_EQ(work.extranonce2[6], 0x00U);
    ASSERT_EQ(work.extranonce2[7], 0x00U);
}

TEST(work_dispatch_capabilities_declare_the_reference_direct_model)
{
    PMAsic::A3197Driver driver(makeConfig(), makeParams());

    // These answers drive MiningCoordinator's work-dispatch model for the A3197
    // (S3), so each one is pinned here.
    ASSERT_TRUE(!driver.wantsHostWorkQueue());
    ASSERT_TRUE(!driver.wantsFlushOnJobChange());
    ASSERT_TRUE(!driver.wantsPeriodicVersionMaskRefresh());
    ASSERT_TRUE(!driver.supportsHitDifficultyAutotune());
    ASSERT_TRUE(!driver.wantsHostWorkRotation());
    ASSERT_EQ(driver.getResultPollPeriodMs(), PMAsic::A3197Driver::kResultPollPeriodMs);
}

TEST(version_lanes_match_avalon_bswapped_register_words)
{
    PMAsic::A3197Driver driver(makeConfig(), makeParams());

    driver.version_mask_ = 0x1FFFE000U;
    driver.prepareVersionLanes(0x20000000U);

    ASSERT_EQ(driver.active_version_lanes_[0], 0x00000020U);
    ASSERT_EQ(driver.active_version_lanes_[1], 0x00E0FF3FU);
    ASSERT_EQ(driver.active_version_lanes_[2], 0x00800020U);
    ASSERT_EQ(driver.active_version_lanes_[3], 0x00000120U);
    ASSERT_EQ(driver.active_version_lanes_[4], 0x00000220U);
}

TEST(a_nonce_keeps_the_version_the_chip_hashed_even_when_the_lanes_moved_on)
{
    PMAsic::A3197Driver driver(makeConfig(), makeParams());
    driver.version_mask_ = 0x1FFFE000U;
    driver.prepareVersionLanes(0x20000000U);

    // Nonce record: nonce at byte 16, version (as written to VERSIONn, byte-swapped) at 20.
    uint32_t words[7] = {};
    PMAsic::MiningResult result = {};

    // A current lane (bit 16) decodes as before.
    words[5] = PMAsic::A3197Driver::bswap32(0x20010000U);
    (void)driver.decodeNonceEntry(words, 16U, 0U, &result);
    ASSERT_EQ(result.version_bits, 0x0008U);

    // Bits 13-14 are in no current lane (the lanes changed while the nonce sat in the FIFO):
    // the share must carry the bits the chip hashed, not lane 0's.
    words[5] = PMAsic::A3197Driver::bswap32(0x20006000U);
    (void)driver.decodeNonceEntry(words, 16U, 0U, &result);
    ASSERT_EQ(result.version_bits, 0x0003U);
}

TEST(enumerate_accepts_init_response_chip_count)
{
    TestEnv env;
    PMHAL::UartBus *bus = createUartBus();
    ASSERT_TRUE(bus != nullptr);

    PMAsic::A3197Driver driver(makeConfig(), makeParams());
    driver.uart_bus_ = bus;

    test_stubs::uart::queueReadResult(15, makeInitResponse(1U));

    ASSERT_EQ(driver.enumerateChips(), ESP_OK);
    ASSERT_EQ(driver.detected_chip_count_, 1U);

    const auto &writes = test_stubs::uart::state().writes;
    ASSERT_TRUE(writes.size() >= 4U);
    ASSERT_EQ(writes[2].data.size(), 10U);
    ASSERT_EQ(writes[2].data[5], 0xFFU);
    ASSERT_EQ(writes[2].data[6], 0xFFU);
    ASSERT_EQ(writes[2].data[7], 0xFFU);
    ASSERT_EQ(writes[2].data[8], 0xFFU);
    ASSERT_EQ(writes[3].data.size(), 5U);
}

TEST(parse_nonce_maps_context)
{
    TestEnv env;
    PMHAL::UartBus *bus = createUartBus();
    ASSERT_TRUE(bus != nullptr);

    PMAsic::A3197Driver driver(makeConfig(), makeParams());
    driver.uart_bus_ = bus;
    driver.detected_chip_count_ = 4U;

    PMAsic::MiningWork work = makeWork();
    driver.storeWorkContext(&work, 0x11223344U, work.merkle_root);

    uint32_t words[7] = {};
    words[0] = PMAsic::A3197Driver::bswap32(0x11223344U);
    words[1] = PMAsic::A3197Driver::bswap32(work.job_id);
    words[2] = PMAsic::A3197Driver::bswap32(3U);
    words[4] = PMAsic::A3197Driver::bswap32(0xDEADBEEFU);
    words[5] = work.version;
    words[6] = 0x0000005AU;
    const std::vector<uint32_t> response_words(words, words + 7U);
    const std::vector<uint8_t> response =
        makeReadResponseWords(3U, PMAsic::A3197Reg::NONCEBUF_FIFO, response_words);
    test_stubs::uart::queueReadResult(32, std::vector<uint8_t>(response.begin(), response.begin() + 32));
    test_stubs::uart::queueReadResult(static_cast<int>(response.size() - 32U),
                                      std::vector<uint8_t>(response.begin() + 32, response.end()));

    PMAsic::MiningResult result1 = {};
    bool has_result1 = false;
    ASSERT_EQ(driver.pollChipForNonces(3U, &result1, &has_result1, 1U), ESP_OK);
    // The FIFO read asks for its 24 words in the command alone (10 bytes, as Canaan's reference
    // uart_write_fifo(NULL) does), not with 24 zero words appended.
    const auto &writes = test_stubs::uart::state().writes;
    ASSERT_TRUE(!writes.empty());
    ASSERT_EQ(writes.back().data.size(), 10U);
    ASSERT_EQ(writes.back().data[8], 24U);
    ASSERT_TRUE(has_result1);
    ASSERT_EQ(result1.nonce, 0xDEADBEEFU);
    ASSERT_EQ(result1.job_id, work.job_id);
    ASSERT_EQ(result1.ntime, work.ntime + 0x5AU);
    ASSERT_EQ(result1.chip_id, 3U);
    ASSERT_EQ(driver.valid_nonces_, 1U);
}

TEST(frame_header_decode_and_filter_match_the_wire_layout)
{
    using PMAsic::A3197Driver;
    const std::vector<uint32_t> words = {0x01020304U, 0x05060708U};
    std::vector<uint8_t> frame = makeReadResponseWords(0x2F2U, 0x3FC0U, words);

    ASSERT_EQ(A3197Driver::findFramePreamble(frame.data(), frame.size()), 0U);
    std::vector<uint8_t> shifted = {0x00U, 0x5AU, 0x11U};
    shifted.insert(shifted.end(), frame.begin(), frame.end());
    ASSERT_EQ(A3197Driver::findFramePreamble(shifted.data(), shifted.size()), 3U);
    const uint8_t four[] = {0x5AU, 0x5AU, 0x5AU, 0x5AU, 0x00U, 0x5AU};
    ASSERT_EQ(A3197Driver::findFramePreamble(four, sizeof(four)), SIZE_MAX);

    const A3197Driver::A3197FrameHeader hdr = A3197Driver::decodeFrameHeader(&frame[5]);
    ASSERT_TRUE(!hdr.init_response);
    ASSERT_EQ(hdr.mode, PMAsic::A3197Proto::MODE_READ);
    ASSERT_EQ(hdr.words, 2U);
    ASSERT_EQ(hdr.chip_id, 0x2F2U);
    ASSERT_EQ(hdr.reg_addr, 0x3FC0U);
    ASSERT_TRUE(A3197Driver::framePayloadCrcOk(frame.data(), hdr.words));
    frame[16] ^= 0x01U; // second payload word
    ASSERT_TRUE(!A3197Driver::framePayloadCrcOk(frame.data(), hdr.words));

    ASSERT_TRUE(A3197Driver::frameIsWanted(hdr, 0x2F2U, 0x3FC0U, false));
    ASSERT_TRUE(A3197Driver::frameIsWanted(hdr, PMAsic::A3197Proto::CHIP_BROADCAST, UINT32_MAX, false));
    ASSERT_TRUE(!A3197Driver::frameIsWanted(hdr, 0x2F3U, 0x3FC0U, true));
    ASSERT_TRUE(!A3197Driver::frameIsWanted(hdr, 0x2F2U, 0x3FC4U, true));
    A3197Driver::A3197FrameHeader write_hdr = hdr;
    write_hdr.mode = PMAsic::A3197Proto::MODE_WRITE;
    ASSERT_TRUE(!A3197Driver::frameIsWanted(write_hdr, 0x2F2U, 0x3FC0U, true));

    const std::vector<uint8_t> init = makeInitResponse(4U);
    const A3197Driver::A3197FrameHeader init_hdr = A3197Driver::decodeFrameHeader(&init[5]);
    ASSERT_TRUE(init_hdr.init_response);
    ASSERT_EQ(init_hdr.words, 1U);
    ASSERT_TRUE(A3197Driver::frameIsWanted(init_hdr, 0x2F2U, 0x3FC0U, true));
    ASSERT_TRUE(!A3197Driver::frameIsWanted(init_hdr, 0x2F2U, 0x3FC0U, false));
}

TEST(apply_target_programs_vendor_target_window)
{
    TestEnv env;
    PMHAL::UartBus *bus = createUartBus();
    ASSERT_TRUE(bus != nullptr);

    PMAsic::A3197Driver driver(makeConfig(), makeParams());
    driver.uart_bus_ = bus;

    PMAsic::MiningWork work = makeWork();
    ASSERT_EQ(driver.applyTargetFromWork(&work), ESP_OK);

    ASSERT_TRUE(sawRegisterWrite(PMAsic::A3197Reg::TARGET_LOW, 0x090A0B0CU));
    ASSERT_TRUE(sawRegisterWrite(PMAsic::A3197Reg::TARGET_HIGH, 0x05060708U));
    ASSERT_EQ(driver.target_low_, 0x090A0B0CU);
    ASSERT_EQ(driver.target_high_, 0x05060708U);
}

TEST(apply_target_uses_pool_difficulty_big_endian_target_as_vendor_little_endian_window)
{
    TestEnv env;
    PMHAL::UartBus *bus = createUartBus();
    ASSERT_TRUE(bus != nullptr);

    PMAsic::A3197Driver driver(makeConfig(), makeParams());
    driver.uart_bus_ = bus;

    PMAsic::MiningWork work = {};
    work.target[4] = 0xFFU;
    work.target[5] = 0xFFU;
    ASSERT_EQ(driver.applyTargetFromWork(&work), ESP_OK);

    ASSERT_TRUE(sawRegisterWrite(PMAsic::A3197Reg::TARGET_LOW, 0x00000000U));
    ASSERT_TRUE(sawRegisterWrite(PMAsic::A3197Reg::TARGET_HIGH, 0xFFFF0000U));
}

TEST(spdlog_updates_quality_and_fail_total_from_asic_counters)
{
    TestEnv env;
    PMHAL::UartBus *bus = createUartBus();
    ASSERT_TRUE(bus != nullptr);

    PMAsic::A3197Driver driver(makeConfig(), makeParams());
    driver.uart_bus_ = bus;
    driver.running_ = true;
    driver.status_ = PMAsic::AsicStatus::MINING;
    driver.detected_chip_count_ = 1U;

    queueRegisterReadResponse(0U, PMAsic::A3197Reg::SPDLOG_TIMER, driver.spdlogTimerValidValue());
    queueRegisterReadResponse(0U, PMAsic::A3197Reg::SPDLOG_PASSCNT, 16U);
    queueRegisterReadResponse(0U, PMAsic::A3197Reg::SPDLOG_FAILCNT, 4U);

    ASSERT_EQ(driver.refreshHashrateFromSpdlogIfDue(), ESP_OK);
    // 16 passes and 4 fails: quality 16 / (16 + 4), checked below.
    // SPDLOG_FAILCNT is an on-die self-check statistic, so it lands in its own
    // counter. It must NOT reach hardware_errors_, which counts transport and
    // protocol faults: mixing the two made that counter grow without bound and
    // mean nothing (a healthy board accumulates thousands of hash fails an hour).
    ASSERT_EQ(driver.spdlog_fail_total_, 4U);
    ASSERT_EQ(driver.hardware_errors_, 0U);
    ASSERT_TRUE(driver.getChipQuality(0U) > 0.799f);
    ASSERT_TRUE(driver.getChipQuality(0U) < 0.801f);

    PMAsic::AsicStats stats = {};
    ASSERT_EQ(driver.getStatistics(&stats), ESP_OK);
    ASSERT_EQ(stats.hardware_errors, 0U);
}

// A re-init must not clear the rolling token: the same job comes back, and the chip would re-hash
// tokens it had already dispatched and send duplicate shares.
TEST(the_same_job_after_a_reinit_rolls_on_above_the_tokens_already_dispatched)
{
    TestEnv env;
    PMHAL::UartBus *bus = createUartBus();
    ASSERT_TRUE(bus != nullptr);
    PMAsic::A3197Driver driver(makeConfig(), makeParams());
    driver.uart_bus_ = bus;
    driver.detected_chip_count_ = 1U;
    driver.status_ = PMAsic::AsicStatus::IDLE;
    ASSERT_EQ(driver.start(), ESP_OK);

    PMAsic::MiningWork work = makeWork();
    const uint32_t base = 0x44332211U; // extranonce2 11 22 33 44, little-endian
    test_stubs::timer::setTimeUs(1000000LL);
    ASSERT_EQ(driver.submitWork(&work), ESP_OK); // dispatches token `base` at once
    ASSERT_EQ(driver.rolling_next_nonce2_token_, base + 1U);

    driver.resetRollingDispatch(); // what initialize()/start()/flushWork() do
    test_stubs::timer::advanceTimeUs(2000LL);
    ASSERT_EQ(driver.submitWork(&work), ESP_OK);
    ASSERT_EQ(driver.rolling_next_nonce2_token_, base + 2U); // dispatched base + 1, not base

    // Another job starts from its own token.
    PMAsic::MiningWork other = makeWork();
    other.job_id = 0x01020304U;
    driver.resetRollingDispatch();
    test_stubs::timer::advanceTimeUs(2000LL);
    ASSERT_EQ(driver.submitWork(&other), ESP_OK);
    ASSERT_EQ(driver.rolling_next_nonce2_token_, base + 1U);
}

/* A coinbase too large for the rebuild context (OCEAN): the token must not overwrite the work's
 * extranonce2 (zeroing bytes 4-7, where the pool client's big-endian counter lives), because the
 * chip hashes the merkle root built from the original extranonce2 and every result would fail
 * validation. */
TEST(work_without_a_rebuild_context_keeps_its_own_extranonce2)
{
    TestEnv env;
    PMHAL::UartBus *bus = createUartBus();
    ASSERT_TRUE(bus != nullptr);
    PMAsic::A3197Driver driver(makeConfig(), makeParams());
    driver.uart_bus_ = bus;
    driver.detected_chip_count_ = 1U;
    driver.status_ = PMAsic::AsicStatus::IDLE;
    ASSERT_EQ(driver.start(), ESP_OK);

    PMAsic::MiningWork work = makeWork();
    work.rebuild_context_valid = false;
    work.extranonce2_len = 8U;
    const uint8_t en2[8] = {0U, 0U, 0U, 0U, 0U, 0U, 0U, 0x05U};
    std::memcpy(work.extranonce2, en2, sizeof(en2));
    test_stubs::timer::setTimeUs(1000000LL);
    ASSERT_EQ(driver.submitWork(&work), ESP_OK);

    PMAsic::A3197Driver::WorkContext ctx = {};
    ASSERT_TRUE(driver.lookupWorkContextByNonce2(driver.rolling_next_nonce2_token_ - 1U, &ctx));
    ASSERT_EQ(ctx.extranonce2_len, 8U);
    ASSERT_EQ(std::memcmp(ctx.extranonce2, en2, sizeof(en2)), 0);
}

/// Work offering a 20 KB coinbase suffix by reference, with its merkle root built from it.
PMAsic::MiningWork makeExternalSuffixWork(const uint8_t *suffix, uint32_t suffix_len)
{
    PMAsic::MiningWork work = makeWork();
    work.rebuild_context_valid = false;
    work.coinbase_prefix_len = 40U;
    for (uint16_t i = 0U; i < work.coinbase_prefix_len; i++)
    {
        work.coinbase_prefix[i] = static_cast<uint8_t>(0xC0U + i);
    }
    work.merkle_branch_count = 2U;
    std::memset(work.merkle_branches[0], 0x5A, 32U);
    std::memset(work.merkle_branches[1], 0xA5, 32U);
    work.coinbase_suffix_ext = suffix;
    work.coinbase_suffix_ext_len = suffix_len;
    const PMHelpers::ByteSpan parts[3] = {
        {work.coinbase_prefix, work.coinbase_prefix_len},
        {work.extranonce2, work.extranonce2_len},
        {suffix, suffix_len},
    };
    uint8_t coinbase_hash[32] = {};
    ASSERT_TRUE(PMHelpers::doubleSha256Parts(parts, 3U, coinbase_hash));
    ASSERT_TRUE(PMHelpers::computeMerkleRoot(coinbase_hash, work.merkle_branches, 2U,
                                             work.merkle_root));
    return work;
}

/* OCEAN-size coinbases: the driver copies the suffix, checks the copy against the pool
 * client's merkle root, then rolls extranonce2 on it like any other job, every
 * WORK_DISPATCH_INTERVAL_MS. */
TEST(an_external_coinbase_suffix_is_copied_checked_and_rolled)
{
    static uint8_t suffix[20000];
    for (size_t i = 0U; i < sizeof(suffix); i++)
    {
        suffix[i] = static_cast<uint8_t>(i * 13U);
    }
    TestEnv env;
    PMHAL::UartBus *bus = createUartBus();
    ASSERT_TRUE(bus != nullptr);
    PMAsic::A3197Driver driver(makeConfig(), makeParams());
    driver.uart_bus_ = bus;
    driver.detected_chip_count_ = 1U;
    driver.status_ = PMAsic::AsicStatus::IDLE;
    ASSERT_EQ(driver.start(), ESP_OK);

    PMAsic::MiningWork work = makeExternalSuffixWork(suffix, sizeof(suffix));
    test_stubs::timer::setTimeUs(1000000LL);
    ASSERT_EQ(driver.submitWork(&work), ESP_OK);
    ASSERT_TRUE(driver.has_rolling_work_template_);
    ASSERT_TRUE(driver.rolling_work_template_.rebuild_context_valid);
    ASSERT_TRUE(driver.rolling_work_template_.coinbase_suffix_ext != suffix); // the driver's copy
    const uint32_t next = driver.rolling_next_nonce2_token_;
    // The UART fake moves the clock while writing, so time is set from the dispatch stamp.
    const int64_t dispatched_us = static_cast<int64_t>(driver.last_work_dispatch_ms_) * 1000LL;

    // The pool client's storage moves on: the copy is unaffected.
    std::memset(suffix, 0, sizeof(suffix));

    test_stubs::timer::setTimeUs(dispatched_us + 5000LL); // within 16 ms: nothing new
    ASSERT_EQ(driver.dispatchRollingWorkIfDue(), ESP_OK);
    ASSERT_EQ(driver.rolling_next_nonce2_token_, next);
    test_stubs::timer::setTimeUs(dispatched_us + 17000LL); // 17 ms: the next token goes out
    ASSERT_EQ(driver.dispatchRollingWorkIfDue(), ESP_OK);
    ASSERT_EQ(driver.rolling_next_nonce2_token_, next + 1U);
}

TEST(an_external_suffix_that_does_not_match_the_root_is_not_used)
{
    static uint8_t suffix[3000];
    std::memset(suffix, 0x33, sizeof(suffix));
    TestEnv env;
    PMHAL::UartBus *bus = createUartBus();
    ASSERT_TRUE(bus != nullptr);
    PMAsic::A3197Driver driver(makeConfig(), makeParams());
    driver.uart_bus_ = bus;
    driver.detected_chip_count_ = 1U;
    driver.status_ = PMAsic::AsicStatus::IDLE;
    ASSERT_EQ(driver.start(), ESP_OK);

    PMAsic::MiningWork work = makeExternalSuffixWork(suffix, sizeof(suffix));
    suffix[100] = 0x34; // the client's slot now holds another job's bytes
    test_stubs::timer::setTimeUs(1000000LL);
    ASSERT_EQ(driver.submitWork(&work), ESP_OK);
    // Mined once on the client's own root and extranonce2, never rebuilt.
    ASSERT_TRUE(!driver.has_rolling_work_template_);
    PMAsic::A3197Driver::WorkContext ctx = {};
    ASSERT_TRUE(driver.lookupWorkContextByNonce2(driver.rolling_next_nonce2_token_ - 1U, &ctx));
    ASSERT_EQ(std::memcmp(ctx.extranonce2, work.extranonce2, work.extranonce2_len), 0);
}

// Without an A3197 reset pin, stop()/reset() are the MODE pin alone and the coordinator must cycle
// the rail; at boot MODE is parked in config before the rail comes up.
TEST(without_a_reset_pin_the_chip_reports_no_hardware_reset_and_parks_mode_before_power)
{
    TestEnv env;
    BoardConfig::AsicConfig cfg = makeConfig();
    PMAsic::A3197Driver no_pin(cfg, makeParams());
    ASSERT_TRUE(!no_pin.hasHardwareReset());

    cfg.reset_pin = 4;
    PMAsic::A3197Driver with_pin(cfg, makeParams());
    ASSERT_TRUE(with_pin.hasHardwareReset());

    cfg = makeConfig();
    cfg.mode_pin = 5;
    PMAsic::A3197Driver driver(cfg, makeParams());
    ASSERT_EQ(driver.preparePinsBeforePower(), ESP_OK);
    const auto &levels = test_stubs::gpio::state().set_levels;
    ASSERT_TRUE(!levels.empty());
    ASSERT_EQ(levels.back().first, 5);
    ASSERT_EQ(levels.back().second, 1); // config level
    // initialize() later drives it again without a second gpio_config().
    const size_t configs = test_stubs::gpio::state().configs.size();
    ASSERT_EQ(driver.initModePin(), ESP_OK);
    ASSERT_EQ(test_stubs::gpio::state().configs.size(), configs);
}

TEST(start_keeps_mode_pin_in_config_until_first_work_dispatch)
{
    TestEnv env;
    PMHAL::UartBus *bus = createUartBus();
    ASSERT_TRUE(bus != nullptr);

    BoardConfig::AsicConfig cfg = makeConfig();
    cfg.mode_pin = 5;
    PMAsic::A3197Driver driver(cfg, makeParams());
    driver.uart_bus_ = bus;
    driver.detected_chip_count_ = 1U;
    driver.status_ = PMAsic::AsicStatus::IDLE;

    ASSERT_EQ(driver.initModePin(), ESP_OK);
    ASSERT_EQ(driver.start(), ESP_OK);
    ASSERT_TRUE(driver.isRunning());

    auto &levels = test_stubs::gpio::state().set_levels;
    ASSERT_TRUE(!levels.empty());
    ASSERT_EQ(levels.back().first, 5);
    ASSERT_EQ(levels.back().second, 1);

    PMAsic::MiningWork work = makeWork();
    ASSERT_EQ(driver.submitWork(&work), ESP_OK);

    ASSERT_TRUE(!levels.empty());
    ASSERT_EQ(levels.back().first, 5);
    ASSERT_EQ(levels.back().second, 0);
}

// A re-init after a rail cycle called gpio_config() on pins that were already configured, which
// ESP-IDF 6.1 reports as a conflict.
TEST(reset_and_mode_pins_are_configured_once_across_reinit)
{
    TestEnv env;
    BoardConfig::AsicConfig cfg = makeConfig();
    cfg.reset_pin = 4;
    cfg.mode_pin = 5;
    PMAsic::A3197Driver driver(cfg, makeParams());

    ASSERT_EQ(driver.initResetPin(), ESP_OK);
    ASSERT_EQ(driver.initModePin(), ESP_OK);
    ASSERT_EQ(driver.initResetPin(), ESP_OK);
    ASSERT_EQ(driver.initModePin(), ESP_OK);

    ASSERT_EQ(test_stubs::gpio::state().configs.size(), 2U);
    size_t reset_highs = 0U;
    for (const auto &level : test_stubs::gpio::state().set_levels)
    {
        if ((level.first == 4) && (level.second == 1U))
        {
            reset_highs++;
        }
    }
    ASSERT_EQ(reset_highs, 2U); // the level is still driven on every init
}

// After a rail cycle the chip's TARGET and VERSION0..7 are back at power-on values;
// configureDefaults() must reset the write caches so the next job writes them again (stale caches
// left the chip at ~1/8 of its rate).
TEST(configure_defaults_invalidates_target_and_version_caches)
{
    TestEnv env;
    PMHAL::UartBus *bus = createUartBus();
    ASSERT_TRUE(bus != nullptr);

    PMAsic::A3197Driver driver(makeConfig(), makeParams());
    driver.uart_bus_ = bus;
    driver.detected_chip_count_ = 1U;

    PMAsic::MiningWork work = makeWork();
    ASSERT_EQ(driver.applyTargetFromWork(&work), ESP_OK);
    driver.prepareVersionLanes(work.version);
    ASSERT_EQ(driver.writeVersionLanesIfChanged(), ESP_OK);

    // Same job again with warm caches: nothing to write.
    test_stubs::uart::state().writes.clear();
    ASSERT_EQ(driver.applyTargetFromWork(&work), ESP_OK);
    ASSERT_EQ(driver.writeVersionLanesIfChanged(), ESP_OK);
    ASSERT_TRUE(!sawRegisterWrite(PMAsic::A3197Reg::TARGET_LOW, 0x090A0B0CU));

    ASSERT_EQ(driver.configureDefaults(), ESP_OK);

    test_stubs::uart::state().writes.clear();
    ASSERT_EQ(driver.applyTargetFromWork(&work), ESP_OK);
    ASSERT_EQ(driver.writeVersionLanesIfChanged(), ESP_OK);
    ASSERT_TRUE(sawRegisterWrite(PMAsic::A3197Reg::TARGET_LOW, 0x090A0B0CU));
    ASSERT_TRUE(sawRegisterWrite(PMAsic::A3197Reg::TARGET_HIGH, 0x05060708U));
    ASSERT_TRUE(sawRegisterWrite(PMAsic::A3197Reg::VERSION0, driver.active_version_lanes_[0]));
}

TEST(configure_nonce_mask_applies_core_control_sequence)
{
    TestEnv env;
    PMHAL::UartBus *bus = createUartBus();
    ASSERT_TRUE(bus != nullptr);

    PMAsic::A3197Driver driver(makeConfig(), makeParams());
    driver.uart_bus_ = bus;

    ASSERT_EQ(driver.configureNonceMask(PMAsic::A3197Proto::CHIP_BROADCAST, 0x03U), ESP_OK);

    const auto &writes = test_stubs::uart::state().writes;
    bool saw_cfg_81ff = false;
    bool saw_wr_mask = false;
    for (const auto &op : writes)
    {
        if (op.data.size() != 15U)
        {
            continue;
        }
        const uint8_t mode = static_cast<uint8_t>((op.data[6] >> 2U) & 0x03U);
        if (mode != PMAsic::A3197Proto::MODE_WRITE)
        {
            continue;
        }
        const uint32_t reg_addr = (static_cast<uint32_t>(op.data[7]) << 6U) |
                                  ((static_cast<uint32_t>(op.data[6]) & 0xF0U) >> 2U);
        const uint32_t value = decodeLe32(op.data, 10U);
        if ((reg_addr == PMAsic::A3197Reg::MX2_CFG) && (value == 0x000081FFU))
        {
            saw_cfg_81ff = true;
        }
        if ((reg_addr == PMAsic::A3197Reg::MX2_WR) && (value == 0x00000003U))
        {
            saw_wr_mask = true;
        }
    }

    ASSERT_TRUE(saw_cfg_81ff);
    ASSERT_TRUE(saw_wr_mask);
}

TEST(set_difficulty_mask_programs_avalon_nonce_mask)
{
    TestEnv env;
    PMHAL::UartBus *bus = createUartBus();
    ASSERT_TRUE(bus != nullptr);

    PMAsic::A3197Driver driver(makeConfig(), makeParams());
    driver.uart_bus_ = bus;
    driver.status_ = PMAsic::AsicStatus::IDLE;

    ASSERT_EQ(driver.setDifficultyMask(64U), ESP_OK);
    ASSERT_EQ(driver.ticket_difficulty_, 64U);
    ASSERT_TRUE(sawRegisterWrite(PMAsic::A3197Reg::MX2_WR, 0x0000003FU));
}

TEST(set_difficulty_mask_clamps_to_avalon_hardware_limit)
{
    TestEnv env;
    PMHAL::UartBus *bus = createUartBus();
    ASSERT_TRUE(bus != nullptr);

    PMAsic::A3197Driver driver(makeConfig(), makeParams());
    driver.uart_bus_ = bus;
    driver.status_ = PMAsic::AsicStatus::IDLE;

    ASSERT_EQ(driver.setDifficultyMask(2048U), ESP_OK);
    ASSERT_EQ(driver.ticket_difficulty_, 256U);
    ASSERT_TRUE(sawRegisterWrite(PMAsic::A3197Reg::MX2_WR, 0x000000FFU));
}

// Canaan's A3197S firmware fixes the core nonce mask at difficulty 2 and leaves share
// filtering to TARGET, so SmartSpeed's per-group pass counts do not thin out as the pool
// difficulty rises. With the mask fixed, a pool difficulty change must not move it.
TEST(a_fixed_core_mask_ignores_the_pool_difficulty)
{
    TestEnv env;
    PMHAL::UartBus *bus = createUartBus();
    ASSERT_TRUE(bus != nullptr);

    BoardConfig::A3197Params params = makeParams();
    params.core_mask_difficulty = 2U;
    PMAsic::A3197Driver driver(makeConfig(), params);
    driver.uart_bus_ = bus;
    driver.status_ = PMAsic::AsicStatus::IDLE;
    driver.detected_chip_count_ = 1U;

    ASSERT_EQ(driver.setDifficultyMask(256U), ESP_OK);
    ASSERT_EQ(driver.ticket_difficulty_, 256U);
    ASSERT_EQ(driver.coreMaskDifficulty(), 2U);
    ASSERT_TRUE(!sawRegisterWrite(PMAsic::A3197Reg::MX2_CFG, 0x000081FFU));

    // Pass counts are counted at the core mask, so they scale at difficulty 2.
    driver.updateSpdlogChipRateFromPassCount(0U, 1000U, 4U);
    ASSERT_EQ(driver.spdlog_chip_rate_hps_[0],
              PMAsic::A3197Driver::estimateHashrateFromSpdlogPassCount(1000ULL, 2U, 114U));
}

TEST(the_pool_following_core_mask_scales_spdlog_at_the_ticket_difficulty)
{
    PMAsic::A3197Driver driver(makeConfig(), makeParams());
    driver.ticket_difficulty_ = 256U;
    ASSERT_EQ(driver.coreMaskDifficulty(), 256U);
    driver.updateSpdlogChipRateFromPassCount(0U, 1000U, 4U);
    ASSERT_EQ(driver.spdlog_chip_rate_hps_[0],
              PMAsic::A3197Driver::estimateHashrateFromSpdlogPassCount(1000ULL, 256U, 114U));
}

TEST(a_window_close_reads_the_lane_counts_and_refreshes_a_fixed_core_mask)
{
    TestEnv env;
    PMHAL::UartBus *bus = createUartBus();
    ASSERT_TRUE(bus != nullptr);

    BoardConfig::A3197Params params = makeParams();
    params.core_mask_difficulty = 2U;
    PMAsic::A3197Driver driver(makeConfig(), params);
    driver.uart_bus_ = bus;
    driver.status_ = PMAsic::AsicStatus::MINING;
    driver.detected_chip_count_ = 1U;

    uint8_t lanes[4] = {};
    ASSERT_EQ(driver.getChipLaneCounts(0U, lanes, 4U), 0U); // no window closed yet

    queueRegisterReadResponse(0U, PMAsic::A3197Reg::SPDLOG_PASSCNT, 450000U);
    queueRegisterReadResponse(0U, PMAsic::A3197Reg::SPDLOG_FAILCNT, 3000U);
    queueRegisterReadResponse(0U, PMAsic::A3197Reg::PLLCNT1, 0x0C2A5C0EU);
    uint32_t pass = 0U;
    uint32_t fail = 0U;
    driver.closeSpdlogWindow(0U, 5000U, &pass, &fail);

    ASSERT_EQ(driver.getChipLaneCounts(0U, lanes, 4U), 4U);
    ASSERT_EQ(lanes[0], 0x0EU);
    ASSERT_EQ(lanes[1], 0x5CU);
    ASSERT_EQ(lanes[2], 0x2AU);
    ASSERT_EQ(lanes[3], 0x0CU);
    ASSERT_TRUE(sawRegisterWrite(PMAsic::A3197Reg::SPDLOG_TIMER, driver.spdlogTimerRunValue()));

    // The core registers are rewritten at Canaan's 131 s, not at each of our 5 s windows.
    ASSERT_TRUE(!sawRegisterWrite(PMAsic::A3197Reg::MX2_CFG, 0x000081FFU));
    queueRegisterReadResponse(0U, PMAsic::A3197Reg::SPDLOG_PASSCNT, 450000U);
    queueRegisterReadResponse(0U, PMAsic::A3197Reg::SPDLOG_FAILCNT, 3000U);
    queueRegisterReadResponse(0U, PMAsic::A3197Reg::PLLCNT1, 0x0C2A5C0EU);
    driver.core_refresh_ms_[0] = 5000U;
    driver.closeSpdlogWindow(0U, 5000U + PMAsic::A3197Driver::CORE_REFRESH_INTERVAL_MS, &pass, &fail);
    ASSERT_TRUE(sawRegisterWrite(PMAsic::A3197Reg::MX2_CFG, 0x000081FFU));
    ASSERT_TRUE(sawRegisterWrite(PMAsic::A3197Reg::MX2_WR, 0x00000001U));
}

// bitcube-3: the chip fell off the UART and the unit went on reporting its last rate, 798 GH/s, for
// six minutes.
TEST(a_chip_that_stops_answering_reads_zero_and_is_reported_stopped)
{
    TestEnv env;
    PMHAL::UartBus *bus = createUartBus();
    ASSERT_TRUE(bus != nullptr);
    PMAsic::A3197Driver driver(makeConfig(), makeParams());
    driver.uart_bus_ = bus;
    driver.running_ = true;
    driver.status_ = PMAsic::AsicStatus::MINING;
    driver.detected_chip_count_ = 1U;
    driver.has_rolling_work_template_ = true;
    driver.spdlog_chip_rate_hps_[0] = 798000000000ULL;
    driver.publishSpdlogHashrate();
    ASSERT_EQ(driver.getHashrate(), 798000000000ULL);

    uint64_t now_ms = 100000U;
    for (int i = 0; i < 80; i++) // 40 s of reads nobody answers, work still going out
    {
        test_stubs::timer::setTimeUs(static_cast<int64_t>(now_ms) * 1000);
        driver.last_work_dispatch_ms_ = now_ms;
        (void)driver.refreshHashrateFromSpdlogIfDue();
        now_ms += 600U;
        if (i == 5)
        {
            ASSERT_TRUE(!driver.hasStoppedHashing());
        }
    }
    ASSERT_EQ(driver.getHashrate(), 0ULL);
    ASSERT_TRUE(driver.hasStoppedHashing());

    // No work out (the pool is away): silence means nothing.
    now_ms += PMAsic::A3197Driver::STOPPED_AFTER_MS + 1000U;
    test_stubs::timer::setTimeUs(static_cast<int64_t>(now_ms) * 1000);
    (void)driver.refreshHashrateFromSpdlogIfDue();
    ASSERT_TRUE(!driver.hasStoppedHashing());
}

// bitcube-3: the chip went on hashing at 20 W with every hash wrong, and the fails counted as
// hashing: 0 GH/s for three minutes, until the ladder's ten-minute window closed.
TEST(a_chip_that_returns_only_failed_hashes_is_reported_stopped)
{
    TestEnv env;
    PMHAL::UartBus *bus = createUartBus();
    ASSERT_TRUE(bus != nullptr);
    PMAsic::A3197Driver driver(makeConfig(), makeParams());
    driver.uart_bus_ = bus;
    driver.running_ = true;
    driver.status_ = PMAsic::AsicStatus::MINING;
    driver.detected_chip_count_ = 1U;
    driver.has_rolling_work_template_ = true;

    uint64_t now_ms = 100000U;
    const auto close_window = [&](uint32_t passes, uint32_t fails)
    {
        now_ms += 5000U;
        test_stubs::timer::setTimeUs(static_cast<int64_t>(now_ms) * 1000);
        queueRegisterReadResponse(0U, PMAsic::A3197Reg::SPDLOG_PASSCNT, passes);
        queueRegisterReadResponse(0U, PMAsic::A3197Reg::SPDLOG_FAILCNT, fails);
        queueRegisterReadResponse(0U, PMAsic::A3197Reg::PLLCNT1, 0x0C2A5C0EU);
        uint32_t pass = 0U;
        uint32_t fail = 0U;
        driver.closeSpdlogWindow(0U, now_ms, &pass, &fail);
        driver.last_work_dispatch_ms_ = now_ms;
        driver.updateStoppedHashing(now_ms);
        ASSERT_EQ(pass, passes);
        ASSERT_EQ(fail, fails);
    };

    close_window(3600U, 45U);
    for (int i = 0; i < 6; i++) // 30 s of nothing but fails
    {
        close_window(0U, 3600U);
        ASSERT_TRUE(!driver.hasStoppedHashing());
        ASSERT_TRUE(driver.getChipQuality(0U) >= 0.0f);
    }
    close_window(0U, 3600U);
    ASSERT_TRUE(driver.hasStoppedHashing());
    ASSERT_TRUE(driver.getChipQuality(0U) < 0.0f); // no reading: nothing to tune by

    close_window(3600U, 45U);
    ASSERT_TRUE(!driver.hasStoppedHashing());
    ASSERT_TRUE(driver.getChipQuality(0U) > 0.0f);
}

TEST(a_pool_following_core_mask_is_not_rewritten_at_each_window)
{
    TestEnv env;
    PMHAL::UartBus *bus = createUartBus();
    ASSERT_TRUE(bus != nullptr);

    PMAsic::A3197Driver driver(makeConfig(), makeParams());
    driver.uart_bus_ = bus;
    driver.status_ = PMAsic::AsicStatus::MINING;
    driver.detected_chip_count_ = 1U;

    queueRegisterReadResponse(0U, PMAsic::A3197Reg::SPDLOG_PASSCNT, 600U);
    queueRegisterReadResponse(0U, PMAsic::A3197Reg::SPDLOG_FAILCNT, 3U);
    queueRegisterReadResponse(0U, PMAsic::A3197Reg::PLLCNT1, 0x00009800U);
    uint32_t pass = 0U;
    uint32_t fail = 0U;
    driver.closeSpdlogWindow(0U, 5000U, &pass, &fail);
    ASSERT_TRUE(!sawRegisterWrite(PMAsic::A3197Reg::MX2_CFG, 0x000081FFU));
}

// SmartSpeed runs groups on PLL0..PLL3 at f + 20 MHz per lane; the nominal the health
// monitor judges hashrate against must sum what each group runs, not count every core at f.
TEST(the_nominal_hashrate_sums_the_groups_on_each_pll)
{
    BoardConfig::AsicConfig cfg = makeConfig();
    cfg.small_core_count = 1216U; // 152 groups x 8 cores
    PMAsic::A3197Driver driver(cfg, makeParams());
    driver.detected_chip_count_ = 1U;
    driver.current_frequency_mhz_ = 620U;

    // No PLLCNT1 reading yet: every core at f.
    ASSERT_EQ(driver.getNominalHashrate(), 1216ULL * 620ULL * 1000000ULL);

    driver.chip_lane_counts_[0][0] = 1U;   // 620 MHz
    driver.chip_lane_counts_[0][3] = 151U; // 680 MHz
    ASSERT_EQ(driver.getNominalHashrate(), ((8ULL * 620ULL) + (151ULL * 8ULL * 680ULL)) * 1000000ULL);
}

TEST(the_clock_tune_step_comes_from_the_driver_params)
{
    BoardConfig::A3197Params params = makeParams();
    params.clock_tune_step_mhz = 6U;
    PMAsic::A3197Driver driver(makeConfig(), params);
    ASSERT_EQ(driver.getClockTuneStepMhz(), 6U);
}

TEST(the_pll_sequence_ends_on_the_boards_ss_ctrl_word)
{
    TestEnv env;
    PMHAL::UartBus *bus = createUartBus();
    ASSERT_TRUE(bus != nullptr);

    BoardConfig::A3197Params params = makeParams();
    params.ss_ctrl = 0x00001C2AU;
    PMAsic::A3197Driver driver(makeConfig(), params);
    driver.uart_bus_ = bus;
    driver.nonce_updates_enabled_ = true; // the runtime phase, as when mining

    ASSERT_EQ(driver.configurePll(400U), ESP_OK);
    ASSERT_TRUE(sawRegisterWrite(PMAsic::A3197Reg::SS_CTRL, 0x00001C2AU));
    ASSERT_TRUE(!sawRegisterWrite(PMAsic::A3197Reg::SS_CTRL, 0xFFFF0C2AU));
}

TEST(spdlog_hashrate_identity_is_exact_at_vendor_window)
{
    // The third argument is SPDLOG_TIMER[15:0], the hardware window in units of 2^20 mid_clk
    // (24 MHz) cycles -- 43.6907 ms per LSB. The vendor value 3000 is 131.072 s.
    // At ticket difficulty 2 the identity reproduces the datasheet's "0.256 MH/s per pass".
    ASSERT_EQ(PMAsic::A3197Driver::estimateHashrateFromSpdlogPassCount(1ULL, 2U, 3000U),
              256000ULL);
    ASSERT_EQ(PMAsic::A3197Driver::estimateHashrateFromSpdlogPassCount(1000ULL, 2U, 3000U),
              256000000ULL);
    ASSERT_EQ(PMAsic::A3197Driver::estimateHashrateFromSpdlogPassCount(2000ULL, 2U, 3000U),
              512000000ULL);
    // At difficulty 256 (A3197_AVALON_MAX_HIT_DIFFICULTY) it gives 32768000 H/s per pass. The next
    // two are samples read from a device, so they pin the scale to real hardware rather than to a
    // re-derivation.
    ASSERT_EQ(PMAsic::A3197Driver::estimateHashrateFromSpdlogPassCount(1ULL, 256U, 3000U),
              32768000ULL);
    ASSERT_EQ(PMAsic::A3197Driver::estimateHashrateFromSpdlogPassCount(13989ULL, 256U, 3000U),
              458391552000ULL);
    ASSERT_EQ(PMAsic::A3197Driver::estimateHashrateFromSpdlogPassCount(15088ULL, 256U, 3000U),
              494403584000ULL);
    ASSERT_EQ(PMAsic::A3197Driver::estimateHashrateFromSpdlogPassCount(14521ULL, 256U, 3000U),
              475824128000ULL);
}

TEST(spdlog_hashrate_is_window_invariant)
{
    // A shorter hardware window collects proportionally fewer passes, so the reported hashrate must
    // not move. A scale that bakes in one particular window length fails here.
    const uint64_t reference =
        PMAsic::A3197Driver::estimateHashrateFromSpdlogPassCount(3000ULL, 256U, 3000U);
    ASSERT_EQ(PMAsic::A3197Driver::estimateHashrateFromSpdlogPassCount(23ULL, 256U, 23U),
              reference);
    ASSERT_EQ(PMAsic::A3197Driver::estimateHashrateFromSpdlogPassCount(46ULL, 256U, 46U),
              reference);
    ASSERT_EQ(PMAsic::A3197Driver::estimateHashrateFromSpdlogPassCount(11ULL, 256U, 11U),
              reference);
    ASSERT_EQ(PMAsic::A3197Driver::estimateHashrateFromSpdlogPassCount(1ULL, 2U, 1U),
              PMAsic::A3197Driver::estimateHashrateFromSpdlogPassCount(3000ULL, 2U, 3000U));
}

TEST(spdlog_window_register_and_scale_agree)
{
    ASSERT_EQ(PMAsic::A3197Proto::DEFAULT_SPDLOG_WINDOW_LSB, 114U);

    PMAsic::A3197Driver driver(makeConfig(), makeParams());
    ASSERT_EQ(driver.spdlogTimerRunValue(), 0x00010072U);
    ASSERT_EQ(driver.spdlogTimerValidValue(), 0x00030072U);
    ASSERT_EQ(driver.spdlogWindowMs(), 4980U); // 114 * 2^20 / 24000
}

TEST(spdlog_window_ms_does_not_overflow_at_max_lsb)
{
    BoardConfig::A3197Params params = makeParams();
    params.spdlog_window_lsb = 0xFFFFU;
    PMAsic::A3197Driver driver(makeConfig(), params);
    // 65535 * 2^20 overflows uint32_t, so this fails if the 64-bit widening is dropped.
    ASSERT_EQ(driver.spdlogWindowMs(), 2863267U);
}

TEST(spdlog_estimator_guards_and_clamps)
{
    ASSERT_EQ(PMAsic::A3197Driver::estimateHashrateFromSpdlogPassCount(0ULL, 2U, 23U), 0ULL);
    // lsb 0 must yield 0 rather than dividing by zero.
    ASSERT_EQ(PMAsic::A3197Driver::estimateHashrateFromSpdlogPassCount(100ULL, 2U, 0U), 0ULL);
    // Difficulty 0 falls back to the driver default (2).
    ASSERT_EQ(PMAsic::A3197Driver::estimateHashrateFromSpdlogPassCount(100ULL, 0U, 23U),
              PMAsic::A3197Driver::estimateHashrateFromSpdlogPassCount(100ULL, 2U, 23U));
    // Difficulty above the hardware ceiling clamps to 256.
    ASSERT_EQ(PMAsic::A3197Driver::estimateHashrateFromSpdlogPassCount(100ULL, 2048U, 23U),
              PMAsic::A3197Driver::estimateHashrateFromSpdlogPassCount(100ULL, 256U, 23U));
    ASSERT_EQ(PMAsic::A3197Driver::estimateHashrateFromSpdlogPassCount(UINT64_MAX, 256U, 1U),
              UINT64_MAX);
    // A full 32-bit pass count at the shortest realistic window must not saturate.
    ASSERT_TRUE(PMAsic::A3197Driver::estimateHashrateFromSpdlogPassCount(0xFFFFFFFFULL, 256U, 23U) <
                UINT64_MAX);
}

TEST(spdlog_hashrate_is_raw_window_mean_and_quality_is_smoothed)
{
    PMAsic::A3197Driver driver(makeConfig(), makeParams());
    driver.status_ = PMAsic::AsicStatus::MINING; // getChipQuality() reports -1 until initialized
    driver.detected_chip_count_ = 1U;
    driver.ticket_difficulty_ = 256U;

    // ~600 passes is what a 4.98 s window collects at ~517 GH/s.
    const uint64_t mean_low =
        PMAsic::A3197Driver::estimateHashrateFromSpdlogPassCount(600ULL, 256U, 114U);
    const uint64_t mean_high =
        PMAsic::A3197Driver::estimateHashrateFromSpdlogPassCount(1200ULL, 256U, 114U);

    // The reported rate is the raw count for the window that just closed -- the mean hashrate
    // over that window. Available from the very first window, with no ramp.
    driver.updateSpdlogChipRateFromPassCount(0U, 600U, 0U);
    ASSERT_EQ(driver.spdlog_chip_rate_hps_[0], mean_low);

    // A doubled count must be reported in full immediately. If any inter-window blending were
    // reintroduced this lands somewhere between mean_low and mean_high instead.
    driver.updateSpdlogChipRateFromPassCount(0U, 1200U, 0U);
    ASSERT_EQ(driver.spdlog_chip_rate_hps_[0], mean_high);

    // ...and back down again, just as promptly.
    driver.updateSpdlogChipRateFromPassCount(0U, 600U, 0U);
    ASSERT_EQ(driver.spdlog_chip_rate_hps_[0], mean_low);

    // Quality, by contrast, is still smoothed over the pass/fail count EMAs, so a step in the
    // fail count moves it only partway.
    driver.updateSpdlogChipRateFromPassCount(0U, 600U, 0U);
    const float quality_clean = driver.getChipQuality(0U);
    ASSERT_TRUE(quality_clean > 0.999f);

    driver.updateSpdlogChipRateFromPassCount(0U, 600U, 600U);
    const float quality_stepped = driver.getChipQuality(0U);
    // Raw would be 1 - 600/1200 = 0.5; smoothed with N=2 it only gets halfway there.
    ASSERT_TRUE(quality_stepped < quality_clean);
    ASSERT_TRUE(quality_stepped > 0.6f);

    // Hashrate for that same window is unaffected by the fail count.
    ASSERT_EQ(driver.spdlog_chip_rate_hps_[0], mean_low);
}

TEST(spdlog_non_valid_timer_does_not_read_pass_or_fail_counters)
{
    // No wall-clock fallback: a window that has not expired must cost exactly one register read.
    // This keeps the 100 ms poll interval cheap, and a fallback would mis-scale the rate.
    TestEnv env;
    PMHAL::UartBus *bus = createUartBus();
    ASSERT_TRUE(bus != nullptr);

    PMAsic::A3197Driver driver(makeConfig(), makeParams());
    driver.uart_bus_ = bus;
    driver.running_ = true;
    driver.status_ = PMAsic::AsicStatus::MINING;
    driver.detected_chip_count_ = 1U;

    queueRegisterReadResponse(0U, PMAsic::A3197Reg::SPDLOG_TIMER, driver.spdlogTimerRunValue());
    ASSERT_EQ(driver.refreshHashrateFromSpdlogIfDue(), ESP_OK);
    ASSERT_TRUE(!sawRegisterRead(PMAsic::A3197Reg::SPDLOG_PASSCNT));
    ASSERT_TRUE(!sawRegisterRead(PMAsic::A3197Reg::SPDLOG_FAILCNT));
    ASSERT_EQ(driver.spdlog_chip_rate_hps_[0], 0ULL);
}

TEST(spdlog_windows_are_discarded_on_difficulty_change)
{
    TestEnv env;
    PMHAL::UartBus *bus = createUartBus();
    ASSERT_TRUE(bus != nullptr);

    PMAsic::A3197Driver driver(makeConfig(), makeParams());
    driver.uart_bus_ = bus;
    driver.running_ = true;
    driver.status_ = PMAsic::AsicStatus::MINING;
    driver.detected_chip_count_ = 1U;
    driver.ticket_difficulty_ = 256U;

    driver.updateSpdlogChipRateFromPassCount(0U, 114U, 4U);
    ASSERT_TRUE(driver.spdlog_ema_primed_[0]);

    // Counts gathered under the old nonce mask must not be rescaled by the new difficulty.
    ASSERT_EQ(driver.setDifficultyMask(2U), ESP_OK);
    ASSERT_EQ(driver.ticket_difficulty_, 2U);
    ASSERT_TRUE(!driver.spdlog_ema_primed_[0]);
    ASSERT_EQ(driver.spdlog_pass_ema_q8_[0], 0U);
    ASSERT_TRUE(sawRegisterWrite(PMAsic::A3197Reg::SPDLOG_TIMER, driver.spdlogTimerRunValue()));
}

// With the pool down no work is out and pollResults() is not called, so the queue's idle
// refresh is the only one: it reads the PVT sensor, at the driver's own 1 s cadence.
TEST(idle_temperature_refresh_reads_the_pvt_sensor_without_work)
{
    TestEnv env;
    PMHAL::UartBus *bus = createUartBus();
    ASSERT_TRUE(bus != nullptr);

    PMAsic::A3197Driver driver(makeConfig(), makeParams());
    driver.uart_bus_ = bus;
    driver.running_ = true;
    driver.status_ = PMAsic::AsicStatus::IDLE;
    driver.detected_chip_count_ = 1U;
    test_stubs::timer::setTimeUs(10000000LL);

    ASSERT_EQ(driver.idleTemperatureRefreshIntervalMs(), 1000U);
    ASSERT_EQ(driver.readAndCacheTemperatures(), ESP_OK);
    ASSERT_TRUE(sawRegisterRead(PMAsic::A3197Reg::TVSENR));

    test_stubs::uart::state().writes.clear();
    ASSERT_EQ(driver.readAndCacheTemperatures(), ESP_OK); // throttled: not due yet
    ASSERT_TRUE(!sawRegisterRead(PMAsic::A3197Reg::TVSENR));
}

// uart_read_bytes() waits until it has every byte asked for, so asking for 32 bytes for a
// 15-byte register reply made every register read last its whole 100 ms timeout.
TEST(a_register_read_asks_the_uart_only_for_the_bytes_its_reply_holds)
{
    TestEnv env;
    PMHAL::UartBus *bus = createUartBus();
    ASSERT_TRUE(bus != nullptr);

    PMAsic::A3197Driver driver(makeConfig(), makeParams());
    driver.uart_bus_ = bus;
    queueRegisterReadResponse(0U, PMAsic::A3197Reg::TVSENR, 0x01000CF2U);
    test_stubs::uart::state().read_requests.clear();

    uint32_t value = 0U;
    ASSERT_EQ(driver.readRegister(0U, PMAsic::A3197Reg::TVSENR, &value), ESP_OK);
    ASSERT_EQ(value, 0x01000CF2U);

    const auto &requests = test_stubs::uart::state().read_requests;
    ASSERT_EQ(requests.size(), 2U);
    ASSERT_EQ(requests[0].len, 10U); // preamble and command
    ASSERT_EQ(requests[1].len, 5U);  // the one payload word
}

// AsicCommandQueue's processor task uses pollResults() as its wait point. The A3197 has no
// result interrupt, so an empty poll sleeps out its own poll period instead of returning at once
// (once register reads stopped stalling, the task spun ~1,700 polls a second).
TEST(an_empty_result_poll_waits_out_the_poll_period)
{
    TestEnv env;
    PMHAL::UartBus *bus = createUartBus();
    ASSERT_TRUE(bus != nullptr);
    PMAsic::A3197Driver driver(makeConfig(), makeParams());
    driver.uart_bus_ = bus;
    driver.detected_chip_count_ = 1U;
    driver.status_ = PMAsic::AsicStatus::IDLE;
    test_stubs::timer::setTimeUs(10000000LL);
    ASSERT_EQ(driver.start(), ESP_OK);
    driver.last_sensor_refresh_ms_ = 10000U; // telemetry not due
    driver.last_spdlog_refresh_ms_ = 10000U;
    test_stubs::freertos::delayState().delays.clear();

    PMAsic::MiningResult result = {};
    ASSERT_EQ(driver.pollResults(&result, 10U), ESP_ERR_TIMEOUT);
    const auto &delays = test_stubs::freertos::delayState().delays;
    ASSERT_EQ(delays.size(), 1U);
    ASSERT_EQ(delays[0], pdMS_TO_TICKS(driver.getResultPollPeriodMs()));
}

// A one-tick wait can end almost at once, and the conversion is not always done by the first read:
// the ready bit is polled, not read once.
TEST(a_pvt_read_polls_until_the_ready_bit_is_set)
{
    TestEnv env;
    PMHAL::UartBus *bus = createUartBus();
    ASSERT_TRUE(bus != nullptr);

    PMAsic::A3197Driver driver(makeConfig(), makeParams());
    driver.uart_bus_ = bus;
    queueRegisterReadResponse(0U, PMAsic::A3197Reg::TVSENR, 0x00000CF1U);
    queueRegisterReadResponse(0U, PMAsic::A3197Reg::TVSENR, 0x01000CF2U);

    uint16_t raw12 = 0U;
    ASSERT_EQ(driver.readPvtRaw(0U, false, &raw12), ESP_OK);
    ASSERT_EQ(raw12, 0x0CF2U);
}

// The ten-minute core-state dump runs on the coordinator's diagnostics cadence (logDiagnostics),
// not inside the 1 ms result poll. ROLLTIME is read only by the dump.
TEST(core_state_dump_runs_from_log_diagnostics_not_the_result_poll)
{
    TestEnv env;
    PMHAL::UartBus *bus = createUartBus();
    ASSERT_TRUE(bus != nullptr);

    PMAsic::A3197Driver driver(makeConfig(), makeParams());
    driver.uart_bus_ = bus;
    driver.running_ = true;
    driver.status_ = PMAsic::AsicStatus::MINING;
    driver.detected_chip_count_ = 1U;
    test_stubs::timer::setTimeUs(120000000LL);
    driver.next_core_dump_ms_ = 60000U; // overdue

    PMAsic::MiningResult result = {};
    (void)driver.pollResults(&result, 0U);
    ASSERT_TRUE(!sawRegisterRead(PMAsic::A3197Reg::ROLLTIME));
    ASSERT_EQ(driver.next_core_dump_ms_, 60000U);

    const uint64_t dump_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    driver.logDiagnostics();
    ASSERT_TRUE(sawRegisterRead(PMAsic::A3197Reg::ROLLTIME));
    ASSERT_EQ(driver.next_core_dump_ms_, dump_ms + 600000U);

    test_stubs::uart::state().writes.clear();
    driver.logDiagnostics(); // not due again for ten minutes
    ASSERT_TRUE(!sawRegisterRead(PMAsic::A3197Reg::ROLLTIME));

    driver.status_ = PMAsic::AsicStatus::IDLE;
    test_stubs::timer::setTimeUs(1000000000LL);
    driver.logDiagnostics(); // due, but not mining
    ASSERT_TRUE(!sawRegisterRead(PMAsic::A3197Reg::ROLLTIME));
}

namespace
{
void dirtySpdlogAndRollingState(PMAsic::A3197Driver *driver)
{
    for (uint8_t i = 0U; i < PMAsic::A3197Proto::MAX_CHIPS; i++)
    {
        driver->spdlog_timer_start_ms_[i] = 1000U + i;
        driver->spdlog_chip_rate_hps_[i] = 5000U + i;
        driver->spdlog_pass_ema_q8_[i] = 77U;
        driver->spdlog_fail_ema_q8_[i] = 3U;
        driver->spdlog_ema_primed_[i] = true;
        driver->chip_quality_cache_[i] = 0.5f;
        driver->chip_quality_update_ms_[i] = 999U;
        driver->spdlog_miss_count_[i] = 4U;
    }
    driver->has_rolling_work_template_ = true;
    driver->rolling_next_nonce2_token_ = 42U;
    driver->last_work_dispatch_ms_ = 1234U;
    driver->pll_runtime_update_done_ = true;
    driver->core_register_update_pending_ = true;
    std::memset(&driver->rolling_work_template_, 0xA5, sizeof(driver->rolling_work_template_));
}

bool spdlogStateIsClear(const PMAsic::A3197Driver &driver)
{
    for (uint8_t i = 0U; i < PMAsic::A3197Proto::MAX_CHIPS; i++)
    {
        if (driver.spdlog_chip_rate_hps_[i] != 0U || driver.spdlog_pass_ema_q8_[i] != 0U ||
            driver.spdlog_fail_ema_q8_[i] != 0U || driver.spdlog_ema_primed_[i] ||
            driver.chip_quality_cache_[i] != -1.0f || driver.chip_quality_update_ms_[i] != 0U ||
            driver.spdlog_miss_count_[i] != 0U)
        {
            return false;
        }
    }
    return true;
}

bool rollingDispatchIsClear(const PMAsic::A3197Driver &driver)
{
    PMAsic::MiningWork zero = {};
    std::memset(&zero, 0, sizeof(zero));
    return !driver.has_rolling_work_template_ && driver.rolling_next_nonce2_token_ == 0U &&
           driver.last_work_dispatch_ms_ == 0U && !driver.pll_runtime_update_done_ &&
           !driver.core_register_update_pending_ &&
           std::memcmp(&driver.rolling_work_template_, &zero, sizeof(zero)) == 0;
}
} // namespace

TEST(every_rearm_site_clears_all_spdlog_and_rolling_dispatch_state)
{
    // The 1/8-rate re-arm bug was a missed reset of scattered state.
    TestEnv env;
    PMAsic::A3197Driver driver(makeConfig(), makeParams());
    driver.uart_bus_ = createUartBus();
    driver.detected_chip_count_ = 4U;
    ASSERT_TRUE(spdlogStateIsClear(driver));
    ASSERT_TRUE(rollingDispatchIsClear(driver));

    dirtySpdlogAndRollingState(&driver);
    driver.status_ = PMAsic::AsicStatus::IDLE;
    ASSERT_EQ(driver.start(), ESP_OK);
    ASSERT_TRUE(spdlogStateIsClear(driver));
    ASSERT_TRUE(rollingDispatchIsClear(driver));

    dirtySpdlogAndRollingState(&driver);
    ASSERT_EQ(driver.reset(), ESP_OK);
    ASSERT_TRUE(spdlogStateIsClear(driver));
    for (uint8_t i = 0U; i < PMAsic::A3197Proto::MAX_CHIPS; i++)
    {
        ASSERT_EQ(driver.spdlog_timer_start_ms_[i], 0U);
    }

    dirtySpdlogAndRollingState(&driver);
    ASSERT_EQ(driver.softResetProtocol(), ESP_OK);
    ASSERT_TRUE(spdlogStateIsClear(driver));
    for (uint8_t i = 0U; i < PMAsic::A3197Proto::MAX_CHIPS; i++)
    {
        ASSERT_EQ(driver.spdlog_timer_start_ms_[i], 0U);
    }

    dirtySpdlogAndRollingState(&driver);
    ASSERT_EQ(driver.flushWork(), ESP_OK);
    ASSERT_TRUE(rollingDispatchIsClear(driver));

    dirtySpdlogAndRollingState(&driver);
    test_stubs::timer::setTimeUs(77'000'000LL);
    driver.resetSpdlogChipState(2U, 77000U);
    ASSERT_EQ(driver.spdlog_miss_count_[2], 0U);
    ASSERT_EQ(driver.spdlog_chip_rate_hps_[2], 0U);
    ASSERT_TRUE(driver.chip_quality_cache_[2] == -1.0f);
    ASSERT_EQ(driver.spdlog_timer_start_ms_[2], 77000U);
    ASSERT_EQ(driver.spdlog_miss_count_[1], 4U); // other chips untouched
}

PM_HOST_TEST_MAIN()
