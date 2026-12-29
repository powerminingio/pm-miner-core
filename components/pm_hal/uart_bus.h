// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file uart_bus.h
 * @brief UART Bus Manager
 *
 * Manages UART bus instances with thread-safe access. Follows the same
 * static factory + registry pattern as I2CBus.
 *
 * Unlike I2C, UART is point-to-point so there is no device addressing.
 * The bus itself is the communication endpoint.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "driver/uart.h"
#include "driver/gpio.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "core/generated/board_capacity.h"

namespace PMHAL
{

/**
 * @brief UART Bus Configuration
 */
struct UartBusConfig
{
    gpio_num_t tx_pin;
    gpio_num_t rx_pin;
    bool invert_tx = false;
    bool invert_rx = false;
    uint32_t baud_rate;
    uart_port_t port;          ///< UART_NUM_0, UART_NUM_1, etc.
    size_t buffer_size = 1024; ///< RX and TX buffer size (bytes)
};

/**
 * @brief UART Bus instance
 *
 * Represents a single UART bus with thread-safe access.
 */
class UartBus
{
  public:
    /**
     * @brief Create or get UART bus instance
     *
     * @param id Bus identifier
     * @param config Bus configuration
     * @return Pointer to UART bus instance, nullptr on failure
     */
    static UartBus *create(const char *id, const UartBusConfig &config);

    /**
     * @brief Get existing UART bus instance
     *
     * @param id Bus identifier
     * @return Pointer to UART bus instance, nullptr if not found
     */
    static UartBus *get(const char *id);

    /**
     * @brief Destroy all UART bus instances
     */
    static void destroyAll();

    // ===== Data Transfer =====

    /**
     * @brief Write bytes to UART (mutex-protected)
     *
     * @param data Data to write
     * @param len Data length
     * @param timeout_ms Timeout in milliseconds
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t write(const uint8_t *data, size_t len, int timeout_ms = 1000);

    /**
     * @brief Read bytes from UART (mutex-protected)
     *
     * @param data Buffer for read data
     * @param len Maximum bytes to read
     * @param timeout_ms Read timeout in milliseconds
     * @return Number of bytes read, negative on error
     */
    int read(uint8_t *data, size_t len, uint32_t timeout_ms);

    // ===== Bus Control =====

    /**
     * @brief Change baud rate at runtime (mutex-protected)
     *
     * @param baud_rate New baud rate
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t setBaudRate(uint32_t baud_rate);

    /**
     * @brief Get current baud rate
     * @return Current baud rate
     */
    uint32_t getBaudRate() const
    {
        return current_baud_rate_;
    }

    /**
     * @brief Flush TX and RX buffers
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t flush();

    /**
     * @brief Flush RX buffer only
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t flushInput();

    // ===== Accessors =====

    /**
     * @brief Check if bus is initialized
     * @return true if initialized, false otherwise
     */
    bool isInitialized() const
    {
        return initialized_;
    }

    UartBus(const char *id, const UartBusConfig &config);
    ~UartBus();

  private:
    /// create(), get() and destroyAll() run on BusRegistry (bus_registry.h), which
    /// builds the bus and calls initialize().
    template <typename Bus, size_t N> friend class BusRegistry;

    esp_err_t initialize();

    UartBusConfig config_;
    uint32_t current_baud_rate_ = 0;
    bool initialized_ = false;
    SemaphoreHandle_t mutex_ = nullptr;
    StaticSemaphore_t mutex_storage_ = {};
};

} // namespace PMHAL
