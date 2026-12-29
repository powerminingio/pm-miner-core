// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file optional_bringup.cpp
 * @brief Bringing up the parts a miner can work without
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "optional_bringup.h"
#include "core/component_registry.h"
#include "core/config_manager.h"
#include "core/fault_injection.h"
#include "core/fault_registry.h"
#include "ui_devices/ui_device_types.h"
#include "esp_log.h"
#include <cstddef>
#include <cstdio>
#include <cstring>

static const char *TAG = "OptionalBringup";

namespace PMMain
{

void raiseOptionalComponentFault(const char *type, const char *name, esp_err_t err)
{
    PMCore::FaultCode code = PMCore::FaultCode::PERIPHERAL_INIT_FAILED;
    if (std::strcmp(type, PMDisplayUI::TOUCH_INPUT_COMPONENT_TYPE) == 0)
    {
        code = PMCore::FaultCode::TOUCH_INIT_FAILED;
    }
    else if (std::strcmp(type, "display") == 0)
    {
        code = PMCore::FaultCode::DISPLAY_INIT_FAILED;
    }
    else if (std::strcmp(type, "pixel_led") == 0)
    {
        code = PMCore::FaultCode::LED_INIT_FAILED;
    }
    else
    {
        // Any other optional part keeps peripheral_init_failed.
    }
    char detail[PMCore::kFaultDetailMaxChars] = {};
    std::snprintf(detail, sizeof(detail), "%s/%s: %s", type, (name != nullptr) ? name : "?",
                  esp_err_to_name(err));
    (void)PMCore::FaultRegistry::instance().raise(code, detail);
}

void runOptionalPhase(const char *type, OptionalPhase phase)
{
    const bool initialize = (phase == OptionalPhase::INITIALIZE);
    for (auto *component : PMCore::ComponentRegistry::instance().getComponentsByType(type))
    {
        if (component == nullptr)
        {
            continue;
        }

        const char *name = component->getName();
        const esp_err_t err = initialize ? component->initialize() : component->start();
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "Optional component %s failed %s/%s: %s", initialize ? "init" : "start",
                     type, name, esp_err_to_name(err));
            raiseOptionalComponentFault(type, name, err);
        }
    }
}

/// Optional output types (docs/ERROR_HANDLING.md, "Optional peripheral fails"): a dead OLED, LED string or
/// log mirror does not end the boot. Bit order is the debug_peripheral_fail mask.
static constexpr const char *kOptionalOutputTypes[] = {
    "display", "pixel_led", "physical_ui", "pixel_led_ui", "telemetry",
};

/// True when a test image was asked to fail @p type's init (never in a release image).
static bool debugPeripheralFailRequested(const char *type)
{
#if defined(CONFIG_PM_DEBUG_FAULT_INJECTION) && CONFIG_PM_DEBUG_FAULT_INJECTION
    uint32_t mask = 0U;
    PMCore::ConfigManager::instance().getUint32(PMCore::NVS_KEY_DEBUG_PERIPHERAL_FAIL, &mask, 0U,
                                                false);
    for (size_t i = 0U; i < (sizeof(kOptionalOutputTypes) / sizeof(kOptionalOutputTypes[0])); i++)
    {
        const uint32_t bit = static_cast<uint32_t>(1U) << static_cast<uint32_t>(i);
        if ((std::strcmp(type, kOptionalOutputTypes[i]) == 0) && ((mask & bit) != 0U))
        {
            return true;
        }
    }
    return false;
#else
    (void)type;
    return false;
#endif
}

bool bringUpOptionalType(const char *type)
{
    auto &registry = PMCore::ComponentRegistry::instance();
    auto components = registry.getComponentsByType(type);
    bool all_up = true;

    for (auto *component : components)
    {
        if (component == nullptr)
        {
            continue;
        }

        const char *name = component->getName();
        ESP_LOGI(TAG, "Initializing %s/%s (optional)", type, name);
        esp_err_t err = ESP_OK;
        if (debugPeripheralFailRequested(type))
        {
            ESP_LOGW(TAG, "TEST IMAGE: failing %s/%s init (%s)", type, name,
                     PMCore::NVS_KEY_DEBUG_PERIPHERAL_FAIL);
            err = ESP_FAIL;
        }
        else
        {
            err = component->initialize();
            if (err == ESP_OK)
            {
                err = component->start();
            }
        }

        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Optional %s/%s did not come up: %s; continuing without it", type,
                     name, esp_err_to_name(err));
            raiseOptionalComponentFault(type, name, err);
            all_up = false;
        }
    }

    return all_up;
}

} // namespace PMMain
