#pragma once
// Small shared utilities: clocks, cache-line constants, error helpers.

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>

namespace net {

// Most x86-64 / ARM64 cores use 64-byte cache lines. Per-thread counters are
// padded to this so two threads never write the same line (false sharing).
inline constexpr std::size_t kCacheLine = 64;

inline std::uint64_t now_ns() noexcept {
    timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ull +
           static_cast<std::uint64_t>(ts.tv_nsec);
}

[[noreturn]] inline void die(const char* what) {
    std::fprintf(stderr, "fatal: %s: %s\n", what, std::strerror(errno));
    std::exit(1);
}

// Resident set size in bytes (/proc on Linux, Mach task info on Apple). 0 if unavailable.
std::size_t current_rss_bytes();
// Peak resident set size in bytes (VmHWM on Linux).
std::size_t peak_rss_bytes();
// Number of threads in this process.
std::size_t thread_count();

}  // namespace net
