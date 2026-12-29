// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file ui_device_types.h
 * @brief UI device component types and task priority
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "freertos/FreeRTOS.h"

namespace PMDisplayUI
{

// Display UI and IRQ-driven touch tasks share this priority (below mining/thermal/ASIC).
static constexpr UBaseType_t kPhysicalUiTaskPriority = 3U;

static constexpr const char *PHYSICAL_UI_INPUT_COMPONENT_TYPE = "physical_ui_input";
/// Touch panels have their own type and fault code; the product module brings them up.
static constexpr const char *TOUCH_INPUT_COMPONENT_TYPE = "touch_input";
static constexpr const char *PHYSICAL_UI_INPUT_PLATFORM_GPIO_BUTTON = "gpio_button";

} // namespace PMDisplayUI
