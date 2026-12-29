# SPDX-License-Identifier: GPL-3.0-only
# HTTP server and REST API
idf_component_register(
    SRCS "http_server.cpp" "setup_page_routes.cpp" "request_body_reader.cpp"
    INCLUDE_DIRS "."
    REQUIRES core helpers gateway wifi ota logging esp_http_server
)
