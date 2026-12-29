// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file board_info_stub.cpp
 * @brief Minimal BoardConfig::getBoardInfo() for host tests
 *
 * The generated board_config.cpp needs C++20 designated initializers and the
 * ESP-IDF GPIO enums, so it is not worth linking for a protocol test. Sv2Client
 * only reads the board's ota_id, to fill SetupConnection.hardware_version.
 *
 * Test scaffolding only -- never compiled into firmware.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "core/generated/board_config.h"

namespace BoardConfig
{

const BoardInfo *getBoardInfo()
{
    static const BoardInfo s_info = {"host_test_board", "esp32s3", "host", "Host test board",
                                     "host_test"};
    return &s_info;
}

} // namespace BoardConfig
