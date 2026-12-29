// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file husb238a_driver.h
 * @brief HUSB238A USB PD sink controller driver
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "power_domain/power_domain_interface.h"
#include "power_domain/power_domain_registry.h"
#include "pm_hal/i2c_bus.h"
#include "esp_err.h"
#include <array>
#include <cstdint>

namespace PMPowerDomain
{

namespace HUSB238AReg
{
static constexpr uint8_t CONTROL1 = 0x02U;
static constexpr uint8_t GO_COMMAND = 0x18U;
static constexpr uint8_t SRC_PDO = 0x19U;
// Not in the datasheet's register map. Found by a register dump either side of a source
// renegotiation: 0x30 on the 12 V contract, 0x40 after the fall-back to 15 V. Bits 7:4 follow the
// HUSB238 PD_STATUS0 voltage code.
static constexpr uint8_t PD_STATUS = 0x67U;

static constexpr uint8_t SRC_PDO_5V = 0x6AU;
static constexpr uint8_t SRC_PDO_9V = 0x6BU;
static constexpr uint8_t SRC_PDO_12V = 0x6CU;
static constexpr uint8_t SRC_PDO_15V = 0x6DU;
static constexpr uint8_t SRC_PDO_20V = 0x6EU;
static constexpr uint8_t SRC_PDO_28V = 0x6FU;
static constexpr uint8_t SRC_PDO_36V = 0x70U;
static constexpr uint8_t SRC_PDO_48V = 0x71U;
} // namespace HUSB238AReg

/// Driver state; nothing outside the driver acts on it (the host tests read it).
enum class PowerDomainStatus
{
    UNINITIALIZED,
    READY,
    ACTIVE,
    ERROR,
};

class HUSB238ADriver : public IPowerDomain
{
  public:
    explicit HUSB238ADriver(const BoardConfig::PowerDomainConfig &config);
    ~HUSB238ADriver() override;

    const char *getName() const override;
    esp_err_t initialize() override;
    esp_err_t start() override;
    esp_err_t stop() override;
    bool isRunning() const override;

    /// Ask the source for this contract; start() and renegotiate() call it with
    /// the configured values.
    esp_err_t requestPower(uint32_t voltage_mv, uint32_t current_ma);
    esp_err_t renegotiate() override;
    esp_err_t checkContract(bool *out_changed) const override;
    esp_err_t debugSoftReset() override;
    uint32_t getRequestedVoltageMv() const override;
    uint32_t getRequestedCurrentMa() const override;
    uint32_t getNegotiatedVoltageMv() const override;
    uint32_t getNegotiatedCurrentMa() const override;
    PowerDomainStatus getStatus() const;

    /// A source renegotiation lands on the pin-strap default contract, not the last requested PDO;
    /// the supervisor must re-select the configured contract afterwards.
    bool revertsToDefaultOnSourceRenegotiation() const override
    {
        return true;
    }

    bool sourceWithoutPd() const override
    {
        return source_without_pd_;
    }

  private:
    struct PdoOption
    {
        uint32_t voltage_mv;
        uint8_t src_pdo_status_reg;
        uint8_t pdo_select_code;
    };

    static constexpr uint8_t kControl1EnableBit = 0x08U;
    static constexpr uint8_t PD_STATUS_VOLTAGE_MASK = 0xF0U;
    static constexpr uint8_t kGoSelectSourcePdo = 0x01U;
    static constexpr uint8_t kGoGetSourceCapabilities = 0x04U;
    static constexpr uint8_t kGoSoftReset = 0x1DU;
    // The source drops VBUS for a hard reset, and VBUS is this board's only
    // supply: sent only by hardResetSilentSource(), at most once per power-up.
    static constexpr uint8_t kGoHardReset = 0x1EU;
    static constexpr uint8_t kI2CAddressMin = 0x08U;
    static constexpr uint8_t kI2CAddressMax = 0x77U;
    static constexpr uint32_t kRegisterAccessAttempts = 3U;
    static constexpr uint32_t kRegisterAccessRetryDelayMs = 5U;
    static constexpr uint32_t kNegotiationAttempts = 3U;
    static constexpr uint32_t kNegotiationRetryDelayMs = 250U;
    static constexpr uint32_t kResetRecoveryDelayMs = 750U;
    static constexpr uint32_t kHardResetRecoveryDelayMs = 1500U;
    static constexpr uint32_t kContractSettleDelayMs = 1000U;
    static constexpr uint32_t kSourceCapsPollIntervalMs = 100U;
    static constexpr uint32_t kSourceCapsWaitTimeoutMs = 3200U;

    static constexpr std::array<PdoOption, 8U> kPdoOptions = {{
        {48000U, HUSB238AReg::SRC_PDO_48V, 0x1CU},
        {36000U, HUSB238AReg::SRC_PDO_36V, 0x1AU},
        {28000U, HUSB238AReg::SRC_PDO_28V, 0x18U},
        {20000U, HUSB238AReg::SRC_PDO_20V, 0x05U},
        {15000U, HUSB238AReg::SRC_PDO_15V, 0x04U},
        {12000U, HUSB238AReg::SRC_PDO_12V, 0x03U},
        {9000U, HUSB238AReg::SRC_PDO_9V, 0x02U},
        {5000U, HUSB238AReg::SRC_PDO_5V, 0x01U},
    }};

    esp_err_t writeRegister(uint8_t reg, uint8_t value);
    esp_err_t readRegister(uint8_t reg, uint8_t *value) const;
    esp_err_t enableSink(bool *out_was_enabled);
    esp_err_t validateAndSelectExactSourcePdo(uint32_t voltage_mv, uint32_t current_ma,
                                              uint8_t *out_code) const;
    esp_err_t waitAndSelectExactSourcePdo(uint32_t voltage_mv, uint32_t current_ma,
                                          uint8_t *out_code) const;
    esp_err_t sendSourcePdoRequest(uint8_t pdo_select_code);
    esp_err_t refreshSourceCapabilities();
    esp_err_t renegotiateSourceContract();
    void hardResetSilentSource();
    bool logSourceCapabilities() const;
    static bool shouldRetryRegisterAccess(esp_err_t err);

    const char *name_ = "husb238a";
    const char *i2c_bus_id_ = nullptr;
    uint8_t i2c_address_ = 0U;
    uint32_t requested_voltage_mv_cfg_ = 0U;
    uint32_t requested_current_ma_cfg_ = 0U;

    PMHAL::I2CBus *i2c_bus_ = nullptr;
    i2c_master_dev_handle_t dev_handle_ = nullptr;

    bool running_ = false;
    PowerDomainStatus status_ = PowerDomainStatus::UNINITIALIZED;

    uint32_t requested_voltage_mv_ = 0U;
    uint32_t requested_current_ma_ = 0U;
    uint32_t negotiated_voltage_mv_ = 0U;
    uint32_t negotiated_current_ma_ = 0U;
    /// PD_STATUS voltage code of the contract requestPower() obtained; 0 = none.
    uint8_t contract_voltage_code_ = 0U;
    /// The last failed request never saw a source PDO: no PD on the connector.
    bool source_without_pd_ = false;
    /// initialize() found the sink disabled on a boot that was not a power-up: it was
    /// off for an unknown time, and a source stops offering PD a few seconds after
    /// attach when nothing answers. Cleared by the one hard reset it allows.
    bool late_enable_ = false;
};

} // namespace PMPowerDomain
