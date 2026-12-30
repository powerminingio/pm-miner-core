// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file wifi_roam_policy.h
 * @brief Decides when the station looks for a stronger access point, and when it moves
 *
 * A pure state machine like WifiRecoveryPolicy: no FreeRTOS, ESP-IDF or NVS calls, and
 * time is passed in, so the host tests drive it directly. WiFiManager feeds it the
 * link's signal once a second while online, runs the scan it asks for, and leaves and
 * rejoins when it says ROAM; the join's all-channel scan then picks the strongest
 * access point of the network.
 *
 * Policy (docs/ERROR_HANDLING.md, Wi-Fi roaming):
 * - The link is weak when the mean of the last 10 one-second samples is below
 *   -70 dBm. A weak link asks for a scan.
 * - The strongest access point of the same network moves the station when it is
 *   another access point and at least 10 dB above that mean.
 * - A scan that found nothing better (or never finished) is not repeated for 5 min;
 *   each one takes the radio off its channel.
 * - After a roam, ours or one the access point asked for (802.11v), there is no new
 *   attempt for 10 min, so two access points of similar signal do not trade the
 *   station back and forth.
 * - An access point that gave no address, or that a roam could not join, is avoided for
 *   30 min: roams and joins take the next strongest. It counts again as soon as it
 *   gives an address.
 *
 * Not thread-safe: the caller serialises access.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace PMWifi
{

/// A link whose mean signal is below this looks for a stronger access point.
static constexpr int16_t kRoamWeakRssiDbm = -70;
/// How much stronger than the link's mean a candidate access point has to be.
static constexpr int16_t kRoamMinGainDb = 10;
/// One-second signal samples the mean is taken over.
static constexpr uint8_t kRoamWindowSamples = 10U;
/// After a scan that found nothing better: no new scan for this long.
static constexpr uint32_t kRoamRescanMs = 5U * 60U * 1000U;
/// After a roam of either kind: no new attempt for this long.
static constexpr uint32_t kRoamHoldoffMs = 10U * 60U * 1000U;
/// A scan with no result after this long counts as one that found nothing.
static constexpr uint32_t kRoamScanTimeoutMs = 20000U;
/// An access point that gave no address is not joined again for this long.
static constexpr uint32_t kRoamAvoidMs = 30U * 60U * 1000U;
/// Access points avoided at a time; a further one replaces the oldest.
static constexpr size_t kRoamMaxAvoided = 4U;

/// The access points avoided now (WifiRoamPolicy::avoided).
struct AvoidedAccessPoints
{
    uint8_t bssid[kRoamMaxAvoided][6];
    size_t count;
};

/**
 * @brief What WiFiManager has to do for roaming
 */
enum class RoamAction : uint8_t
{
    NONE = 0U, ///< Nothing
    SCAN,      ///< Scan, then report the network's strongest access point (onScanResult)
    ROAM       ///< Leave and rejoin: the join picks the strongest access point
};

class WifiRoamPolicy
{
  public:
    WifiRoamPolicy();

    /// Not online (no address, setup hotspot, test join): the window and a scan in flight go.
    void onOffline();

    /// The current link's signal, once a second while online.
    void sample(int8_t rssi_dbm);

    /// Asks for a scan when the link is weak and no wait is running; gives up a lost scan.
    RoamAction tick(uint32_t now_ms);

    /**
     * @brief The scan asked for has finished
     *
     * @param found the network was in the result
     * @param candidate_rssi_dbm signal of the network's strongest access point
     * @param candidate_is_current that access point is the one the station is on
     * @return ROAM when the candidate is another access point at least kRoamMinGainDb
     *         above the link's mean (the 10 min hold-off starts); else NONE and the
     *         5 min rescan wait starts
     */
    RoamAction onScanResult(bool found, int8_t candidate_rssi_dbm, bool candidate_is_current,
                            uint32_t now_ms);

    /// The access point moved the station (802.11v): the hold-off starts.
    void onRoamed(uint32_t now_ms);

    /// @p bssid gave no address, or a roam could not join it: avoided for kRoamAvoidMs.
    void avoid(const uint8_t bssid[6], uint32_t now_ms);

    /// @p bssid gives addresses: no longer avoided.
    void onAddress(const uint8_t bssid[6]);

    /// The user asked for a fresh attempt, or the network changed: nothing is avoided.
    void clearAvoided();

    /// The access points avoided at @p now_ms.
    AvoidedAccessPoints avoided(uint32_t now_ms) const;

    /// A scan was asked for and its result has not been reported yet.
    bool scanPending() const
    {
        return scan_pending_;
    }

    /// The window's mean in dBm (rounded towards zero), 0 while it is empty.
    int8_t meanRssi() const;

  private:
    struct Avoided
    {
        uint8_t bssid[6];
        bool used;
        uint32_t since_ms;
    };

    static uint32_t elapsed(uint32_t now_ms, uint32_t since_ms);

    Avoided avoided_[kRoamMaxAvoided];
    int8_t samples_[kRoamWindowSamples];
    uint8_t count_;
    uint8_t next_;
    int16_t sum_;
    bool scan_pending_;
    uint32_t scan_since_ms_;
    bool rescan_wait_;
    uint32_t rescan_since_ms_;
    bool holdoff_;
    uint32_t holdoff_since_ms_;
};

} // namespace PMWifi
