// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "esp_err.h"
#include <cstddef>
#include <cstdint>

typedef enum
{
    SPI1_HOST = 0,
    SPI2_HOST = 1,
    SPI3_HOST = 2,
} spi_host_device_t;

typedef void *spi_device_handle_t;

typedef struct
{
    int mosi_io_num;
    int miso_io_num;
    int sclk_io_num;
    int quadwp_io_num;
    int quadhd_io_num;
    int max_transfer_sz;
} spi_bus_config_t;

typedef struct
{
    int clock_speed_hz;
    uint8_t mode;
    int spics_io_num;
    int queue_size;
    uint32_t flags;
} spi_device_interface_config_t;

typedef struct
{
    uint32_t flags;
    uint32_t length;
    const void *tx_buffer;
    void *rx_buffer;
} spi_transaction_t;

static constexpr int SPI_DMA_CH_AUTO = 0;
static constexpr uint32_t SPI_DEVICE_HALFDUPLEX = 0x0001U;
static constexpr uint32_t SPI_TRANS_DMA_USE_PSRAM = 0x0002U;

inline uint32_t g_spi_last_transaction_flags = 0U;
inline uint32_t g_spi_last_transaction_length = 0U;
inline const void *g_spi_last_transaction_tx_buffer = nullptr;

// Bus limit per host, as spi_bus_initialize() sets it: max_transfer_sz, or 4092 bytes
// (one DMA descriptor) when the config leaves it 0.
static constexpr size_t SPI_STUB_HOST_COUNT = 3U;
static constexpr int SPI_STUB_DEFAULT_MAX_TRANSFER_SZ = 4092;
inline int g_spi_bus_max_transfer_sz[SPI_STUB_HOST_COUNT] = {
    SPI_STUB_DEFAULT_MAX_TRANSFER_SZ, SPI_STUB_DEFAULT_MAX_TRANSFER_SZ, SPI_STUB_DEFAULT_MAX_TRANSFER_SZ};

static constexpr size_t SPI_STUB_MAX_QUEUED = 16U;
inline spi_transaction_t *g_spi_queued_transactions[SPI_STUB_MAX_QUEUED] = {};
inline size_t g_spi_queued_count = 0U;
inline size_t g_spi_completed_index = 0U;

static inline void spi_stub_reset_queue()
{
    g_spi_queued_count = 0U;
    g_spi_completed_index = 0U;
    for (size_t i = 0U; i < SPI_STUB_MAX_QUEUED; i++)
    {
        g_spi_queued_transactions[i] = nullptr;
    }
}

static inline size_t spi_stub_queued_count()
{
    return g_spi_queued_count;
}

static inline spi_transaction_t *spi_stub_queued_transaction(size_t index)
{
    if (index >= g_spi_queued_count)
    {
        return nullptr;
    }
    return g_spi_queued_transactions[index];
}

static inline void spi_stub_record_transaction(spi_transaction_t *tx)
{
    if (tx == nullptr)
    {
        return;
    }

    g_spi_last_transaction_flags = tx->flags;
    g_spi_last_transaction_length = tx->length;
    g_spi_last_transaction_tx_buffer = tx->tx_buffer;
}

static inline esp_err_t spi_bus_initialize(spi_host_device_t host, const spi_bus_config_t *config, int)
{
    const size_t index = static_cast<size_t>(host);
    if ((config == nullptr) || (index >= SPI_STUB_HOST_COUNT))
    {
        return ESP_ERR_INVALID_ARG;
    }
    g_spi_bus_max_transfer_sz[index] =
        (config->max_transfer_sz > 0) ? config->max_transfer_sz : SPI_STUB_DEFAULT_MAX_TRANSFER_SZ;
    return ESP_OK;
}

static inline esp_err_t spi_bus_add_device(spi_host_device_t host, const spi_device_interface_config_t *,
                                           spi_device_handle_t *out_handle)
{
    if (out_handle != nullptr)
    {
        // The handle encodes the host (1-based, never null) so a transaction can find
        // its bus limit.
        *out_handle = reinterpret_cast<void *>(static_cast<uintptr_t>(host) + 1U);
    }
    return ESP_OK;
}

// ESP-IDF rejects a null transaction and one longer (in bits) than the bus limit.
static inline esp_err_t spi_stub_check_transaction(spi_device_handle_t handle, const spi_transaction_t *tx)
{
    if (tx == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    const uintptr_t encoded = reinterpret_cast<uintptr_t>(handle);
    const size_t index = (encoded > 0U) ? static_cast<size_t>(encoded - 1U) : SPI_STUB_HOST_COUNT;
    const int max_bytes =
        (index < SPI_STUB_HOST_COUNT) ? g_spi_bus_max_transfer_sz[index] : SPI_STUB_DEFAULT_MAX_TRANSFER_SZ;
    if (static_cast<uint64_t>(tx->length) > (static_cast<uint64_t>(max_bytes) * 8U))
    {
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

static inline esp_err_t spi_bus_remove_device(spi_device_handle_t)
{
    return ESP_OK;
}

static inline esp_err_t spi_device_transmit(spi_device_handle_t handle, spi_transaction_t *tx)
{
    const esp_err_t err = spi_stub_check_transaction(handle, tx);
    if (err != ESP_OK)
    {
        return err;
    }
    spi_stub_record_transaction(tx);
    return ESP_OK;
}

static inline esp_err_t spi_device_queue_trans(spi_device_handle_t handle, spi_transaction_t *tx, int)
{
    const esp_err_t err = spi_stub_check_transaction(handle, tx);
    if (err != ESP_OK)
    {
        return err;
    }
    if (g_spi_queued_count >= SPI_STUB_MAX_QUEUED)
    {
        return ESP_ERR_NO_MEM;
    }

    g_spi_queued_transactions[g_spi_queued_count] = tx;
    g_spi_queued_count++;
    spi_stub_record_transaction(tx);
    return ESP_OK;
}

static inline esp_err_t spi_device_get_trans_result(spi_device_handle_t, spi_transaction_t **out_tx,
                                                    int)
{
    if (g_spi_completed_index >= g_spi_queued_count)
    {
        return ESP_ERR_NOT_FOUND;
    }

    if (out_tx != nullptr)
    {
        *out_tx = g_spi_queued_transactions[g_spi_completed_index];
    }
    g_spi_completed_index++;
    return ESP_OK;
}
