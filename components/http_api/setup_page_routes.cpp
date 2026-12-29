// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file setup_page_routes.cpp
 * @brief Dashboard paths and the setup hotspot's entry-point redirects
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "setup_page_routes.h"
#include <cstring>

namespace PMWebUI
{

namespace
{
static constexpr size_t kPathMax = 128U;
} // namespace

void copyUriPath(const char *uri, char *out, size_t out_size)
{
    if ((out == nullptr) || (out_size == 0U))
    {
        return;
    }
    out[0] = '\0';
    if (uri == nullptr)
    {
        return;
    }
    const char *query = std::strchr(uri, '?');
    const size_t len = (query != nullptr) ? static_cast<size_t>(query - uri) : std::strlen(uri);
    if (len >= out_size)
    {
        return;
    }
    (void)std::memcpy(out, uri, len);
    out[len] = '\0';
}

bool redirectsToSetupPage(const char *uri)
{
    char path[kPathMax] = {};
    copyUriPath(uri, path, sizeof(path));
    return (std::strcmp(path, "/") == 0) || (std::strcmp(path, "/settings") == 0) ||
           (std::strcmp(path, "/settings/") == 0);
}

bool isSpaPath(const char *uri)
{
    if ((uri == nullptr) || (uri[0] == '\0'))
    {
        return false;
    }
    if (std::strncmp(uri, "/api/", 5U) == 0)
    {
        return false;
    }

    // A dot in the last path segment is a file name; the query string is not looked at.
    bool dot_in_last_segment = false;
    for (size_t i = 0U; (uri[i] != '\0') && (uri[i] != '?'); i++)
    {
        if (uri[i] == '/')
        {
            dot_in_last_segment = false;
        }
        else if (uri[i] == '.')
        {
            dot_in_last_segment = true;
        }
        else
        {
            // Any other character leaves the segment as it is.
        }
    }
    return !dot_in_last_segment;
}

} // namespace PMWebUI
