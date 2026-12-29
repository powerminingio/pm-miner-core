// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file power_domain_nvs_keys.h
 * @brief NVS keys of the requested USB-PD contract
 *
 * The one definition of each key. Boot (system_init) creates the first power
 * domain with them; the gateway reports and writes them (they apply on the
 * next boot).
 *
 * The key strings are stored on devices in use: they never change.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

namespace PMPowerDomain
{

inline constexpr const char *NVS_KEY_PD_REQUESTED_VOLTAGE_MV = "pd_req_mv";
inline constexpr const char *NVS_KEY_PD_REQUESTED_CURRENT_MA = "pd_req_ma";

} // namespace PMPowerDomain
