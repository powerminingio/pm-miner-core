// SPDX-License-Identifier: GPL-3.0-only
#include "helpers/json/json_view.h"
#include "helpers/json/json_writer.h"

#include <cstring>
#include "host_test.h"

TEST(writer_escaping_and_overflow)
{
    char buffer[64] = {};
    PMHelpers::JsonWriter writer(buffer, sizeof(buffer));
    ASSERT_TRUE(writer.appendRaw("{\"s\":") == ESP_OK);
    ASSERT_TRUE(writer.appendString("a\"b\\c\n") == ESP_OK);
    ASSERT_TRUE(writer.appendRaw(",\"n\":") == ESP_OK);
    ASSERT_TRUE(writer.appendSigned(-42) == ESP_OK);
    ASSERT_TRUE(writer.appendChar('}') == ESP_OK);
    ASSERT_TRUE(std::strcmp(buffer, "{\"s\":\"a\\\"b\\\\c\\n\",\"n\":-42}") == 0);

    char tiny[8] = {};
    PMHelpers::JsonWriter small(tiny, sizeof(tiny));
    ASSERT_TRUE(small.appendString("too long for buffer") == ESP_ERR_NO_MEM);
    ASSERT_TRUE(!small.ok());
}

TEST(view_nested_lookup)
{
    const char *json = "{\"result\":[[[\"mining.notify\",\"sub\"]],\"abcd\",4],\"id\":1}";
    PMHelpers::JsonToken tokens[24] = {};
    PMHelpers::JsonView view(json, tokens, sizeof(tokens) / sizeof(tokens[0]));
    ASSERT_TRUE(view.parse());

    const PMHelpers::JsonToken *result = nullptr;
    ASSERT_TRUE(view.objectGet(view.root(), "result", &result));
    ASSERT_TRUE(view.isArray(result));
    ASSERT_TRUE(view.arraySize(result) == 3U);

    const PMHelpers::JsonToken *en1 = nullptr;
    char en1_text[8] = {};
    ASSERT_TRUE(view.arrayGet(result, 1U, &en1));
    ASSERT_TRUE(view.copyString(en1, en1_text, sizeof(en1_text)));
    ASSERT_TRUE(std::strcmp(en1_text, "abcd") == 0);

    const PMHelpers::JsonToken *en2 = nullptr;
    int en2_size = 0;
    ASSERT_TRUE(view.arrayGet(result, 2U, &en2));
    ASSERT_TRUE(view.numberToInt(en2, &en2_size));
    ASSERT_TRUE(en2_size == 4);
}

TEST(view_stratum_notify_shape)
{
    const char *json =
        "{\"id\":null,\"method\":\"mining.notify\",\"params\":[\"job\","
        "\"0000000000000000000000000000000000000000000000000000000000000000\","
        "\"abcd\",\"1234\",[\"ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff\"],"
        "\"20000000\",\"1a2b3c4d\",\"5e6f7788\",true]}";

    PMHelpers::JsonToken tokens[48] = {};
    PMHelpers::JsonView view(json, tokens, sizeof(tokens) / sizeof(tokens[0]));
    ASSERT_TRUE(view.parse());

    const PMHelpers::JsonToken *method = nullptr;
    const PMHelpers::JsonToken *params = nullptr;
    ASSERT_TRUE(view.objectGet(view.root(), "method", &method));
    ASSERT_TRUE(view.stringEquals(method, "mining.notify"));
    ASSERT_TRUE(view.objectGet(view.root(), "params", &params));
    ASSERT_TRUE(view.arraySize(params) == 9U);

    const PMHelpers::JsonToken *clean = nullptr;
    bool clean_jobs = false;
    ASSERT_TRUE(view.arrayGet(params, 8U, &clean));
    ASSERT_TRUE(view.boolValue(clean, &clean_jobs));
    ASSERT_TRUE(clean_jobs);
}

TEST(view_rejects_invalid_primitive)
{
    const char *json = "{\"id\":abc}";
    PMHelpers::JsonToken tokens[8] = {};
    PMHelpers::JsonView view(json, tokens, sizeof(tokens) / sizeof(tokens[0]));
    ASSERT_TRUE(!view.parse());
}

// A string value equal to a later key must not be taken for that key: {"name":"text","text":"SLOT
// 1"} holds "SLOT 1" under "text".
TEST(view_a_value_is_never_taken_for_a_key)
{
    const char *json = "{\"index\":0,\"name\":\"text\",\"nested\":{\"text\":\"inner\"},\"text\":\"SLOT 1\"}";
    PMHelpers::JsonToken tokens[16] = {};
    PMHelpers::JsonView view(json, tokens, sizeof(tokens) / sizeof(tokens[0]));
    ASSERT_TRUE(view.parse());

    const PMHelpers::JsonToken *text = nullptr;
    char value[16] = {};
    ASSERT_TRUE(view.objectGet(view.root(), "text", &text));
    ASSERT_TRUE(view.copyString(text, value, sizeof(value)));
    ASSERT_TRUE(std::strcmp(value, "SLOT 1") == 0);
    ASSERT_FALSE(view.objectGet(view.root(), "inner", &text));
}

PM_HOST_TEST_MAIN()
