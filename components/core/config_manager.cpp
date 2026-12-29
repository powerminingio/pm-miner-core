// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file config_manager.cpp
 * @brief Configuration Manager implementation
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "config_manager.h"
#include "nvs_flash.h"
#include "esp_log.h"

static const char *TAG = "ConfigManager";

namespace PMCore
{

ConfigManager &ConfigManager::instance()
{
    static ConfigManager instance;
    return instance;
}

ConfigManager::~ConfigManager()
{
    shutdown();
}

esp_err_t ConfigManager::initialize(const char *namespace_name)
{
    if (initialized_)
    {
        ESP_LOGW(TAG, "Already initialized");
        return ESP_OK;
    }

    // Create mutex for thread-safe NVS access
    mutex_ = xSemaphoreCreateMutexStatic(&mutex_storage_);
    if (mutex_ == nullptr)
    {
        ESP_LOGE(TAG, "Failed to create mutex");
        return ESP_ERR_NO_MEM;
    }

    // Initialize NVS
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND)
    {
        ESP_LOGW(TAG, "NVS partition truncated, erasing...");
        err = nvs_flash_erase();
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to erase NVS: %s", esp_err_to_name(err));
            mutex_ = nullptr;
            return err;
        }
        err = nvs_flash_init();
    }
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to initialize NVS: %s", esp_err_to_name(err));
        mutex_ = nullptr;
        return err;
    }

    // Open NVS handle
    err = nvs_open(namespace_name, NVS_READWRITE, &nvs_handle_);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to open NVS namespace: %s", esp_err_to_name(err));
        mutex_ = nullptr;
        return err;
    }

    initialized_ = true;

    ESP_LOGI(TAG, "Configuration manager initialized (namespace: %s)", namespace_name);

    return ESP_OK;
}

esp_err_t ConfigManager::shutdown()
{
    if (!initialized_)
    {
        return ESP_OK;
    }

    // Close NVS handle
    if (nvs_handle_ != 0)
    {
        nvs_close(nvs_handle_);
        nvs_handle_ = 0;
    }

    // Release mutex handle; backing storage is static.
    if (mutex_ != nullptr)
    {
        mutex_ = nullptr;
    }

    initialized_ = false;

    ESP_LOGI(TAG, "Configuration manager shut down");

    return ESP_OK;
}

// String operations
esp_err_t ConfigManager::setString(const char *key, const char *value)
{
    if (!initialized_)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (key == nullptr || value == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t err = nvs_set_str(nvs_handle_, key, value);
    if (err == ESP_OK)
    {
        err = nvs_commit(nvs_handle_);
    }

    xSemaphoreGive(mutex_);
    return err;
}

esp_err_t ConfigManager::getString(const char *key, char *value, size_t *length,
                                   const char *default_val, bool persist_if_missing)
{
    if (!initialized_)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (key == nullptr || value == nullptr || length == nullptr || *length == 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t err = nvs_get_str(nvs_handle_, key, value, length);
    if ((err == ESP_ERR_NVS_NOT_FOUND || err == ESP_ERR_NVS_INVALID_LENGTH) &&
        default_val != nullptr)
    {
        size_t default_len = strlen(default_val);
        size_t out_len = *length;
        if (out_len == 0U)
        {
            xSemaphoreGive(mutex_);
            return ESP_ERR_INVALID_ARG;
        }

        if (default_len >= out_len)
        {
            // Truncate to fit buffer, always null-terminate
            memcpy(value, default_val, out_len - 1U);
            value[out_len - 1U] = '\0';
            *length = out_len - 1U;
        }
        else
        {
            memcpy(value, default_val, default_len + 1);
            *length = default_len;
        }

        if (persist_if_missing && err == ESP_ERR_NVS_NOT_FOUND)
        {
            err = nvs_set_str(nvs_handle_, key, default_val);
            if (err == ESP_OK)
            {
                err = nvs_commit(nvs_handle_);
            }
        }
        else
        {
            err = ESP_OK;
        }

        xSemaphoreGive(mutex_);
        return err;
    }

    if (err == ESP_ERR_NVS_INVALID_LENGTH)
    {
        ESP_LOGW(TAG, "String key '%s' exceeds provided buffer, returning empty string", key);
        value[0] = '\0';
        *length = 0U;
    }
    else if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND)
    {
        value[0] = '\0';
        *length = 0U;
    }

    xSemaphoreGive(mutex_);
    return err;
}

namespace
{

// Float and bool have no NVS type of their own: a float is a sizeof(float) blob and a bool
// is a u8 holding 0 or 1. These adapters give them the nvs_get_* / nvs_set_* shape.
esp_err_t nvsSetFloat(nvs_handle_t handle, const char *key, float value)
{
    return nvs_set_blob(handle, key, &value, sizeof(float));
}

esp_err_t nvsGetFloat(nvs_handle_t handle, const char *key, float *out_value)
{
    size_t length = sizeof(float);
    return nvs_get_blob(handle, key, out_value, &length);
}

esp_err_t nvsSetBool(nvs_handle_t handle, const char *key, bool value)
{
    return nvs_set_u8(handle, key, value ? 1U : 0U);
}

esp_err_t nvsGetBool(nvs_handle_t handle, const char *key, bool *out_value)
{
    uint8_t stored = 0U;
    const esp_err_t err = nvs_get_u8(handle, key, &stored);
    if (err == ESP_OK)
    {
        *out_value = (stored != 0U);
    }
    return err;
}

} // namespace

template <typename T>
esp_err_t ConfigManager::setScalar(const char *key, T value, NvsSetFn<T> set_fn)
{
    if (!initialized_)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (key == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t err = set_fn(nvs_handle_, key, value);
    if (err == ESP_OK)
    {
        err = nvs_commit(nvs_handle_);
    }

    xSemaphoreGive(mutex_);
    return err;
}

template <typename T>
esp_err_t ConfigManager::getScalar(const char *key, T *value, T default_val,
                                   bool persist_if_missing, NvsGetFn<T> get_fn,
                                   NvsSetFn<T> set_fn)
{
    if (!initialized_)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (key == nullptr || value == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t err = get_fn(nvs_handle_, key, value);
    if (err == ESP_ERR_NVS_NOT_FOUND)
    {
        *value = default_val;
        if (persist_if_missing)
        {
            err = set_fn(nvs_handle_, key, default_val);
            if (err == ESP_OK)
            {
                err = nvs_commit(nvs_handle_);
            }
        }
        else
        {
            err = ESP_OK;
        }
    }

    xSemaphoreGive(mutex_);
    return err;
}

// Unsigned integer operations
esp_err_t ConfigManager::setUint8(const char *key, uint8_t value)
{
    return setScalar<uint8_t>(key, value, &nvs_set_u8);
}

esp_err_t ConfigManager::getUint8(const char *key, uint8_t *value, uint8_t default_val,
                                  bool persist_if_missing)
{
    return getScalar<uint8_t>(key, value, default_val, persist_if_missing, &nvs_get_u8,
                              &nvs_set_u8);
}

esp_err_t ConfigManager::setUint16(const char *key, uint16_t value)
{
    return setScalar<uint16_t>(key, value, &nvs_set_u16);
}

esp_err_t ConfigManager::getUint16(const char *key, uint16_t *value, uint16_t default_val,
                                   bool persist_if_missing)
{
    return getScalar<uint16_t>(key, value, default_val, persist_if_missing, &nvs_get_u16,
                               &nvs_set_u16);
}

esp_err_t ConfigManager::setUint32(const char *key, uint32_t value)
{
    return setScalar<uint32_t>(key, value, &nvs_set_u32);
}

esp_err_t ConfigManager::getUint32(const char *key, uint32_t *value, uint32_t default_val,
                                   bool persist_if_missing)
{
    return getScalar<uint32_t>(key, value, default_val, persist_if_missing, &nvs_get_u32,
                               &nvs_set_u32);
}

esp_err_t ConfigManager::setUint64(const char *key, uint64_t value)
{
    return setScalar<uint64_t>(key, value, &nvs_set_u64);
}

esp_err_t ConfigManager::getUint64(const char *key, uint64_t *value, uint64_t default_val,
                                   bool persist_if_missing)
{
    return getScalar<uint64_t>(key, value, default_val, persist_if_missing, &nvs_get_u64,
                               &nvs_set_u64);
}

// Signed integer operations
esp_err_t ConfigManager::setInt32(const char *key, int32_t value)
{
    return setScalar<int32_t>(key, value, &nvs_set_i32);
}

esp_err_t ConfigManager::getInt32(const char *key, int32_t *value, int32_t default_val,
                                  bool persist_if_missing)
{
    return getScalar<int32_t>(key, value, default_val, persist_if_missing, &nvs_get_i32,
                              &nvs_set_i32);
}

esp_err_t ConfigManager::setInt64(const char *key, int64_t value)
{
    return setScalar<int64_t>(key, value, &nvs_set_i64);
}

esp_err_t ConfigManager::getInt64(const char *key, int64_t *value, int64_t default_val,
                                  bool persist_if_missing)
{
    return getScalar<int64_t>(key, value, default_val, persist_if_missing, &nvs_get_i64,
                              &nvs_set_i64);
}

// Float operation (stored as a sizeof(float) blob)
esp_err_t ConfigManager::setFloat(const char *key, float value)
{
    return setScalar<float>(key, value, &nvsSetFloat);
}

esp_err_t ConfigManager::getFloat(const char *key, float *value, float default_val,
                                  bool persist_if_missing)
{
    return getScalar<float>(key, value, default_val, persist_if_missing, &nvsGetFloat,
                            &nvsSetFloat);
}

esp_err_t ConfigManager::setBlob(const char *key, const void *value, size_t length)
{
    if (!initialized_)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (key == nullptr || value == nullptr || length == 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t err = nvs_set_blob(nvs_handle_, key, value, length);
    if (err == ESP_OK)
    {
        err = nvs_commit(nvs_handle_);
    }

    xSemaphoreGive(mutex_);
    return err;
}

esp_err_t ConfigManager::getBlob(const char *key, void *value, size_t *length)
{
    if (!initialized_)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (key == nullptr || value == nullptr || length == nullptr || *length == 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    const esp_err_t err = nvs_get_blob(nvs_handle_, key, value, length);
    xSemaphoreGive(mutex_);
    return err;
}

// Boolean operation (stored as a u8, 0 or 1)
esp_err_t ConfigManager::setBool(const char *key, bool value)
{
    return setScalar<bool>(key, value, &nvsSetBool);
}

esp_err_t ConfigManager::getBool(const char *key, bool *value, bool default_val,
                                 bool persist_if_missing)
{
    return getScalar<bool>(key, value, default_val, persist_if_missing, &nvsGetBool,
                           &nvsSetBool);
}

esp_err_t ConfigManager::erase(const char *key)
{
    if (!initialized_)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t err = nvs_erase_key(nvs_handle_, key);
    if (err == ESP_OK)
    {
        err = nvs_commit(nvs_handle_);
    }

    xSemaphoreGive(mutex_);
    return err;
}

esp_err_t ConfigManager::eraseAll()
{
    if (!initialized_)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t err = nvs_erase_all(nvs_handle_);
    if (err == ESP_OK)
    {
        err = nvs_commit(nvs_handle_);
    }

    xSemaphoreGive(mutex_);
    return err;
}

esp_err_t ConfigManager::commit()
{
    if (!initialized_)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t err = nvs_commit(nvs_handle_);

    xSemaphoreGive(mutex_);
    return err;
}

esp_err_t ConfigManager::getUsedEntryCount(size_t *out_count)
{
    if (out_count == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    *out_count = 0U;

    if (!initialized_)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t err = nvs_get_used_entry_count(nvs_handle_, out_count);

    xSemaphoreGive(mutex_);
    return err;
}

} // namespace PMCore
