// SPDX-License-Identifier: GPL-3.0-only
// Minimal PMHAL I2CBus stub for host tests
//
// Argument checks mirror components/pm_hal/i2c_bus.cpp: a call the real bus
// rejects with ESP_ERR_INVALID_ARG is rejected here too, before it is recorded
// or consumes a queued result. Not modelled: the real bus's ESP_ERR_INVALID_STATE
// before initialize() (stub buses are always ready) and create()'s
// kHalMaxI2CBuses cap (board-generated; host suites build against whichever
// board was generated last).
#pragma once

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_err.h"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <vector>

namespace PMHAL
{

struct I2CBusConfig
{
    gpio_num_t sda_pin;
    gpio_num_t scl_pin;
    uint32_t frequency;
    bool pullup_enable;
    i2c_port_num_t port;
};

class I2CBus
{
  public:
    struct WriteOp
    {
        i2c_master_dev_handle_t dev_handle;
        std::vector<uint8_t> data;
        int timeout_ms;
    };

    struct ReadOp
    {
        i2c_master_dev_handle_t dev_handle;
        size_t size;
        int timeout_ms;
    };

    struct WriteReadOp
    {
        i2c_master_dev_handle_t dev_handle;
        std::vector<uint8_t> write_data;
        size_t read_size;
        int timeout_ms;
    };

    struct ReadResult
    {
        esp_err_t err;
        std::vector<uint8_t> data;
    };

    static I2CBus *create(const char *id, const I2CBusConfig &config)
    {
        if (id == nullptr)
        {
            return nullptr;
        }
        const std::string key(id);
        auto it = buses_.find(key);
        if (it != buses_.end())
        {
            return it->second;
        }
        I2CBus *bus = new I2CBus(id, config);
        buses_[key] = bus;
        return bus;
    }

    static I2CBus *get(const char *id)
    {
        if (id == nullptr)
        {
            return nullptr;
        }
        auto it = buses_.find(std::string(id));
        return (it == buses_.end()) ? nullptr : it->second;
    }

    static void destroyAll()
    {
        for (auto &entry : buses_)
        {
            delete entry.second;
        }
        buses_.clear();
    }

    esp_err_t addDevice(uint16_t dev_addr, i2c_master_dev_handle_t *dev_handle)
    {
        if (dev_handle == nullptr)
        {
            return ESP_ERR_INVALID_ARG;
        }
        add_device_history_.push_back(dev_addr);
        esp_err_t err = ESP_OK;
        if (!add_device_results_.empty())
        {
            err = add_device_results_.front();
            add_device_results_.pop_front();
        }
        if (err == ESP_OK)
        {
            *dev_handle = reinterpret_cast<i2c_master_dev_handle_t>(next_handle_++);
        }
        else
        {
            *dev_handle = nullptr;
        }
        return err;
    }

    esp_err_t removeDevice(i2c_master_dev_handle_t dev_handle)
    {
        if (dev_handle == nullptr)
        {
            return ESP_ERR_INVALID_ARG;
        }
        remove_device_history_.push_back(dev_handle);
        if (!remove_device_results_.empty())
        {
            esp_err_t err = remove_device_results_.front();
            remove_device_results_.pop_front();
            return err;
        }
        return ESP_OK;
    }

    esp_err_t write(i2c_master_dev_handle_t dev_handle, const uint8_t *data, size_t size,
                    int timeout_ms = 1000)
    {
        if (dev_handle == nullptr || data == nullptr || size == 0)
        {
            return ESP_ERR_INVALID_ARG;
        }
        WriteOp op;
        op.dev_handle = dev_handle;
        op.timeout_ms = timeout_ms;
        op.data.assign(data, data + size);
        write_history_.push_back(op);

        if (!write_results_.empty())
        {
            esp_err_t err = write_results_.front();
            write_results_.pop_front();
            return err;
        }
        return ESP_OK;
    }

    esp_err_t read(i2c_master_dev_handle_t dev_handle, uint8_t *data, size_t size,
                   int timeout_ms = 1000)
    {
        if (dev_handle == nullptr || data == nullptr || size == 0)
        {
            return ESP_ERR_INVALID_ARG;
        }
        ReadOp op;
        op.dev_handle = dev_handle;
        op.size = size;
        op.timeout_ms = timeout_ms;
        read_history_.push_back(op);

        ReadResult result = popReadResult(read_results_);
        if (result.err != ESP_OK)
        {
            return result.err;
        }

        memset(data, 0, size);
        const size_t copy_len = (result.data.size() < size) ? result.data.size() : size;
        if (copy_len > 0)
        {
            memcpy(data, result.data.data(), copy_len);
        }
        return ESP_OK;
    }

    esp_err_t writeRead(i2c_master_dev_handle_t dev_handle, const uint8_t *write_data,
                        size_t write_size, uint8_t *read_data, size_t read_size,
                        int timeout_ms = 1000)
    {
        if (dev_handle == nullptr || write_data == nullptr || read_data == nullptr)
        {
            return ESP_ERR_INVALID_ARG;
        }
        if (write_size == 0 || read_size == 0)
        {
            return ESP_ERR_INVALID_ARG;
        }
        WriteReadOp op;
        op.dev_handle = dev_handle;
        op.read_size = read_size;
        op.timeout_ms = timeout_ms;
        op.write_data.assign(write_data, write_data + write_size);
        write_read_history_.push_back(op);

        ReadResult result = popReadResult(write_read_results_);
        if (result.err != ESP_OK)
        {
            return result.err;
        }

        memset(read_data, 0, read_size);
        const size_t copy_len = (result.data.size() < read_size) ? result.data.size() : read_size;
        if (copy_len > 0)
        {
            memcpy(read_data, result.data.data(), copy_len);
        }
        return ESP_OK;
    }

    esp_err_t resetBus()
    {
        bus_reset_count_++;
        if (!bus_reset_results_.empty())
        {
            esp_err_t err = bus_reset_results_.front();
            bus_reset_results_.pop_front();
            return err;
        }
        return ESP_OK;
    }

    esp_err_t probe(uint16_t dev_addr, int timeout_ms = 50)
    {
        (void)timeout_ms;
        probe_history_.push_back(dev_addr);
        if (!probe_results_.empty())
        {
            esp_err_t err = probe_results_.front();
            probe_results_.pop_front();
            return err;
        }
        return ESP_OK;
    }


    void reset()
    {
        add_device_history_.clear();
        remove_device_history_.clear();
        write_history_.clear();
        read_history_.clear();
        write_read_history_.clear();
        probe_history_.clear();
        bus_reset_count_ = 0U;
        add_device_results_.clear();
        remove_device_results_.clear();
        write_results_.clear();
        read_results_.clear();
        write_read_results_.clear();
        probe_results_.clear();
        bus_reset_results_.clear();
    }

    void queueAddDeviceResult(esp_err_t err)
    {
        add_device_results_.push_back(err);
    }

    void queueRemoveDeviceResult(esp_err_t err)
    {
        remove_device_results_.push_back(err);
    }

    void queueWriteResult(esp_err_t err)
    {
        write_results_.push_back(err);
    }

    void queueReadResult(const std::vector<uint8_t> &data, esp_err_t err = ESP_OK)
    {
        read_results_.push_back({err, data});
    }

    void queueWriteReadResult(const std::vector<uint8_t> &data, esp_err_t err = ESP_OK)
    {
        write_read_results_.push_back({err, data});
    }

    void queueProbeResult(esp_err_t err)
    {
        probe_results_.push_back(err);
    }

    void queueBusResetResult(esp_err_t err)
    {
        bus_reset_results_.push_back(err);
    }

    const std::vector<uint16_t> &probeHistory() const
    {
        return probe_history_;
    }

    uint32_t busResetCount() const
    {
        return bus_reset_count_;
    }

    const std::vector<uint16_t> &addDeviceHistory() const
    {
        return add_device_history_;
    }
    const std::vector<i2c_master_dev_handle_t> &removeDeviceHistory() const
    {
        return remove_device_history_;
    }
    const std::vector<WriteOp> &writeHistory() const
    {
        return write_history_;
    }
    const std::vector<ReadOp> &readHistory() const
    {
        return read_history_;
    }
    const std::vector<WriteReadOp> &writeReadHistory() const
    {
        return write_read_history_;
    }

  private:
    I2CBus(const char *id, const I2CBusConfig &config) : id_(id), config_(config)
    {
    }

    static ReadResult popReadResult(std::deque<ReadResult> &queue)
    {
        if (queue.empty())
        {
            return {ESP_OK, {}};
        }
        ReadResult result = queue.front();
        queue.pop_front();
        return result;
    }

    std::string id_;
    I2CBusConfig config_;

    std::vector<uint16_t> add_device_history_;
    std::vector<i2c_master_dev_handle_t> remove_device_history_;
    std::vector<WriteOp> write_history_;
    std::vector<ReadOp> read_history_;
    std::vector<WriteReadOp> write_read_history_;
    std::vector<uint16_t> probe_history_;
    uint32_t bus_reset_count_ = 0U;

    std::deque<esp_err_t> add_device_results_;
    std::deque<esp_err_t> remove_device_results_;
    std::deque<esp_err_t> write_results_;
    std::deque<ReadResult> read_results_;
    std::deque<ReadResult> write_read_results_;
    std::deque<esp_err_t> probe_results_;
    std::deque<esp_err_t> bus_reset_results_;

    inline static std::map<std::string, I2CBus *> buses_{};
    inline static uintptr_t next_handle_ = 1;
};

} // namespace PMHAL
