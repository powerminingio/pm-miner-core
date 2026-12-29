// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file config_manager.h
 * @brief Configuration Manager for NVS storage
 *
 * Provides type-safe configuration storage and retrieval using ESP-IDF's
 * Non-Volatile Storage (NVS). Every write is synchronous.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstdint>
#include <cstring>
#include "esp_err.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

namespace PMCore
{

/**
 * @brief Configuration Manager (Singleton)
 *
 * Manages persistent configuration storage using NVS. Provides type-safe
 * access to configuration values.
 *
 * Thread-safe for all operations.
 */
class ConfigManager
{
  public:
    /**
     * @brief Get singleton instance
     * @return Reference to ConfigManager instance
     */
    static ConfigManager &instance();

    /**
     * @brief Initialize configuration manager
     *
     * Opens the NVS namespace.
     *
     * @param namespace_name NVS namespace (default: "pm_miner")
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t initialize(const char *namespace_name = "pm_miner");

    /**
     * @brief Shutdown configuration manager
     *
     * Closes the NVS handle.
     *
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t shutdown();

    // String operations
    esp_err_t setString(const char *key, const char *value);
    esp_err_t getString(const char *key, char *value, size_t *length,
                        const char *default_val = nullptr, bool persist_if_missing = true);

    // Unsigned integer operations
    esp_err_t setUint8(const char *key, uint8_t value);
    esp_err_t getUint8(const char *key, uint8_t *value, uint8_t default_val = 0,
                       bool persist_if_missing = true);

    esp_err_t setUint16(const char *key, uint16_t value);
    esp_err_t getUint16(const char *key, uint16_t *value, uint16_t default_val = 0,
                        bool persist_if_missing = true);

    esp_err_t setUint32(const char *key, uint32_t value);
    esp_err_t getUint32(const char *key, uint32_t *value, uint32_t default_val = 0,
                        bool persist_if_missing = true);

    esp_err_t setUint64(const char *key, uint64_t value);
    esp_err_t getUint64(const char *key, uint64_t *value, uint64_t default_val = 0,
                        bool persist_if_missing = true);

    // Signed integer operations
    esp_err_t setInt32(const char *key, int32_t value);
    esp_err_t getInt32(const char *key, int32_t *value, int32_t default_val = 0,
                       bool persist_if_missing = true);

    esp_err_t setInt64(const char *key, int64_t value);
    esp_err_t getInt64(const char *key, int64_t *value, int64_t default_val = 0,
                       bool persist_if_missing = true);

    // Float operation
    esp_err_t setFloat(const char *key, float value);
    esp_err_t getFloat(const char *key, float *value, float default_val = 0.0f,
                       bool persist_if_missing = true);

    // Boolean operation
    esp_err_t setBool(const char *key, bool value);
    esp_err_t getBool(const char *key, bool *value, bool default_val = false,
                      bool persist_if_missing = true);

    // Fixed-size binary record operations
    esp_err_t setBlob(const char *key, const void *value, size_t length);
    esp_err_t getBlob(const char *key, void *value, size_t *length);

    /**
     * @brief Erase configuration key
     * @param key Configuration key to erase
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t erase(const char *key);

    /**
     * @brief Erase all configuration
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t eraseAll();

    /**
     * @brief Commit pending writes to flash
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t commit();

    /**
     * @brief Number of NVS entries currently used by this namespace
     *
     * Zero means the namespace holds nothing — either a first boot or an NVS
     * erase (e.g. an OTA requested with factory_reset). Callers use this to
     * decide whether shipped board defaults need reseeding.
     *
     * @param out_count Receives the used entry count
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t getUsedEntryCount(size_t *out_count);

  private:
    ConfigManager() = default;
    ~ConfigManager();

    // Delete copy/move constructors and assignment
    ConfigManager(const ConfigManager &) = delete;
    ConfigManager &operator=(const ConfigManager &) = delete;
    ConfigManager(ConfigManager &&) = delete;
    ConfigManager &operator=(ConfigManager &&) = delete;

    template <typename T> using NvsSetFn = esp_err_t (*)(nvs_handle_t, const char *, T);
    template <typename T> using NvsGetFn = esp_err_t (*)(nvs_handle_t, const char *, T *);

    // One body for every typed set/get: argument checks, lock, NVS call, commit. The
    // typed public methods pass the matching nvs_set_* / nvs_get_* (or an adapter).
    template <typename T> esp_err_t setScalar(const char *key, T value, NvsSetFn<T> set_fn);
    template <typename T>
    esp_err_t getScalar(const char *key, T *value, T default_val, bool persist_if_missing,
                        NvsGetFn<T> get_fn, NvsSetFn<T> set_fn);

    nvs_handle_t nvs_handle_ = 0;
    bool initialized_ = false;
    SemaphoreHandle_t mutex_ = nullptr;
    StaticSemaphore_t mutex_storage_ = {};
};

} // namespace PMCore
