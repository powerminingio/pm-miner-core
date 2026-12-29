// SPDX-License-Identifier: GPL-3.0-only
// Minimal ESP-IDF uart.h stub for host tests
#pragma once

#include "esp_err.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <vector>

typedef int uart_port_t;

static constexpr uart_port_t UART_NUM_0 = 0;
static constexpr uart_port_t UART_NUM_1 = 1;
static constexpr int UART_PIN_NO_CHANGE = -1;
static constexpr uint32_t UART_SIGNAL_INV_DISABLE = 0x0U;
static constexpr uint32_t UART_SIGNAL_TXD_INV = 0x1U;
static constexpr uint32_t UART_SIGNAL_RXD_INV = 0x2U;

typedef int uart_word_length_t;
typedef int uart_parity_t;
typedef int uart_stop_bits_t;
typedef int uart_hw_flowcontrol_t;
typedef int uart_sclk_t;

static constexpr uart_word_length_t UART_DATA_8_BITS = 8;
static constexpr uart_parity_t UART_PARITY_DISABLE = 0;
static constexpr uart_stop_bits_t UART_STOP_BITS_1 = 1;
static constexpr uart_hw_flowcontrol_t UART_HW_FLOWCTRL_DISABLE = 0;
static constexpr uart_sclk_t UART_SCLK_DEFAULT = 0;

typedef struct
{
    int baud_rate;
    uart_word_length_t data_bits;
    uart_parity_t parity;
    uart_stop_bits_t stop_bits;
    uart_hw_flowcontrol_t flow_ctrl;
    uart_sclk_t source_clk;
} uart_config_t;

namespace test_stubs
{
namespace uart
{

struct WriteOp
{
    uart_port_t port;
    std::vector<uint8_t> data;
};

struct ReadRequest
{
    uart_port_t port;
    size_t len;
    TickType_t timeout_ticks;
};

struct ReadResponse
{
    int ret;
    std::vector<uint8_t> data;
};

struct State
{
    std::vector<uart_config_t> param_configs;
    std::vector<uart_port_t> installed_ports;
    std::vector<uart_port_t> deleted_ports;
    std::vector<WriteOp> writes;
    std::vector<ReadRequest> read_requests;
    std::vector<uart_port_t> flush_inputs;
    std::vector<uart_port_t> flushes;
    std::vector<std::pair<uart_port_t, uint32_t>> baud_updates;
    std::vector<std::pair<uart_port_t, uint32_t>> line_inverse_updates;
    std::vector<std::vector<int>> pin_updates;

    std::deque<esp_err_t> param_config_results;
    std::deque<esp_err_t> set_baud_results;
    std::deque<esp_err_t> set_line_inverse_results;
    std::deque<int> write_results;
    std::deque<ReadResponse> read_results;
};

inline State &state()
{
    static State s;
    return s;
}

inline void reset()
{
    State &s = state();
    s.param_configs.clear();
    s.installed_ports.clear();
    s.deleted_ports.clear();
    s.writes.clear();
    s.read_requests.clear();
    s.flush_inputs.clear();
    s.flushes.clear();
    s.baud_updates.clear();
    s.line_inverse_updates.clear();
    s.pin_updates.clear();
    s.param_config_results.clear();
    s.set_baud_results.clear();
    s.set_line_inverse_results.clear();
    s.write_results.clear();
    s.read_results.clear();
}

inline void queueParamConfigResult(esp_err_t err)
{
    state().param_config_results.push_back(err);
}
inline void queueSetBaudResult(esp_err_t err)
{
    state().set_baud_results.push_back(err);
}
inline void queueSetLineInverseResult(esp_err_t err)
{
    state().set_line_inverse_results.push_back(err);
}
inline void queueWriteResult(int written)
{
    state().write_results.push_back(written);
}
inline void queueReadResult(int ret, const std::vector<uint8_t> &data)
{
    state().read_results.push_back({ret, data});
}

} // namespace uart
} // namespace test_stubs

inline esp_err_t uart_param_config(uart_port_t, const uart_config_t *config)
{
    if (config == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    auto &s = test_stubs::uart::state();
    s.param_configs.push_back(*config);
    if (!s.param_config_results.empty())
    {
        esp_err_t err = s.param_config_results.front();
        s.param_config_results.pop_front();
        return err;
    }
    return ESP_OK;
}

inline esp_err_t uart_set_pin(uart_port_t port, int tx, int rx, int rts, int cts)
{
    auto &s = test_stubs::uart::state();
    s.pin_updates.push_back({port, tx, rx, rts, cts});
    return ESP_OK;
}

inline esp_err_t uart_driver_install(uart_port_t port, int, int, int, void *, int)
{
    auto &s = test_stubs::uart::state();
    s.installed_ports.push_back(port);
    return ESP_OK;
}

inline esp_err_t uart_driver_delete(uart_port_t port)
{
    auto &s = test_stubs::uart::state();
    s.deleted_ports.push_back(port);
    return ESP_OK;
}

inline int uart_write_bytes(uart_port_t port, const void *src, size_t size)
{
    // ESP-IDF returns -1 for a null buffer and writes nothing.
    if (src == nullptr)
    {
        return -1;
    }
    test_stubs::uart::WriteOp op;
    op.port = port;
    if (src != nullptr && size > 0)
    {
        const uint8_t *bytes = static_cast<const uint8_t *>(src);
        op.data.assign(bytes, bytes + size);
    }
    auto &s = test_stubs::uart::state();
    s.writes.push_back(op);
    if (!s.write_results.empty())
    {
        int ret = s.write_results.front();
        s.write_results.pop_front();
        return ret;
    }
    return static_cast<int>(size);
}

inline int uart_read_bytes(uart_port_t port, void *dst, uint32_t length, TickType_t ticks_to_wait)
{
    auto &s = test_stubs::uart::state();
    s.read_requests.push_back({port, static_cast<size_t>(length), ticks_to_wait});

    if (dst == nullptr || length == 0)
    {
        return -1;
    }

    if (s.read_results.empty())
    {
        test_stubs::timer::advanceTimeUs(static_cast<int64_t>(ticks_to_wait) * 1000);
        return 0;
    }

    test_stubs::uart::ReadResponse resp = s.read_results.front();
    s.read_results.pop_front();

    if (resp.ret > 0)
    {
        size_t copy_len = static_cast<size_t>(resp.ret);
        if (copy_len > length)
        {
            copy_len = length;
        }
        if (copy_len > resp.data.size())
        {
            copy_len = resp.data.size();
        }
        if (copy_len > 0)
        {
            memcpy(dst, resp.data.data(), copy_len);
        }
        // Like the driver's RX ring buffer: bytes the caller did not ask for stay for its next read.
        const size_t available = std::min(static_cast<size_t>(resp.ret), resp.data.size());
        if (copy_len == length && available > copy_len)
        {
            s.read_results.push_front(
                {static_cast<int>(available - copy_len),
                 std::vector<uint8_t>(resp.data.begin() + static_cast<std::ptrdiff_t>(copy_len),
                                      resp.data.begin() + static_cast<std::ptrdiff_t>(available))});
        }
        // ESP-IDF returns the number of bytes copied, never more than asked for.
        return static_cast<int>(copy_len);
    }

    return resp.ret;
}

inline esp_err_t uart_flush_input(uart_port_t port)
{
    test_stubs::uart::state().flush_inputs.push_back(port);
    return ESP_OK;
}

inline esp_err_t uart_flush(uart_port_t port)
{
    test_stubs::uart::state().flushes.push_back(port);
    return ESP_OK;
}

inline esp_err_t uart_set_baudrate(uart_port_t port, uint32_t baudrate)
{
    auto &s = test_stubs::uart::state();
    s.baud_updates.push_back({port, baudrate});
    if (!s.set_baud_results.empty())
    {
        esp_err_t err = s.set_baud_results.front();
        s.set_baud_results.pop_front();
        return err;
    }
    return ESP_OK;
}

inline esp_err_t uart_set_line_inverse(uart_port_t port, uint32_t inverse_mask)
{
    auto &s = test_stubs::uart::state();
    s.line_inverse_updates.push_back({port, inverse_mask});
    if (!s.set_line_inverse_results.empty())
    {
        esp_err_t err = s.set_line_inverse_results.front();
        s.set_line_inverse_results.pop_front();
        return err;
    }
    return ESP_OK;
}
