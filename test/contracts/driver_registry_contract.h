// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file driver_registry_contract.h
 * @brief The PMCore::DriverRegistry behaviour every driver family must show
 *
 * Every driver family registry (ASIC, voltage regulator, display, pixel LED, ...)
 * is an alias of one template, so one contract covers them all. A family suite
 * describes its family once and runs runDriverRegistryContract<Family>():
 *
 *   struct Family
 *   {
 *       using Registry = ...;                       // the family's DriverRegistry alias
 *       static constexpr const char *kPlatformPrefix = "test_foo_";
 *       static Registry::Config makeConfig(const char *name);
 *       static Registry::Product make(const char *name);   // a fake reporting @p name
 *       static const char *nameOf(Registry::Product product);
 *   };
 *
 * The registries are process-wide singletons with no reset, so every case
 * registers under a platform name of its own.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "../host_test.h"

#include <cstdio>
#include <string>

namespace PMTestContracts
{

template <class Family> struct DriverRegistryContract
{
    using Registry = typename Family::Registry;
    using Config = typename Family::Registry::Config;
    using Product = typename Family::Registry::Product;

    static int &factoryCalls()
    {
        static int calls = 0;
        return calls;
    }

    // Factories are plain function pointers: captureless functions only.
    static Product fromConfig(const Config &config)
    {
        factoryCalls()++;
        return Family::make(config.name);
    }
    static Product oldFactory(const Config &)
    {
        return Family::make("old_factory");
    }
    static Product newFactory(const Config &)
    {
        return Family::make("new_factory");
    }
    static Product failingFactory(const Config &)
    {
        return Product{};
    }

    static std::string uniquePlatform()
    {
        static int counter = 0;
        char buf[32] = {};
        std::snprintf(buf, sizeof(buf), "%s%d", Family::kPlatformPrefix, counter++);
        return std::string(buf);
    }

    static void unknownAndNullPlatformsCreateNothing()
    {
        Registry &registry = Registry::instance();
        const std::string platform = uniquePlatform();
        ASSERT_FALSE(registry.hasDriver(nullptr));
        ASSERT_FALSE(registry.hasDriver(platform.c_str()));
        ASSERT_TRUE(registry.createDriver(nullptr, Family::makeConfig("drv0")) == Product{});
        ASSERT_TRUE(registry.createDriver(platform.c_str(), Family::makeConfig("drv0")) ==
                    Product{});
    }

    static void nullPlatformOrFactoryIsIgnored()
    {
        Registry &registry = Registry::instance();
        registry.registerDriver(nullptr, fromConfig);
        ASSERT_FALSE(registry.hasDriver(nullptr));
        ASSERT_TRUE(registry.createDriver(nullptr, Family::makeConfig("drv0")) == Product{});

        const std::string platform = uniquePlatform();
        registry.registerDriver(platform.c_str(), nullptr);
        ASSERT_FALSE(registry.hasDriver(platform.c_str()));
    }

    static void registeredFactoryCreatesFromTheConfig()
    {
        Registry &registry = Registry::instance();
        const std::string platform = uniquePlatform();
        factoryCalls() = 0;
        registry.registerDriver(platform.c_str(), fromConfig);
        ASSERT_TRUE(registry.hasDriver(platform.c_str()));

        Product product = registry.createDriver(platform.c_str(), Family::makeConfig("main_drv"));
        ASSERT_TRUE(product != Product{});
        ASSERT_STREQ(Family::nameOf(product), "main_drv");
        ASSERT_EQ(factoryCalls(), 1);
        delete product;
    }

    static void registeringAgainReplacesTheFactory()
    {
        Registry &registry = Registry::instance();
        const std::string platform = uniquePlatform();
        registry.registerDriver(platform.c_str(), oldFactory);
        registry.registerDriver(platform.c_str(), newFactory);

        Product product = registry.createDriver(platform.c_str(), Family::makeConfig("drv0"));
        ASSERT_TRUE(product != Product{});
        ASSERT_STREQ(Family::nameOf(product), "new_factory");
        delete product;
    }

    /// The registry kept the caller's pointer, so a name in a reused buffer aliased later lookups.
    /// It must keep its own copy.
    static void registeredNameIsCopied()
    {
        Registry &registry = Registry::instance();
        const std::string platform = uniquePlatform();
        char buffer[32] = {};
        std::snprintf(buffer, sizeof(buffer), "%s", platform.c_str());
        registry.registerDriver(buffer, fromConfig);
        std::snprintf(buffer, sizeof(buffer), "%s", "overwritten");
        ASSERT_TRUE(registry.hasDriver(platform.c_str()));
        ASSERT_FALSE(registry.hasDriver("overwritten"));
    }

    static void overlongNameIsIgnored()
    {
        Registry &registry = Registry::instance();
        const std::string platform(40U, 'x');
        registry.registerDriver(platform.c_str(), fromConfig);
        ASSERT_FALSE(registry.hasDriver(platform.c_str()));
    }

    static void failingFactoryCreatesNothing()
    {
        Registry &registry = Registry::instance();
        const std::string platform = uniquePlatform();
        registry.registerDriver(platform.c_str(), failingFactory);
        ASSERT_TRUE(registry.hasDriver(platform.c_str()));
        ASSERT_TRUE(registry.createDriver(platform.c_str(), Family::makeConfig("drv0")) ==
                    Product{});
    }
};

/// Runs every DriverRegistry behaviour against one family; ASSERT_* failures name the line.
template <class Family> void runDriverRegistryContract()
{
    using Contract = DriverRegistryContract<Family>;
    Contract::unknownAndNullPlatformsCreateNothing();
    Contract::nullPlatformOrFactoryIsIgnored();
    Contract::registeredFactoryCreatesFromTheConfig();
    Contract::registeringAgainReplacesTheFactory();
    Contract::registeredNameIsCopied();
    Contract::overlongNameIsIgnored();
    Contract::failingFactoryCreatesNothing();
}

} // namespace PMTestContracts
