// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file component_registry.cpp
 * @brief Component Registry implementation
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "component_registry.h"
#include "esp_log.h"
#include <cstring>

static const char *TAG = "ComponentRegistry";

namespace PMCore
{

ComponentRegistry &ComponentRegistry::instance()
{
    static ComponentRegistry instance;
    return instance;
}

ComponentRegistry::ComponentRegistry()
    : components_(), component_count_(0U), mutex_(nullptr), mutex_storage_()
{
    mutex_ = xSemaphoreCreateMutexStatic(&mutex_storage_);
    if (mutex_ == nullptr)
    {
        ESP_LOGE(TAG, "Failed to create mutex");
    }
}

ComponentRegistry::~ComponentRegistry()
{
    component_count_ = 0U;
    mutex_ = nullptr;
}

esp_err_t ComponentRegistry::registerComponent(const char *type, IComponent *component)
{
    if ((type == nullptr) || (component == nullptr))
    {
        ESP_LOGE(TAG, "Invalid parameters: type or component is null");
        return ESP_ERR_INVALID_ARG;
    }

    const char *name = component->getName();
    if (name == nullptr)
    {
        ESP_LOGE(TAG, "Component name is null");
        return ESP_ERR_INVALID_ARG;
    }

    if (mutex_ == nullptr)
    {
        ESP_LOGE(TAG, "Registry mutex unavailable");
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        ESP_LOGE(TAG, "Failed to acquire mutex");
        return ESP_ERR_TIMEOUT;
    }

    RegistryEntry *existing = findEntryLocked(type, name);
    if (existing != nullptr)
    {
        ESP_LOGW(TAG, "Component %s/%s already registered, replacing", type, name);
        existing->component = component;
        xSemaphoreGive(mutex_);
        return ESP_OK;
    }

    if (component_count_ >= components_.size())
    {
        ESP_LOGE(TAG, "Component registry full: kComponentRegistryMaxEntries=%zu",
                 components_.size());
        xSemaphoreGive(mutex_);
        return ESP_ERR_NO_MEM;
    }

    components_[component_count_] = RegistryEntry{type, component};
    component_count_++;

    xSemaphoreGive(mutex_);

    ESP_LOGI(TAG, "Registered component: %s/%s", type, name);

    return ESP_OK;
}

IComponent *ComponentRegistry::getComponent(const char *type, const char *name)
{
    if ((type == nullptr) || (name == nullptr) || (mutex_ == nullptr))
    {
        return nullptr;
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return nullptr;
    }

    IComponent *result = getComponentLocked(type, name);

    xSemaphoreGive(mutex_);

    return result;
}

ComponentRegistry::RegistryEntry *ComponentRegistry::findEntryLocked(const char *type,
                                                                     const char *name)
{
    for (size_t i = 0U; i < component_count_; i++)
    {
        RegistryEntry &entry = components_[i];
        if ((std::strcmp(entry.type, type) == 0) &&
            (std::strcmp(entry.component->getName(), name) == 0))
        {
            return &entry;
        }
    }

    return nullptr;
}

const ComponentRegistry::RegistryEntry *ComponentRegistry::findEntryLocked(const char *type,
                                                                          const char *name) const
{
    for (size_t i = 0U; i < component_count_; i++)
    {
        const RegistryEntry &entry = components_[i];
        if ((std::strcmp(entry.type, type) == 0) &&
            (std::strcmp(entry.component->getName(), name) == 0))
        {
            return &entry;
        }
    }

    return nullptr;
}

IComponent *ComponentRegistry::getComponentLocked(const char *type, const char *name) const
{
    const RegistryEntry *entry = findEntryLocked(type, name);
    return (entry != nullptr) ? entry->component : nullptr;
}

ComponentRegistry::ComponentList ComponentRegistry::getComponentsByType(const char *type) const
{
    ComponentList result;
    if ((type == nullptr) || (mutex_ == nullptr))
    {
        return result;
    }

    if (xSemaphoreTake(mutex_, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return result;
    }

    for (size_t i = 0U; i < component_count_; i++)
    {
        const RegistryEntry &entry = components_[i];
        if (std::strcmp(entry.type, type) == 0)
        {
            (void)result.pushBack(entry.component);
        }
    }

    xSemaphoreGive(mutex_);

    return result;
}

esp_err_t ComponentRegistry::initializeByType(const char *type)
{
    if (type == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    bool found = false;
    for (size_t i = 0U; i < component_count_; i++)
    {
        RegistryEntry &entry = components_[i];
        if (std::strcmp(entry.type, type) != 0)
        {
            continue;
        }

        found = true;
        IComponent *component = entry.component;
        const char *name = component->getName();
        ESP_LOGI(TAG, "Initializing %s/%s", type, name);

        esp_err_t err = component->initialize();
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to initialize %s/%s: %s", type, name, esp_err_to_name(err));
            return err;
        }
    }

    if (!found)
    {
        ESP_LOGD(TAG, "No components of type '%s' to initialize", type);
    }

    return ESP_OK;
}

esp_err_t ComponentRegistry::startByType(const char *type)
{
    if (type == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    bool found = false;
    for (size_t i = 0U; i < component_count_; i++)
    {
        RegistryEntry &entry = components_[i];
        if (std::strcmp(entry.type, type) != 0)
        {
            continue;
        }

        found = true;
        IComponent *component = entry.component;
        const char *name = component->getName();
        ESP_LOGI(TAG, "Starting %s/%s", type, name);

        esp_err_t err = component->start();
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to start %s/%s: %s", type, name, esp_err_to_name(err));
            return err;
        }
    }

    if (!found)
    {
        ESP_LOGD(TAG, "No components of type '%s' to start", type);
    }

    return ESP_OK;
}

size_t ComponentRegistry::getComponentCount() const
{
    return component_count_;
}

} // namespace PMCore
