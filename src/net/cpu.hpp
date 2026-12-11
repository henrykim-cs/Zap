#pragma once
// CPU affinity and per-process CPU accounting, for Linux and Android.
//
// Pinning is per thread in the kernel: sched_setaffinity(0, ...) changes the calling
// thread, and threads it starts afterwards inherit the mask. Calling pin_to_cpus() at
// the top of main(), before any other thread exists, therefore pins the whole program.
// Android's libc has no pthread_setaffinity_np, which is why this uses sched_setaffinity.
//
// Apple platforms have no CPU affinity at all (the scheduler places threads by quality
// of service instead): there pin_to_cpus() fails with ENOTSUP, current_affinity() lists
// every CPU, the process readers work for the calling process only, and cpu_freq_mhz()
// returns nothing.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace net {

inline constexpr int kMaxCpus = 1024;

// Parses a kernel-style CPU list such as "0-3,6" or "7" into sorted, unique CPU numbers.
// Returns nullopt for bad syntax, a reversed range, or a CPU number >= kMaxCpus.
std::optional<std::vector<int>> parse_cpu_list(std::string_view text);

// The compact form of a CPU list: {0, 1, 2, 3, 6} -> "0-3,6".
std::string format_cpu_list(const std::vector<int>& cpus);

// CPUs the calling thread may run on (sorted). Empty if the kernel call fails.
std::vector<int> current_affinity();

// Restricts the calling thread, and every thread it starts later, to `cpus`. The kernel
// intersects the request with the process's cpuset (Android places processes in
// cpusets), so this returns the CPUs actually allowed afterwards. Returns an empty
// vector, with errno set, if the request was rejected, for example because none of the
// requested CPUs is allowed.
std::vector<int> pin_to_cpus(const std::vector<int>& cpus);

// User plus system CPU time of a whole process (all its threads), from /proc/PID/stat.
std::optional<double> process_cpu_seconds(int pid);

// A "Key:  value" field from /proc/PID/status, e.g. "VmHWM" (in kB) or "Threads".
std::optional<std::uint64_t> process_status_value(int pid, std::string_view key);

// Current clock of one CPU in MHz, from cpufreq. nullopt where cpufreq is not exposed
// (many VMs and containers) or not readable.
std::optional<double> cpu_freq_mhz(int cpu);

}  // namespace net
