// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file ota_image_identity.h
 * @brief Board-identity check for candidate OTA application images
 *
 * The OTA endpoint has no authentication, so an image built for a different
 * board can otherwise be pushed onto this one by anyone on the LAN. That is not
 * merely cosmetic: the wrong firmware drives this hardware with another board's
 * voltage-regulator and thermal setpoints.
 *
 * ESP-IDF already validates the image checksum, SHA-256 digest and chip id;
 * board identity is the remaining gap. Every build stamps
 * esp_app_desc_t.version as "<board ota_id>@<git describe>" (see the top-level
 * CMakeLists.txt), and this module extracts that token from the first bytes of
 * an incoming image so it can be compared against BoardInfo::ota_id before any
 * of the image is committed to flash.
 *
 * Deliberately expressed over raw bytes with explicit offsets rather than the
 * ESP-IDF structs, so the parser builds and is unit-tested on the host. The
 * offsets are static_assert-ed against the real structs in ota_manager.cpp.
 *
 * OtaImagePrefixGate applies both checks of an upload's first bytes (header
 * magic, then board identity) chunk by chunk; OtaManager feeds it.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace PMOta
{

// Byte layout of the leading part of an ESP-IDF application image, verified
// against ESP-IDF v6.0.2 and v6.1: a 24-byte esp_image_header_t, then the first 8-byte
// esp_image_segment_header_t, then esp_app_desc_t.
static constexpr size_t kEspImageHeaderBytes = 24U;
static constexpr size_t kEspImageSegmentHeaderBytes = 8U;
static constexpr size_t kEspAppDescBytes = 256U;
static constexpr size_t kEspAppDescOffset = kEspImageHeaderBytes + kEspImageSegmentHeaderBytes;

/** esp_image_header_t.magic (its first byte) must be ESP_IMAGE_HEADER_MAGIC. */
static constexpr size_t kEspImageHeaderMagicOffset = 0U;
static constexpr uint8_t kEspImageHeaderMagic = 0xE9U;

/** Bytes of an image that must be buffered before the identity can be checked. */
static constexpr size_t kOtaImagePrefixBytes = kEspAppDescOffset + kEspAppDescBytes;

/** ESP_APP_DESC_MAGIC_WORD from esp_app_desc.h. */
static constexpr uint32_t kEspAppDescMagicWord = 0xABCD5432UL;

// Offsets of the fields we read, relative to the start of esp_app_desc_t.
static constexpr size_t kEspAppDescVersionOffset = 16U;
static constexpr size_t kEspAppDescVersionBytes = 32U;

/** Separator between the board token and the git description in `version`. */
static constexpr char kOtaImageBoardTokenSeparator = '@';

/**
 * Buffer size that always holds the extracted token plus its terminator.
 * `version` is not guaranteed to be NUL-terminated, so a token can be up to
 * kEspAppDescVersionBytes - 1 characters long.
 */
static constexpr size_t kOtaImageBoardTokenBufferBytes = kEspAppDescVersionBytes + 1U;

enum class OtaImageIdentity
{
    MATCH,                 //!< Image is built for this board.
    PREFIX_TOO_SHORT,      //!< Fewer than kOtaImagePrefixBytes bytes supplied.
    BAD_DESCRIPTOR_MAGIC,  //!< No esp_app_desc_t where one is required.
    MISSING_BOARD_TOKEN,   //!< `version` carries no "<token>@" prefix.
    BOARD_MISMATCH,        //!< Token names a different board.
    EXPECTED_ID_MISSING,   //!< This build has no board identity to compare with.
};

/**
 * @brief Compare a candidate image's board token against the expected board id.
 *
 * @param prefix          First bytes of the candidate application image.
 * @param prefix_len      Number of valid bytes in @p prefix.
 * @param expected_ota_id This board's identity token (BoardInfo::ota_id).
 * @param out_token       Optional buffer receiving the token found in the image,
 *                        always NUL-terminated when @p out_token_size > 0.
 *                        Populated for diagnostics even on mismatch; may be
 *                        empty when no token could be read.
 * @param out_token_size  Size of @p out_token; use kOtaImageBoardTokenBufferBytes.
 *
 * @return OtaImageIdentity::MATCH only when the image is safe to install.
 */
OtaImageIdentity checkOtaImageBoardIdentity(const uint8_t *prefix, size_t prefix_len,
                                            const char *expected_ota_id, char *out_token,
                                            size_t out_token_size);

/** @brief Human-readable form of @p identity for logs and API error messages. */
const char *otaImageIdentityToString(OtaImageIdentity identity);

/**
 * @brief The POST /api/ota 400 message for an image whose identity is not MATCH
 *
 * "Firmware rejected: <reason> (image is for '<token>', this board is '<ota_id>')",
 * with "unknown" for an empty token or a missing ota_id. Always NUL-terminated.
 */
void formatOtaImageRejection(char *out, size_t out_size, OtaImageIdentity identity,
                             const char *image_board, const char *expected_ota_id);

/** What OtaImagePrefixGate::feed() decided about the bytes seen so far. */
enum class OtaPrefixVerdict
{
    NEED_MORE,         //!< Header (if seen) is fine; the identity needs more bytes.
    ACCEPTED,          //!< Header magic and board identity both passed.
    BAD_HEADER_MAGIC,  //!< First byte is not ESP_IMAGE_HEADER_MAGIC.
    IDENTITY_REJECTED, //!< checkOtaImageBoardIdentity() did not return MATCH.
};

/**
 * @brief Checks an upload's leading bytes as they arrive, in any chunking
 *
 * Buffers the first kOtaImagePrefixBytes. The header magic is checked once
 * esp_image_header_t is complete, the board identity once the whole prefix is.
 * Every chunk up to and including the one that completes the prefix may be
 * written to flash only when the verdict is NEED_MORE or ACCEPTED. After
 * ACCEPTED every further chunk is ACCEPTED without being looked at. There is no
 * override: a mislabelled image is a USB flash.
 */
class OtaImagePrefixGate
{
  public:
    /// Start a new image; @p expected_ota_id is BoardInfo::ota_id (not copied).
    void reset(const char *expected_ota_id);

    OtaPrefixVerdict feed(const uint8_t *chunk, size_t chunk_len);

    /// The magic byte read, for the log after BAD_HEADER_MAGIC.
    uint8_t headerMagic() const
    {
        return prefix_[kEspImageHeaderMagicOffset];
    }
    /// The identity verdict once the whole prefix was seen.
    OtaImageIdentity identity() const
    {
        return identity_;
    }
    /// The image's board token (may be empty), for the log and the 400 message.
    const char *imageBoard() const
    {
        return image_board_;
    }
    const char *expectedOtaId() const
    {
        return expected_ota_id_;
    }

  private:
    uint8_t prefix_[kOtaImagePrefixBytes] = {};
    size_t received_ = 0U;
    bool header_checked_ = false;
    bool identity_checked_ = false;
    const char *expected_ota_id_ = nullptr;
    OtaImageIdentity identity_ = OtaImageIdentity::PREFIX_TOO_SHORT;
    char image_board_[kOtaImageBoardTokenBufferBytes] = {};
};

} // namespace PMOta
