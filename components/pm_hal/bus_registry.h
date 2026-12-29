// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file bus_registry.h
 * @brief Fixed pool of named bus objects behind one lazily created mutex
 *
 * I2CBus and UartBus are static factories: create() builds a bus in a fixed slot the
 * first time an id is asked for and returns the same object after that; get() finds it;
 * destroyAll() empties the pool. This is that pool, once. Each bus class logs the
 * outcomes in its own words.
 *
 * The bus type needs a constructor (const char *id, const Config &) and a private
 * esp_err_t initialize() it shares with this class as a friend.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

namespace PMHAL
{

/// What BusRegistry::create() did.
enum class BusCreateStatus : uint8_t
{
    CREATED,      ///< built and initialised in a free slot
    EXISTS,       ///< a bus with this id was there already: that one is returned
    NO_MUTEX,     ///< the registry mutex could not be created
    LOCK_TIMEOUT, ///< the registry mutex was not free within 1 s
    NO_SLOT,      ///< every slot holds a bus
    INIT_FAILED,  ///< initialize() failed; the slot is free again
};

template <typename Bus> struct BusCreateResult
{
    BusCreateStatus status;
    Bus *bus;           ///< CREATED or EXISTS, else nullptr
    esp_err_t init_err; ///< INIT_FAILED: what initialize() returned, else ESP_OK
};

template <typename Bus, size_t N> class BusRegistry
{
  public:
    /// The bus called @p id, built and initialised in a free slot if there is none yet.
    template <typename Config> BusCreateResult<Bus> create(const char *id, const Config &config)
    {
        SemaphoreHandle_t lock = mutex();
        if (lock == nullptr)
        {
            return {BusCreateStatus::NO_MUTEX, nullptr, ESP_OK};
        }
        if (xSemaphoreTake(lock, pdMS_TO_TICKS(kLockTimeoutMs)) != pdTRUE)
        {
            return {BusCreateStatus::LOCK_TIMEOUT, nullptr, ESP_OK};
        }

        BusCreateResult<Bus> result = {BusCreateStatus::NO_SLOT, nullptr, ESP_OK};
        Bus *existing = findLocked(id);
        if (existing != nullptr)
        {
            result = {BusCreateStatus::EXISTS, existing, ESP_OK};
        }
        else
        {
            Slot *slot = freeSlotLocked();
            if (slot != nullptr)
            {
                slot->id = id;
                slot->bus.emplace(id, config);
                const esp_err_t err = slot->bus->initialize();
                if (err == ESP_OK)
                {
                    result = {BusCreateStatus::CREATED, &slot->bus.value(), ESP_OK};
                }
                else
                {
                    slot->bus.reset();
                    slot->id = nullptr;
                    result = {BusCreateStatus::INIT_FAILED, nullptr, err};
                }
            }
        }

        (void)xSemaphoreGive(lock);
        return result;
    }

    /// The bus called @p id; nullptr when there is none or the registry is busy for 1 s.
    Bus *get(const char *id)
    {
        if (id == nullptr)
        {
            return nullptr;
        }
        SemaphoreHandle_t lock = mutex();
        if ((lock == nullptr) || (xSemaphoreTake(lock, pdMS_TO_TICKS(kLockTimeoutMs)) != pdTRUE))
        {
            return nullptr;
        }
        Bus *bus = findLocked(id);
        (void)xSemaphoreGive(lock);
        return bus;
    }

    /// Destroy every bus (each releases its driver) and empty the registry.
    void destroyAll()
    {
        SemaphoreHandle_t lock = mutex();
        if (lock != nullptr)
        {
            (void)xSemaphoreTake(lock, portMAX_DELAY);
        }
        for (Slot &slot : slots_)
        {
            slot.bus.reset();
            slot.id = nullptr;
        }
        if (lock != nullptr)
        {
            (void)xSemaphoreGive(lock);
        }
    }

  private:
    static constexpr uint32_t kLockTimeoutMs = 1000U;

    struct Slot
    {
        const char *id = nullptr; ///< the caller's id, as registered
        std::optional<Bus> bus;
    };

    /// Created on first use: buses are made before the scheduler starts.
    SemaphoreHandle_t mutex()
    {
        if (mutex_ == nullptr)
        {
            mutex_ = xSemaphoreCreateMutexStatic(&mutex_storage_);
        }
        return mutex_;
    }

    Bus *findLocked(const char *id)
    {
        for (Slot &slot : slots_)
        {
            if (slot.bus.has_value() && (std::strcmp(slot.id, id) == 0))
            {
                return &slot.bus.value();
            }
        }
        return nullptr;
    }

    Slot *freeSlotLocked()
    {
        for (Slot &slot : slots_)
        {
            if (!slot.bus.has_value())
            {
                return &slot;
            }
        }
        return nullptr;
    }

    std::array<Slot, N> slots_ = {};
    SemaphoreHandle_t mutex_ = nullptr;
    StaticSemaphore_t mutex_storage_ = {};
};

} // namespace PMHAL
