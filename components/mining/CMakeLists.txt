# SPDX-License-Identifier: GPL-3.0-only
#Mining Component
#Mining coordination and job processing

idf_component_register(SRCS "mining_coordinator.cpp" "hash_gate_policy.cpp" "hash_gate_state.cpp"
                            "asic_health_monitor.cpp"
                            "share_scoreboard.cpp"
                            "share_stats.cpp" "pool_latency.cpp"
                            "hit_difficulty_autotune.cpp" "adaptive_work_rotation.cpp" "maintenance_state.cpp"
                            "version_bits_window.cpp" "poll_liveness.cpp"
                            "recent_work_ring.cpp" "work_dispatch_state.cpp"
                            "dvfs_controller.cpp" INCLUDE_DIRS
                            ".." REQUIRES core helpers pm_hal asic pool voltage_regulator freertos
                            PRIV_REQUIRES esp_timer)
