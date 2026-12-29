// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file fault_registry.cpp
 * @brief Process-wide registry of active and latched faults
 *
 * Storage: the per-fault records (~70 x 76 B) sit in PSRAM; nothing reaches them
 * from an ISR, a DMA engine or a flash-operation path. The spinlock and the
 * summary masks stay in internal RAM, as spinlock atomics require. Every
 * critical section copies at most one record, so interrupts are never held off
 * for long; whole-table readers take the lock once per record.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "fault_registry.h"

#include <cstring>

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace PMCore
{

namespace
{

const char *const TAG = "Fault";

struct RegistryState
{
    uint64_t active_mask[kFaultMaskWords];
    uint64_t latched_mask[kFaultMaskWords];
    uint64_t unacked_mask[kFaultMaskWords];
    uint32_t generation;
    FaultCode pending_persist_code;
    bool pending_persist;
};

/// Storage form of FaultRecord: plain zero-initialised data, as .ext_ram.bss requires.
struct FaultSlot
{
    bool active;
    bool latched;
    bool acknowledged;
    uint16_t count;
    uint32_t first_raised_s;
    uint32_t last_raised_s;
    uint32_t cleared_s;
    char detail[kFaultDetailMaxChars];
};

portMUX_TYPE s_fault_mux = portMUX_INITIALIZER_UNLOCKED;
RegistryState s_state = {{}, {}, {}, 0U, FaultCode::COUNT, false};
char s_pending_persist_detail[kFaultDetailMaxChars] = {};
EXT_RAM_BSS_ATTR FaultSlot s_slots[kFaultCodeCount];

constexpr uint16_t kCountSaturation = 0xFFFFU;

uint32_t uptimeSeconds()
{
    const int64_t now_us = esp_timer_get_time();
    return (now_us > 0) ? static_cast<uint32_t>(now_us / 1000000) : 0U;
}

bool validCode(FaultCode code)
{
    return static_cast<size_t>(code) < kFaultCodeCount;
}

size_t wordOf(FaultCode code)
{
    return static_cast<size_t>(code) / 64U;
}

uint64_t bitOf(FaultCode code)
{
    return static_cast<uint64_t>(1U) << (static_cast<size_t>(code) % 64U);
}

void setBit(uint64_t *mask, FaultCode code, bool value)
{
    if (value)
    {
        mask[wordOf(code)] |= bitOf(code);
    }
    else
    {
        mask[wordOf(code)] &= ~bitOf(code);
    }
}

bool testBit(const uint64_t *mask, size_t index)
{
    return (mask[index / 64U] & (static_cast<uint64_t>(1U) << (index % 64U))) != 0U;
}

/// Recompute the summary-mask bits of one slot. Caller holds the lock.
void syncMasksLocked(FaultCode code, const FaultSlot &slot)
{
    const bool outstanding = slot.active || slot.latched;
    setBit(s_state.active_mask, code, slot.active);
    setBit(s_state.latched_mask, code, slot.latched);
    setBit(s_state.unacked_mask, code, outstanding && !slot.acknowledged);
}

uint32_t clearedStamp()
{
    const uint32_t now_s = uptimeSeconds();
    return (now_s == 0U) ? 1U : now_s; // 0 means "still active"
}

void copyDetail(char *dest, const char *detail)
{
    if (detail == nullptr)
    {
        dest[0] = '\0';
        return;
    }
    (void)std::strncpy(dest, detail, kFaultDetailMaxChars - 1U);
    dest[kFaultDetailMaxChars - 1U] = '\0';
}

bool detailDiffers(const char *current, const char *detail)
{
    if (detail == nullptr)
    {
        return current[0] != '\0';
    }
    return std::strncmp(current, detail, kFaultDetailMaxChars - 1U) != 0;
}

uint8_t severityRank(FaultCode code)
{
    return static_cast<uint8_t>(getFaultInfo(code).severity);
}

/// true when a ranks strictly above b
bool ranksAbove(const FaultRecord &a, const FaultRecord &b)
{
    const uint8_t sa = severityRank(a.code);
    const uint8_t sb = severityRank(b.code);
    if (sa != sb)
    {
        return sa > sb;
    }
    if (a.active != b.active)
    {
        return a.active;
    }
    if (a.last_raised_s != b.last_raised_s)
    {
        return a.last_raised_s > b.last_raised_s;
    }
    return static_cast<size_t>(a.code) < static_cast<size_t>(b.code);
}

bool matchesFilter(const FaultRecord &record, FaultCollectFilter filter)
{
    const bool outstanding = record.active || record.latched;
    switch (filter)
    {
    case FaultCollectFilter::OUTSTANDING:
        return outstanding;
    case FaultCollectFilter::OUTSTANDING_UNACKNOWLEDGED:
        return outstanding && !record.acknowledged;
    case FaultCollectFilter::HISTORY:
        return record.count > 0U;
    default:
        return false;
    }
}

void readRecord(size_t index, FaultRecord *out)
{
    FaultSlot slot;
    taskENTER_CRITICAL(&s_fault_mux);
    slot = s_slots[index];
    taskEXIT_CRITICAL(&s_fault_mux);

    out->code = static_cast<FaultCode>(index);
    out->active = slot.active;
    out->latched = slot.latched;
    out->acknowledged = slot.acknowledged;
    out->count = slot.count;
    out->first_raised_s = slot.first_raised_s;
    out->last_raised_s = slot.last_raised_s;
    out->cleared_s = slot.cleared_s;
    (void)std::memcpy(out->detail, slot.detail, sizeof(out->detail));
    out->detail[kFaultDetailMaxChars - 1U] = '\0';
}

} // namespace

FaultRegistry &FaultRegistry::instance()
{
    static FaultRegistry registry;
    return registry;
}

bool FaultRegistry::raise(FaultCode code, const char *detail)
{
    if (!validCode(code))
    {
        return false;
    }

    const FaultInfo &info = getFaultInfo(code);
    const uint32_t now_s = uptimeSeconds();
    bool rising = false;
    bool detail_changed = false;

    taskENTER_CRITICAL(&s_fault_mux);
    FaultSlot &record = s_slots[static_cast<size_t>(code)];
    if (!record.active)
    {
        rising = true;
        record.active = true;
        record.acknowledged = false;
        record.cleared_s = 0U;
        if (record.count < kCountSaturation)
        {
            record.count++;
        }
        if (record.count == 1U)
        {
            record.first_raised_s = now_s;
        }
        record.latched = (info.policy != FaultPolicy::AUTO_CLEAR);
        copyDetail(record.detail, detail);
        if (info.persist_last && (info.severity == FaultSeverity::CRITICAL))
        {
            s_state.pending_persist = true;
            s_state.pending_persist_code = code;
            copyDetail(s_pending_persist_detail, detail);
        }
    }
    else if (detailDiffers(record.detail, detail))
    {
        detail_changed = true;
        copyDetail(record.detail, detail);
    }
    record.last_raised_s = now_s;
    if (rising || detail_changed)
    {
        syncMasksLocked(code, record);
        s_state.generation++;
    }
    taskEXIT_CRITICAL(&s_fault_mux);

    if (rising)
    {
        ESP_LOGW(TAG, "RAISED %s (%s)%s%s", info.id, faultSeverityId(info.severity),
                 (detail != nullptr && detail[0] != '\0') ? ": " : "",
                 (detail != nullptr) ? detail : "");
    }
    return rising;
}

bool FaultRegistry::clear(FaultCode code)
{
    if (!validCode(code))
    {
        return false;
    }

    bool falling = false;
    taskENTER_CRITICAL(&s_fault_mux);
    FaultSlot &record = s_slots[static_cast<size_t>(code)];
    if (record.active)
    {
        falling = true;
        record.active = false;
        record.cleared_s = clearedStamp();
        // An acknowledged latched fault has nothing left to show once it clears.
        if (record.acknowledged)
        {
            record.latched = false;
        }
        syncMasksLocked(code, record);
        s_state.generation++;
    }
    taskEXIT_CRITICAL(&s_fault_mux);

    if (falling)
    {
        ESP_LOGI(TAG, "cleared %s", getFaultInfo(code).id);
    }
    return falling;
}

void FaultRegistry::set(FaultCode code, bool condition, const char *detail)
{
    if (condition)
    {
        (void)raise(code, detail);
    }
    else
    {
        (void)clear(code);
    }
}

esp_err_t FaultRegistry::acknowledge(FaultCode code)
{
    if (!validCode(code))
    {
        return ESP_ERR_INVALID_ARG;
    }

    const FaultInfo &info = getFaultInfo(code);
    esp_err_t result = ESP_OK;

    taskENTER_CRITICAL(&s_fault_mux);
    FaultSlot &record = s_slots[static_cast<size_t>(code)];
    const bool outstanding = record.active || record.latched;
    if (!outstanding)
    {
        result = ESP_ERR_NOT_FOUND;
    }
    else if (!info.acknowledgeable)
    {
        result = ESP_ERR_NOT_SUPPORTED;
    }
    else if (!faultAcknowledgeableNow(code, record.active))
    {
        result = ESP_ERR_INVALID_STATE;
    }
    else
    {
        record.acknowledged = true;
        if (info.policy == FaultPolicy::BOOT_SCOPED)
        {
            // A boot-scoped fault reports something that already happened;
            // acknowledging it is the end of it.
            if (record.active)
            {
                record.active = false;
                record.cleared_s = clearedStamp();
            }
            record.latched = false;
        }
        else if (!record.active)
        {
            record.latched = false;
        }
        syncMasksLocked(code, record);
        s_state.generation++;
    }
    taskEXIT_CRITICAL(&s_fault_mux);

    if (result == ESP_OK)
    {
        ESP_LOGI(TAG, "acknowledged %s", info.id);
    }
    return result;
}

size_t FaultRegistry::acknowledgeAll()
{
    size_t acknowledged = 0U;
    for (size_t i = 0U; i < kFaultCodeCount; i++)
    {
        const FaultCode code = static_cast<FaultCode>(i);
        if (!isOutstanding(code))
        {
            continue;
        }
        FaultRecord record;
        readRecord(i, &record);
        if (record.acknowledged && !record.latched)
        {
            continue;
        }
        if (acknowledge(code) == ESP_OK)
        {
            acknowledged++;
        }
    }
    return acknowledged;
}

bool FaultRegistry::isActive(FaultCode code) const
{
    if (!validCode(code))
    {
        return false;
    }
    taskENTER_CRITICAL(&s_fault_mux);
    const bool active = testBit(s_state.active_mask, static_cast<size_t>(code));
    taskEXIT_CRITICAL(&s_fault_mux);
    return active;
}

bool FaultRegistry::isOutstanding(FaultCode code) const
{
    if (!validCode(code))
    {
        return false;
    }
    const size_t index = static_cast<size_t>(code);
    taskENTER_CRITICAL(&s_fault_mux);
    const bool outstanding =
        testBit(s_state.active_mask, index) || testBit(s_state.latched_mask, index);
    taskEXIT_CRITICAL(&s_fault_mux);
    return outstanding;
}

bool FaultRegistry::getRecord(FaultCode code, FaultRecord *out_record) const
{
    if (!validCode(code) || (out_record == nullptr))
    {
        return false;
    }
    readRecord(static_cast<size_t>(code), out_record);
    return out_record->count > 0U;
}

size_t FaultRegistry::collect(FaultCollectFilter filter, FaultRecord *out_records,
                              size_t max_count) const
{
    if ((out_records == nullptr) || (max_count == 0U))
    {
        return 0U;
    }

    size_t written = 0U;
    for (size_t i = 0U; i < kFaultCodeCount; i++)
    {
        FaultRecord record;
        readRecord(i, &record);
        if (!matchesFilter(record, filter))
        {
            continue;
        }

        // Bounded insertion into a list kept sorted by priority.
        size_t position = written;
        while ((position > 0U) && ranksAbove(record, out_records[position - 1U]))
        {
            position--;
        }
        if (position >= max_count)
        {
            continue;
        }
        const size_t last = (written < max_count) ? written : (max_count - 1U);
        for (size_t j = last; j > position; j--)
        {
            out_records[j] = out_records[j - 1U];
        }
        out_records[position] = record;
        if (written < max_count)
        {
            written++;
        }
    }
    return written;
}

FaultSummary FaultRegistry::getSummary() const
{
    RegistryState snapshot;
    taskENTER_CRITICAL(&s_fault_mux);
    snapshot = s_state;
    taskEXIT_CRITICAL(&s_fault_mux);

    FaultSummary summary;
    summary.generation = snapshot.generation;

    uint8_t halt_rank = 0U;
    uint8_t top_rank = 0U;
    bool top_active = false;
    for (size_t i = 0U; i < kFaultCodeCount; i++)
    {
        const bool active = testBit(snapshot.active_mask, i);
        const bool latched = testBit(snapshot.latched_mask, i);
        if (!active && !latched)
        {
            continue;
        }
        const FaultCode code = static_cast<FaultCode>(i);
        const FaultInfo &info = getFaultInfo(code);
        const uint8_t rank = static_cast<uint8_t>(info.severity);

        summary.any_outstanding = true;
        summary.outstanding_count++;
        if (active)
        {
            summary.active_count++;
        }
        if (rank > static_cast<uint8_t>(summary.worst_severity))
        {
            summary.worst_severity = info.severity;
        }
        if (active && info.halts_mining)
        {
            if (!summary.mining_halted || (rank > halt_rank))
            {
                summary.mining_halted = true;
                summary.halt_code = code;
                halt_rank = rank;
            }
        }
        if (testBit(snapshot.unacked_mask, i))
        {
            summary.unacknowledged_count++;
            const bool better = (summary.top_code == FaultCode::COUNT) || (rank > top_rank) ||
                                ((rank == top_rank) && active && !top_active);
            if (better)
            {
                summary.top_code = code;
                top_rank = rank;
                top_active = active;
            }
        }
    }
    return summary;
}

uint32_t FaultRegistry::generation() const
{
    taskENTER_CRITICAL(&s_fault_mux);
    const uint32_t generation = s_state.generation;
    taskEXIT_CRITICAL(&s_fault_mux);
    return generation;
}

bool FaultRegistry::takePendingPersist(FaultCode *out_code, char *out_detail, size_t detail_len)
{
    if ((out_code == nullptr) || (out_detail == nullptr) || (detail_len == 0U))
    {
        return false;
    }

    bool pending = false;
    taskENTER_CRITICAL(&s_fault_mux);
    if (s_state.pending_persist)
    {
        pending = true;
        *out_code = s_state.pending_persist_code;
        const size_t copy_len =
            (detail_len < kFaultDetailMaxChars) ? (detail_len - 1U) : (kFaultDetailMaxChars - 1U);
        (void)std::memcpy(out_detail, s_pending_persist_detail, copy_len);
        out_detail[copy_len] = '\0';
        s_state.pending_persist = false;
    }
    taskEXIT_CRITICAL(&s_fault_mux);
    return pending;
}

#if defined(PM_HOST_TEST)
void FaultRegistry::resetForTest()
{
    taskENTER_CRITICAL(&s_fault_mux);
    for (size_t i = 0U; i < kFaultCodeCount; i++)
    {
        s_slots[i] = FaultSlot{};
    }
    s_state = RegistryState{{}, {}, {}, 0U, FaultCode::COUNT, false};
    s_pending_persist_detail[0] = '\0';
    taskEXIT_CRITICAL(&s_fault_mux);
}
#endif

} // namespace PMCore
