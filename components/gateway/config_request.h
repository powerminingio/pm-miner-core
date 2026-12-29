// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file config_request.h
 * @brief What the code of a configuration section uses: the answer, the shared field checks and
 *        the apply session
 *
 * A POST /api/config (or /api/gateway) request is validated whole, then applied section by
 * section. The gateway's own sections and a product's (gateway_extension.h) use the same parts.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "esp_err.h"
#include <cstddef>
#include <cstdint>

struct cJSON;

namespace PMGateway
{

class DeviceGateway;

/**
 * @brief Result of applying a unified configuration payload
 */
struct GatewayApplyResult
{
    bool need_wifi_reconnect = false;
    bool need_pool_reconnect = false;
    bool bad_request = false;
    char message[160] = {};
};

/// The answer's message (POST /api/config replies with it).
void setResultMessage(GatewayApplyResult *result, const char *message);

/// An invalid field: bad_request set (POST answers 400) and @p message.
void setBadRequest(GatewayApplyResult *result, const char *message);

/// An absent @p node or a boolean; else a bad request naming @p field_name.
bool validateOptionalBoolNode(cJSON *node, const char *field_name, GatewayApplyResult *out_result);

/// A whole number in [@p minimum, @p maximum] on @p step; else a bad request naming @p field_name.
bool validateSteppedInt32Node(cJSON *node, const char *field_name, int32_t minimum,
                              int32_t maximum, int32_t step, int32_t *out_value,
                              GatewayApplyResult *out_result);

/**
 * @brief The apply phase of one request
 *
 * Holds the request tree it frees, the sections started so far, the first persist failure and
 * the result it fills.
 */
class ApplySession
{
  public:
    ApplySession(DeviceGateway &gateway, cJSON *root, GatewayApplyResult *out_result)
        : gateway_(gateway), root_(root), out_result_(out_result)
    {
    }
    ApplySession(const ApplySession &) = delete;
    ApplySession &operator=(const ApplySession &) = delete;

    DeviceGateway &gateway() const
    {
        return gateway_;
    }

    GatewayApplyResult *result() const
    {
        return out_result_;
    }

    /// A section starts; @p section is a string literal. A runtime failure names it.
    void markApplied(const char *section);

    // Logs every failed save; the first one is reported when the request ends.
    void markPersistFailure(const char *key, esp_err_t err);

    // One save's result: anything but ESP_OK is a persist failure of @p key.
    void persist(const char *key, esp_err_t err)
    {
        if (err != ESP_OK)
        {
            markPersistFailure(key, err);
        }
    }

    // Ends the request on a runtime failure: writes the message naming the sections already
    // started, frees the tree and returns the error for the caller to pass up.
    esp_err_t failRuntime(const char *what, esp_err_t err, const char *detail);

    // Ends a request whose sections all applied: frees the tree, then reports the first
    // persist failure or sets the success message.
    esp_err_t finish(bool power_domain_update_seen);

  private:
    static constexpr size_t kMaxSections = 12U;

    DeviceGateway &gateway_;
    cJSON *root_;
    GatewayApplyResult *out_result_;
    const char *applied_sections_[kMaxSections] = {};
    size_t applied_section_count_ = 0U;
    bool persist_failed_ = false;
    // A copy: some keys are built in a section helper's buffer, gone by the time it is reported.
    char persist_failed_key_[32] = {};
    const char *persist_failed_key_ptr_ = nullptr;
    esp_err_t persist_failed_err_ = ESP_OK;
};

} // namespace PMGateway
