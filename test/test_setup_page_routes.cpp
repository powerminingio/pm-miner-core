// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_setup_page_routes.cpp
 * @brief Host tests: the dashboard's paths, and the setup hotspot's entry-point redirects
 *
 * The setup hotspot has no captive portal: a phone opens the page from the screen's QR code or the
 * typed address. Only the bare address and the old /settings path are sent on to the setup page.
 */

#include "setup_page_routes.h"
#include <cstdio>
#include <cstring>
#include "host_test.h"

TEST(the_root_and_old_entry_points_redirect_to_the_setup_page)
{
    ASSERT_TRUE(PMWebUI::redirectsToSetupPage("/"));
    ASSERT_TRUE(PMWebUI::redirectsToSetupPage("/?utm=1"));
    ASSERT_TRUE(PMWebUI::redirectsToSetupPage("/settings"));
    ASSERT_TRUE(PMWebUI::redirectsToSetupPage("/settings/"));
}

TEST(the_setup_page_its_assets_the_api_and_old_probe_paths_are_served)
{
    ASSERT_TRUE(!PMWebUI::redirectsToSetupPage("/config"));
    ASSERT_TRUE(!PMWebUI::redirectsToSetupPage("/config?step=2"));
    ASSERT_TRUE(!PMWebUI::redirectsToSetupPage("/assets/app.js?v=abc"));
    ASSERT_TRUE(!PMWebUI::redirectsToSetupPage("/api/gateway"));
    ASSERT_TRUE(!PMWebUI::redirectsToSetupPage("/api/wifi/scan?refresh=1"));
    // No captive portal: OS connectivity probes are ordinary paths now.
    ASSERT_TRUE(!PMWebUI::redirectsToSetupPage("/generate_204"));
    ASSERT_TRUE(!PMWebUI::redirectsToSetupPage("/hotspot-detect.html"));
    ASSERT_TRUE(!PMWebUI::redirectsToSetupPage(nullptr));
}

TEST(hotspot_host_and_settings_url_name_the_same_address)
{
    // One address for the redirects, the setup screen and the Wi-Fi manager's QR.
    char host[16] = {};
    (void)std::snprintf(host, sizeof(host), "%u.%u.%u.%u",
                        static_cast<unsigned int>(PMWifi::kSetupApIp[0]),
                        static_cast<unsigned int>(PMWifi::kSetupApIp[1]),
                        static_cast<unsigned int>(PMWifi::kSetupApIp[2]),
                        static_cast<unsigned int>(PMWifi::kSetupApIp[3]));
    ASSERT_TRUE(std::strcmp(host, PMWifi::kSetupApHost) == 0);

    char url[48] = {};
    (void)std::snprintf(url, sizeof(url), "http://%s/config", PMWifi::kSetupApHost);
    ASSERT_TRUE(std::strcmp(url, PMWifi::kSetupSettingsUrl) == 0);
    ASSERT_TRUE(std::strcmp(PMWebUI::SETUP_PAGE_URL, "http://192.168.4.1/config") == 0);
}

TEST(uri_path_copy_drops_the_query_and_refuses_what_does_not_fit)
{
    char out[8] = {'x', 'x', 'x', 'x', 'x', 'x', 'x', 'x'};
    PMWebUI::copyUriPath("/a.js?v=1", out, sizeof(out));
    ASSERT_TRUE(std::strcmp(out, "/a.js") == 0);
    PMWebUI::copyUriPath("/1234567", out, sizeof(out)); // 8 chars + NUL: too long
    ASSERT_TRUE(out[0] == '\0');
    PMWebUI::copyUriPath("/123456", out, sizeof(out)); // 7 chars + NUL: fits exactly
    ASSERT_TRUE(std::strcmp(out, "/123456") == 0);
    PMWebUI::copyUriPath("/1234567?q", out, sizeof(out));
    ASSERT_TRUE(out[0] == '\0');
    PMWebUI::copyUriPath("?only=query", out, sizeof(out));
    ASSERT_TRUE(out[0] == '\0');
    PMWebUI::copyUriPath(nullptr, out, sizeof(out));
    ASSERT_TRUE(out[0] == '\0');
    out[0] = 'x';
    PMWebUI::copyUriPath("/a", out, 0U); // nothing written
    ASSERT_TRUE(out[0] == 'x');
    PMWebUI::copyUriPath("/a", nullptr, 4U);
}

TEST(every_dashboard_page_is_an_spa_path)
{
    // The catch-all serves the app's index for these; they have no routes of their own, so each
    // one, with or without a query, must stay an SPA path.
    static const char *const kPages[] = {"/",          "/settings", "/settings/", "/config",
                                         "/config/",   "/pool",     "/logs",      "/about",
                                         "/activity",  "/device",   "/firmware",  "/settings/wifi"};
    for (const char *page : kPages)
    {
        ASSERT_TRUE(PMWebUI::isSpaPath(page));
    }
    ASSERT_TRUE(PMWebUI::isSpaPath("/config?host=192.168.1.5"));
    ASSERT_TRUE(PMWebUI::isSpaPath("/?v=1.2"));
    ASSERT_TRUE(PMWebUI::isSpaPath("/v1.2/pool"));
}

TEST(files_api_and_empty_paths_are_not_spa_paths)
{
    ASSERT_TRUE(!PMWebUI::isSpaPath("/assets/app.js"));
    ASSERT_TRUE(!PMWebUI::isSpaPath("/assets/brand-logo.png?v=2"));
    ASSERT_TRUE(!PMWebUI::isSpaPath("/favicon.ico"));
    ASSERT_TRUE(!PMWebUI::isSpaPath("/api/status"));
    ASSERT_TRUE(!PMWebUI::isSpaPath("/api/unknown"));
    ASSERT_TRUE(!PMWebUI::isSpaPath(""));
    ASSERT_TRUE(!PMWebUI::isSpaPath(nullptr));
}

PM_HOST_TEST_MAIN()
