#pragma once
// Wire protocol: length-prefixed frames.
//
//   +----------------------+-------------------------+
//   | u32 length (big end) | payload (length bytes)  |
//   +----------------------+-------------------------+
//
// TCP is a byte stream: one read() may return half a frame or ten frames.
// parse_frame() is the single place that turns bytes back into messages.

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace net {

inline constexpr std::size_t kHeaderSize = 4;
inline constexpr std::uint32_t kDefaultMaxFrame = 1u << 20;  // 1 MiB

// Big-endian encode/decode with byte shifts: portable (no <endian.h>, which
// macOS and iOS lack) and compilers fold each into a single bswap/rev.
inline void put_u32(char* p, std::uint32_t v) noexcept {
    p[0] = static_cast<char>(v >> 24);
    p[1] = static_cast<char>(v >> 16);
    p[2] = static_cast<char>(v >> 8);
    p[3] = static_cast<char>(v);
}
inline std::uint32_t get_u32(const char* p) noexcept {
    const auto* b = reinterpret_cast<const unsigned char*>(p);
    return (std::uint32_t{b[0]} << 24) | (std::uint32_t{b[1]} << 16) |
           (std::uint32_t{b[2]} << 8) | std::uint32_t{b[3]};
}
inline void put_u64(char* p, std::uint64_t v) noexcept {
    put_u32(p, static_cast<std::uint32_t>(v >> 32));
    put_u32(p + 4, static_cast<std::uint32_t>(v));
}
inline std::uint64_t get_u64(const char* p) noexcept {
    return (std::uint64_t{get_u32(p)} << 32) | get_u32(p + 4);
}

enum class ParseResult { kNeedMore, kFrame, kError };

// Try to parse one frame from [data, data+len).
// On kFrame: `payload` views the payload and `consumed` is header+payload size.
// kError means the peer sent a length above `max_frame` (protocol violation;
// without this check a hostile client could make us allocate 4 GiB).
inline ParseResult parse_frame(const char* data, std::size_t len, std::uint32_t max_frame,
                               std::string_view& payload, std::size_t& consumed) noexcept {
    if (len < kHeaderSize) return ParseResult::kNeedMore;
    const std::uint32_t n = get_u32(data);
    if (n > max_frame) return ParseResult::kError;
    if (len - kHeaderSize < n) return ParseResult::kNeedMore;
    payload = std::string_view(data + kHeaderSize, n);
    consumed = kHeaderSize + n;
    return ParseResult::kFrame;
}

}  // namespace net
