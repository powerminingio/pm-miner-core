// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file system_init.h
 * @brief System Initialization
 *
 * Initializes all hardware and software components based on
 * the board configuration.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "esp_err.h"

namespace PMMain
{

/**
 * @brief Initialize all system hardware and components
 *
 * Phases, as system_init.cpp logs them:
 * - Start the stratum control task. It idles until the network is up and is what
 *   connects to a pool later; systemInit() itself never connects one.
 * - 1: configuration (NVS, persisted settings)
 * - 2: HAL (I2C, UART, GPIO); 2b: early power domain
 * - 3: create every component instance, and the gateway
 * - 4a: display and physical UI (startup splash), then the boot holds (no USB-PD
 *   contract, boot-loop guard)
 * - 4b: auxiliary rails
 * - 4c: hash-engine VR and ASIC power sequencing, then the boot hash-power gate
 * - the gateway: dependencies bound, initialised and started
 * - 4e: the remaining components in the generated init order
 * - 5: self-test, when NVS "self_test" is set
 *
 * @return ESP_OK on success
 */
esp_err_t systemInit();

/**
 * @brief After a failed systemInit(): hashing off, network and web up
 *
 * @param boot_err What systemInit() returned
 * @return ESP_OK once Wi-Fi, the gateway and the web server are running
 */
esp_err_t enterSafeMode(esp_err_t boot_err);

} // namespace PMMain
