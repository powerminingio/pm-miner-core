// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_share_scoreboard.cpp
 * @brief Host-based tests for the Top-N best share scoreboard
 *
 * The firmware keeps its own ranking of the best shares it has found (pools do not
 * track this per device) and persists it in NVS as a fixed little-endian blob. These
 * tests pin the ranking rules and the blob format so a firmware update can read back
 * what the previous build wrote.
 */

#include "mining/share_scoreboard.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include "host_test.h"

using PMMining::SHARE_SCOREBOARD_BLOB_BYTES;
using PMMining::SHARE_SCOREBOARD_SIZE;
using PMMining::ShareScoreboard;
using PMMining::shareScoreboardCount;
using PMMining::shareScoreboardDecode;
using PMMining::shareScoreboardEncode;
using PMMining::shareScoreboardInsert;

TEST(empty_scoreboard_has_no_entries)
{
    const ShareScoreboard board = {};
    ASSERT_EQ(shareScoreboardCount(&board), 0U);
}

TEST(entries_are_ranked_highest_first)
{
    ShareScoreboard board = {};
    ASSERT_TRUE(shareScoreboardInsert(&board, 200U, 2U));
    ASSERT_TRUE(shareScoreboardInsert(&board, 500U, 5U));
    ASSERT_TRUE(shareScoreboardInsert(&board, 300U, 3U));

    ASSERT_EQ(shareScoreboardCount(&board), 3U);
    ASSERT_EQ(board.entries[0].difficulty, 500U);
    ASSERT_EQ(board.entries[0].ntime, 5U);
    ASSERT_EQ(board.entries[1].difficulty, 300U);
    ASSERT_EQ(board.entries[1].ntime, 3U);
    ASSERT_EQ(board.entries[2].difficulty, 200U);
    ASSERT_EQ(board.entries[2].ntime, 2U);
}

TEST(better_share_pushes_out_the_lowest)
{
    ShareScoreboard board = {};
    (void)shareScoreboardInsert(&board, 300U, 3U);
    (void)shareScoreboardInsert(&board, 200U, 2U);
    (void)shareScoreboardInsert(&board, 100U, 1U);

    ASSERT_TRUE(shareScoreboardInsert(&board, 250U, 25U));
    ASSERT_EQ(board.entries[0].difficulty, 300U);
    ASSERT_EQ(board.entries[1].difficulty, 250U);
    ASSERT_EQ(board.entries[1].ntime, 25U);
    ASSERT_EQ(board.entries[2].difficulty, 200U);
}

TEST(share_below_the_board_is_ignored)
{
    ShareScoreboard board = {};
    (void)shareScoreboardInsert(&board, 300U, 3U);
    (void)shareScoreboardInsert(&board, 200U, 2U);
    (void)shareScoreboardInsert(&board, 100U, 1U);
    const ShareScoreboard before = board;

    ASSERT_TRUE(!shareScoreboardInsert(&board, 50U, 9U));
    ASSERT_TRUE(std::memcmp(&before, &board, sizeof(board)) == 0);
}

TEST(tie_keeps_the_first_found)
{
    ShareScoreboard board = {};
    (void)shareScoreboardInsert(&board, 300U, 3U);
    (void)shareScoreboardInsert(&board, 200U, 2U);
    (void)shareScoreboardInsert(&board, 100U, 1U);

    // Equal to #3: does not displace it.
    ASSERT_TRUE(!shareScoreboardInsert(&board, 100U, 99U));
    ASSERT_EQ(board.entries[2].ntime, 1U);

    // Equal to #1: ranks below it.
    ASSERT_TRUE(shareScoreboardInsert(&board, 300U, 33U));
    ASSERT_EQ(board.entries[0].ntime, 3U);
    ASSERT_EQ(board.entries[1].difficulty, 300U);
    ASSERT_EQ(board.entries[1].ntime, 33U);
    ASSERT_EQ(board.entries[2].difficulty, 200U);
}

TEST(zero_difficulty_and_null_are_rejected)
{
    ShareScoreboard board = {};
    ASSERT_TRUE(!shareScoreboardInsert(&board, 0U, 1U));
    ASSERT_TRUE(!shareScoreboardInsert(nullptr, 100U, 1U));
    ASSERT_EQ(shareScoreboardCount(&board), 0U);
    ASSERT_EQ(shareScoreboardCount(nullptr), 0U);
}

TEST(full_uint64_range_is_kept)
{
    ShareScoreboard board = {};
    const uint64_t above_uint32 = 2540000000ULL * 4ULL; // ~10.2 G, beyond the old u32 cap
    ASSERT_TRUE(shareScoreboardInsert(&board, above_uint32, 7U));
    ASSERT_TRUE(shareScoreboardInsert(&board, UINT64_MAX, 8U));
    ASSERT_EQ(board.entries[0].difficulty, UINT64_MAX);
    ASSERT_EQ(board.entries[1].difficulty, above_uint32);
}

TEST(blob_round_trips)
{
    ShareScoreboard board = {};
    (void)shareScoreboardInsert(&board, 0x0123456789ABCDEFULL, 0xA1B2C3D4U);
    (void)shareScoreboardInsert(&board, 394060000ULL, 1790873480U);

    uint8_t blob[SHARE_SCOREBOARD_BLOB_BYTES] = {};
    ASSERT_TRUE(shareScoreboardEncode(&board, blob, sizeof(blob)));

    ShareScoreboard restored = {};
    ASSERT_TRUE(shareScoreboardDecode(blob, sizeof(blob), &restored));
    ASSERT_EQ(shareScoreboardCount(&restored), 2U);
    ASSERT_TRUE(std::memcmp(&board, &restored, sizeof(board)) == 0);
}

TEST(blob_layout_is_fixed_little_endian)
{
    // Pinned so a later firmware can always read what an earlier one wrote.
    ShareScoreboard board = {};
    (void)shareScoreboardInsert(&board, 0x0102030405060708ULL, 0x0A0B0C0DU);

    uint8_t blob[SHARE_SCOREBOARD_BLOB_BYTES] = {};
    ASSERT_TRUE(shareScoreboardEncode(&board, blob, sizeof(blob)));
    ASSERT_EQ(SHARE_SCOREBOARD_BLOB_BYTES, 37U);
    const uint8_t expected_head[13] = {0x01, 0x08, 0x07, 0x06, 0x05, 0x04, 0x03,
                                       0x02, 0x01, 0x0D, 0x0C, 0x0B, 0x0A};
    ASSERT_TRUE(std::memcmp(blob, expected_head, sizeof(expected_head)) == 0);
    for (size_t i = sizeof(expected_head); i < sizeof(blob); i++)
    {
        ASSERT_EQ(blob[i], 0U);
    }
}

TEST(encode_rejects_short_buffer)
{
    const ShareScoreboard board = {};
    uint8_t blob[SHARE_SCOREBOARD_BLOB_BYTES - 1U] = {};
    ASSERT_TRUE(!shareScoreboardEncode(&board, blob, sizeof(blob)));
}

TEST(decode_rejects_unknown_format)
{
    ShareScoreboard board = {};
    (void)shareScoreboardInsert(&board, 100U, 1U);
    uint8_t blob[SHARE_SCOREBOARD_BLOB_BYTES] = {};
    ASSERT_TRUE(shareScoreboardEncode(&board, blob, sizeof(blob)));

    ShareScoreboard restored = {};
    ASSERT_TRUE(!shareScoreboardDecode(blob, sizeof(blob) - 1U, &restored));
    ASSERT_EQ(shareScoreboardCount(&restored), 0U);

    blob[0] = 0x02;
    ASSERT_TRUE(!shareScoreboardDecode(blob, sizeof(blob), &restored));
    ASSERT_EQ(shareScoreboardCount(&restored), 0U);

    ASSERT_TRUE(!shareScoreboardDecode(nullptr, sizeof(blob), &restored));
}

TEST(decode_reranks_unsorted_blob)
{
    // Hand-built blob with entries out of order and a gap: decode must still rank.
    uint8_t blob[SHARE_SCOREBOARD_BLOB_BYTES] = {};
    blob[0] = 0x01;
    blob[1] = 10U;          // entry 0: difficulty 10, ntime 1
    blob[9] = 1U;
    blob[1 + 24] = 30U;     // entry 2: difficulty 30, ntime 3 (entry 1 left empty)
    blob[9 + 24] = 3U;

    ShareScoreboard restored = {};
    ASSERT_TRUE(shareScoreboardDecode(blob, sizeof(blob), &restored));
    ASSERT_EQ(shareScoreboardCount(&restored), 2U);
    ASSERT_EQ(restored.entries[0].difficulty, 30U);
    ASSERT_EQ(restored.entries[0].ntime, 3U);
    ASSERT_EQ(restored.entries[1].difficulty, 10U);
    ASSERT_EQ(restored.entries[2].difficulty, 0U);
}

PM_HOST_TEST_MAIN()
