// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file component_registry.h
 * @brief Component Registry for plugin architecture
 *
 * Provides a centralized registry for all system components (ASICs, voltage
 * regulators, sensors, etc.) enabling runtime/compile-time driver selection.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <array>
#include <cstdint>
#include "esp_err.h"
#include "fixed_storage.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "generated/board_capacity.h"

namespace PMCore
{

/**
 * @brief Base interface for all components
 *
 * All components in the system must implement this interface to be
 * registered and managed by the ComponentRegistry.
 */
class IComponent
{
  public:
    virtual ~IComponent() = default;

    /**
     * @brief Get component name
     * @return Component name string
     */
    virtual const char *getName() const = 0;

    /**
     * @brief Initialize component
     *
     * Called during system initialization. Component should perform
     * hardware initialization and resource allocation.
     *
     * @return ESP_OK on success, error code otherwise
     */
    virtual esp_err_t initialize() = 0;

    /**
     * @brief Start component operation
     *
     * Called after all components are initialized. Component should
     * start its operational tasks.
     *
     * @return ESP_OK on success, error code otherwise
     */
    virtual esp_err_t start() = 0;

    /**
     * @brief Stop component operation
     *
     * Called during shutdown. Component should gracefully stop
     * operation and release resources.
     *
     * @return ESP_OK on success, error code otherwise
     */
    virtual esp_err_t stop() = 0;

    /**
     * @brief Get component status
     * @return true if component is running, false otherwise
     */
    virtual bool isRunning() const = 0;
};

/**
 * @brief Component Registry (Singleton)
 *
 * Central registry for all components in the system. Provides component
 * registration, lookup, and lifecycle management.
 *
 * Thread-safe for registration and lookup operations.
 */
class ComponentRegistry
{
  public:
    using ComponentList = FixedVector<IComponent *, BoardConfig::kComponentRegistryMaxEntries>;

    /**
     * @brief Get singleton instance
     * @return Reference to ComponentRegistry instance
     */
    static ComponentRegistry &instance();

    /**
     * @brief Register a component
     *
     * Registers a component with the registry. Component type is used
     * for categorization (e.g., "asic", "vr", "sensor").
     *
     * @param type Component type identifier
     * @param component Pointer to component instance
     * @return ESP_OK on success, error code otherwise
     */
    esp_err_t registerComponent(const char *type, IComponent *component);

    /**
     * @brief Get component by type and name
     *
     * @param type Component type identifier
     * @param name Component name
     * @return Pointer to component, nullptr if not found
     */
    IComponent *getComponent(const char *type, const char *name);

    /**
     * @brief Get all components of a specific type
     *
     * @param type Component type identifier
     * @return Fixed-capacity component pointer list
     */
    ComponentList getComponentsByType(const char *type) const;

    /**
     * @brief Initialize components of a specific type
     *
     * @param type Component type to initialize
     * @return ESP_OK if all succeed, ESP_ERR_NOT_FOUND if type absent
     */
    esp_err_t initializeByType(const char *type);

    /**
     * @brief Start components of a specific type
     *
     * @param type Component type to start
     * @return ESP_OK if all succeed, ESP_ERR_NOT_FOUND if type absent
     */
    esp_err_t startByType(const char *type);

    /**
     * @brief Get total component count
     * @return Total number of registered components
     */
    size_t getComponentCount() const;

  private:
    ComponentRegistry();
    ~ComponentRegistry();

    // Delete copy/move constructors and assignment
    ComponentRegistry(const ComponentRegistry &) = delete;
    ComponentRegistry &operator=(const ComponentRegistry &) = delete;
    ComponentRegistry(ComponentRegistry &&) = delete;
    ComponentRegistry &operator=(ComponentRegistry &&) = delete;

    struct RegistryEntry
    {
        const char *type;
        IComponent *component;
    };

    IComponent *getComponentLocked(const char *type, const char *name) const;
    RegistryEntry *findEntryLocked(const char *type, const char *name);
    const RegistryEntry *findEntryLocked(const char *type, const char *name) const;

    std::array<RegistryEntry, BoardConfig::kComponentRegistryMaxEntries> components_;
    size_t component_count_;
    SemaphoreHandle_t mutex_;
    StaticSemaphore_t mutex_storage_;
};

} // namespace PMCore
