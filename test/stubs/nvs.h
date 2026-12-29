// SPDX-License-Identifier: GPL-3.0-only
// In-memory ESP-IDF NVS stub for host tests.
//
// One flat key store: every entry records the namespace it was written through, and
// nvs_erase_all() / nvs_get_used_entry_count() act on that namespace only (keys must still
// be unique across namespaces, as a read does not check it). Mirrors the
// semantics the firmware relies on: typed entries, ESP_ERR_NVS_TYPE_MISMATCH on a typed
// read of a different type, ESP_ERR_NVS_KEY_TOO_LONG past 15 characters, and the
// nvs_get_str / nvs_get_blob length protocol (null buffer = size query, short buffer =
// ESP_ERR_NVS_INVALID_LENGTH, *length includes the terminating NUL for strings).
#pragma once

#include "esp_err.h"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <map>
#include <string>
#include <vector>

typedef unsigned int nvs_handle_t;

typedef enum
{
    NVS_READONLY,
    NVS_READWRITE
} nvs_open_mode_t;

#ifndef ESP_ERR_NVS_NOT_INITIALIZED
#define ESP_ERR_NVS_NOT_INITIALIZED 0x1101
#endif
#ifndef ESP_ERR_NVS_TYPE_MISMATCH
#define ESP_ERR_NVS_TYPE_MISMATCH 0x1103
#endif
#ifndef ESP_ERR_NVS_INVALID_HANDLE
#define ESP_ERR_NVS_INVALID_HANDLE 0x1107
#endif
#ifndef ESP_ERR_NVS_KEY_TOO_LONG
#define ESP_ERR_NVS_KEY_TOO_LONG 0x1109
#endif
#ifndef ESP_ERR_NVS_NO_FREE_PAGES
#define ESP_ERR_NVS_NO_FREE_PAGES 0x110D
#endif
#ifndef ESP_ERR_NVS_NEW_VERSION_FOUND
#define ESP_ERR_NVS_NEW_VERSION_FOUND 0x1110
#endif

namespace test_stubs
{
namespace nvs
{

enum class EntryType
{
    U8,
    I8,
    U16,
    I16,
    U32,
    I32,
    U64,
    I64,
    STR,
    BLOB
};

struct Entry
{
    EntryType type;
    std::vector<uint8_t> bytes;
    std::string ns; ///< namespace of the handle that wrote it
};

struct State
{
    std::map<std::string, Entry> entries;
    std::map<std::string, uint32_t> set_counts;
    std::map<nvs_handle_t, std::string> handle_namespaces;
    std::string opened_namespace;
    nvs_handle_t next_handle = 1U;
    bool open = false;
    uint32_t flash_init_count = 0U;
    uint32_t flash_erase_count = 0U;
    esp_err_t flash_init_result = ESP_OK;  // returned once by the next nvs_flash_init()
    esp_err_t next_set_result = ESP_OK;    // returned once by the next nvs_set_*()
    uint32_t erase_all_failures = 0U;      // the next N nvs_erase_all() calls fail (ESP_FAIL)
};

inline State &state()
{
    static State s;
    return s;
}

inline void reset()
{
    // Open handles outlive a store reset (ConfigManager's singleton keeps its own), so a
    // handle opened afterwards must not reuse its number or lose its namespace.
    State fresh;
    fresh.next_handle = state().next_handle;
    fresh.handle_namespaces = state().handle_namespaces;
    state() = fresh;
}

inline bool contains(const char *key)
{
    return state().entries.find(key) != state().entries.end();
}

inline uint32_t setCount(const char *key)
{
    auto it = state().set_counts.find(key);
    return (it == state().set_counts.end()) ? 0U : it->second;
}

constexpr size_t MAX_KEY_LEN = 15U;

inline esp_err_t checkKey(const char *key)
{
    if (key == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (strlen(key) > MAX_KEY_LEN)
    {
        return ESP_ERR_NVS_KEY_TOO_LONG;
    }
    return ESP_OK;
}

inline std::string namespaceOf(nvs_handle_t handle)
{
    auto it = state().handle_namespaces.find(handle);
    return (it == state().handle_namespaces.end()) ? std::string() : it->second;
}

inline esp_err_t put(nvs_handle_t handle, const char *key, EntryType type, const void *data,
                     size_t len)
{
    esp_err_t err = checkKey(key);
    if (err != ESP_OK)
    {
        return err;
    }
    if (state().next_set_result != ESP_OK)
    {
        err = state().next_set_result;
        state().next_set_result = ESP_OK;
        return err;
    }
    Entry entry;
    entry.type = type;
    const uint8_t *src = static_cast<const uint8_t *>(data);
    entry.bytes.assign(src, src + len);
    entry.ns = namespaceOf(handle);
    state().entries[key] = entry;
    state().set_counts[key] += 1U;
    return ESP_OK;
}

inline esp_err_t get(const char *key, EntryType type, void *out, size_t len)
{
    esp_err_t err = checkKey(key);
    if (err != ESP_OK)
    {
        return err;
    }
    auto it = state().entries.find(key);
    if (it == state().entries.end())
    {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    if (it->second.type != type)
    {
        return ESP_ERR_NVS_TYPE_MISMATCH;
    }
    if (out != nullptr)
    {
        memcpy(out, it->second.bytes.data(), len);
    }
    return ESP_OK;
}

inline esp_err_t getSized(const char *key, EntryType type, void *out, size_t *length)
{
    if (length == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = checkKey(key);
    if (err != ESP_OK)
    {
        return err;
    }
    auto it = state().entries.find(key);
    if (it == state().entries.end())
    {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    if (it->second.type != type)
    {
        return ESP_ERR_NVS_TYPE_MISMATCH;
    }
    const size_t needed = it->second.bytes.size();
    if (out == nullptr)
    {
        *length = needed;
        return ESP_OK;
    }
    if (*length < needed)
    {
        return ESP_ERR_NVS_INVALID_LENGTH;
    }
    memcpy(out, it->second.bytes.data(), needed);
    *length = needed;
    return ESP_OK;
}

} // namespace nvs
} // namespace test_stubs

inline esp_err_t nvs_open(const char *namespace_name, nvs_open_mode_t mode, nvs_handle_t *out_handle)
{
    (void)mode;
    if (namespace_name == nullptr || out_handle == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    auto &s = test_stubs::nvs::state();
    s.opened_namespace = namespace_name;
    s.open = true;
    *out_handle = s.next_handle++;
    s.handle_namespaces[*out_handle] = namespace_name;
    return ESP_OK;
}

inline void nvs_close(nvs_handle_t handle)
{
    (void)handle;
    test_stubs::nvs::state().open = false;
}

inline esp_err_t nvs_commit(nvs_handle_t handle)
{
    (void)handle;
    return ESP_OK;
}

#define PM_NVS_STUB_SCALAR(suffix, ctype, tag)                                                  \
    inline esp_err_t nvs_set_##suffix(nvs_handle_t handle, const char *key, ctype value)        \
    {                                                                                           \
        return test_stubs::nvs::put(handle, key, test_stubs::nvs::EntryType::tag, &value,       \
                                    sizeof(value));                                             \
    }                                                                                           \
    inline esp_err_t nvs_get_##suffix(nvs_handle_t handle, const char *key, ctype *out_value)   \
    {                                                                                           \
        (void)handle;                                                                           \
        return test_stubs::nvs::get(key, test_stubs::nvs::EntryType::tag, out_value,            \
                                    sizeof(ctype));                                             \
    }

PM_NVS_STUB_SCALAR(u8, uint8_t, U8)
PM_NVS_STUB_SCALAR(i8, int8_t, I8)
PM_NVS_STUB_SCALAR(u16, uint16_t, U16)
PM_NVS_STUB_SCALAR(i16, int16_t, I16)
PM_NVS_STUB_SCALAR(u32, uint32_t, U32)
PM_NVS_STUB_SCALAR(i32, int32_t, I32)
PM_NVS_STUB_SCALAR(u64, uint64_t, U64)
PM_NVS_STUB_SCALAR(i64, int64_t, I64)

#undef PM_NVS_STUB_SCALAR

inline esp_err_t nvs_set_str(nvs_handle_t handle, const char *key, const char *value)
{
    if (value == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    return test_stubs::nvs::put(handle, key, test_stubs::nvs::EntryType::STR, value,
                                strlen(value) + 1U);
}

inline esp_err_t nvs_get_str(nvs_handle_t handle, const char *key, char *out_value, size_t *length)
{
    (void)handle;
    return test_stubs::nvs::getSized(key, test_stubs::nvs::EntryType::STR, out_value, length);
}

inline esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key, const void *value, size_t length)
{
    if (value == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    return test_stubs::nvs::put(handle, key, test_stubs::nvs::EntryType::BLOB, value, length);
}

inline esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *out_value, size_t *length)
{
    (void)handle;
    return test_stubs::nvs::getSized(key, test_stubs::nvs::EntryType::BLOB, out_value, length);
}

inline esp_err_t nvs_erase_key(nvs_handle_t handle, const char *key)
{
    (void)handle;
    const esp_err_t err = test_stubs::nvs::checkKey(key);
    if (err != ESP_OK)
    {
        return err;
    }
    return (test_stubs::nvs::state().entries.erase(key) > 0U) ? ESP_OK : ESP_ERR_NVS_NOT_FOUND;
}

inline esp_err_t nvs_erase_all(nvs_handle_t handle)
{
    auto &s = test_stubs::nvs::state();
    if (s.erase_all_failures > 0U)
    {
        s.erase_all_failures--;
        return ESP_FAIL;
    }
    const std::string ns = test_stubs::nvs::namespaceOf(handle);
    for (auto it = s.entries.begin(); it != s.entries.end();)
    {
        it = (it->second.ns == ns) ? s.entries.erase(it) : std::next(it);
    }
    return ESP_OK;
}

inline esp_err_t nvs_get_used_entry_count(nvs_handle_t handle, size_t *used_entries)
{
    if (used_entries == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    const std::string ns = test_stubs::nvs::namespaceOf(handle);
    size_t count = 0U;
    for (const auto &entry : test_stubs::nvs::state().entries)
    {
        count += (entry.second.ns == ns) ? 1U : 0U;
    }
    *used_entries = count;
    return ESP_OK;
}
