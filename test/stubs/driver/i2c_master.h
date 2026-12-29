// SPDX-License-Identifier: GPL-3.0-only
// Minimal ESP-IDF i2c_master.h stub for host tests
#pragma once

#include <cstdint>

typedef void *i2c_master_bus_handle_t;
typedef void *i2c_master_dev_handle_t;
typedef int i2c_port_num_t;

static constexpr i2c_port_num_t I2C_NUM_0 = 0;
static constexpr i2c_port_num_t I2C_NUM_1 = 1;
