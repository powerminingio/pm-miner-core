// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file husb238a_driver.cpp
 * @brief HUSB238A USB PD sink controller driver implementation
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "power_domain/husb238a/husb238a_driver.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/task.h"

static const char *const TAG = "HUSB238A";

namespace PMPowerDomain
{

namespace
{

/// PD_STATUS bits 7:4 once a fixed PDO is granted; 0 when unknown. shortcut: 5-15 V follow the
/// HUSB238 PD_STATUS0 codes; 20 V and the EPR voltages are unknown and go unchecked. Read them off
/// a part before a board requests one.
uint8_t expectedStatusCode(uint8_t pdo_select_code)
{
    return ((pdo_select_code >= 0x01U) && (pdo_select_code <= 0x04U))
               ? static_cast<uint8_t>(pdo_select_code << 4U)
               : 0U;
}

} // namespace

HUSB238ADriver::HUSB238ADriver(const BoardConfig::PowerDomainConfig &config)
    : i2c_bus_id_(config.i2c_bus), i2c_address_(config.i2c_address),
      requested_voltage_mv_cfg_(config.requested_voltage_mv),
      requested_current_ma_cfg_(config.requested_current_ma)
{
    if (config.name != nullptr)
    {
        name_ = config.name;
    }

    ESP_LOGI(TAG, "Driver created: %s (addr=0x%02X bus=%s)", name_, i2c_address_,
             (i2c_bus_id_ != nullptr) ? i2c_bus_id_ : "null");
}

HUSB238ADriver::~HUSB238ADriver()
{
    if (running_)
    {
        (void)stop();
    }

    if (dev_handle_ != nullptr && i2c_bus_ != nullptr)
    {
        (void)i2c_bus_->removeDevice(dev_handle_);
        dev_handle_ = nullptr;
    }
}

const char *HUSB238ADriver::getName() const
{
    return name_;
}

esp_err_t HUSB238ADriver::initialize()
{
    if (i2c_bus_id_ == nullptr)
    {
        status_ = PowerDomainStatus::ERROR;
        return ESP_ERR_INVALID_ARG;
    }
    if (i2c_address_ < kI2CAddressMin || i2c_address_ > kI2CAddressMax)
    {
        status_ = PowerDomainStatus::ERROR;
        return ESP_ERR_INVALID_ARG;
    }

    i2c_bus_ = PMHAL::I2CBus::get(i2c_bus_id_);
    if (i2c_bus_ == nullptr)
    {
        status_ = PowerDomainStatus::ERROR;
        return ESP_ERR_NOT_FOUND;
    }

    // A caller may initialise again after boot (a production test does).
    if (dev_handle_ == nullptr)
    {
        const esp_err_t add_err = i2c_bus_->addDevice(i2c_address_, &dev_handle_);
        if (add_err != ESP_OK)
        {
            status_ = PowerDomainStatus::ERROR;
            return add_err;
        }
    }

    bool was_enabled = false;
    const esp_err_t err = enableSink(&was_enabled);
    if (err != ESP_OK)
    {
        status_ = PowerDomainStatus::ERROR;
        return err;
    }

    // ENABLE resets to 0 with the chip, so on a power-up it says nothing; otherwise
    // the sink sat silent while this ESP ran something that never enabled it.
    const esp_reset_reason_t reason = esp_reset_reason();
    const bool fresh_power_up = (reason == ESP_RST_POWERON) || (reason == ESP_RST_BROWNOUT);
    late_enable_ = !was_enabled && !fresh_power_up;

    status_ = PowerDomainStatus::READY;
    return ESP_OK;
}

esp_err_t HUSB238ADriver::start()
{
    if (status_ == PowerDomainStatus::UNINITIALIZED || status_ == PowerDomainStatus::ERROR)
    {
        return ESP_ERR_INVALID_STATE;
    }

    running_ = true;
    if (requested_voltage_mv_cfg_ == 0U || requested_current_ma_cfg_ == 0U)
    {
        return ESP_OK;
    }

    return requestPower(requested_voltage_mv_cfg_, requested_current_ma_cfg_);
}

esp_err_t HUSB238ADriver::renegotiate()
{
    if (requested_voltage_mv_cfg_ == 0U || requested_current_ma_cfg_ == 0U)
    {
        return ESP_ERR_NOT_SUPPORTED;
    }
    // requestPower() only needs the device handle and running_; a failed boot
    // attempt left status_ at ERROR, which start() would refuse.
    return requestPower(requested_voltage_mv_cfg_, requested_current_ma_cfg_);
}

esp_err_t HUSB238ADriver::checkContract(bool *out_changed) const
{
    if (out_changed == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (contract_voltage_code_ == 0U)
    {
        return ESP_ERR_INVALID_STATE;
    }

    // A change holds hashing and re-requests the PDO, so one read is not enough
    // to act on: a mismatch is read again at once and counts only if it repeats.
    *out_changed = false;
    for (uint8_t read = 0U; read < 2U; read++)
    {
        uint8_t pd_status = 0U;
        const esp_err_t err = readRegister(HUSB238AReg::PD_STATUS, &pd_status);
        if (err != ESP_OK)
        {
            return err;
        }
        if (static_cast<uint8_t>(pd_status & PD_STATUS_VOLTAGE_MASK) == contract_voltage_code_)
        {
            return ESP_OK;
        }
    }
    *out_changed = true;
    return ESP_OK;
}

esp_err_t HUSB238ADriver::debugSoftReset()
{
    if (!running_)
    {
        return ESP_ERR_INVALID_STATE;
    }
    return renegotiateSourceContract();
}

esp_err_t HUSB238ADriver::stop()
{
    running_ = false;
    return ESP_OK;
}

bool HUSB238ADriver::isRunning() const
{
    return running_;
}

esp_err_t HUSB238ADriver::requestPower(uint32_t voltage_mv, uint32_t current_ma)
{
    if (!running_)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (voltage_mv < 5000U || current_ma == 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }

    // What was asked for, granted or not: the supervisor compares a supply without PD
    // against it, and the governor budgets on it while there is no contract.
    requested_voltage_mv_ = voltage_mv;
    requested_current_ma_ = current_ma;
    source_without_pd_ = false;
    bool pdo_seen = false;

    esp_err_t last_err = ESP_FAIL;
    esp_err_t result_err = ESP_FAIL;
    uint8_t selected_code = 0U;

    for (uint32_t attempt = 1U; attempt <= kNegotiationAttempts; attempt++)
    {
        bool source_pdo_detected = logSourceCapabilities();
        selected_code = 0U;
        // Right after ENABLE the source's capabilities take a few hundred ms to
        // arrive; nothing is sent to the source before it has spoken.
        last_err = waitAndSelectExactSourcePdo(voltage_mv, current_ma, &selected_code);
        if (!source_pdo_detected && (last_err == ESP_ERR_INVALID_ARG))
        {
            // Capabilities without the requested voltage may have arrived meanwhile.
            source_pdo_detected = logSourceCapabilities();
        }
        source_pdo_detected = source_pdo_detected || (last_err == ESP_OK) ||
                              (last_err == ESP_ERR_INVALID_SIZE);
        pdo_seen = pdo_seen || source_pdo_detected;
        if (!pdo_seen)
        {
            // A source that has sent nothing does not answer a soft reset either,
            // and an unanswered one escalates to a hard reset at no chosen time.
            result_err = last_err;
            if (!late_enable_ || (last_err != ESP_ERR_INVALID_ARG))
            {
                break;
            }
            late_enable_ = false;
            hardResetSilentSource();
            continue;
        }

        // The source has told us what it offers and the request is not in it:
        // no reset can change that, and every reset costs a VBUS transition.
        if (source_pdo_detected &&
            ((last_err == ESP_ERR_INVALID_ARG) || (last_err == ESP_ERR_INVALID_SIZE)))
        {
            ESP_LOGE(TAG, "Source does not offer %lu mV @ %lu mA (%s); not retrying",
                     static_cast<unsigned long>(voltage_mv), static_cast<unsigned long>(current_ma),
                     esp_err_to_name(last_err));
            result_err = last_err;
            break;
        }
        if (last_err == ESP_OK)
        {
            last_err = sendSourcePdoRequest(selected_code);
            if (last_err == ESP_OK)
            {
                vTaskDelay(pdMS_TO_TICKS(kContractSettleDelayMs));

                uint8_t confirmed_code = 0U;
                last_err =
                    validateAndSelectExactSourcePdo(voltage_mv, current_ma, &confirmed_code);
                if (last_err != ESP_OK)
                {
                    ESP_LOGW(TAG,
                             "PD contract capability check failed after settle: target=%lu mV @ "
                             "%lu mA (err=%s)",
                             static_cast<unsigned long>(voltage_mv),
                             static_cast<unsigned long>(current_ma), esp_err_to_name(last_err));
                }
                else
                {
                    // The live contract, and the reference checkContract() compares
                    // against; 0 when unreadable, which leaves the check to READ_VIN.
                    uint8_t pd_status = 0U;
                    const uint8_t live_code =
                        (readRegister(HUSB238AReg::PD_STATUS, &pd_status) == ESP_OK)
                            ? static_cast<uint8_t>(pd_status & PD_STATUS_VOLTAGE_MASK)
                            : 0U;
                    const uint8_t want_code = expectedStatusCode(selected_code);
                    if ((live_code != 0U) && (want_code != 0U) && (live_code != want_code))
                    {
                        // Capabilities that had just arrived: the sink's own default
                        // request was still running and the source granted that one
                        // instead. The source is talking: ask again.
                        ESP_LOGW(TAG,
                                 "Contract not live after settle: pd_status=0x%02X, want "
                                 "0x%02X; requesting again",
                                 pd_status, want_code);
                        result_err = ESP_ERR_INVALID_RESPONSE;
                        continue;
                    }

                    negotiated_voltage_mv_ = voltage_mv;
                    negotiated_current_ma_ = current_ma;
                    status_ = PowerDomainStatus::ACTIVE;
                    contract_voltage_code_ = live_code;

                    ESP_LOGI(TAG,
                             "Requested contract: target=%lu mV @ %lu mA (code=0x%02X, "
                             "pd_status=0x%02X)",
                             static_cast<unsigned long>(voltage_mv),
                             static_cast<unsigned long>(current_ma), selected_code, pd_status);
                    return ESP_OK;
                }
            }
        }

        if (last_err == ESP_OK)
        {
            last_err = ESP_FAIL;
        }

        ESP_LOGW(TAG,
                 "PD contract attempt %lu/%lu failed: target=%lu mV @ %lu mA (err=%s)",
                 static_cast<unsigned long>(attempt),
                 static_cast<unsigned long>(kNegotiationAttempts),
                 static_cast<unsigned long>(voltage_mv),
                 static_cast<unsigned long>(current_ma),
                 esp_err_to_name(last_err));

        if (result_err == ESP_FAIL || result_err == ESP_ERR_INVALID_ARG)
        {
            result_err = last_err;
        }

        if (attempt < kNegotiationAttempts)
        {
            esp_err_t renegotiate_err = renegotiateSourceContract();
            if (renegotiate_err != ESP_OK)
            {
                ESP_LOGW(TAG, "PD renegotiation step failed: attempt=%lu err=%s",
                         static_cast<unsigned long>(attempt), esp_err_to_name(renegotiate_err));
            }
            vTaskDelay(pdMS_TO_TICKS(kNegotiationRetryDelayMs));
        }
    }

    status_ = PowerDomainStatus::ERROR;
    source_without_pd_ = !pdo_seen;
    ESP_LOGW(TAG, "No PD contract: target=%lu mV @ %lu mA (%s, err=%s)",
             static_cast<unsigned long>(voltage_mv), static_cast<unsigned long>(current_ma),
             pdo_seen ? "source PDOs seen" : "the source sent no capabilities",
             esp_err_to_name(result_err));
    return result_err;
}

uint32_t HUSB238ADriver::getRequestedVoltageMv() const
{
    return requested_voltage_mv_;
}

uint32_t HUSB238ADriver::getRequestedCurrentMa() const
{
    return requested_current_ma_;
}

uint32_t HUSB238ADriver::getNegotiatedVoltageMv() const
{
    return negotiated_voltage_mv_;
}

uint32_t HUSB238ADriver::getNegotiatedCurrentMa() const
{
    return negotiated_current_ma_;
}

PowerDomainStatus HUSB238ADriver::getStatus() const
{
    return status_;
}

esp_err_t HUSB238ADriver::enableSink(bool *out_was_enabled)
{
    uint8_t control1 = 0U;
    esp_err_t err = readRegister(HUSB238AReg::CONTROL1, &control1);
    if (err != ESP_OK)
    {
        return err;
    }

    if (out_was_enabled != nullptr)
    {
        *out_was_enabled = (control1 & kControl1EnableBit) != 0U;
    }
    control1 = static_cast<uint8_t>(control1 | kControl1EnableBit);
    return writeRegister(HUSB238AReg::CONTROL1, control1);
}

esp_err_t HUSB238ADriver::writeRegister(uint8_t reg, uint8_t value)
{
    if (i2c_bus_ == nullptr || dev_handle_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t data[2] = {reg, value};
    esp_err_t err = ESP_OK;
    for (uint32_t attempt = 1U; attempt <= kRegisterAccessAttempts; attempt++)
    {
        err = i2c_bus_->write(dev_handle_, data, sizeof(data));
        if (err == ESP_OK)
        {
            return ESP_OK;
        }
        if (!shouldRetryRegisterAccess(err) || attempt == kRegisterAccessAttempts)
        {
            return err;
        }
        vTaskDelay(pdMS_TO_TICKS(kRegisterAccessRetryDelayMs));
    }

    return err;
}

esp_err_t HUSB238ADriver::readRegister(uint8_t reg, uint8_t *value) const
{
    if (i2c_bus_ == nullptr || dev_handle_ == nullptr)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (value == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = ESP_OK;
    for (uint32_t attempt = 1U; attempt <= kRegisterAccessAttempts; attempt++)
    {
        uint8_t read_byte = 0U;
        err = i2c_bus_->writeRead(dev_handle_, &reg, 1U, &read_byte, 1U);
        if (err == ESP_OK)
        {
            *value = read_byte;
            return ESP_OK;
        }
        if (!shouldRetryRegisterAccess(err) || attempt == kRegisterAccessAttempts)
        {
            return err;
        }
        vTaskDelay(pdMS_TO_TICKS(kRegisterAccessRetryDelayMs));
    }

    return err;
}

esp_err_t HUSB238ADriver::validateAndSelectExactSourcePdo(uint32_t voltage_mv, uint32_t current_ma,
                                                           uint8_t *out_code) const
{
    if (out_code == nullptr)
    {
        return ESP_ERR_INVALID_ARG;
    }

    for (const PdoOption &option : kPdoOptions)
    {
        if (option.voltage_mv != voltage_mv)
        {
            continue;
        }

        uint8_t capability = 0U;
        esp_err_t err = readRegister(option.src_pdo_status_reg, &capability);
        if (err != ESP_OK)
        {
            return err;
        }

        const bool detected = (capability & 0x80U) != 0U;
        if (!detected)
        {
            continue;
        }

        const uint32_t max_current_ma = static_cast<uint32_t>(capability & 0x7FU) * 100U;
        if (max_current_ma < current_ma)
        {
            return ESP_ERR_INVALID_SIZE;
        }

        *out_code = option.pdo_select_code;
        return ESP_OK;
    }

    return ESP_ERR_INVALID_ARG;
}

esp_err_t HUSB238ADriver::waitAndSelectExactSourcePdo(uint32_t voltage_mv, uint32_t current_ma,
                                                       uint8_t *out_code) const
{
    esp_err_t last_err = ESP_ERR_INVALID_ARG;
    esp_err_t result_err = ESP_ERR_INVALID_ARG;

    for (uint32_t elapsed_ms = 0U; elapsed_ms <= kSourceCapsWaitTimeoutMs;
         elapsed_ms += kSourceCapsPollIntervalMs)
    {
        last_err = validateAndSelectExactSourcePdo(voltage_mv, current_ma, out_code);
        if (last_err == ESP_OK)
        {
            return ESP_OK;
        }

        if (last_err != ESP_ERR_INVALID_ARG && last_err != ESP_ERR_INVALID_SIZE)
        {
            return last_err;
        }
        if (last_err == ESP_ERR_INVALID_SIZE)
        {
            result_err = last_err;
        }

        if (elapsed_ms < kSourceCapsWaitTimeoutMs)
        {
            vTaskDelay(pdMS_TO_TICKS(kSourceCapsPollIntervalMs));
        }
    }

    return result_err;
}

esp_err_t HUSB238ADriver::sendSourcePdoRequest(uint8_t pdo_select_code)
{
    uint8_t src_pdo_reg = 0U;
    esp_err_t err = readRegister(HUSB238AReg::SRC_PDO, &src_pdo_reg);
    if (err != ESP_OK)
    {
        return err;
    }

    uint8_t next_src_pdo =
        static_cast<uint8_t>((src_pdo_reg & 0x07U) | static_cast<uint8_t>(pdo_select_code << 3U));
    err = writeRegister(HUSB238AReg::SRC_PDO, next_src_pdo);
    if (err != ESP_OK)
    {
        return err;
    }

    err = writeRegister(HUSB238AReg::GO_COMMAND, kGoSelectSourcePdo);
    if (err != ESP_OK)
    {
        return err;
    }

    return ESP_OK;
}

esp_err_t HUSB238ADriver::refreshSourceCapabilities()
{
    return writeRegister(HUSB238AReg::GO_COMMAND, kGoGetSourceCapabilities);
}

esp_err_t HUSB238ADriver::renegotiateSourceContract()
{
    esp_err_t err = refreshSourceCapabilities();
    if (err != ESP_OK)
    {
        return err;
    }

    // Soft reset only. A PD hard reset makes the source drop VBUS to 0 V, and this board runs from
    // that VBUS: a request the source cannot meet would make the board cut its own power at every
    // boot. hardResetSilentSource() is the one exception, at most once per power-up.
    err = writeRegister(HUSB238AReg::GO_COMMAND, kGoSoftReset);
    if (err != ESP_OK)
    {
        return err;
    }

    ESP_LOGW(TAG, "Forced PD soft reset before retry");
    vTaskDelay(pdMS_TO_TICKS(kResetRecoveryDelayMs));

    err = enableSink(nullptr);
    if (err != ESP_OK)
    {
        return err;
    }

    return refreshSourceCapabilities();
}

void HUSB238ADriver::hardResetSilentSource()
{
    // The sink was enabled long after attach and the source sent nothing: it has
    // stopped offering PD and only a VBUS cycle restarts it. A compliant source
    // answers Hard Reset even then, so this board loses power here and boots
    // from power-up, when the sink is enabled in time (late_enable_ stays false).
    ESP_LOGW(TAG, "Sink enabled late and the source is silent: PD hard reset (VBUS cycles)");
    const esp_err_t err = writeRegister(HUSB238AReg::GO_COMMAND, kGoHardReset);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "PD hard reset not sent: %s", esp_err_to_name(err));
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(kHardResetRecoveryDelayMs));
    // Still running: the source kept VBUS up; listen again.
    (void)enableSink(nullptr);
}

bool HUSB238ADriver::logSourceCapabilities() const
{
    bool any_detected = false;
    for (const PdoOption &option : kPdoOptions)
    {
        uint8_t capability = 0U;
        esp_err_t err = readRegister(option.src_pdo_status_reg, &capability);
        if (err != ESP_OK)
        {
            ESP_LOGI(TAG, "SRC_PDO %lu mV: read error (%s)",
                     static_cast<unsigned long>(option.voltage_mv), esp_err_to_name(err));
            continue;
        }

        const bool detected = (capability & 0x80U) != 0U;
        if (detected)
        {
            any_detected = true;
        }
        const uint32_t max_current_ma = static_cast<uint32_t>(capability & 0x7FU) * 100U;
        ESP_LOGI(TAG, "SRC_PDO %lu mV: %s, max=%lu mA (raw=0x%02X)",
                 static_cast<unsigned long>(option.voltage_mv), detected ? "detected" : "not_detected",
                 static_cast<unsigned long>(max_current_ma), capability);
    }
    return any_detected;
}

bool HUSB238ADriver::shouldRetryRegisterAccess(esp_err_t err)
{
    // ESP_ERR_NOT_FINISHED means another task held the bus mutex, not a device
    // fault, so it is worth retrying just like a NACK or a bus timeout.
    return (err == ESP_ERR_INVALID_RESPONSE) || (err == ESP_ERR_TIMEOUT) ||
           (err == ESP_ERR_NOT_FINISHED);
}

static bool s_husb238a_registered = []() {
    PowerDomainRegistry::instance().registerDriver(
        "husb238a",
        [](const BoardConfig::PowerDomainConfig &cfg) -> IPowerDomain *
        {
            static HUSB238ADriver driver(cfg);
            return &driver;
        });
    return true;
}();

} // namespace PMPowerDomain
