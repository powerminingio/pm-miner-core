// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file i2c_bus.h
 * @brief I2C Bus Manager
 *
 * Manages shared I2C buses for multiple devices. Provides thread-safe
 * access to I2C peripherals.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "driver/i2c_master.h"
#include "driver/gpio.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "core/generated/board_capacity.h"

namespace PMHAL
{

/**
 * @brief I2C Bus Configuration
 */
struct I2CBusConfig
{
    gpio_num_t sda_pin;
    gpio_num_t scl_pin;
    uint32_t frequency;
    bool pullup_enable;
    i2c_port_num_t port; // I2C port number (I2C_NUM_0, I2C_NUM_1)
};

/**
 * @brief I2C Bus instance
 *
 * Represents a single I2C bus with thread-safe access.
 */
class I2CBus
{
  public:
    /// Floor applied to a transaction timeout after subtracting mutex wait time
    static constexpr int K_MIN_XFER_TIMEOUT_MS = 5;
    /// Default timeout for a presence probe
    static constexpr int K_PROBE_TIMEOUT_MS = 50;
    /// Budget for acquiring the bus before a reset
    static constexpr int K_BUS_RESET_TIMEOUT_MS = 200;

    /**
     * @brief Create or get I2C bus instance
     *
     * @param id Bus identifier
     * @param config Bus configuration
     * @return Pointer to I2C bus instance, nullptr on failure
     */
    static I2CBus *create(const char *id, const I2CBusConfig &config);

    /**
     * @brief Get existing I2C bus instance
     *
     * @param id Bus identifier
     * @return Pointer to I2C bus instance, nullptr if not found
     */
    static I2CBus *get(const char *id);

    /**
     * @brief Destroy all I2C bus instances
     */
    static void destroyAll();

    /**
     * @brief Add device to bus
     *
     * @param dev_addr Device I2C address
     * @param dev_handle Output device handle
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t addDevice(uint16_t dev_addr, i2c_master_dev_handle_t *dev_handle);

    /**
     * @brief Remove device from bus
     *
     * @param dev_handle Device handle to remove
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t removeDevice(i2c_master_dev_handle_t dev_handle);

    /**
     * @brief Write to I2C device
     *
     * @param dev_handle Device handle
     * @param data Data to write
     * @param size Data size
     * @param timeout_ms Total timeout covering the bus wait and the transaction
     * @return ESP_OK on success, ESP_ERR_NOT_FINISHED if the bus mutex could not
     *         be acquired in time, other error codes on transaction failure
     */
    esp_err_t write(i2c_master_dev_handle_t dev_handle, const uint8_t *data, size_t size,
                    int timeout_ms = 1000);

    /**
     * @brief Read from I2C device
     *
     * @param dev_handle Device handle
     * @param data Buffer for read data
     * @param size Number of bytes to read
     * @param timeout_ms Total timeout covering the bus wait and the transaction
     * @return ESP_OK on success, ESP_ERR_NOT_FINISHED if the bus mutex could not
     *         be acquired in time, other error codes on transaction failure
     */
    esp_err_t read(i2c_master_dev_handle_t dev_handle, uint8_t *data, size_t size,
                   int timeout_ms = 1000);

    /**
     * @brief Write then read (combined transaction)
     *
     * @param dev_handle Device handle
     * @param write_data Data to write
     * @param write_size Write data size
     * @param read_data Buffer for read data
     * @param read_size Number of bytes to read
     * @param timeout_ms Total timeout covering the bus wait and the transaction
     * @return ESP_OK on success, ESP_ERR_NOT_FINISHED if the bus mutex could not
     *         be acquired in time, other error codes on transaction failure
     */
    esp_err_t writeRead(i2c_master_dev_handle_t dev_handle, const uint8_t *write_data,
                        size_t write_size, uint8_t *read_data, size_t read_size,
                        int timeout_ms = 1000);

    /**
     * @brief Reset the I2C master bus hardware
     *
     * Releases a bus wedged by a peripheral holding SDA low and returns the
     * master state machine to idle. This affects every device on the bus, so
     * it is a last-resort recovery step.
     *
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t resetBus();

    /**
     * @brief Probe for a device by address
     *
     * @param dev_addr Device I2C address
     * @param timeout_ms Timeout in milliseconds
     * @return ESP_OK if the device acknowledged, error code otherwise
     */
    esp_err_t probe(uint16_t dev_addr, int timeout_ms = K_PROBE_TIMEOUT_MS);

    I2CBus(const char *id, const I2CBusConfig &config);
    ~I2CBus();

  private:
    /// create(), get() and destroyAll() run on BusRegistry (bus_registry.h), which
    /// builds the bus and calls initialize().
    template <typename Bus, size_t N> friend class BusRegistry;

    esp_err_t initialize();

    /**
     * @brief Take the bus mutex and report how much of the budget remains
     *
     * The caller's @p timeout_ms covers the mutex wait and the transaction
     * together, so waiting for the bus must not also grant a full transaction
     * timeout on top.
     *
     * @param timeout_ms Total budget in milliseconds
     * @param remaining_ms Output: budget left for the transaction itself
     * @return ESP_OK when the mutex is held, ESP_ERR_NOT_FINISHED on contention
     */
    esp_err_t takeBus(int timeout_ms, int *remaining_ms);

    const char *id_;
    I2CBusConfig config_;
    i2c_master_bus_handle_t bus_handle_ = nullptr;
    SemaphoreHandle_t mutex_ = nullptr;
    StaticSemaphore_t mutex_storage_ = {};
};

} // namespace PMHAL
