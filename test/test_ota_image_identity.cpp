// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file test_ota_image_identity.cpp
 * @brief Host-based tests for the OTA image board-identity guard and the prefix gate
 */

#include "ota_image_identity.h"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include "host_test.h"

using PMOta::checkOtaImageBoardIdentity;
using PMOta::formatOtaImageRejection;
using PMOta::kEspAppDescMagicWord;
using PMOta::kEspAppDescOffset;
using PMOta::kEspAppDescVersionBytes;
using PMOta::kEspAppDescVersionOffset;
using PMOta::kEspImageHeaderBytes;
using PMOta::kEspImageHeaderMagic;
using PMOta::kOtaImageBoardTokenBufferBytes;
using PMOta::kOtaImagePrefixBytes;
using PMOta::OtaImageIdentity;
using PMOta::OtaImagePrefixGate;
using PMOta::OtaPrefixVerdict;

namespace
{

/**
 * Build a synthetic image prefix. @p version_len lets a test write an
 * unterminated 32-byte version field, which ESP-IDF permits.
 */
void buildPrefix(uint8_t *prefix, uint32_t magic, const char *version, size_t version_len)
{
    std::memset(prefix, 0, kOtaImagePrefixBytes);
    prefix[0] = 0xE9U; // ESP_IMAGE_HEADER_MAGIC

    prefix[kEspAppDescOffset + 0U] = static_cast<uint8_t>(magic & 0xFFU);
    prefix[kEspAppDescOffset + 1U] = static_cast<uint8_t>((magic >> 8U) & 0xFFU);
    prefix[kEspAppDescOffset + 2U] = static_cast<uint8_t>((magic >> 16U) & 0xFFU);
    prefix[kEspAppDescOffset + 3U] = static_cast<uint8_t>((magic >> 24U) & 0xFFU);

    if (version != nullptr && version_len > 0U)
    {
        std::memcpy(prefix + kEspAppDescOffset + kEspAppDescVersionOffset, version, version_len);
    }
}

void buildPrefix(uint8_t *prefix, const char *version)
{
    buildPrefix(prefix, kEspAppDescMagicWord, version, std::strlen(version));
}

} // namespace

TEST(accepts_matching_board_token)
{
    uint8_t prefix[kOtaImagePrefixBytes] = {};
    char token[kOtaImageBoardTokenBufferBytes] = {};
    buildPrefix(prefix, "bitcube@3732dff-dirty");

    ASSERT_EQ(checkOtaImageBoardIdentity(prefix, sizeof(prefix), "bitcube", token,
                                         sizeof(token)),
              OtaImageIdentity::MATCH);
    ASSERT_STREQ(token, "bitcube");
}

TEST(rejects_other_board)
{
    uint8_t prefix[kOtaImagePrefixBytes] = {};
    char token[kOtaImageBoardTokenBufferBytes] = {};
    buildPrefix(prefix, "bitaxe_gamma@3732dff");

    ASSERT_EQ(checkOtaImageBoardIdentity(prefix, sizeof(prefix), "bitcube", token,
                                         sizeof(token)),
              OtaImageIdentity::BOARD_MISMATCH);
    // The token is still reported so the API error can name both boards.
    ASSERT_STREQ(token, "bitaxe_gamma");
}

TEST(rejects_board_token_that_is_a_prefix_of_expected)
{
    // "bitcub" must not satisfy "bitcube": the comparison is on the
    // whole token, not a prefix.
    uint8_t prefix[kOtaImagePrefixBytes] = {};
    char token[kOtaImageBoardTokenBufferBytes] = {};
    buildPrefix(prefix, "bitcub@3732dff");

    ASSERT_EQ(checkOtaImageBoardIdentity(prefix, sizeof(prefix), "bitcube", token,
                                         sizeof(token)),
              OtaImageIdentity::BOARD_MISMATCH);
}

TEST(rejects_expected_that_is_a_prefix_of_board_token)
{
    uint8_t prefix[kOtaImagePrefixBytes] = {};
    char token[kOtaImageBoardTokenBufferBytes] = {};
    buildPrefix(prefix, "bitcube_x@3732dff");

    ASSERT_EQ(checkOtaImageBoardIdentity(prefix, sizeof(prefix), "bitcube", token,
                                         sizeof(token)),
              OtaImageIdentity::BOARD_MISMATCH);
}

TEST(rejects_missing_separator)
{
    // Images built before board-locked versions carry a bare git description.
    uint8_t prefix[kOtaImagePrefixBytes] = {};
    char token[kOtaImageBoardTokenBufferBytes] = {};
    buildPrefix(prefix, "3732dff-dirty");

    ASSERT_EQ(checkOtaImageBoardIdentity(prefix, sizeof(prefix), "bitcube", token,
                                         sizeof(token)),
              OtaImageIdentity::MISSING_BOARD_TOKEN);
    ASSERT_STREQ(token, "");
}

TEST(rejects_empty_board_token)
{
    uint8_t prefix[kOtaImagePrefixBytes] = {};
    char token[kOtaImageBoardTokenBufferBytes] = {};
    buildPrefix(prefix, "@3732dff");

    ASSERT_EQ(checkOtaImageBoardIdentity(prefix, sizeof(prefix), "bitcube", token,
                                         sizeof(token)),
              OtaImageIdentity::MISSING_BOARD_TOKEN);
}

TEST(rejects_empty_version_field)
{
    uint8_t prefix[kOtaImagePrefixBytes] = {};
    char token[kOtaImageBoardTokenBufferBytes] = {};
    buildPrefix(prefix, "");

    ASSERT_EQ(checkOtaImageBoardIdentity(prefix, sizeof(prefix), "bitcube", token,
                                         sizeof(token)),
              OtaImageIdentity::MISSING_BOARD_TOKEN);
}

TEST(rejects_bad_descriptor_magic)
{
    uint8_t prefix[kOtaImagePrefixBytes] = {};
    char token[kOtaImageBoardTokenBufferBytes] = {};
    buildPrefix(prefix, 0x00000050UL, "bitcube@3732dff", 19U); // bootloader descriptor

    ASSERT_EQ(checkOtaImageBoardIdentity(prefix, sizeof(prefix), "bitcube", token,
                                         sizeof(token)),
              OtaImageIdentity::BAD_DESCRIPTOR_MAGIC);
}

TEST(rejects_short_prefix)
{
    uint8_t prefix[kOtaImagePrefixBytes] = {};
    char token[kOtaImageBoardTokenBufferBytes] = {};
    buildPrefix(prefix, "bitcube@3732dff");

    ASSERT_EQ(checkOtaImageBoardIdentity(prefix, kOtaImagePrefixBytes - 1U, "bitcube",
                                         token, sizeof(token)),
              OtaImageIdentity::PREFIX_TOO_SHORT);
    ASSERT_EQ(checkOtaImageBoardIdentity(prefix, 0U, "bitcube", token, sizeof(token)),
              OtaImageIdentity::PREFIX_TOO_SHORT);
    ASSERT_EQ(checkOtaImageBoardIdentity(nullptr, sizeof(prefix), "bitcube", token,
                                         sizeof(token)),
              OtaImageIdentity::PREFIX_TOO_SHORT);
}

TEST(handles_unterminated_version_field)
{
    // A 32-character version exactly fills `version` with no NUL. The parser
    // must stop at the field boundary rather than run into project_name.
    uint8_t prefix[kOtaImagePrefixBytes] = {};
    char token[kOtaImageBoardTokenBufferBytes] = {};
    const char *version = "abcdefghijklmnop@0123456789abcde"; // exactly 32 chars
    ASSERT_EQ(std::strlen(version), kEspAppDescVersionBytes);
    buildPrefix(prefix, kEspAppDescMagicWord, version, kEspAppDescVersionBytes);

    // project_name immediately follows and must not be read as part of `version`.
    std::memcpy(prefix + kEspAppDescOffset + 48U, "pm-miner", 8U);

    ASSERT_EQ(checkOtaImageBoardIdentity(prefix, sizeof(prefix), "abcdefghijklmnop", token,
                                         sizeof(token)),
              OtaImageIdentity::MATCH);
    ASSERT_STREQ(token, "abcdefghijklmnop");
}

TEST(handles_unterminated_version_field_without_separator)
{
    uint8_t prefix[kOtaImagePrefixBytes] = {};
    char token[kOtaImageBoardTokenBufferBytes] = {};
    // 32 chars, no '@' anywhere; a '@' in the following field must not be found.
    const char *version = "0123456789abcdef0123456789abcdef";
    buildPrefix(prefix, kEspAppDescMagicWord, version, kEspAppDescVersionBytes);
    prefix[kEspAppDescOffset + kEspAppDescVersionOffset + kEspAppDescVersionBytes] =
        static_cast<uint8_t>('@');

    ASSERT_EQ(checkOtaImageBoardIdentity(prefix, sizeof(prefix), "0123456789abcdef", token,
                                         sizeof(token)),
              OtaImageIdentity::MISSING_BOARD_TOKEN);
}

TEST(accepts_maximum_length_version)
{
    // 31 characters plus a NUL is what ESP-IDF stores for a full-length
    // PROJECT_VER; the board token must survive intact.
    uint8_t prefix[kOtaImagePrefixBytes] = {};
    char token[kOtaImageBoardTokenBufferBytes] = {};
    const char *version = "bitcube@v1.0.0-12-g3732190a1b2c"; // 31 chars
    ASSERT_EQ(std::strlen(version), kEspAppDescVersionBytes - 1U);
    buildPrefix(prefix, version);

    ASSERT_EQ(checkOtaImageBoardIdentity(prefix, sizeof(prefix), "bitcube", token,
                                         sizeof(token)),
              OtaImageIdentity::MATCH);
}

TEST(reports_missing_expected_id)
{
    uint8_t prefix[kOtaImagePrefixBytes] = {};
    char token[kOtaImageBoardTokenBufferBytes] = {};
    buildPrefix(prefix, "bitcube@3732dff");

    ASSERT_EQ(
        checkOtaImageBoardIdentity(prefix, sizeof(prefix), nullptr, token, sizeof(token)),
        OtaImageIdentity::EXPECTED_ID_MISSING);
    ASSERT_EQ(checkOtaImageBoardIdentity(prefix, sizeof(prefix), "", token, sizeof(token)),
              OtaImageIdentity::EXPECTED_ID_MISSING);
}

TEST(tolerates_absent_or_tiny_token_buffer)
{
    uint8_t prefix[kOtaImagePrefixBytes] = {};
    buildPrefix(prefix, "bitcube@3732dff");

    ASSERT_EQ(checkOtaImageBoardIdentity(prefix, sizeof(prefix), "bitcube", nullptr, 0U),
              OtaImageIdentity::MATCH);

    // A truncated diagnostic buffer must not affect the verdict.
    char small[4] = {};
    ASSERT_EQ(checkOtaImageBoardIdentity(prefix, sizeof(prefix), "bitcube", small,
                                         sizeof(small)),
              OtaImageIdentity::MATCH);
    ASSERT_STREQ(small, "bit");
}

TEST(prefix_size_matches_esp_idf_layout)
{
    ASSERT_EQ(kEspAppDescOffset, 32U);
    ASSERT_EQ(kOtaImagePrefixBytes, 288U);
    ASSERT_EQ(kEspAppDescMagicWord, 0xABCD5432UL);
    ASSERT_EQ(kEspImageHeaderMagic, 0xE9U);
}

// ---- formatOtaImageRejection: the POST /api/ota 400 message ----

TEST(rejection_message_names_both_boards)
{
    char message[160] = {};
    formatOtaImageRejection(message, sizeof(message), OtaImageIdentity::BOARD_MISMATCH,
                            "bitaxe_gamma", "bitcube");
    ASSERT_STREQ(message, "Firmware rejected: image built for a different board (image is for "
                          "'bitaxe_gamma', this board is 'bitcube')");
}

TEST(rejection_message_says_unknown_for_missing_names)
{
    char message[160] = {};
    formatOtaImageRejection(message, sizeof(message), OtaImageIdentity::MISSING_BOARD_TOKEN, "",
                            nullptr);
    ASSERT_STREQ(message, "Firmware rejected: image has no board identity token (image is for "
                          "'unknown', this board is 'unknown')");
    formatOtaImageRejection(message, sizeof(message), OtaImageIdentity::BAD_DESCRIPTOR_MAGIC,
                            nullptr, "bitcube");
    ASSERT_STREQ(message, "Firmware rejected: no ESP-IDF app descriptor in image (image is for "
                          "'unknown', this board is 'bitcube')");
}

TEST(rejection_message_tolerates_small_or_absent_buffer)
{
    formatOtaImageRejection(nullptr, 16U, OtaImageIdentity::BOARD_MISMATCH, "a", "b");
    char small[9] = {};
    formatOtaImageRejection(small, sizeof(small), OtaImageIdentity::BOARD_MISMATCH, "a", "b");
    ASSERT_STREQ(small, "Firmware");
}

// ---- OtaImagePrefixGate: what POST /api/ota checks before writing a chunk ----

namespace
{

/// Feed @p image to a fresh gate in chunks of @p chunk_len; returns the first verdict
/// that is not NEED_MORE (or NEED_MORE if all bytes were taken), and how many chunks ran.
OtaPrefixVerdict feedInChunks(OtaImagePrefixGate &gate, const uint8_t *image, size_t image_len,
                              size_t chunk_len, size_t *chunks_fed)
{
    OtaPrefixVerdict verdict = OtaPrefixVerdict::NEED_MORE;
    size_t offset = 0U;
    size_t chunks = 0U;
    while (offset < image_len)
    {
        const size_t remaining = image_len - offset;
        const size_t len = (remaining < chunk_len) ? remaining : chunk_len;
        verdict = gate.feed(image + offset, len);
        ++chunks;
        offset += len;
        if (verdict != OtaPrefixVerdict::NEED_MORE)
        {
            break;
        }
    }
    if (chunks_fed != nullptr)
    {
        *chunks_fed = chunks;
    }
    return verdict;
}

} // namespace

TEST(gate_accepts_matching_image_in_one_chunk)
{
    uint8_t image[2048] = {};
    buildPrefix(image, "bitcube@3732dff");
    OtaImagePrefixGate gate;
    gate.reset("bitcube");

    ASSERT_EQ(gate.feed(image, sizeof(image)), OtaPrefixVerdict::ACCEPTED);
    ASSERT_EQ(gate.identity(), OtaImageIdentity::MATCH);
    ASSERT_STREQ(gate.imageBoard(), "bitcube");
    // Later chunks are not looked at, whatever they hold.
    uint8_t junk[16] = {};
    ASSERT_EQ(gate.feed(junk, sizeof(junk)), OtaPrefixVerdict::ACCEPTED);
}

TEST(gate_accepts_matching_image_byte_by_byte)
{
    uint8_t image[kOtaImagePrefixBytes + 8U] = {};
    buildPrefix(image, "bitcube@3732dff");
    OtaImagePrefixGate gate;
    gate.reset("bitcube");

    size_t chunks = 0U;
    ASSERT_EQ(feedInChunks(gate, image, sizeof(image), 1U, &chunks), OtaPrefixVerdict::ACCEPTED);
    // Decided on exactly the byte that completes the prefix.
    ASSERT_EQ(chunks, kOtaImagePrefixBytes);
}

TEST(gate_rejects_bad_header_magic_as_soon_as_the_header_is_complete)
{
    uint8_t image[kOtaImagePrefixBytes] = {};
    buildPrefix(image, "bitcube@3732dff");
    image[0] = 0x50U;
    OtaImagePrefixGate gate;
    gate.reset("bitcube");

    size_t chunks = 0U;
    ASSERT_EQ(feedInChunks(gate, image, sizeof(image), 1U, &chunks),
              OtaPrefixVerdict::BAD_HEADER_MAGIC);
    ASSERT_EQ(chunks, kEspImageHeaderBytes);
    ASSERT_EQ(gate.headerMagic(), 0x50U);
}

TEST(gate_checks_header_magic_before_identity)
{
    // A bad magic and a wrong board in the same chunk: the magic is reported.
    uint8_t image[kOtaImagePrefixBytes] = {};
    buildPrefix(image, "bitaxe_gamma@3732dff");
    image[0] = 0x00U;
    OtaImagePrefixGate gate;
    gate.reset("bitcube");

    ASSERT_EQ(gate.feed(image, sizeof(image)), OtaPrefixVerdict::BAD_HEADER_MAGIC);
}

TEST(gate_rejects_other_board_on_the_chunk_that_completes_the_prefix)
{
    uint8_t image[1000] = {};
    buildPrefix(image, "bitaxe_gamma@3732dff");
    OtaImagePrefixGate gate;
    gate.reset("bitcube");

    // 100-byte chunks: the header passes in the first, the prefix completes in the third.
    size_t chunks = 0U;
    ASSERT_EQ(feedInChunks(gate, image, sizeof(image), 100U, &chunks),
              OtaPrefixVerdict::IDENTITY_REJECTED);
    ASSERT_EQ(chunks, 3U);
    ASSERT_EQ(gate.identity(), OtaImageIdentity::BOARD_MISMATCH);
    ASSERT_STREQ(gate.imageBoard(), "bitaxe_gamma");
    ASSERT_STREQ(gate.expectedOtaId(), "bitcube");

    char message[160] = {};
    formatOtaImageRejection(message, sizeof(message), gate.identity(), gate.imageBoard(),
                            gate.expectedOtaId());
    ASSERT_STREQ(message, "Firmware rejected: image built for a different board (image is for "
                          "'bitaxe_gamma', this board is 'bitcube')");
}

TEST(gate_has_no_override_for_untagged_images)
{
    uint8_t image[kOtaImagePrefixBytes] = {};
    buildPrefix(image, "3732dff-dirty");
    OtaImagePrefixGate gate;
    gate.reset("bitcube");

    ASSERT_EQ(gate.feed(image, sizeof(image)), OtaPrefixVerdict::IDENTITY_REJECTED);
    ASSERT_EQ(gate.identity(), OtaImageIdentity::MISSING_BOARD_TOKEN);
}

TEST(gate_rejects_when_this_build_has_no_board_id)
{
    uint8_t image[kOtaImagePrefixBytes] = {};
    buildPrefix(image, "bitcube@3732dff");
    OtaImagePrefixGate gate;
    gate.reset(nullptr);

    ASSERT_EQ(gate.feed(image, sizeof(image)), OtaPrefixVerdict::IDENTITY_REJECTED);
    ASSERT_EQ(gate.identity(), OtaImageIdentity::EXPECTED_ID_MISSING);
}

TEST(gate_reset_forgets_the_previous_upload)
{
    uint8_t good[kOtaImagePrefixBytes] = {};
    buildPrefix(good, "bitcube@3732dff");
    uint8_t other[kOtaImagePrefixBytes] = {};
    buildPrefix(other, "bitaxe_gamma@3732dff");
    OtaImagePrefixGate gate;

    gate.reset("bitcube");
    ASSERT_EQ(gate.feed(good, sizeof(good)), OtaPrefixVerdict::ACCEPTED);
    gate.reset("bitcube");
    ASSERT_EQ(gate.feed(other, 100U), OtaPrefixVerdict::NEED_MORE);
    ASSERT_STREQ(gate.imageBoard(), "");
    ASSERT_EQ(gate.feed(other + 100U, sizeof(other) - 100U), OtaPrefixVerdict::IDENTITY_REJECTED);
}

TEST(gate_ignores_a_null_chunk)
{
    OtaImagePrefixGate gate;
    gate.reset("bitcube");
    ASSERT_EQ(gate.feed(nullptr, 64U), OtaPrefixVerdict::NEED_MORE);

    uint8_t image[kOtaImagePrefixBytes] = {};
    buildPrefix(image, "bitcube@3732dff");
    ASSERT_EQ(gate.feed(image, sizeof(image)), OtaPrefixVerdict::ACCEPTED);
}

PM_HOST_TEST_MAIN()
