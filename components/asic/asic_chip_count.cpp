// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file asic_chip_count.cpp
 * @brief Report a chain on which fewer chips answered than the board declares
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "asic_chip_count.h"

#include <cstdio>

#include "core/fault_registry.h"
#include "esp_log.h"

namespace PMAsic
{

namespace
{
constexpr const char *TAG = "AsicChipCount";
}

bool reportChipCountShortfall(const IAsicDriver &asic)
{
    const uint8_t declared = asic.getDeclaredChipCount();
    const uint8_t answered = asic.getChipCount();
    if ((declared == 0U) || (answered >= declared))
    {
        return false;
    }

    const char *name = (asic.getName() != nullptr) ? asic.getName() : "?";
    char detail[PMCore::kFaultDetailMaxChars] = {};
    (void)std::snprintf(detail, sizeof(detail), "%s: %u of %u chips", name,
                        static_cast<unsigned int>(answered), static_cast<unsigned int>(declared));
    ESP_LOGW(TAG, "%s", detail);
    (void)PMCore::FaultRegistry::instance().raise(PMCore::FaultCode::ASIC_CHIP_COUNT_MISMATCH,
                                                  detail);
    return true;
}

} // namespace PMAsic
