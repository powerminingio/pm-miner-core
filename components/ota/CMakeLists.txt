# SPDX-License-Identifier: GPL-3.0-only
#OTA component - the OTA domain (OtaManager, ota_manager.h). HttpServer keeps the HTTP transport.
idf_component_register(SRCS "ota_manager.cpp" "ota_image_identity.cpp"
                       INCLUDE_DIRS ".."
                       REQUIRES core app_update esp_app_format esp_system freertos log)
