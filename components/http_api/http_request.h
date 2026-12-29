// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file http_request.h
 * @brief Request helpers the route files share (defined in http_server.cpp)
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include "request_body_reader.h"
#include "esp_http_server.h"
#include <cstddef>
#include <cstdint>

namespace PMWebUI
{

/** Query parameter @p key of @p uri, percent-decoded (at most 63 bytes); false if absent or empty. */
bool readQueryParam(const char *uri, const char *key, char *out, size_t out_size);

/** The request body as a bounded receive source (request_body_reader.h). */
BodyRecvSource requestBody(httpd_req_t *req, uint32_t max_timeouts);

/** Mark the answer as never cached. */
void setNoCacheHeaders(httpd_req_t *req);

} // namespace PMWebUI
