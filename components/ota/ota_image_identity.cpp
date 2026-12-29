// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file ota_image_identity.cpp
 * @brief Board-identity check for candidate OTA application images
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#include "ota_image_identity.h"

#include <cstdio>
#include <cstring>

namespace PMOta
{

namespace
{

/** Read a little-endian uint32 without assuming host endianness or alignment. */
uint32_t readUint32Le(const uint8_t *bytes)
{
    return static_cast<uint32_t>(bytes[0]) | (static_cast<uint32_t>(bytes[1]) << 8U) |
           (static_cast<uint32_t>(bytes[2]) << 16U) | (static_cast<uint32_t>(bytes[3]) << 24U);
}

/**
 * Length of a fixed-width character field, which ESP-IDF does not guarantee to
 * be NUL-terminated when the value exactly fills the field.
 */
size_t fixedFieldLength(const uint8_t *field, size_t field_size)
{
    size_t length = 0U;
    while ((length < field_size) && (field[length] != 0U))
    {
        length++;
    }
    return length;
}

void writeToken(char *out_token, size_t out_token_size, const uint8_t *token, size_t token_len)
{
    if ((out_token == nullptr) || (out_token_size == 0U))
    {
        return;
    }

    size_t copy_len = token_len;
    if (copy_len > (out_token_size - 1U))
    {
        copy_len = out_token_size - 1U;
    }

    if (copy_len > 0U)
    {
        std::memcpy(out_token, token, copy_len);
    }
    out_token[copy_len] = '\0';
}

} // namespace

OtaImageIdentity checkOtaImageBoardIdentity(const uint8_t *prefix, size_t prefix_len,
                                            const char *expected_ota_id, char *out_token,
                                            size_t out_token_size)
{
    writeToken(out_token, out_token_size, nullptr, 0U);

    if ((prefix == nullptr) || (prefix_len < kOtaImagePrefixBytes))
    {
        return OtaImageIdentity::PREFIX_TOO_SHORT;
    }

    if (readUint32Le(prefix + kEspAppDescOffset) != kEspAppDescMagicWord)
    {
        return OtaImageIdentity::BAD_DESCRIPTOR_MAGIC;
    }

    const uint8_t *version = prefix + kEspAppDescOffset + kEspAppDescVersionOffset;
    const size_t version_len = fixedFieldLength(version, kEspAppDescVersionBytes);

    size_t token_len = 0U;
    bool separator_found = false;
    while (token_len < version_len)
    {
        if (version[token_len] == static_cast<uint8_t>(kOtaImageBoardTokenSeparator))
        {
            separator_found = true;
            break;
        }
        token_len++;
    }

    if (!separator_found || (token_len == 0U))
    {
        // An image with no board token predates board-locked builds (or was
        // produced outside the build pipeline); refuse rather than guess.
        return OtaImageIdentity::MISSING_BOARD_TOKEN;
    }

    writeToken(out_token, out_token_size, version, token_len);

    if ((expected_ota_id == nullptr) || (expected_ota_id[0] == '\0'))
    {
        return OtaImageIdentity::EXPECTED_ID_MISSING;
    }

    const size_t expected_len = std::strlen(expected_ota_id);
    if ((expected_len != token_len) || (std::memcmp(version, expected_ota_id, token_len) != 0))
    {
        return OtaImageIdentity::BOARD_MISMATCH;
    }

    return OtaImageIdentity::MATCH;
}

const char *otaImageIdentityToString(OtaImageIdentity identity)
{
    switch (identity)
    {
    case OtaImageIdentity::MATCH:
        return "board match";
    case OtaImageIdentity::PREFIX_TOO_SHORT:
        return "image too small to carry an app descriptor";
    case OtaImageIdentity::BAD_DESCRIPTOR_MAGIC:
        return "no ESP-IDF app descriptor in image";
    case OtaImageIdentity::MISSING_BOARD_TOKEN:
        return "image has no board identity token";
    case OtaImageIdentity::BOARD_MISMATCH:
        return "image built for a different board";
    case OtaImageIdentity::EXPECTED_ID_MISSING:
        return "this build has no board identity token";
    default:
        return "unknown";
    }
}

void formatOtaImageRejection(char *out, size_t out_size, OtaImageIdentity identity,
                             const char *image_board, const char *expected_ota_id)
{
    if ((out == nullptr) || (out_size == 0U))
    {
        return;
    }

    const bool have_image_board = (image_board != nullptr) && (image_board[0] != '\0');
    (void)std::snprintf(out, out_size,
                        "Firmware rejected: %s (image is for '%s', this board is '%s')",
                        otaImageIdentityToString(identity),
                        have_image_board ? image_board : "unknown",
                        (expected_ota_id != nullptr) ? expected_ota_id : "unknown");
}

void OtaImagePrefixGate::reset(const char *expected_ota_id)
{
    std::memset(prefix_, 0, sizeof(prefix_));
    received_ = 0U;
    header_checked_ = false;
    identity_checked_ = false;
    expected_ota_id_ = expected_ota_id;
    identity_ = OtaImageIdentity::PREFIX_TOO_SHORT;
    image_board_[0] = '\0';
}

OtaPrefixVerdict OtaImagePrefixGate::feed(const uint8_t *chunk, size_t chunk_len)
{
    if (identity_checked_)
    {
        return OtaPrefixVerdict::ACCEPTED;
    }

    size_t bytes_to_copy = 0U;
    if (chunk != nullptr)
    {
        bytes_to_copy = sizeof(prefix_) - received_;
        if (bytes_to_copy > chunk_len)
        {
            bytes_to_copy = chunk_len;
        }
    }
    if (bytes_to_copy > 0U)
    {
        std::memcpy(prefix_ + received_, chunk, bytes_to_copy);
        received_ += bytes_to_copy;
    }

    if (!header_checked_ && (received_ >= kEspImageHeaderBytes))
    {
        if (prefix_[kEspImageHeaderMagicOffset] != kEspImageHeaderMagic)
        {
            return OtaPrefixVerdict::BAD_HEADER_MAGIC;
        }
        header_checked_ = true;
    }

    if (received_ == sizeof(prefix_))
    {
        // Board guard: refuse an image built for a different board before any
        // more of it is committed. Enforced on the device and not only in the
        // browser because the endpoint has no authentication.
        identity_ = checkOtaImageBoardIdentity(prefix_, sizeof(prefix_), expected_ota_id_,
                                               image_board_, sizeof(image_board_));
        if (identity_ != OtaImageIdentity::MATCH)
        {
            return OtaPrefixVerdict::IDENTITY_REJECTED;
        }
        identity_checked_ = true;
        return OtaPrefixVerdict::ACCEPTED;
    }

    return OtaPrefixVerdict::NEED_MORE;
}

} // namespace PMOta
