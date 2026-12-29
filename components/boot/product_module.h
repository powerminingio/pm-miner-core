// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file product_module.h
 * @brief Where a product adds its own components to the boot
 *
 * The base firmware boots, mines and serves the REST API without one. A product (its
 * screens, touch, LEDs, web pages) implements IProductModule in a component of its own and
 * registers it with a static ProductModuleRegistrar; that component needs WHOLE_ARCHIVE, or
 * the linker drops the registrar.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "boot/driver_bringup.h"
#include "esp_err.h"

namespace PMGateway
{
class DeviceGateway;
}
namespace PMMining
{
class MiningCoordinator;
}

namespace PMMain
{

/// What the boot has created when the product's turn comes. All of it outlives the boot.
struct ProductContext
{
    const DriverBringup::Lists *drivers;
    PMGateway::DeviceGateway *gateway;
    PMMining::MiningCoordinator *mining;
    PMDisplayUI::ButtonInputRouter *buttons;
};

struct ProductBringUp
{
    bool display_up;   ///< Every display runs (or the board has none)
    bool pixel_led_up; ///< Every LED string runs (or the board has none)
    /// The self-test draws on the display later in this boot: keep off it until startDeferred().
    bool self_test;
};

class IProductModule
{
  public:
    virtual ~IProductModule() = default;

    /// Create, register and bind. Runs once, before the web server exists, so HTTP routes
    /// are added here. An error ends the boot in safe mode.
    virtual esp_err_t create(const ProductContext &context) = 0;
    /// Initialize and start, right after the displays, LEDs and buttons. A part that fails
    /// is reported as a fault; the miner works without it.
    virtual void bringUp(const ProductBringUp &state) = 0;
    /// Start what bringUp() held back for the self-test. Safe mode calls it too, on any
    /// boot, so it does nothing when nothing was held back.
    virtual void startDeferred() = 0;
};

/// Registers the image's one product module from a static object.
class ProductModuleRegistrar
{
  public:
    explicit ProductModuleRegistrar(IProductModule &module);
};

/// nullptr when the image has none.
IProductModule *productModule();

/**
 * @brief Runs instead of the normal boot when CONFIG_PM_BOOT_OVERRIDE is set
 *
 * Defined by the component whose Kconfig option selects that symbol. No safe mode and no
 * system tasks follow: after an error the image waits for a reflash.
 */
esp_err_t bootOverride();

} // namespace PMMain
