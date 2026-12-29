// SPDX-License-Identifier: GPL-3.0-only
// Minimal ESP-IDF esp_log.h stub for host tests
#pragma once

#include <cstdarg>

/// esp_log's output hook (a log bridge installs one); kept for tests to call.
typedef int (*vprintf_like_t)(const char *, va_list);

namespace test_stubs
{
namespace log
{
inline vprintf_like_t &vprintfHook()
{
    static vprintf_like_t hook = nullptr;
    return hook;
}
} // namespace log
} // namespace test_stubs

inline vprintf_like_t esp_log_set_vprintf(vprintf_like_t func)
{
    const vprintf_like_t previous = test_stubs::log::vprintfHook();
    test_stubs::log::vprintfHook() = func;
    return previous;
}

#define ESP_LOG_NONE 0
#define ESP_LOG_ERROR 1
#define ESP_LOG_WARN 2
#define ESP_LOG_INFO 3
#define ESP_LOG_DEBUG 4
#define ESP_LOG_VERBOSE 5

#define ESP_LOGI(tag, fmt, ...)
#define ESP_LOGW(tag, fmt, ...)
#define ESP_LOGE(tag, fmt, ...)
#define ESP_LOGD(tag, fmt, ...)
#define ESP_LOG_BUFFER_HEX_LEVEL(tag, buffer, buff_len, level)
