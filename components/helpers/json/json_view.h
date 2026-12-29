// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file json_view.h
 * @brief Allocation-free JSON token view for bounded runtime parsing.
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace PMHelpers
{

enum class JsonTokenType : uint8_t
{
    INVALID = 0U,
    OBJECT,
    ARRAY,
    STRING,
    PRIMITIVE
};

struct JsonToken
{
    JsonTokenType type;
    size_t start;
    size_t end;
    int parent;
    uint16_t child_count;
};

class JsonView
{
  public:
    JsonView(const char *json, JsonToken *tokens, size_t token_capacity);

    bool parse();
    const JsonToken *root() const;

    bool objectGet(const JsonToken *object, const char *key, const JsonToken **out_token) const;
    bool arrayGet(const JsonToken *array, size_t index, const JsonToken **out_token) const;
    size_t arraySize(const JsonToken *array) const;

    bool isObject(const JsonToken *token) const;
    bool isArray(const JsonToken *token) const;
    bool isString(const JsonToken *token) const;
    bool isNull(const JsonToken *token) const;
    bool stringEquals(const JsonToken *token, const char *value) const;
    bool copyString(const JsonToken *token, char *out, size_t out_len) const;
    /// A string's characters (no quotes, escapes not decoded) or a primitive's text, in place
    bool rawSpan(const JsonToken *token, const char **out_text, size_t *out_len) const;
    bool numberToDouble(const JsonToken *token, double *out_value) const;
    bool numberToInt(const JsonToken *token, int *out_value) const;
    bool boolValue(const JsonToken *token, bool *out_value) const;

  private:
    bool parseValue(int parent, size_t *out_index);
    bool parseObject(int parent, size_t *out_index);
    bool parseArray(int parent, size_t *out_index);
    bool parseString(int parent, size_t *out_index);
    bool parsePrimitive(int parent, size_t *out_index);
    bool addToken(JsonTokenType type, size_t start, size_t end, int parent, size_t *out_index);
    void skipWhitespace();

    const char *json_;
    size_t length_;
    JsonToken *tokens_;
    size_t token_capacity_;
    size_t token_count_;
    size_t cursor_;
};

} // namespace PMHelpers
