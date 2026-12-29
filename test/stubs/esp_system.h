// SPDX-License-Identifier: GPL-3.0-only
// Minimal ESP-IDF esp_system.h stub for host tests
#pragma once

#include "esp_err.h"

typedef enum
{
    ESP_RST_UNKNOWN,
    ESP_RST_POWERON,
    ESP_RST_EXT,
    ESP_RST_SW,
    ESP_RST_PANIC,
    ESP_RST_INT_WDT,
    ESP_RST_TASK_WDT,
    ESP_RST_WDT,
    ESP_RST_DEEPSLEEP,
    ESP_RST_BROWNOUT,
    ESP_RST_SDIO,
    ESP_RST_USB,
    ESP_RST_JTAG,
    ESP_RST_EFUSE,
    ESP_RST_PWR_GLITCH,
    ESP_RST_CPU_LOCKUP,
} esp_reset_reason_t;

namespace test_stubs
{
namespace system
{
inline esp_reset_reason_t &resetReason()
{
    static esp_reset_reason_t reason = ESP_RST_POWERON;
    return reason;
}

inline unsigned &restartCount()
{
    static unsigned count = 0U;
    return count;
}
} // namespace system
} // namespace test_stubs

inline esp_reset_reason_t esp_reset_reason(void)
{
    return test_stubs::system::resetReason();
}

inline void esp_restart(void)
{
    ++test_stubs::system::restartCount();
}

typedef void (*shutdown_handler_t)(void);

inline esp_err_t esp_register_shutdown_handler(shutdown_handler_t handler)
{
    (void)handler;
    return ESP_OK;
}
