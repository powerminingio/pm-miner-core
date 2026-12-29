// SPDX-License-Identifier: GPL-3.0-only
// Minimal ESP-IDF PCNT stub for PWM fan host tests
#pragma once

#include "esp_err.h"
#include <cstdint>
#include <deque>
#include <vector>

typedef struct PcntUnit *pcnt_unit_handle_t;
typedef struct PcntChannel *pcnt_channel_handle_t;

typedef struct
{
    int low_limit;
    int high_limit;
} pcnt_unit_config_t;

typedef struct
{
    uint32_t max_glitch_ns;
} pcnt_glitch_filter_config_t;

typedef struct
{
    int edge_gpio_num;
    int level_gpio_num;
} pcnt_chan_config_t;

typedef int pcnt_channel_edge_action_t;
typedef int pcnt_channel_level_action_t;

static constexpr pcnt_channel_edge_action_t PCNT_CHANNEL_EDGE_ACTION_INCREASE = 1;
static constexpr pcnt_channel_edge_action_t PCNT_CHANNEL_EDGE_ACTION_HOLD = 2;
static constexpr pcnt_channel_level_action_t PCNT_CHANNEL_LEVEL_ACTION_KEEP = 1;

struct PcntUnit
{
    int count = 0;
    bool enabled = false;
};

struct PcntChannel
{
    PcntUnit *unit = nullptr;
};

namespace test_stubs
{
namespace pcnt
{

enum class Call
{
    NEW_UNIT,
    SET_GLITCH_FILTER,
    NEW_CHANNEL,
    SET_EDGE_ACTION,
    SET_LEVEL_ACTION,
    ENABLE,
    CLEAR,
    START
};

struct State
{
    std::vector<Call> calls;
    std::vector<uint32_t> filter_widths_ns;
    std::vector<PcntUnit *> units;
    std::deque<esp_err_t> filter_results;
};

inline State &state()
{
    static State s;
    return s;
}

inline void reset()
{
    State &s = state();
    for (PcntUnit *unit : s.units)
    {
        delete unit;
    }
    s = {};
}

inline void setLastUnitCount(int count)
{
    State &s = state();
    if (!s.units.empty())
    {
        s.units.back()->count = count;
    }
}

inline esp_err_t popResult(std::deque<esp_err_t> &results)
{
    if (results.empty())
    {
        return ESP_OK;
    }
    const esp_err_t err = results.front();
    results.pop_front();
    return err;
}

} // namespace pcnt
} // namespace test_stubs

inline esp_err_t pcnt_new_unit(const pcnt_unit_config_t *, pcnt_unit_handle_t *unit)
{
    auto &s = test_stubs::pcnt::state();
    s.calls.push_back(test_stubs::pcnt::Call::NEW_UNIT);
    PcntUnit *new_unit = new PcntUnit();
    s.units.push_back(new_unit);
    *unit = new_unit;
    return ESP_OK;
}

inline esp_err_t pcnt_unit_set_glitch_filter(pcnt_unit_handle_t,
                                              const pcnt_glitch_filter_config_t *config)
{
    auto &s = test_stubs::pcnt::state();
    s.calls.push_back(test_stubs::pcnt::Call::SET_GLITCH_FILTER);
    s.filter_widths_ns.push_back((config != nullptr) ? config->max_glitch_ns : 0U);
    return test_stubs::pcnt::popResult(s.filter_results);
}

inline esp_err_t pcnt_new_channel(pcnt_unit_handle_t unit, const pcnt_chan_config_t *,
                                  pcnt_channel_handle_t *channel)
{
    auto &s = test_stubs::pcnt::state();
    s.calls.push_back(test_stubs::pcnt::Call::NEW_CHANNEL);
    *channel = new PcntChannel{unit};
    return ESP_OK;
}

inline esp_err_t pcnt_channel_set_edge_action(pcnt_channel_handle_t, pcnt_channel_edge_action_t,
                                               pcnt_channel_edge_action_t)
{
    auto &s = test_stubs::pcnt::state();
    s.calls.push_back(test_stubs::pcnt::Call::SET_EDGE_ACTION);
    return ESP_OK;
}

inline esp_err_t pcnt_channel_set_level_action(pcnt_channel_handle_t, pcnt_channel_level_action_t,
                                                pcnt_channel_level_action_t)
{
    auto &s = test_stubs::pcnt::state();
    s.calls.push_back(test_stubs::pcnt::Call::SET_LEVEL_ACTION);
    return ESP_OK;
}

inline esp_err_t pcnt_unit_enable(pcnt_unit_handle_t unit)
{
    auto &s = test_stubs::pcnt::state();
    s.calls.push_back(test_stubs::pcnt::Call::ENABLE);
    unit->enabled = true;
    return ESP_OK;
}

inline esp_err_t pcnt_unit_clear_count(pcnt_unit_handle_t unit)
{
    auto &s = test_stubs::pcnt::state();
    s.calls.push_back(test_stubs::pcnt::Call::CLEAR);
    unit->count = 0;
    return ESP_OK;
}

inline esp_err_t pcnt_unit_start(pcnt_unit_handle_t)
{
    auto &s = test_stubs::pcnt::state();
    s.calls.push_back(test_stubs::pcnt::Call::START);
    return ESP_OK;
}

inline esp_err_t pcnt_unit_stop(pcnt_unit_handle_t)
{
    return ESP_OK;
}

inline esp_err_t pcnt_unit_disable(pcnt_unit_handle_t unit)
{
    unit->enabled = false;
    return ESP_OK;
}

inline esp_err_t pcnt_del_channel(pcnt_channel_handle_t channel)
{
    delete channel;
    return ESP_OK;
}

inline esp_err_t pcnt_del_unit(pcnt_unit_handle_t unit)
{
    auto &units = test_stubs::pcnt::state().units;
    for (auto it = units.begin(); it != units.end(); ++it)
    {
        if (*it == unit)
        {
            delete unit;
            units.erase(it);
            break;
        }
    }
    return ESP_OK;
}

inline esp_err_t pcnt_unit_get_count(pcnt_unit_handle_t unit, int *value)
{
    *value = unit->count;
    return ESP_OK;
}
