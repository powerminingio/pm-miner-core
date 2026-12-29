// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file serial_commands.h
 * @brief Line commands over the USB serial console, for demos and UI testing
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "esp_err.h"

namespace PMMining
{
class MiningCoordinator;
}

namespace PMMain
{

/**
 * @brief Start the task that reads line commands from the USB serial console
 *
 * "block_found" plays the Block Found celebration without a block, "personal_best"
 * the new-best-share moment. Nothing touches mining.
 *
 * @param coordinator The mining coordinator the commands act on (TaskManager's
 *                    binding); nullptr: each command answers "not running"
 * @return ESP_OK, or ESP_ERR_NO_MEM if the task could not be created
 */
esp_err_t startSerialCommands(PMMining::MiningCoordinator *coordinator);

} // namespace PMMain
