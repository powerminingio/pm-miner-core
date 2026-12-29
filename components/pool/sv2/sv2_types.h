// SPDX-License-Identifier: GPL-3.0-only
/**
 * @file sv2_types.h
 * @brief Stratum V2 primitive data types and bounded serialization helpers
 *
 * Implements the wire encoding from the Stratum V2 specification, chapter 3:
 * every multi-byte integer is little-endian, and variable-length fields carry a
 * length prefix (1, 2 or 3 bytes depending on the type).
 *
 * Reader and Writer both work over a caller-supplied fixed buffer and latch an
 * error flag on the first out-of-bounds access, so a truncated or hostile frame
 * can never read or write past the buffer. Nothing here allocates.
 *
 * @copyright Copyright (c) 2026 PowerMining.io
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace PMPool
{
namespace Sv2
{

/// Size of the Stratum V2 frame header in bytes
static constexpr size_t kFrameHeaderBytes = 6U;

/// Bit 15 of extension_type marks a message routed to a channel
static constexpr uint16_t kChannelMsgBit = 0x8000U;

/// Mask selecting the extension identifier out of extension_type
static constexpr uint16_t kExtensionTypeMask = 0x7FFFU;

/// Largest payload a frame may declare (U24)
static constexpr uint32_t kMaxMsgLength = 0x00FFFFFFUL;

/// Length of a U256 field in bytes
static constexpr size_t kU256Bytes = 32U;

/**
 * @brief Stratum V2 frame header
 */
struct FrameHeader
{
    uint16_t extension_type; ///< Extension id, with the channel_msg bit in bit 15
    uint8_t msg_type;        ///< Message identifier
    uint32_t msg_length;     ///< Payload length, excluding this header

    /**
     * @brief Check whether the payload begins with a channel_id
     * @return true when the channel_msg bit is set
     */
    bool isChannelMsg() const
    {
        return (extension_type & kChannelMsgBit) != 0U;
    }

    /**
     * @brief Get the extension identifier without the channel_msg bit
     * @return Extension id (0 for all core-specification messages)
     */
    uint16_t extensionId() const
    {
        return static_cast<uint16_t>(extension_type & kExtensionTypeMask);
    }
};

/**
 * @brief Bounds-checked little-endian reader over a fixed buffer
 *
 * Every accessor checks the remaining length first. On overflow the read is
 * skipped, a zero value is returned and ok() latches false for the rest of the
 * object's life, so callers can decode a whole message and test once at the end.
 */
class Reader
{
  public:
    /**
     * @brief Construct a reader over a buffer
     *
     * @param buf Buffer to read from (may be null only when len is 0)
     * @param len Number of readable bytes
     */
    Reader(const uint8_t *buf, size_t len)
        : buf_(buf), len_(len), pos_(0U), ok_(buf != nullptr || len == 0U)
    {
    }

    /**
     * @brief Check whether every read so far stayed in bounds
     * @return true when no read has overflowed
     */
    bool ok() const
    {
        return ok_;
    }

    /**
     * @brief Get the number of bytes not yet consumed
     * @return Remaining byte count, 0 once the reader has failed
     */
    size_t remaining() const
    {
        return ok_ ? (len_ - pos_) : 0U;
    }

    /**
     * @brief Get the number of bytes consumed so far
     * @return Current read offset
     */
    size_t consumed() const
    {
        return pos_;
    }

    /// @brief Read a U8
    uint8_t u8()
    {
        if (!take(1U))
        {
            return 0U;
        }
        const uint8_t value = buf_[pos_];
        pos_ += 1U;
        return value;
    }

    /// @brief Read a BOOL (LSB carries the value; other bits are padding)
    bool boolean()
    {
        return (u8() & 0x01U) != 0U;
    }

    /// @brief Read a little-endian U16
    uint16_t u16()
    {
        return static_cast<uint16_t>(readLe(2U));
    }

    /// @brief Read a little-endian U24 into a U32
    uint32_t u24()
    {
        return static_cast<uint32_t>(readLe(3U));
    }

    /// @brief Read a little-endian U32
    uint32_t u32()
    {
        return static_cast<uint32_t>(readLe(4U));
    }

    /// @brief Read a little-endian U64
    uint64_t u64()
    {
        return readLe(8U);
    }

    /**
     * @brief Read an F32 (IEEE-754 single, little-endian)
     * @return Decoded float, 0.0F when the read overflowed
     */
    float f32()
    {
        const uint32_t bits = u32();
        float value = 0.0F;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    }

    /**
     * @brief Read a fixed-size byte run
     *
     * @param out Destination buffer of at least n bytes
     * @param n Number of bytes to read
     */
    void bytes(uint8_t *out, size_t n)
    {
        if (out == nullptr || !take(n))
        {
            return;
        }
        std::memcpy(out, &buf_[pos_], n);
        pos_ += n;
    }

    /**
     * @brief Read a U256 (32 bytes, little-endian on the wire)
     *
     * @param out Destination buffer of 32 bytes, wire order preserved
     */
    void u256(uint8_t out[kU256Bytes])
    {
        bytes(out, kU256Bytes);
    }

    /**
     * @brief Read a STR0_255 into a NUL-terminated buffer
     *
     * Fails (latching ok() false) rather than truncating when the field does not
     * fit, so a caller never silently mines against a clipped identity.
     *
     * @param out Destination buffer
     * @param out_cap Capacity of out, including room for the terminator
     * @return Number of characters written, excluding the terminator
     */
    size_t str0_255(char *out, size_t out_cap)
    {
        const size_t n = lengthPrefixed(1U, out_cap == 0U ? 0U : (out_cap - 1U));
        if (n == kNoRead)
        {
            return 0U;
        }
        if (out != nullptr && out_cap > 0U)
        {
            std::memcpy(out, &buf_[pos_], n);
            out[n] = '\0';
        }
        pos_ += n;
        return n;
    }

    /**
     * @brief Read a B0_32 byte string
     *
     * @param out Destination buffer
     * @param out_cap Capacity of out
     * @return Number of bytes written
     */
    size_t b0_32(uint8_t *out, size_t out_cap)
    {
        return readBytesField(1U, 32U, out, out_cap);
    }

    /**
     * @brief Read a B0_64K byte string
     *
     * @param out Destination buffer
     * @param out_cap Capacity of out
     * @return Number of bytes written
     */
    size_t b0_64k(uint8_t *out, size_t out_cap)
    {
        return readBytesField(2U, 65535U, out, out_cap);
    }

    /**
     * @brief Read the element count of a SEQ0_255
     * @return Number of elements that follow
     */
    uint8_t seq0_255Count()
    {
        return u8();
    }

    /**
     * @brief Read an OPTION[u32]
     *
     * Encoded as a one-byte presence flag followed by the value when present.
     *
     * @param out_value Receives the value when present
     * @return true when a value was present
     */
    bool optionU32(uint32_t *out_value)
    {
        const uint8_t present = u8();
        if (present == 0U)
        {
            return false;
        }
        const uint32_t value = u32();
        if (out_value != nullptr)
        {
            *out_value = value;
        }
        return true;
    }

  private:
    static constexpr size_t kNoRead = static_cast<size_t>(-1);

    bool take(size_t n)
    {
        if (!ok_ || n > (len_ - pos_))
        {
            ok_ = false;
            return false;
        }
        return true;
    }

    uint64_t readLe(size_t n)
    {
        if (!take(n))
        {
            return 0U;
        }
        uint64_t value = 0U;
        for (size_t i = 0U; i < n; i++)
        {
            value |= static_cast<uint64_t>(buf_[pos_ + i]) << (8U * i);
        }
        pos_ += n;
        return value;
    }

    /// @brief Read a length prefix and validate it against wire and buffer limits
    size_t lengthPrefixed(size_t prefix_bytes, size_t out_cap)
    {
        const size_t n = static_cast<size_t>(readLe(prefix_bytes));
        if (!ok_)
        {
            return kNoRead;
        }
        if (n > out_cap)
        {
            // Rejecting beats truncating: a clipped field is silently wrong data.
            ok_ = false;
            return kNoRead;
        }
        if (!take(n))
        {
            return kNoRead;
        }
        return n;
    }

    size_t readBytesField(size_t prefix_bytes, size_t wire_max, uint8_t *out, size_t out_cap)
    {
        const size_t cap = (out_cap < wire_max) ? out_cap : wire_max;
        const size_t n = lengthPrefixed(prefix_bytes, cap);
        if (n == kNoRead)
        {
            return 0U;
        }
        if (out != nullptr && n > 0U)
        {
            std::memcpy(out, &buf_[pos_], n);
        }
        pos_ += n;
        return n;
    }

    const uint8_t *buf_;
    size_t len_;
    size_t pos_;
    bool ok_;
};

/**
 * @brief Bounds-checked little-endian writer over a fixed buffer
 *
 * Mirrors Reader: the first write that would overflow is dropped and ok()
 * latches false.
 */
class Writer
{
  public:
    /**
     * @brief Construct a writer over a buffer
     *
     * @param buf Buffer to write into (may be null only when cap is 0)
     * @param cap Capacity of buf in bytes
     */
    Writer(uint8_t *buf, size_t cap)
        : buf_(buf), cap_(cap), pos_(0U), ok_(buf != nullptr || cap == 0U)
    {
    }

    /**
     * @brief Check whether every write so far fit
     * @return true when no write has overflowed
     */
    bool ok() const
    {
        return ok_;
    }

    /**
     * @brief Get the number of bytes written
     * @return Current write offset
     */
    size_t size() const
    {
        return pos_;
    }

    /// @brief Write a U8
    void u8(uint8_t value)
    {
        if (!take(1U))
        {
            return;
        }
        buf_[pos_] = value;
        pos_ += 1U;
    }

    /// @brief Write a BOOL
    void boolean(bool value)
    {
        u8(value ? 1U : 0U);
    }

    /// @brief Write a little-endian U16
    void u16(uint16_t value)
    {
        writeLe(value, 2U);
    }

    /// @brief Write a little-endian U24
    void u24(uint32_t value)
    {
        writeLe(value, 3U);
    }

    /// @brief Write a little-endian U32
    void u32(uint32_t value)
    {
        writeLe(value, 4U);
    }

    /// @brief Write a little-endian U64
    void u64(uint64_t value)
    {
        writeLe(value, 8U);
    }

    /// @brief Write an F32 (IEEE-754 single, little-endian)
    void f32(float value)
    {
        uint32_t bits = 0U;
        std::memcpy(&bits, &value, sizeof(bits));
        u32(bits);
    }

    /**
     * @brief Write a fixed-size byte run
     *
     * @param data Source bytes
     * @param n Number of bytes to write
     */
    void bytes(const uint8_t *data, size_t n)
    {
        if (n == 0U)
        {
            return;
        }
        if (data == nullptr || !take(n))
        {
            ok_ = false;
            return;
        }
        std::memcpy(&buf_[pos_], data, n);
        pos_ += n;
    }

    /**
     * @brief Write a U256 (32 bytes, wire order)
     * @param value Source buffer of 32 bytes
     */
    void u256(const uint8_t value[kU256Bytes])
    {
        bytes(value, kU256Bytes);
    }

    /**
     * @brief Write a STR0_255 from a NUL-terminated string
     * @param text Source string (nullptr writes an empty string)
     */
    void str0_255(const char *text)
    {
        const size_t n = (text != nullptr) ? std::strlen(text) : 0U;
        if (n > 255U)
        {
            ok_ = false;
            return;
        }
        u8(static_cast<uint8_t>(n));
        bytes(static_cast<const uint8_t *>(static_cast<const void *>(text)), n);
    }

    /**
     * @brief Write a B0_32 byte string
     * @param data Source bytes
     * @param n Number of bytes (must be <= 32)
     */
    void b0_32(const uint8_t *data, size_t n)
    {
        writeBytesField(1U, 32U, data, n);
    }

    /**
     * @brief Write a B0_64K byte string
     * @param data Source bytes
     * @param n Number of bytes (must be <= 65535)
     */
    void b0_64k(const uint8_t *data, size_t n)
    {
        writeBytesField(2U, 65535U, data, n);
    }

    /**
     * @brief Write the element count of a SEQ0_255
     * @param count Number of elements that follow
     */
    void seq0_255Count(uint8_t count)
    {
        u8(count);
    }

    /**
     * @brief Write an OPTION[u32]
     *
     * @param has_value true to emit the value, false to emit an empty option
     * @param value Value to emit when has_value is true
     */
    void optionU32(bool has_value, uint32_t value)
    {
        u8(has_value ? 1U : 0U);
        if (has_value)
        {
            u32(value);
        }
    }

  private:
    bool take(size_t n)
    {
        if (!ok_ || n > (cap_ - pos_))
        {
            ok_ = false;
            return false;
        }
        return true;
    }

    void writeLe(uint64_t value, size_t n)
    {
        if (!take(n))
        {
            return;
        }
        for (size_t i = 0U; i < n; i++)
        {
            buf_[pos_ + i] = static_cast<uint8_t>((value >> (8U * i)) & 0xFFU);
        }
        pos_ += n;
    }

    void writeBytesField(size_t prefix_bytes, size_t wire_max, const uint8_t *data, size_t n)
    {
        if (n > wire_max)
        {
            ok_ = false;
            return;
        }
        writeLe(static_cast<uint64_t>(n), prefix_bytes);
        bytes(data, n);
    }

    uint8_t *buf_;
    size_t cap_;
    size_t pos_;
    bool ok_;
};

/**
 * @brief Decode a frame header from the start of a buffer
 *
 * @param data Buffer positioned at a frame header
 * @param len Bytes available in data
 * @param out_header Receives the decoded header
 * @return true when a full header was present and decoded
 */
inline bool decodeFrameHeader(const uint8_t *data, size_t len, FrameHeader *out_header)
{
    if (data == nullptr || out_header == nullptr || len < kFrameHeaderBytes)
    {
        return false;
    }

    Reader reader(data, len);
    out_header->extension_type = reader.u16();
    out_header->msg_type = reader.u8();
    out_header->msg_length = reader.u24();

    return reader.ok();
}

/**
 * @brief Encode a frame header at the start of a buffer
 *
 * @param out Destination buffer
 * @param cap Capacity of out
 * @param header Header to encode
 * @return true when the header fit and was written
 */
inline bool encodeFrameHeader(uint8_t *out, size_t cap, const FrameHeader &header)
{
    if (header.msg_length > kMaxMsgLength)
    {
        return false;
    }

    Writer writer(out, cap);
    writer.u16(header.extension_type);
    writer.u8(header.msg_type);
    writer.u24(header.msg_length);

    return writer.ok();
}

} // namespace Sv2
} // namespace PMPool
