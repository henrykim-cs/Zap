#include "net/cpu.hpp"

#include <sys/resource.h>
#include <unistd.h>

#if defined(__linux__)
#include <sched.h>
#endif

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "net/common.hpp"

namespace net {

#if defined(__linux__)
static_assert(kMaxCpus <= CPU_SETSIZE, "cpu_set_t is too small for kMaxCpus");
#endif

namespace {

bool parse_uint(std::string_view s, int& out) {
    if (s.empty() || s.size() > 6) return false;
    int v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + (c - '0');
    }
    out = v;
    return true;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\n')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\n')) s.remove_suffix(1);
    return s;
}

// Reads a small text file into `buf`. Returns the number of bytes read, or -1.
[[maybe_unused]] long read_small_file(const char* path, char* buf, std::size_t cap) {
    std::FILE* f = std::fopen(path, "r");
    if (!f) return -1;
    const std::size_t n = std::fread(buf, 1, cap - 1, f);
    std::fclose(f);
    buf[n] = '\0';
    return static_cast<long>(n);
}

}  // namespace

std::optional<std::vector<int>> parse_cpu_list(std::string_view text) {
    text = trim(text);
    if (text.empty()) return std::nullopt;
    std::vector<int> cpus;
    while (!text.empty()) {
        const std::size_t comma = text.find(',');
        const std::string_view item = trim(text.substr(0, comma));
        text = comma == std::string_view::npos ? std::string_view{} : text.substr(comma + 1);
        if (item.empty()) return std::nullopt;
        const std::size_t dash = item.find('-');
        int lo = 0;
        int hi = 0;
        if (dash == std::string_view::npos) {
            if (!parse_uint(item, lo)) return std::nullopt;
            hi = lo;
        } else if (!parse_uint(trim(item.substr(0, dash)), lo) || !parse_uint(trim(item.substr(dash + 1)), hi)) {
            return std::nullopt;
        }
        if (lo > hi || hi >= kMaxCpus) return std::nullopt;
        for (int c = lo; c <= hi; ++c) cpus.push_back(c);
        if (comma == std::string_view::npos) break;
        if (text.empty()) return std::nullopt;  // trailing comma
    }
    std::sort(cpus.begin(), cpus.end());
    cpus.erase(std::unique(cpus.begin(), cpus.end()), cpus.end());
    return cpus;
}

std::string format_cpu_list(const std::vector<int>& in) {
    std::vector<int> cpus = in;
    std::sort(cpus.begin(), cpus.end());
    cpus.erase(std::unique(cpus.begin(), cpus.end()), cpus.end());
    std::string out;
    for (std::size_t i = 0; i < cpus.size();) {
        std::size_t j = i;
        while (j + 1 < cpus.size() && cpus[j + 1] == cpus[j] + 1) ++j;
        if (!out.empty()) out += ',';
        out += std::to_string(cpus[i]);
        if (j > i) out += '-' + std::to_string(cpus[j]);
        i = j + 1;
    }
    return out;
}

#if defined(__linux__)

std::vector<int> current_affinity() {
    cpu_set_t set;
    CPU_ZERO(&set);
    std::vector<int> cpus;
    if (::sched_getaffinity(0, sizeof set, &set) != 0) return cpus;
    for (int c = 0; c < kMaxCpus; ++c)
        if (CPU_ISSET(c, &set)) cpus.push_back(c);
    return cpus;
}

std::vector<int> pin_to_cpus(const std::vector<int>& cpus) {
    cpu_set_t set;
    CPU_ZERO(&set);
    for (int c : cpus)
        if (c >= 0 && c < kMaxCpus) CPU_SET(c, &set);
    if (CPU_COUNT(&set) == 0) {
        errno = EINVAL;
        return {};
    }
    if (::sched_setaffinity(0, sizeof set, &set) != 0) return {};
    return current_affinity();
}

std::optional<double> process_cpu_seconds(int pid) {
    char path[64];
    std::snprintf(path, sizeof path, "/proc/%d/stat", pid);
    char buf[1024];
    if (read_small_file(path, buf, sizeof buf) <= 0) return std::nullopt;
    // "pid (comm) state ppid ...": comm may contain spaces and ')', so parse after the
    // last ')'. utime and stime are fields 14 and 15, i.e. the 12th and 13th after it.
    const char* p = std::strrchr(buf, ')');
    if (!p) return std::nullopt;
    ++p;
    unsigned long long utime = 0;
    unsigned long long stime = 0;
    for (int field = 3; field <= 15; ++field) {
        while (*p == ' ') ++p;
        if (*p == '\0') return std::nullopt;
        char* end = nullptr;
        const unsigned long long v = std::strtoull(p, &end, 10);
        if (field == 14) utime = v;
        if (field == 15) stime = v;
        while (*p != ' ' && *p != '\0') ++p;
    }
    const long ticks = ::sysconf(_SC_CLK_TCK);
    if (ticks <= 0) return std::nullopt;
    return static_cast<double>(utime + stime) / static_cast<double>(ticks);
}

std::optional<std::uint64_t> process_status_value(int pid, std::string_view key) {
    char path[64];
    std::snprintf(path, sizeof path, "/proc/%d/status", pid);
    std::FILE* f = std::fopen(path, "r");
    if (!f) return std::nullopt;
    char line[256];
    std::optional<std::uint64_t> value;
    while (std::fgets(line, sizeof line, f)) {
        const std::string_view l(line);
        if (l.size() > key.size() && l.substr(0, key.size()) == key && l[key.size()] == ':') {
            value = std::strtoull(line + key.size() + 1, nullptr, 10);
            break;
        }
    }
    std::fclose(f);
    return value;
}

std::optional<double> cpu_freq_mhz(int cpu) {
    char path[96];
    std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", cpu);
    char buf[64];
    if (read_small_file(path, buf, sizeof buf) <= 0) return std::nullopt;
    char* end = nullptr;
    const double khz = std::strtod(buf, &end);
    if (end == buf || khz <= 0) return std::nullopt;
    return khz / 1000.0;
}

#else  // Apple: no affinity, no /proc, no cpufreq

std::vector<int> current_affinity() {
    const long n = ::sysconf(_SC_NPROCESSORS_ONLN);
    std::vector<int> cpus;
    for (int c = 0; c < n && c < kMaxCpus; ++c) cpus.push_back(c);
    return cpus;
}

std::vector<int> pin_to_cpus(const std::vector<int>&) {
    errno = ENOTSUP;
    return {};
}

std::optional<double> process_cpu_seconds(int pid) {
    if (pid != static_cast<int>(::getpid())) return std::nullopt;
    rusage ru{};
    if (::getrusage(RUSAGE_SELF, &ru) != 0) return std::nullopt;
    auto sec = [](const timeval& tv) { return static_cast<double>(tv.tv_sec) + static_cast<double>(tv.tv_usec) / 1e6; };
    return sec(ru.ru_utime) + sec(ru.ru_stime);
}

std::optional<std::uint64_t> process_status_value(int pid, std::string_view key) {
    if (pid != static_cast<int>(::getpid())) return std::nullopt;
    if (key == "VmHWM") return peak_rss_bytes() / 1024;
    if (key == "VmRSS") return current_rss_bytes() / 1024;
    if (key == "Threads") return thread_count();
    return std::nullopt;
}

std::optional<double> cpu_freq_mhz(int) { return std::nullopt; }

#endif

}  // namespace net
