// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file json_writer.cpp
 * @brief Bounded JSON writer implementation.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "helpers/json/json_writer.h"
#include <cstdio>

namespace PMHelpers
{

JsonWriter::JsonWriter(char *buffer, size_t capacity)
    : buffer_(buffer), capacity_(capacity), length_(0U), overflow_(false)
{
    if (buffer_ != nullptr && capacity_ > 0U)
    {
        buffer_[0] = '\0';
    }
    else
    {
        overflow_ = true;
    }
}

esp_err_t JsonWriter::appendByte(char ch)
{
    if (buffer_ == nullptr || capacity_ == 0U || (length_ + 1U) >= capacity_)
    {
        overflow_ = true;
        return ESP_ERR_NO_MEM;
    }

    buffer_[length_] = ch;
    length_++;
    buffer_[length_] = '\0';
    return ESP_OK;
}

esp_err_t JsonWriter::appendChar(char ch)
{
    return appendByte(ch);
}

esp_err_t JsonWriter::appendRaw(const char *text)
{
    if (text == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    const char *cursor = text;
    while (*cursor != '\0')
    {
        esp_err_t err = appendByte(*cursor);
        if (err != ESP_OK)
        {
            return err;
        }
        cursor++;
    }
    return ESP_OK;
}

esp_err_t JsonWriter::appendString(const char *text)
{
    if (text == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = appendByte('"');
    if (err != ESP_OK)
    {
        return err;
    }

    const char *cursor = text;
    while (*cursor != '\0')
    {
        const unsigned char ch = static_cast<unsigned char>(*cursor);
        if (ch == '"' || ch == '\\')
        {
            err = appendByte('\\');
            if (err == ESP_OK)
            {
                err = appendByte(static_cast<char>(ch));
            }
        }
        else if (ch == '\b')
        {
            err = appendRaw("\\b");
        }
        else if (ch == '\f')
        {
            err = appendRaw("\\f");
        }
        else if (ch == '\n')
        {
            err = appendRaw("\\n");
        }
        else if (ch == '\r')
        {
            err = appendRaw("\\r");
        }
        else if (ch == '\t')
        {
            err = appendRaw("\\t");
        }
        else if (ch < 0x20U)
        {
            char escaped[7] = {};
            int written = std::snprintf(escaped, sizeof(escaped), "\\u%04x",
                                        static_cast<unsigned int>(ch));
            if (written != 6)
            {
                overflow_ = true;
                return ESP_FAIL;
            }
            err = appendRaw(escaped);
        }
        else
        {
            err = appendByte(static_cast<char>(ch));
        }

        if (err != ESP_OK)
        {
            return err;
        }
        cursor++;
    }

    return appendByte('"');
}

esp_err_t JsonWriter::appendSigned(int64_t value)
{
    char number[24] = {};
    int written = std::snprintf(number, sizeof(number), "%lld",
                                static_cast<long long>(value));
    if (written <= 0 || static_cast<size_t>(written) >= sizeof(number))
    {
        overflow_ = true;
        return ESP_FAIL;
    }
    return appendRaw(number);
}

} // namespace PMHelpers
