// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file driver_registry.h
 * @brief Shared driver-factory registry template
 *
 * One implementation of the platform-name-keyed factory registry for every
 * driver family (ASIC, voltage regulator, display, power domain, pixel LED, ...).
 * Each family instantiates it through a traits struct in a thin alias header.
 *
 * Traits requirements:
 *   using Product = IFoo *;                        // default-constructed == "not created"
 *   using Config  = BoardConfig::FooConfig;        // passed by const reference to factories
 *   static constexpr size_t kMaxFactories = 8U;    // fixed capacity, no allocation
 *   static constexpr const char *kLogTag = "FooRegistry";
 *
 * Registration happens from static initializers in each driver's translation
 * unit (kept by WHOLE_ARCHIVE); factories are plain function pointers, so only
 * captureless lambdas convert. Driver instances come from fixed static pools
 * inside the factories - the registry never allocates.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "esp_log.h"
#include <array>
#include <cstddef>
#include <cstring>

namespace PMCore
{

template <typename TTraits>
class DriverRegistry
{
  public:
    using Product = typename TTraits::Product;
    using Config = typename TTraits::Config;
    using Factory = Product (*)(const Config &);

    static DriverRegistry &instance()
    {
        static DriverRegistry registry;
        return registry;
    }

    /**
     * @brief Register a driver factory under a platform name
     *
     * The name is copied into a fixed slot, so callers may pass temporaries.
     * Registering an already-known platform replaces its factory.
     */
    void registerDriver(const char *platform, Factory factory)
    {
        if (platform == nullptr)
        {
            ESP_LOGE(TTraits::kLogTag, "Platform name is null");
            return;
        }

        if (factory == nullptr)
        {
            ESP_LOGE(TTraits::kLogTag, "Factory function is null for platform: %s", platform);
            return;
        }

        const size_t name_len = boundedPlatformNameLength(platform);
        if (name_len >= kMaxPlatformNameLength)
        {
            ESP_LOGE(TTraits::kLogTag, "Platform name longer than %zu characters: %.*s...",
                     kMaxPlatformNameLength - 1U, static_cast<int>(kMaxPlatformNameLength - 1U),
                     platform);
            return;
        }

        for (size_t i = 0U; i < factory_count_; i++)
        {
            if (std::strcmp(factories_[i].platform, platform) == 0)
            {
                factories_[i].factory = factory;
                ESP_LOGI(TTraits::kLogTag, "Registered driver: %s", platform);
                return;
            }
        }

        if (factory_count_ >= factories_.size())
        {
            ESP_LOGE(TTraits::kLogTag, "Factory registry full: %zu factories",
                     factories_.size());
            return;
        }

        FactoryEntry &entry = factories_[factory_count_];
        (void)std::memcpy(entry.platform, platform, name_len);
        entry.platform[name_len] = '\0';
        entry.factory = factory;
        factory_count_++;
        ESP_LOGI(TTraits::kLogTag, "Registered driver: %s", platform);
    }

    /**
     * @brief Create a driver for a platform name
     *
     * @return The factory's product, or a default-constructed (null) product
     *         when the platform is unknown or the factory failed.
     */
    Product createDriver(const char *platform, const Config &config)
    {
        if (platform == nullptr)
        {
            ESP_LOGE(TTraits::kLogTag, "Platform name is null");
            return Product{};
        }

        const FactoryEntry *entry = findFactory(platform);
        if (entry == nullptr)
        {
            ESP_LOGE(TTraits::kLogTag, "No driver registered for platform: %s", platform);
            return Product{};
        }

        Product product = entry->factory(config);
        if (product == Product{})
        {
            ESP_LOGE(TTraits::kLogTag, "Failed to create driver for platform: %s", platform);
        }

        return product;
    }

    bool hasDriver(const char *platform) const
    {
        if (platform == nullptr)
        {
            return false;
        }
        return findFactory(platform) != nullptr;
    }

  private:
    DriverRegistry() = default;

    DriverRegistry(const DriverRegistry &) = delete;
    DriverRegistry &operator=(const DriverRegistry &) = delete;

    /// Longest platform name plus its terminator; names are copied in.
    static constexpr size_t kMaxPlatformNameLength = 32U;

    /// strnlen semantics without the libc call: GCC's -Wstringop-overread
    /// misfires when a short name literal is inlined against the 32-byte bound.
    static size_t boundedPlatformNameLength(const char *platform)
    {
        size_t len = 0U;
        while ((len < kMaxPlatformNameLength) && (platform[len] != '\0'))
        {
            len++;
        }
        return len;
    }

    struct FactoryEntry
    {
        char platform[kMaxPlatformNameLength] = {}; ///< Owned copy: callers may pass temporaries
        Factory factory = nullptr;
    };

    const FactoryEntry *findFactory(const char *platform) const
    {
        for (size_t i = 0U; i < factory_count_; i++)
        {
            if (std::strcmp(factories_[i].platform, platform) == 0)
            {
                return &factories_[i];
            }
        }

        return nullptr;
    }

    std::array<FactoryEntry, TTraits::kMaxFactories> factories_ = {};
    size_t factory_count_ = 0U;
};

} // namespace PMCore
