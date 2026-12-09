#pragma once
// Wire protocol: length-prefixed frames.
//
//   +----------------------+-------------------------+
//   | u32 length (big end) | payload (length bytes)  |
//   +----------------------+-------------------------+
//
// TCP is a byte stream: one read() may return half a frame or ten frames.
// parse_frame() is the single place that turns bytes back into messages.

#include <endian.h>

#include <cstdint>
#include <cstring>
#include <string_view>

namespace net {

inline constexpr std::size_t kHeaderSize = 4;
inline constexpr std::uint32_t kDefaultMaxFrame = 1u << 20;  // 1 MiB

inline void put_u32(char* p, std::uint32_t v) noexcept {
    v = htobe32(v);
    std::memcpy(p, &v, sizeof v);
}
inline std::uint32_t get_u32(const char* p) noexcept {
    std::uint32_t v;
    std::memcpy(&v, p, sizeof v);
    return be32toh(v);
}
inline void put_u64(char* p, std::uint64_t v) noexcept {
    v = htobe64(v);
    std::memcpy(p, &v, sizeof v);
}
inline std::uint64_t get_u64(const char* p) noexcept {
    std::uint64_t v;
    std::memcpy(&v, p, sizeof v);
    return be64toh(v);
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
