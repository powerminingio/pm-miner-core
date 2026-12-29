// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file optional_bringup.h
 * @brief Bringing up the parts a miner can work without
 *
 * A display, LED string, button, touch panel or log mirror that fails is reported with a
 * fault and the boot carries on (docs/ERROR_HANDLING.md, "Optional peripheral fails").
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "esp_err.h"
#include <cstdint>

namespace PMMain
{

/// Raise the fault of an optional part that did not come up. A display, an LED string and a
/// touch panel have their own codes; any other type is `peripheral_init_failed`.
void raiseOptionalComponentFault(const char *type, const char *name, esp_err_t err);

/// The halves of an optional type's bring-up, when something has to run between them.
enum class OptionalPhase : uint8_t
{
    INITIALIZE,
    START,
};

/**
 * @brief Initialize, or start, every component of an optional type
 *
 * A component that fails is reported (raiseOptionalComponentFault()) and the boot carries
 * on, so there is nothing to return. bringUpOptionalType() does both halves per component
 * instead.
 */
void runOptionalPhase(const char *type, OptionalPhase phase);

/**
 * @brief Initialize and start every component of an optional output type
 *
 * A component that fails is reported (`display_init_failed`, `led_init_failed`,
 * otherwise `peripheral_init_failed`; detail: the component and the error), is
 * not started, and the boot carries on.
 *
 * @return true when every component of the type is running (or none exists)
 */
bool bringUpOptionalType(const char *type);

} // namespace PMMain
