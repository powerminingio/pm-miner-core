// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file share_scoreboard.cpp
 * @brief Fixed-size Top-N leaderboard of best share difficulties
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "share_scoreboard.h"

namespace PMMining
{

bool shareScoreboardInsert(ShareScoreboard *board, uint64_t difficulty, uint32_t ntime)
{
    if ((board == nullptr) || (difficulty == 0U))
    {
        return false;
    }

    size_t rank = SHARE_SCOREBOARD_SIZE;
    for (size_t i = 0U; i < SHARE_SCOREBOARD_SIZE; i++)
    {
        if (difficulty > board->entries[i].difficulty)
        {
            rank = i;
            break;
        }
    }
    if (rank == SHARE_SCOREBOARD_SIZE)
    {
        return false;
    }

    for (size_t i = SHARE_SCOREBOARD_SIZE - 1U; i > rank; i--)
    {
        board->entries[i] = board->entries[i - 1U];
    }
    board->entries[rank].difficulty = difficulty;
    board->entries[rank].ntime = ntime;
    return true;
}

size_t shareScoreboardCount(const ShareScoreboard *board)
{
    if (board == nullptr)
    {
        return 0U;
    }

    size_t count = 0U;
    while ((count < SHARE_SCOREBOARD_SIZE) && (board->entries[count].difficulty != 0U))
    {
        count++;
    }
    return count;
}

bool shareScoreboardEncode(const ShareScoreboard *board, uint8_t *out, size_t out_len)
{
    if ((board == nullptr) || (out == nullptr) || (out_len < SHARE_SCOREBOARD_BLOB_BYTES))
    {
        return false;
    }

    out[0] = SHARE_SCOREBOARD_BLOB_VERSION;
    size_t offset = 1U;
    for (size_t i = 0U; i < SHARE_SCOREBOARD_SIZE; i++)
    {
        const uint64_t difficulty = board->entries[i].difficulty;
        for (size_t b = 0U; b < 8U; b++)
        {
            out[offset + b] = static_cast<uint8_t>((difficulty >> (8U * b)) & 0xFFU);
        }
        const uint32_t ntime = board->entries[i].ntime;
        for (size_t b = 0U; b < 4U; b++)
        {
            out[offset + 8U + b] = static_cast<uint8_t>((ntime >> (8U * b)) & 0xFFU);
        }
        offset += SHARE_SCOREBOARD_ENTRY_BYTES;
    }
    return true;
}

bool shareScoreboardDecode(const uint8_t *blob, size_t blob_len, ShareScoreboard *board)
{
    if (board == nullptr)
    {
        return false;
    }
    *board = {};

    if ((blob == nullptr) || (blob_len != SHARE_SCOREBOARD_BLOB_BYTES) ||
        (blob[0] != SHARE_SCOREBOARD_BLOB_VERSION))
    {
        return false;
    }

    size_t offset = 1U;
    for (size_t i = 0U; i < SHARE_SCOREBOARD_SIZE; i++)
    {
        uint64_t difficulty = 0U;
        for (size_t b = 0U; b < 8U; b++)
        {
            difficulty |= static_cast<uint64_t>(blob[offset + b]) << (8U * b);
        }
        uint32_t ntime = 0U;
        for (size_t b = 0U; b < 4U; b++)
        {
            ntime |= static_cast<uint32_t>(blob[offset + 8U + b]) << (8U * b);
        }
        (void)shareScoreboardInsert(board, difficulty, ntime);
        offset += SHARE_SCOREBOARD_ENTRY_BYTES;
    }
    return true;
}

} // namespace PMMining
