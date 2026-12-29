// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file asic_frequency_applier.h
 * @brief What DvfsController needs from the mining coordinator: a clock change on the chain
 *
 * MiningCoordinator implements it (adjustFrequency() enforces the hash-power gate and the
 * maintenance guard, then DvfsController::applyChainFrequency() moves the PLLs). DvfsController
 * depends on this interface only, so the host tests bind a fake.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "esp_err.h"
#include <cstdint>

namespace PMMining
{

class IAsicFrequencyApplier
{
  public:
    virtual ~IAsicFrequencyApplier() = default;

    /**
     * @brief Set every ASIC's frequency on the running chain
     *
     * @param freq_mhz Target frequency in MHz
     * @return ESP_OK on success; ESP_ERR_INVALID_STATE while the chain cannot take it
     */
    virtual esp_err_t adjustFrequency(uint32_t freq_mhz) = 0;
};

} // namespace PMMining
