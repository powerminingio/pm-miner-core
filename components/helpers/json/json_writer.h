// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file json_writer.h
 * @brief Bounded JSON writer for fixed caller-owned buffers.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "esp_err.h"
#include <cstddef>
#include <cstdint>

namespace PMHelpers
{

class JsonWriter
{
  public:
    JsonWriter(char *buffer, size_t capacity);

    esp_err_t appendRaw(const char *text);
    esp_err_t appendChar(char ch);
    esp_err_t appendString(const char *text);
    esp_err_t appendSigned(int64_t value);

    const char *c_str() const
    {
        return buffer_;
    }

    size_t length() const
    {
        return length_;
    }

    bool ok() const
    {
        return !overflow_;
    }

  private:
    esp_err_t appendByte(char ch);

    char *buffer_;
    size_t capacity_;
    size_t length_;
    bool overflow_;
};

} // namespace PMHelpers
