// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file share_scoreboard.h
 * @brief Fixed-size Top-N leaderboard of best share difficulties, host-testable
 *
 * Mirrors the ESP-Miner (AxeOS) scoreboard: the device keeps its own ranking of
 * the highest-difficulty shares it has found, persisted in NVS so it survives
 * reboots, OTA updates and pool changes. Pools do not track per-device best shares. The idea and
 * the API format are ESP-Miner's (GPL-3.0), the code is our own.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace PMMining
{

/// Number of ranked entries kept.
static constexpr size_t SHARE_SCOREBOARD_SIZE = 3U;

/// Serialised layout: 1 version byte + per entry (u64 difficulty LE, u32 ntime LE).
static constexpr uint8_t SHARE_SCOREBOARD_BLOB_VERSION = 1U;
static constexpr size_t SHARE_SCOREBOARD_ENTRY_BYTES = 12U;
static constexpr size_t SHARE_SCOREBOARD_BLOB_BYTES =
    1U + (SHARE_SCOREBOARD_SIZE * SHARE_SCOREBOARD_ENTRY_BYTES);

struct ShareScoreboardEntry
{
    /// Exact share difficulty, floor(diff1_target / hash). 0 marks an empty slot.
    uint64_t difficulty;
    /// Block header ntime of the share (Unix seconds, pool-supplied).
    uint32_t ntime;
};

/**
 * @brief Ranked entries, highest difficulty first; empty slots trail with difficulty 0.
 *
 * A plain aggregate on purpose: the all-zero state is a valid empty scoreboard.
 * Use only through the functions below.
 */
struct ShareScoreboard
{
    ShareScoreboardEntry entries[SHARE_SCOREBOARD_SIZE];
};

/**
 * @brief Insert a share if it ranks within the Top-N.
 *
 * A share equal to an existing entry ranks below it (first found keeps its place).
 *
 * @return true if the scoreboard changed (caller should persist it)
 */
bool shareScoreboardInsert(ShareScoreboard *board, uint64_t difficulty, uint32_t ntime);

/** @brief Number of non-empty entries. */
size_t shareScoreboardCount(const ShareScoreboard *board);

/**
 * @brief Serialise to a fixed little-endian blob (independent of struct padding).
 * @param out     Destination buffer
 * @param out_len Capacity of @p out; must be at least SHARE_SCOREBOARD_BLOB_BYTES
 * @return true on success
 */
bool shareScoreboardEncode(const ShareScoreboard *board, uint8_t *out, size_t out_len);

/**
 * @brief Restore from a blob written by shareScoreboardEncode().
 *
 * Entries are re-inserted, so an unsorted or partially corrupt blob still yields a
 * valid ranking. On any format mismatch @p board is left empty.
 *
 * @return true if the blob was recognised
 */
bool shareScoreboardDecode(const uint8_t *blob, size_t blob_len, ShareScoreboard *board);

} // namespace PMMining
