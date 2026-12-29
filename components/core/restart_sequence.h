// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file restart_sequence.h
 * @brief The one quiesce sequence every deliberate restart runs first
 *
 * Mining loops stop first, then ASIC I/O, then the voltage regulators, so no
 * rail is cut under a chip that is still being driven. Used by the reboot
 * endpoint and action, OTA, factory reset, the Wi-Fi stack's last resort, the
 * thermal_mon stall restart, the ASIC recovery reboot and the BLE RESTART command.
 *
 * Blocks for a few hundred ms; call from a task (never an ISR or a timer that
 * others depend on promptly), then esp_restart().
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstdint>

namespace PMCore
{

/**
 * @brief Stop mining, then ASICs, then VRs
 *
 * @param reason Logged with the sequence (may be nullptr)
 * @param reply_grace_ms Wait before stopping anything, so an HTTP reply that
 *        triggered the restart can leave first; 0 when there is none
 */
void runCoordinatedQuiesce(const char *reason, uint32_t reply_grace_ms);

} // namespace PMCore
