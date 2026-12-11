#include "net/common.hpp"

#include <unistd.h>

#include <cstdio>

#if defined(__APPLE__)
#include <mach/mach.h>
#endif

namespace net {

#if defined(__APPLE__)

// macOS and iOS have no /proc; the Mach task APIs report the same numbers.
namespace {
bool task_memory(mach_task_basic_info& info) {
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    return ::task_info(::mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count) ==
           KERN_SUCCESS;
}
}  // namespace

std::size_t current_rss_bytes() {
    mach_task_basic_info info{};
    return task_memory(info) ? static_cast<std::size_t>(info.resident_size) : 0;
}

std::size_t peak_rss_bytes() {
    mach_task_basic_info info{};
    return task_memory(info) ? static_cast<std::size_t>(info.resident_size_max) : 0;
}

std::size_t thread_count() {
    thread_act_array_t threads = nullptr;
    mach_msg_type_number_t n = 0;
    if (::task_threads(::mach_task_self(), &threads, &n) != KERN_SUCCESS) return 0;
    for (mach_msg_type_number_t i = 0; i < n; ++i) ::mach_port_deallocate(::mach_task_self(), threads[i]);
    ::vm_deallocate(::mach_task_self(), reinterpret_cast<vm_address_t>(threads), n * sizeof(thread_act_t));
    return n;
}

#else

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

#endif

}  // namespace net
