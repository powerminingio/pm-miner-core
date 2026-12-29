// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file power_domain_interface.h
 * @brief Power-domain driver interface
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "core/component_registry.h"
#include "esp_err.h"
#include <cstdint>

namespace PMPowerDomain
{

class IPowerDomain : public PMCore::IComponent
{
  public:
    virtual ~IPowerDomain() = default;

    /**
     * @brief Ask again for the configured contract after start() failed to get it
     *
     * @return ESP_OK once the contract is in place; ESP_ERR_NOT_SUPPORTED when
     *         the driver has nothing configured to ask for
     */
    virtual esp_err_t renegotiate()
    {
        return ESP_ERR_NOT_SUPPORTED;
    }

    /**
     * @brief Whether the sink still runs the contract the driver obtained
     *
     * A source may renegotiate on its own, after which a sink can fall back to
     * its own default request.
     *
     * @param[out] out_changed true when the live contract differs
     * @return ESP_OK when read; ESP_ERR_INVALID_STATE before a contract exists;
     *         ESP_ERR_NOT_SUPPORTED when the driver cannot tell
     */
    virtual esp_err_t checkContract(bool *out_changed) const
    {
        (void)out_changed;
        return ESP_ERR_NOT_SUPPORTED;
    }

    /**
     * @brief Test images only: renegotiate without re-selecting the contract
     *
     * Reproduces a source-initiated renegotiation, after which a sink may fall
     * back to its own default request. Never called in a release image.
     */
    virtual esp_err_t debugSoftReset()
    {
        return ESP_ERR_NOT_SUPPORTED;
    }

    /**
     * @brief Whether a source-initiated renegotiation drops the requested contract
     *
     * Some sinks answer a source renegotiation with their pin-strap default
     * contract instead of the last requested PDO. A supervisor watching such a
     * device must re-request the configured contract after the source
     * renegotiates; a sink without the quirk keeps its contract on its own.
     */
    virtual bool revertsToDefaultOnSourceRenegotiation() const
    {
        return false;
    }

    /**
     * @brief The last request found a source that sent no USB-PD capabilities at all
     *
     * A supply without PD on the connector, as opposed to a PD source whose offer
     * did not fit. False when the source spoke PD or the driver cannot tell.
     */
    virtual bool sourceWithoutPd() const
    {
        return false;
    }

    /// The contract last asked for, granted or not (0 before any request).

    virtual uint32_t getRequestedVoltageMv() const = 0;
    virtual uint32_t getRequestedCurrentMa() const = 0;
    virtual uint32_t getNegotiatedVoltageMv() const = 0;
    virtual uint32_t getNegotiatedCurrentMa() const = 0;
};

} // namespace PMPowerDomain
