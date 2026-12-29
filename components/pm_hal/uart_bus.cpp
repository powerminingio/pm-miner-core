// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file uart_bus.cpp
 * @brief UART Bus Manager implementation
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "uart_bus.h"
#include "esp_log.h"
#include "bus_registry.h"

static const char *const TAG = "UartBus";

namespace PMHAL
{

// The pool behind create(), get() and destroyAll() (bus_registry.h).
static BusRegistry<UartBus, BoardConfig::kHalMaxUartBuses> s_registry;

UartBus::UartBus(const char *id, const UartBusConfig &config) : config_(config)
{

    mutex_ = xSemaphoreCreateMutexStatic(&mutex_storage_);
    if (mutex_ == nullptr)
    {
        ESP_LOGE(TAG, "Failed to create mutex for bus %s", id);
    }
}

UartBus::~UartBus()
{
    if (initialized_)
    {
        uart_driver_delete(config_.port);
        initialized_ = false;
    }

    if (mutex_ != nullptr)
    {
        mutex_ = nullptr;
    }
}

UartBus *UartBus::create(const char *id, const UartBusConfig &config)
{
    if (id == nullptr)
    {
        ESP_LOGE(TAG, "Bus ID is null");
        return nullptr;
    }

    const BusCreateResult<UartBus> result = s_registry.create(id, config);
    switch (result.status)
    {
    case BusCreateStatus::NO_MUTEX:
        ESP_LOGE(TAG, "Failed to get registry mutex");
        return nullptr;
    case BusCreateStatus::LOCK_TIMEOUT:
        ESP_LOGE(TAG, "Failed to acquire registry mutex");
        return nullptr;
    case BusCreateStatus::EXISTS:
        ESP_LOGW(TAG, "Bus %s already exists", id);
        return result.bus;
    case BusCreateStatus::NO_SLOT:
        ESP_LOGE(TAG, "No free UART bus slots: kHalMaxUartBuses=%zu",
                 BoardConfig::kHalMaxUartBuses);
        return nullptr;
    case BusCreateStatus::INIT_FAILED:
        ESP_LOGE(TAG, "Failed to initialize bus %s: %s", id, esp_err_to_name(result.init_err));
        return nullptr;
    case BusCreateStatus::CREATED:
    default:
        break;
    }

    ESP_LOGI(TAG, "Created UART bus %s (TX: %d, RX: %d, Baud: %lu, Port: %d)", id, config.tx_pin,
             config.rx_pin, static_cast<unsigned long>(config.baud_rate), config.port);
    return result.bus;
}

UartBus *UartBus::get(const char *id)
{
    return s_registry.get(id);
}

void UartBus::destroyAll()
{
    s_registry.destroyAll();
}

esp_err_t UartBus::initialize()
{
    uart_config_t uart_config = {};
    uart_config.baud_rate = static_cast<int>(config_.baud_rate);
    uart_config.data_bits = UART_DATA_8_BITS;
    uart_config.parity = UART_PARITY_DISABLE;
    uart_config.stop_bits = UART_STOP_BITS_1;
    uart_config.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    uart_config.source_clk = UART_SCLK_DEFAULT;

    esp_err_t err = uart_param_config(config_.port, &uart_config);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to configure UART: %s", esp_err_to_name(err));
        return err;
    }

    err = uart_set_pin(config_.port, config_.tx_pin, config_.rx_pin, UART_PIN_NO_CHANGE,
                       UART_PIN_NO_CHANGE);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to set UART pins: %s", esp_err_to_name(err));
        return err;
    }

    err = uart_driver_install(config_.port, static_cast<int>(config_.buffer_size),
                              static_cast<int>(config_.buffer_size), 0, nullptr, 0);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to install UART driver: %s", esp_err_to_name(err));
        return err;
    }

    uint32_t inverse_mask = 0U;
    if (config_.invert_tx)
    {
        inverse_mask |= static_cast<uint32_t>(UART_SIGNAL_TXD_INV);
    }
    if (config_.invert_rx)
    {
        inverse_mask |= static_cast<uint32_t>(UART_SIGNAL_RXD_INV);
    }

    err = uart_set_line_inverse(config_.port, inverse_mask);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to set UART line inversion mask 0x%08lx: %s",
                 static_cast<unsigned long>(inverse_mask), esp_err_to_name(err));
        return err;
    }

    current_baud_rate_ = config_.baud_rate;
    initialized_ = true;

    return ESP_OK;
}

esp_err_t UartBus::write(const uint8_t *data, size_t len, int timeout_ms)
{
    if (data == nullptr || len == 0)
    {
        return ESP_ERR_INVALID_ARG;
    }

    if (!initialized_)
    {
        return ESP_ERR_INVALID_STATE;
    }

    if (mutex_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(timeout_ms)) != pdTRUE)
    {
        ESP_LOGW(TAG, "Failed to acquire mutex for write");
        return ESP_ERR_TIMEOUT;
    }

    int written = uart_write_bytes(config_.port, data, len);

    xSemaphoreGive(mutex_);

    if (written < 0 || static_cast<size_t>(written) != len)
    {
        ESP_LOGE(TAG, "UART write failed: %d/%zu", written, len);
        return ESP_FAIL;
    }

    return ESP_OK;
}

int UartBus::read(uint8_t *data, size_t len, uint32_t timeout_ms)
{
    if (data == nullptr || len == 0 || !initialized_)
    {
        return -1;
    }

    if (mutex_ == nullptr)
    {
        return -1;
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(timeout_ms)) != pdTRUE)
    {
        ESP_LOGW(TAG, "Failed to acquire mutex for read");
        return -1;
    }

    int bytes_read = uart_read_bytes(config_.port, data, len, pdMS_TO_TICKS(timeout_ms));

    xSemaphoreGive(mutex_);

    return bytes_read;
}

esp_err_t UartBus::setBaudRate(uint32_t baud_rate)
{
    if (!initialized_)
    {
        return ESP_ERR_INVALID_STATE;
    }

    if (mutex_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        ESP_LOGW(TAG, "Failed to acquire mutex for setBaudRate");
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t err = uart_set_baudrate(config_.port, baud_rate);

    if (err == ESP_OK)
    {
        current_baud_rate_ = baud_rate;
    }

    xSemaphoreGive(mutex_);

    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to set baud rate to %lu: %s", static_cast<unsigned long>(baud_rate),
                 esp_err_to_name(err));
    }

    return err;
}

esp_err_t UartBus::flush()
{
    if (!initialized_)
    {
        return ESP_ERR_INVALID_STATE;
    }

    return uart_flush(config_.port);
}

esp_err_t UartBus::flushInput()
{
    if (!initialized_)
    {
        return ESP_ERR_INVALID_STATE;
    }

    return uart_flush_input(config_.port);
}

} // namespace PMHAL
