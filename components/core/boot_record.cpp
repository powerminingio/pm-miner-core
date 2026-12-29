// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file boot_record.cpp
 * @brief What happened before this boot: reset reason, crash counters, last fault
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "boot_record.h"

#include <cstdio>
#include <cstring>

#include "config_manager.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "esp_system.h"
#include "fault_registry.h"

namespace PMCore
{

namespace
{

const char *const TAG = "BootRecord";

constexpr uint32_t kBootRecordMagic = 0x504D4252U; // "PMBR"
constexpr uint8_t kBootRecordVersion = 3U;
constexpr uint8_t kAbnormalSaturation = 0xFFU;
/// flags bit: the last factory reset could not erase the settings.
constexpr uint8_t kFlagFactoryResetFailed = 0x01U;

constexpr const char *kNvsKeyBootCount = "boot_cnt";
constexpr const char *kNvsKeyLastFault = "flt_last";

struct BootRecordRtc
{
    uint32_t magic;
    uint8_t version;
    uint8_t consecutive_abnormal;
    uint8_t flags;
    uint8_t recovery_reboots; ///< ASIC-recovery reboots without a stable stretch between
    uint32_t boot_seq;
    uint32_t crc32;
};

/// Persisted form of the last critical fault. The fault is stored by its catalog id, not its
/// FaultCode number: removing or reordering a code would otherwise rename a fault saved by the
/// firmware before an update. A record of another size (the old numeric layout) is dropped unread.
struct LastFaultBlob
{
    char code_id[kFaultIdMaxChars];
    uint8_t reset_reason;
    uint8_t reserved[3];
    uint32_t uptime_s;
    char detail[kFaultDetailMaxChars];
};

RTC_NOINIT_ATTR BootRecordRtc s_rtc;
BootRecordInfo s_info;

void putLe32(uint8_t *out, uint32_t value)
{
    out[0] = static_cast<uint8_t>(value & 0xFFU);
    out[1] = static_cast<uint8_t>((value >> 8U) & 0xFFU);
    out[2] = static_cast<uint8_t>((value >> 16U) & 0xFFU);
    out[3] = static_cast<uint8_t>((value >> 24U) & 0xFFU);
}

/// Field by field, so the CRC never depends on padding or a pointer cast.
uint32_t recordCrc(const BootRecordRtc &record)
{
    uint8_t bytes[12] = {};
    putLe32(&bytes[0], record.magic);
    bytes[4] = record.version;
    bytes[5] = record.consecutive_abnormal;
    putLe32(&bytes[6], record.boot_seq);
    bytes[10] = record.flags;
    bytes[11] = record.recovery_reboots;
    return esp_rom_crc32_le(0U, bytes, static_cast<uint32_t>(sizeof(bytes)));
}

bool recordValid(const BootRecordRtc &record)
{
    return (record.magic == kBootRecordMagic) && (record.version == kBootRecordVersion) &&
           (record.crc32 == recordCrc(record));
}

void sealRecord()
{
    s_rtc.crc32 = recordCrc(s_rtc);
}

bool isCleanReset(int reason)
{
    return (reason == static_cast<int>(ESP_RST_POWERON)) ||
           (reason == static_cast<int>(ESP_RST_SW));
}

} // namespace

void bootRecordBegin()
{
    const int reason = static_cast<int>(esp_reset_reason());

    // Power-on leaves RTC memory random, and a brownout may corrupt it.
    if (!recordValid(s_rtc) || (reason == static_cast<int>(ESP_RST_POWERON)))
    {
        (void)std::memset(&s_rtc, 0, sizeof(s_rtc));
        s_rtc.magic = kBootRecordMagic;
        s_rtc.version = kBootRecordVersion;
    }

    s_rtc.boot_seq++;
    const bool factory_reset_failed = (s_rtc.flags & kFlagFactoryResetFailed) != 0U;
    s_rtc.flags = static_cast<uint8_t>(s_rtc.flags & static_cast<uint8_t>(~kFlagFactoryResetFailed));
    FaultCode reset_fault = FaultCode::COUNT;
    const bool abnormal = faultFromResetReason(reason, &reset_fault);
    if (abnormal)
    {
        if (s_rtc.consecutive_abnormal < kAbnormalSaturation)
        {
            s_rtc.consecutive_abnormal++;
        }
    }
    else if (isCleanReset(reason))
    {
        s_rtc.consecutive_abnormal = 0U;
    }
    sealRecord();

    s_info = BootRecordInfo();
    s_info.reset_reason = reason;
    s_info.boot_seq = s_rtc.boot_seq;
    s_info.consecutive_abnormal = s_rtc.consecutive_abnormal;

    ESP_LOGI(TAG, "Reset reason: %s (%d), boot #%lu since power-on, abnormal streak %u",
             resetReasonName(reason), reason, static_cast<unsigned long>(s_rtc.boot_seq),
             static_cast<unsigned int>(s_rtc.consecutive_abnormal));

    if (abnormal)
    {
        char detail[kFaultDetailMaxChars] = {};
        (void)std::snprintf(detail, sizeof(detail), "%s, %u in a row", resetReasonName(reason),
                            static_cast<unsigned int>(s_rtc.consecutive_abnormal));
        (void)FaultRegistry::instance().raise(reset_fault, detail);
    }

    if (factory_reset_failed)
    {
        ESP_LOGE(TAG, "The factory reset before this restart could not erase the settings");
        (void)FaultRegistry::instance().raise(FaultCode::SYSTEM_FACTORY_RESET_FAILED,
                                              "settings were not erased");
    }
}

void bootRecordMarkFactoryResetFailed()
{
    if (!recordValid(s_rtc))
    {
        return;
    }
    s_rtc.flags = static_cast<uint8_t>(s_rtc.flags | kFlagFactoryResetFailed);
    sealRecord();
}

void bootRecordOnConfigReady(ConfigManager &cfg)
{
    uint32_t boot_count = 0U;
    (void)cfg.getUint32(kNvsKeyBootCount, &boot_count, 0U, false);
    if (boot_count < 0xFFFFFFFFU)
    {
        boot_count++;
    }
    if (cfg.setUint32(kNvsKeyBootCount, boot_count) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to store boot count");
    }
    s_info.boot_count = boot_count;

    LastFaultBlob blob = {};
    size_t blob_len = sizeof(blob);
    const esp_err_t blob_err = cfg.getBlob(kNvsKeyLastFault, &blob, &blob_len);
    if ((blob_err == ESP_OK) || (blob_err == ESP_ERR_NVS_INVALID_LENGTH))
    {
        if ((blob_err == ESP_OK) && (blob_len == sizeof(blob)))
        {
            blob.code_id[kFaultIdMaxChars - 1U] = '\0';
            blob.detail[kFaultDetailMaxChars - 1U] = '\0';
            char detail[kFaultDetailMaxChars] = {};
            (void)std::snprintf(detail, sizeof(detail), "%s at %lus uptime", blob.code_id,
                                static_cast<unsigned long>(blob.uptime_s));
            (void)FaultRegistry::instance().raise(FaultCode::SYSTEM_PREVIOUS_CRITICAL, detail);
        }
        // Reported once, on the boot after it happened; a record of another layout is
        // dropped unread.
        (void)cfg.erase(kNvsKeyLastFault);
    }
}

void bootRecordMarkStable()
{
    if (s_info.stable)
    {
        return;
    }
    s_info.stable = true;
    if (recordValid(s_rtc) && (s_rtc.consecutive_abnormal != 0U))
    {
        s_rtc.consecutive_abnormal = 0U;
        sealRecord();
        ESP_LOGI(TAG, "Boot is stable; abnormal-reset streak cleared");
    }
}

uint8_t bootRecordRecoveryReboots()
{
    return recordValid(s_rtc) ? s_rtc.recovery_reboots : 0U;
}

void bootRecordNoteRecoveryReboot()
{
    if (!recordValid(s_rtc))
    {
        return;
    }
    if (s_rtc.recovery_reboots < 0xFFU)
    {
        s_rtc.recovery_reboots++;
    }
    sealRecord();
}

void bootRecordClearRecoveryReboots()
{
    if (recordValid(s_rtc) && (s_rtc.recovery_reboots != 0U))
    {
        s_rtc.recovery_reboots = 0U;
        sealRecord();
        ESP_LOGI(TAG, "ASIC recovery-reboot count cleared");
    }
}

void bootRecordServicePersist(ConfigManager &cfg)
{
    FaultCode code = FaultCode::COUNT;
    char detail[kFaultDetailMaxChars] = {};
    if (!FaultRegistry::instance().takePendingPersist(&code, detail, sizeof(detail)))
    {
        return;
    }

    FaultRecord record;
    (void)FaultRegistry::instance().getRecord(code, &record);

    LastFaultBlob blob = {};
    (void)std::snprintf(blob.code_id, sizeof(blob.code_id), "%s", getFaultInfo(code).id);
    blob.reset_reason = static_cast<uint8_t>(s_info.reset_reason);
    blob.uptime_s = record.first_raised_s;
    (void)std::memcpy(blob.detail, detail, sizeof(blob.detail));
    blob.detail[kFaultDetailMaxChars - 1U] = '\0';
    if (cfg.setBlob(kNvsKeyLastFault, &blob, sizeof(blob)) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to persist last critical fault %s", getFaultInfo(code).id);
    }
}

BootRecordInfo bootRecordGetInfo()
{
    return s_info;
}

BootLoopAction bootLoopAction(uint8_t consecutive_abnormal)
{
    if (consecutive_abnormal >= kBootLoopSafeModeResets)
    {
        return BootLoopAction::SAFE_MODE;
    }
    if (consecutive_abnormal >= kBootLoopHoldResets)
    {
        return BootLoopAction::HOLD_HASHING;
    }
    return BootLoopAction::NONE;
}

#if defined(PM_HOST_TEST)
void bootRecordInvalidateForTest()
{
    (void)std::memset(&s_rtc, 0, sizeof(s_rtc));
    s_info = BootRecordInfo();
}
#endif

} // namespace PMCore
