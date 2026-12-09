#include "net/common.hpp"

#include <unistd.h>

#include <cstdio>

namespace net {

namespace {
std::size_t read_status_value(const char* key) {
    std::FILE* f = std::fopen("/proc/self/status", "r");
    if (!f) return 0;
    char line[256];
    std::size_t value = 0;
    const std::size_t klen = std::strlen(key);
    while (std::fgets(line, sizeof line, f)) {
        if (std::strncmp(line, key, klen) == 0) {
            std::sscanf(line + klen, " %zu", &value);
            break;
        }
    }
    std::fclose(f);
    return value;
}
}  // namespace

std::size_t current_rss_bytes() { return read_status_value("VmRSS:") * 1024; }
std::size_t peak_rss_bytes() { return read_status_value("VmHWM:") * 1024; }
std::size_t thread_count() { return read_status_value("Threads:"); }

}  // namespace net
