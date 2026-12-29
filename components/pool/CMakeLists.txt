# SPDX-License-Identifier: GPL-3.0-only
#Pool Component
#Stratum V1/V2 pool clients, shared transport and work queue

idf_component_register(
    SRCS
        "coinbase_info.cpp"
        "pool_client_base.cpp"
        "pool_controller.cpp"
        "pool_supervisor.cpp"
        "pool_transport.cpp"
        "sv2/sv2_authority.cpp"
        "sv2/sv2_client.cpp"
        "sv2/sv2_codec.cpp"
        "sv2/sv2_hash.cpp"
        "sv2/sv2_noise.cpp"
        "stratum_client.cpp"
        "stratum_runtime.cpp"
        "stratum_work.cpp"
        "work_queue.cpp"
    INCLUDE_DIRS
        ".."
    REQUIRES
        core
        helpers
        pm_hal
        asic
        freertos
        lwip
        esp-tls
        mbedtls
        secp256k1
    PRIV_REQUIRES
        esp_app_format
        esp_timer
)
