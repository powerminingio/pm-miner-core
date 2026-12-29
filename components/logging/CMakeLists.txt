# SPDX-License-Identifier: GPL-3.0-only
idf_component_register(SRCS "tcp_log_mirror.cpp" INCLUDE_DIRS ".." REQUIRES core helpers freertos lwip esp_timer)
