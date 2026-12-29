// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file i2c_bus.cpp
 * @brief I2C Bus Manager implementation
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "i2c_bus.h"
#include "esp_log.h"
#include "bus_registry.h"

static const char *TAG = "I2CBus";

namespace PMHAL
{

// The pool behind create(), get() and destroyAll() (bus_registry.h).
static BusRegistry<I2CBus, BoardConfig::kHalMaxI2CBuses> s_registry;

I2CBus::I2CBus(const char *id, const I2CBusConfig &config) : id_(id), config_(config)
{

    mutex_ = xSemaphoreCreateMutexStatic(&mutex_storage_);
    if (mutex_ == nullptr)
    {
        ESP_LOGE(TAG, "Failed to create mutex for bus %s", id);
    }
}

I2CBus::~I2CBus()
{
    if (bus_handle_ != nullptr)
    {
        i2c_del_master_bus(bus_handle_);
        bus_handle_ = nullptr;
    }

    if (mutex_ != nullptr)
    {
        mutex_ = nullptr;
    }
}

I2CBus *I2CBus::create(const char *id, const I2CBusConfig &config)
{
    if (id == nullptr)
    {
        ESP_LOGE(TAG, "Bus ID is null");
        return nullptr;
    }

    const BusCreateResult<I2CBus> result = s_registry.create(id, config);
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
        ESP_LOGE(TAG, "No free I2C bus slots: kHalMaxI2CBuses=%zu",
                 BoardConfig::kHalMaxI2CBuses);
        return nullptr;
    case BusCreateStatus::INIT_FAILED:
        ESP_LOGE(TAG, "Failed to initialize bus %s: %s", id, esp_err_to_name(result.init_err));
        return nullptr;
    case BusCreateStatus::CREATED:
    default:
        break;
    }

    ESP_LOGI(TAG, "Created I2C bus %s (SDA: %d, SCL: %d, Freq: %lu Hz, Port: %d)", id,
             config.sda_pin, config.scl_pin, config.frequency, config.port);
    return result.bus;
}

I2CBus *I2CBus::get(const char *id)
{
    return s_registry.get(id);
}

void I2CBus::destroyAll()
{
    s_registry.destroyAll();
}

esp_err_t I2CBus::initialize()
{
    i2c_master_bus_config_t bus_config = {};
    bus_config.i2c_port = config_.port;
    bus_config.sda_io_num = config_.sda_pin;
    bus_config.scl_io_num = config_.scl_pin;
    bus_config.clk_source = I2C_CLK_SRC_DEFAULT;
    bus_config.glitch_ignore_cnt = 7;
    bus_config.flags.enable_internal_pullup = config_.pullup_enable;

    esp_err_t err = i2c_new_master_bus(&bus_config, &bus_handle_);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to create I2C master bus: %s", esp_err_to_name(err));
        return err;
    }

    // Clear the bus once before any device is added. i2c_new_master_bus() does not, and an ESP-only
    // reset (esptool, OTA, panic) can cut a transaction mid-byte while the slaves stay powered from
    // VBUS, leaving one holding SDA until a power cycle. i2c_master_bus_reset() clocks SCL nine
    // times and resets the controller.
    const esp_err_t clear_err = i2c_master_bus_reset(bus_handle_);
    if (clear_err != ESP_OK)
    {
        ESP_LOGW(TAG, "I2C bus clear at init failed: %s", esp_err_to_name(clear_err));
    }

    return ESP_OK;
}

esp_err_t I2CBus::addDevice(uint16_t dev_addr, i2c_master_dev_handle_t *dev_handle)
{
    if (bus_handle_ == nullptr)
    {
        ESP_LOGE(TAG, "Bus not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    if (dev_handle == nullptr)
    {
        ESP_LOGE(TAG, "Device handle pointer is null");
        return ESP_ERR_INVALID_ARG;
    }

    i2c_device_config_t dev_config = {};
    dev_config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    dev_config.device_address = dev_addr;
    dev_config.scl_speed_hz = config_.frequency;

    esp_err_t err = i2c_master_bus_add_device(bus_handle_, &dev_config, dev_handle);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to add device 0x%02X to bus %s: %s", dev_addr, id_,
                 esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "Added device 0x%02X to bus %s", dev_addr, id_);

    return ESP_OK;
}

esp_err_t I2CBus::removeDevice(i2c_master_dev_handle_t dev_handle)
{
    if (dev_handle == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = i2c_master_bus_rm_device(dev_handle);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to remove device from bus %s: %s", id_, esp_err_to_name(err));
    }

    return err;
}

esp_err_t I2CBus::takeBus(int timeout_ms, int *remaining_ms)
{
    const TickType_t start_tick = xTaskGetTickCount();

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(timeout_ms)) != pdTRUE)
    {
        // Contention, not a bus fault. Callers retry this with a different
        // policy and count it separately from a genuine transaction timeout.
        return ESP_ERR_NOT_FINISHED;
    }

    const int waited_ms = static_cast<int>(pdTICKS_TO_MS(xTaskGetTickCount() - start_tick));
    int left_ms = timeout_ms - waited_ms;
    if (left_ms < K_MIN_XFER_TIMEOUT_MS)
    {
        left_ms = K_MIN_XFER_TIMEOUT_MS;
    }
    *remaining_ms = left_ms;

    return ESP_OK;
}

esp_err_t I2CBus::write(i2c_master_dev_handle_t dev_handle, const uint8_t *data, size_t size,
                        int timeout_ms)
{
    if (dev_handle == nullptr || data == nullptr || size == 0)
    {
        return ESP_ERR_INVALID_ARG;
    }

    if (mutex_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }

    int xfer_timeout_ms = 0;
    esp_err_t err = takeBus(timeout_ms, &xfer_timeout_ms);
    if (err != ESP_OK)
    {
        ESP_LOGD(TAG, "Bus %s busy, write not started", id_);
        return err;
    }

    err = i2c_master_transmit(dev_handle, data, size, xfer_timeout_ms);

    xSemaphoreGive(mutex_);

    if (err != ESP_OK)
    {
        // Callers own error reporting and counters; logging here as well
        // duplicated every failure and had no rate limit.
        ESP_LOGD(TAG, "I2C write failed: %s", esp_err_to_name(err));
    }

    return err;
}

esp_err_t I2CBus::read(i2c_master_dev_handle_t dev_handle, uint8_t *data, size_t size,
                       int timeout_ms)
{
    if (dev_handle == nullptr || data == nullptr || size == 0)
    {
        return ESP_ERR_INVALID_ARG;
    }

    if (mutex_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }

    int xfer_timeout_ms = 0;
    esp_err_t err = takeBus(timeout_ms, &xfer_timeout_ms);
    if (err != ESP_OK)
    {
        ESP_LOGD(TAG, "Bus %s busy, read not started", id_);
        return err;
    }

    err = i2c_master_receive(dev_handle, data, size, xfer_timeout_ms);

    xSemaphoreGive(mutex_);

    if (err != ESP_OK)
    {
        ESP_LOGD(TAG, "I2C read failed: %s", esp_err_to_name(err));
    }

    return err;
}

esp_err_t I2CBus::writeRead(i2c_master_dev_handle_t dev_handle, const uint8_t *write_data,
                            size_t write_size, uint8_t *read_data, size_t read_size, int timeout_ms)
{
    if (dev_handle == nullptr || write_data == nullptr || read_data == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    if (write_size == 0 || read_size == 0)
    {
        return ESP_ERR_INVALID_ARG;
    }

    if (mutex_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }

    int xfer_timeout_ms = 0;
    esp_err_t err = takeBus(timeout_ms, &xfer_timeout_ms);
    if (err != ESP_OK)
    {
        ESP_LOGD(TAG, "Bus %s busy, write-read not started", id_);
        return err;
    }

    err = i2c_master_transmit_receive(dev_handle, write_data, write_size, read_data, read_size,
                                      xfer_timeout_ms);

    xSemaphoreGive(mutex_);

    if (err != ESP_OK)
    {
        ESP_LOGD(TAG, "I2C write-read failed: %s", esp_err_to_name(err));
    }

    return err;
}

esp_err_t I2CBus::resetBus()
{
    if (bus_handle_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }

    if (mutex_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }

    int xfer_timeout_ms = 0;
    esp_err_t err = takeBus(K_BUS_RESET_TIMEOUT_MS, &xfer_timeout_ms);
    if (err != ESP_OK)
    {
        return err;
    }

    err = i2c_master_bus_reset(bus_handle_);

    xSemaphoreGive(mutex_);

    // Every device on this bus is affected, so this is always worth reporting.
    if (err == ESP_OK)
    {
        ESP_LOGW(TAG, "Bus %s reset", id_);
    }
    else
    {
        ESP_LOGE(TAG, "Bus %s reset failed: %s", id_, esp_err_to_name(err));
    }

    return err;
}

esp_err_t I2CBus::probe(uint16_t dev_addr, int timeout_ms)
{
    if (bus_handle_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }

    if (mutex_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }

    int xfer_timeout_ms = 0;
    esp_err_t err = takeBus(timeout_ms, &xfer_timeout_ms);
    if (err != ESP_OK)
    {
        return err;
    }

    err = i2c_master_probe(bus_handle_, dev_addr, xfer_timeout_ms);

    xSemaphoreGive(mutex_);

    return err;
}

} // namespace PMHAL
