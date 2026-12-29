// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file esp_app_desc.h
 * @brief Host stub: the running image's description (version string only)
 */

#pragma once

typedef struct
{
    char version[32];
    char project_name[32];
    char time[16];
    char date[16];
} esp_app_desc_t;

/// Same shape as a real build: "<ota_id>@<git describe>".
static inline const esp_app_desc_t *esp_app_get_description(void)
{
    static const esp_app_desc_t desc = {"host@v0.0.0-test", "pm-miner", "", ""};
    return &desc;
}
