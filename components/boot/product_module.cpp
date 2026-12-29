// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file product_module.cpp
 * @brief The registered product module
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "product_module.h"
#include "esp_log.h"

static const char *TAG = "ProductModule";

namespace PMMain
{

/// Constant-initialised, so a registrar in any other file may run first.
static IProductModule *s_module = nullptr;

ProductModuleRegistrar::ProductModuleRegistrar(IProductModule &module)
{
    if (s_module != nullptr)
    {
        ESP_LOGE(TAG, "A second product module is linked in; it is ignored");
        return;
    }
    s_module = &module;
}

IProductModule *productModule()
{
    return s_module;
}

} // namespace PMMain
