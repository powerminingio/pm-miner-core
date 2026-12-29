// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file json_view.cpp
 * @brief Allocation-free JSON token view implementation.
 */

#include "helpers/json/json_view.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>

namespace PMHelpers
{

static bool isJsonWhitespace(char value)
{
    return value == ' ' || value == '\t' || value == '\r' || value == '\n';
}

static int hexNibble(char value)
{
    if (value >= '0' && value <= '9')
    {
        return value - '0';
    }
    if (value >= 'a' && value <= 'f')
    {
        return value - 'a' + 10;
    }
    if (value >= 'A' && value <= 'F')
    {
        return value - 'A' + 10;
    }
    return -1;
}

/* Decodes the escape whose letter is at json[pos] (just after the backslash), with the
 * string ending at end. Returns how many characters it used after the backslash (1, or 5 for
 * 'u' and its four hex digits), or 0 when it is not a valid escape. A code point above 0x7F
 * becomes '?'. */
static size_t decodeEscape(const char *json, size_t pos, size_t end, char *value)
{
    if (pos >= end)
    {
        return 0U;
    }
    switch (json[pos])
    {
    case '"':
    case '\\':
    case '/':
        *value = json[pos];
        return 1U;
    case 'b':
        *value = '\b';
        return 1U;
    case 'f':
        *value = '\f';
        return 1U;
    case 'n':
        *value = '\n';
        return 1U;
    case 'r':
        *value = '\r';
        return 1U;
    case 't':
        *value = '\t';
        return 1U;
    case 'u':
        break;
    default:
        return 0U;
    }

    if (pos + 4U >= end)
    {
        return 0U;
    }
    int code = 0;
    for (size_t i = 0U; i < 4U; ++i)
    {
        const int nibble = hexNibble(json[pos + 1U + i]);
        if (nibble < 0)
        {
            return 0U;
        }
        code = (code << 4) | nibble;
    }
    *value = (code <= 0x7F) ? static_cast<char>(code) : '?';
    return 5U;
}

static bool isDigit(char value)
{
    return value >= '0' && value <= '9';
}

static bool isJsonNumber(const char *text, size_t length)
{
    size_t pos = 0U;
    if (length == 0U)
    {
        return false;
    }
    if (text[pos] == '-')
    {
        ++pos;
        if (pos >= length)
        {
            return false;
        }
    }
    if (text[pos] == '0')
    {
        ++pos;
    }
    else if (text[pos] >= '1' && text[pos] <= '9')
    {
        while (pos < length && isDigit(text[pos]))
        {
            ++pos;
        }
    }
    else
    {
        return false;
    }
    if (pos < length && text[pos] == '.')
    {
        ++pos;
        if (pos >= length || !isDigit(text[pos]))
        {
            return false;
        }
        while (pos < length && isDigit(text[pos]))
        {
            ++pos;
        }
    }
    if (pos < length && (text[pos] == 'e' || text[pos] == 'E'))
    {
        ++pos;
        if (pos < length && (text[pos] == '+' || text[pos] == '-'))
        {
            ++pos;
        }
        if (pos >= length || !isDigit(text[pos]))
        {
            return false;
        }
        while (pos < length && isDigit(text[pos]))
        {
            ++pos;
        }
    }
    return pos == length;
}

JsonView::JsonView(const char *json, JsonToken *tokens, size_t token_capacity)
    : json_(json), length_(json == nullptr ? 0U : std::strlen(json)), tokens_(tokens),
      token_capacity_(token_capacity), token_count_(0U), cursor_(0U)
{
}

bool JsonView::parse()
{
    if (json_ == nullptr || tokens_ == nullptr || token_capacity_ == 0U)
    {
        return false;
    }

    token_count_ = 0U;
    cursor_ = 0U;

    size_t root_index = 0U;
    skipWhitespace();
    if (!parseValue(-1, &root_index))
    {
        return false;
    }
    skipWhitespace();
    return cursor_ == length_ && root_index == 0U;
}

const JsonToken *JsonView::root() const
{
    return token_count_ > 0U ? &tokens_[0] : nullptr;
}

bool JsonView::objectGet(const JsonToken *object, const char *key, const JsonToken **out_token) const
{
    if (out_token != nullptr)
    {
        *out_token = nullptr;
    }
    if (!isObject(object) || key == nullptr)
    {
        return false;
    }

    const int parent = static_cast<int>(object - tokens_);
    bool is_key = true; // an object's direct children alternate key, value
    for (size_t i = static_cast<size_t>(parent) + 1U; i + 1U < token_count_; ++i)
    {
        if (tokens_[i].parent != parent)
        {
            continue;
        }
        if (!is_key)
        {
            is_key = true;
            continue;
        }
        is_key = false;
        if (tokens_[i].type == JsonTokenType::STRING && stringEquals(&tokens_[i], key))
        {
            if (tokens_[i + 1U].parent == parent)
            {
                if (out_token != nullptr)
                {
                    *out_token = &tokens_[i + 1U];
                }
                return true;
            }
            return false;
        }
    }
    return false;
}

bool JsonView::arrayGet(const JsonToken *array, size_t index, const JsonToken **out_token) const
{
    if (out_token != nullptr)
    {
        *out_token = nullptr;
    }
    if (!isArray(array))
    {
        return false;
    }

    const int parent = static_cast<int>(array - tokens_);
    size_t seen = 0U;
    for (size_t i = 1U; i < token_count_; ++i)
    {
        if (tokens_[i].parent == parent)
        {
            if (seen == index)
            {
                if (out_token != nullptr)
                {
                    *out_token = &tokens_[i];
                }
                return true;
            }
            ++seen;
        }
    }
    return false;
}

size_t JsonView::arraySize(const JsonToken *array) const
{
    return isArray(array) ? array->child_count : 0U;
}

bool JsonView::isObject(const JsonToken *token) const
{
    return token != nullptr && token->type == JsonTokenType::OBJECT;
}

bool JsonView::isArray(const JsonToken *token) const
{
    return token != nullptr && token->type == JsonTokenType::ARRAY;
}

bool JsonView::isString(const JsonToken *token) const
{
    return token != nullptr && token->type == JsonTokenType::STRING;
}

bool JsonView::rawSpan(const JsonToken *token, const char **out_text, size_t *out_len) const
{
    if (token == nullptr || out_text == nullptr || out_len == nullptr ||
        (token->type != JsonTokenType::STRING && token->type != JsonTokenType::PRIMITIVE))
    {
        return false;
    }
    *out_text = &json_[token->start];
    *out_len = token->end - token->start;
    return true;
}

bool JsonView::isNull(const JsonToken *token) const
{
    return token != nullptr && token->type == JsonTokenType::PRIMITIVE &&
           (token->end - token->start) == 4U &&
           std::strncmp(&json_[token->start], "null", 4U) == 0;
}

bool JsonView::stringEquals(const JsonToken *token, const char *value) const
{
    if (!isString(token) || value == nullptr)
    {
        return false;
    }
    const size_t token_len = token->end - token->start;
    return std::strlen(value) == token_len &&
           std::strncmp(&json_[token->start], value, token_len) == 0;
}

bool JsonView::copyString(const JsonToken *token, char *out, size_t out_len) const
{
    if (!isString(token) || out == nullptr || out_len == 0U)
    {
        return false;
    }

    size_t out_pos = 0U;
    for (size_t pos = token->start; pos < token->end; ++pos)
    {
        char value = json_[pos];
        if (value == '\\')
        {
            const size_t consumed = decodeEscape(json_, pos + 1U, token->end, &value);
            if (consumed == 0U)
            {
                return false;
            }
            pos += consumed;
        }

        if (out_pos + 1U >= out_len)
        {
            return false;
        }
        out[out_pos] = value;
        ++out_pos;
    }
    out[out_pos] = '\0';
    return true;
}

bool JsonView::numberToDouble(const JsonToken *token, double *out_value) const
{
    if (token == nullptr || token->type != JsonTokenType::PRIMITIVE || out_value == nullptr ||
        token->end <= token->start)
    {
        return false;
    }

    char buffer[40] = {};
    const size_t len = token->end - token->start;
    if (len >= sizeof(buffer))
    {
        return false;
    }
    std::memcpy(buffer, &json_[token->start], len);
    buffer[len] = '\0';

    char *end_ptr = nullptr;
    errno = 0;
    const double value = std::strtod(buffer, &end_ptr);
    if (errno != 0 || end_ptr == buffer || *end_ptr != '\0')
    {
        return false;
    }
    *out_value = value;
    return true;
}

bool JsonView::numberToInt(const JsonToken *token, int *out_value) const
{
    double value = 0.0;
    if (!numberToDouble(token, &value))
    {
        return false;
    }
    const int int_value = static_cast<int>(value);
    if (static_cast<double>(int_value) != value)
    {
        return false;
    }
    *out_value = int_value;
    return true;
}

bool JsonView::boolValue(const JsonToken *token, bool *out_value) const
{
    if (token == nullptr || token->type != JsonTokenType::PRIMITIVE || out_value == nullptr)
    {
        return false;
    }
    const size_t len = token->end - token->start;
    if (len == 4U && std::strncmp(&json_[token->start], "true", 4U) == 0)
    {
        *out_value = true;
        return true;
    }
    if (len == 5U && std::strncmp(&json_[token->start], "false", 5U) == 0)
    {
        *out_value = false;
        return true;
    }
    return false;
}

bool JsonView::parseValue(int parent, size_t *out_index)
{
    skipWhitespace();
    if (cursor_ >= length_)
    {
        return false;
    }

    switch (json_[cursor_])
    {
    case '{':
        return parseObject(parent, out_index);
    case '[':
        return parseArray(parent, out_index);
    case '"':
        return parseString(parent, out_index);
    default:
        return parsePrimitive(parent, out_index);
    }
}

bool JsonView::parseObject(int parent, size_t *out_index)
{
    size_t object_index = 0U;
    if (!addToken(JsonTokenType::OBJECT, cursor_, cursor_, parent, &object_index))
    {
        return false;
    }
    ++cursor_;
    skipWhitespace();
    if (cursor_ < length_ && json_[cursor_] == '}')
    {
        ++cursor_;
        tokens_[object_index].end = cursor_;
        *out_index = object_index;
        return true;
    }

    while (cursor_ < length_)
    {
        size_t key_index = 0U;
        if (json_[cursor_] != '"' || !parseString(static_cast<int>(object_index), &key_index))
        {
            return false;
        }
        skipWhitespace();
        if (cursor_ >= length_ || json_[cursor_] != ':')
        {
            return false;
        }
        ++cursor_;
        size_t value_index = 0U;
        if (!parseValue(static_cast<int>(object_index), &value_index))
        {
            return false;
        }
        skipWhitespace();
        if (cursor_ < length_ && json_[cursor_] == ',')
        {
            ++cursor_;
            skipWhitespace();
            continue;
        }
        if (cursor_ < length_ && json_[cursor_] == '}')
        {
            ++cursor_;
            tokens_[object_index].end = cursor_;
            *out_index = object_index;
            return true;
        }
        return false;
    }
    return false;
}

bool JsonView::parseArray(int parent, size_t *out_index)
{
    size_t array_index = 0U;
    if (!addToken(JsonTokenType::ARRAY, cursor_, cursor_, parent, &array_index))
    {
        return false;
    }
    ++cursor_;
    skipWhitespace();
    if (cursor_ < length_ && json_[cursor_] == ']')
    {
        ++cursor_;
        tokens_[array_index].end = cursor_;
        *out_index = array_index;
        return true;
    }

    while (cursor_ < length_)
    {
        size_t value_index = 0U;
        if (!parseValue(static_cast<int>(array_index), &value_index))
        {
            return false;
        }
        skipWhitespace();
        if (cursor_ < length_ && json_[cursor_] == ',')
        {
            ++cursor_;
            skipWhitespace();
            continue;
        }
        if (cursor_ < length_ && json_[cursor_] == ']')
        {
            ++cursor_;
            tokens_[array_index].end = cursor_;
            *out_index = array_index;
            return true;
        }
        return false;
    }
    return false;
}

bool JsonView::parseString(int parent, size_t *out_index)
{
    if (cursor_ >= length_ || json_[cursor_] != '"')
    {
        return false;
    }

    const size_t start = cursor_ + 1U;
    ++cursor_;
    while (cursor_ < length_)
    {
        const char value = json_[cursor_];
        if (value == '"')
        {
            const size_t end = cursor_;
            ++cursor_;
            return addToken(JsonTokenType::STRING, start, end, parent, out_index);
        }
        if (value == '\\')
        {
            ++cursor_;
            if (cursor_ >= length_)
            {
                return false;
            }
            if (json_[cursor_] == 'u')
            {
                for (size_t i = 0U; i < 4U; ++i)
                {
                    ++cursor_;
                    if (cursor_ >= length_ || hexNibble(json_[cursor_]) < 0)
                    {
                        return false;
                    }
                }
            }
        }
        else if (static_cast<unsigned char>(value) < 0x20U)
        {
            return false;
        }
        ++cursor_;
    }
    return false;
}

bool JsonView::parsePrimitive(int parent, size_t *out_index)
{
    const size_t start = cursor_;
    while (cursor_ < length_)
    {
        const char value = json_[cursor_];
        if (value == ',' || value == ']' || value == '}' || isJsonWhitespace(value))
        {
            break;
        }
        if (value == ':' || value == '"' || value == '[' || value == '{')
        {
            return false;
        }
        ++cursor_;
    }
    if (cursor_ == start)
    {
        return false;
    }
    const size_t length = cursor_ - start;
    const char *primitive = &json_[start];
    const bool is_literal =
        (length == 4U && std::strncmp(primitive, "true", 4U) == 0) ||
        (length == 5U && std::strncmp(primitive, "false", 5U) == 0) ||
        (length == 4U && std::strncmp(primitive, "null", 4U) == 0);
    if (!is_literal && !isJsonNumber(primitive, length))
    {
        return false;
    }
    return addToken(JsonTokenType::PRIMITIVE, start, cursor_, parent, out_index);
}

bool JsonView::addToken(JsonTokenType type, size_t start, size_t end, int parent, size_t *out_index)
{
    if (token_count_ >= token_capacity_)
    {
        return false;
    }
    const size_t index = token_count_;
    tokens_[index].type = type;
    tokens_[index].start = start;
    tokens_[index].end = end;
    tokens_[index].parent = parent;
    tokens_[index].child_count = 0U;
    ++token_count_;
    if (parent >= 0)
    {
        ++tokens_[static_cast<size_t>(parent)].child_count;
    }
    *out_index = index;
    return true;
}

void JsonView::skipWhitespace()
{
    while (cursor_ < length_ && isJsonWhitespace(json_[cursor_]))
    {
        ++cursor_;
    }
}

} // namespace PMHelpers
