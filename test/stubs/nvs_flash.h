// SPDX-License-Identifier: GPL-3.0-only
// Minimal ESP-IDF nvs_flash.h stub for host tests (see nvs.h for the store).
#pragma once

#include "nvs.h"

inline esp_err_t nvs_flash_init()
{
    auto &s = test_stubs::nvs::state();
    s.flash_init_count += 1U;
    const esp_err_t err = s.flash_init_result;
    s.flash_init_result = ESP_OK;
    return err;
}

inline esp_err_t nvs_flash_erase()
{
    auto &s = test_stubs::nvs::state();
    s.flash_erase_count += 1U;
    s.entries.clear();
    return ESP_OK;
}
