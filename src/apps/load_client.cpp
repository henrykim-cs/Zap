// load_client: closed-loop load generator with per-request latency.
//
// Opens C connections spread over T threads (each thread runs its own epoll
// loop), keeps `pipeline` requests in flight per connection, and records the
// round-trip time of every response into a per-thread histogram. Histograms
// are merged at the end, so the hot path shares nothing between threads.
//
// Each request payload starts with [u64 send_ts_ns][u64 seq]; the server
// echoes it back, so latency is computed from the response alone.
//
//   ./load_client --conns 1000 --threads 2 --duration 10 --size 64 --pipeline 1
//
// Options for efficiency measurements (used by scripts/bench_android.py):
//   --rate R          cap the total send rate at R requests/s (a token bucket per thread),
//                     to compare CPU use at the same load
//   --cpus LIST       run the client only on these CPUs
//   --server-pid PID  report that process's CPU time, peak memory and threads over the
//                     measured window, and requests per CPU-second
//   --sample-cpus L   average the clock of these CPUs over the window (cpufreq)

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <latch>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "net/chunk_pool.hpp"
#include "net/common.hpp"
#include "net/cpu.hpp"
#include "net/histogram.hpp"
#include "net/protocol.hpp"
#include "net/term.hpp"

using namespace net;

namespace {

struct Options {
    std::string host = "127.0.0.1";
    std::uint16_t port = 9000;
    unsigned conns = 100;
    unsigned threads = 2;
    double duration = 10;
    double warmup = 2;
    unsigned size = 64;  // payload bytes (>= 16)
    unsigned pipeline = 1;
    double connect_timeout = 15;
    double rate = 0;  // total requests/s across all connections; 0 = as fast as replies allow
    bool json = false;
    std::string label;
    std::vector<int> cpus;         // pin the client here (empty = no pinning)
    int server_pid = 0;            // sample this process during the window (0 = off)
    std::vector<int> sample_cpus;  // average these CPUs' clocks during the window
};

std::uint64_t to_ns(double seconds) { return static_cast<std::uint64_t>(seconds * 1e9); }

struct Conn {
    explicit Conn(ChunkPool* p) : in(p), out(p) {}
    int fd = -1;
    bool connected = false;
    bool dead = false;
    bool waiting = false;  // queued for a rate-limit token
    unsigned outstanding = 0;
    std::uint64_t seq = 0;
    Buffer in;
    Buffer out;
};

struct alignas(kCacheLine) WorkerResult {
    Histogram hist;
    std::uint64_t completed = 0;
    std::uint64_t bytes = 0;
    std::uint64_t connected = 0;
    std::uint64_t connect_failed = 0;
    std::uint64_t errors = 0;
    std::uint64_t bad_responses = 0;
    double measured_s = 0;
};

class Worker {
public:
    Worker(const Options& o, unsigned nconns, const sockaddr_in& addr, std::latch& ready, WorkerResult& res)
        : o_(o), nconns_(nconns), addr_(addr), ready_(ready), res_(res), pool_(16 * 1024) {
        if (o.rate > 0) {
            const double per_thread = o.rate / o.threads;
            rate_per_ns_ = per_thread / 1e9;
            burst_ = std::max(1.0, per_thread * 0.002);  // at most 2 ms of sends banked
        }
    }

    void run() {
        epfd_ = ::epoll_create1(EPOLL_CLOEXEC);
        if (epfd_ < 0) die("epoll_create1");
        conns_.reserve(nconns_);
        for (unsigned i = 0; i < nconns_; ++i) open_conn();

        // Phase 1: wait until every connection is established (or failed),
        // then rendezvous with the other threads so load starts all at once.
        connect_phase();
        ready_.arrive_and_wait();

        // Phase 2: traffic.
        const std::uint64_t start = now_ns();
        measure_from_ = start + to_ns(o_.warmup);
        const std::uint64_t end = measure_from_ + to_ns(o_.duration);
        refill_ns_ = start;
        tokens_ = burst_;
        for (auto& c : conns_)
            if (c->connected && !c->dead) fill(*c);

        epoll_event evs[512];
        for (;;) {
            const std::uint64_t now = now_ns();
            if (now >= end) break;
            const int n = ::epoll_wait(epfd_, evs, 512, wait_ms());
            for (int i = 0; i < n; ++i) {
                Conn& c = *static_cast<Conn*>(evs[i].data.ptr);
                if (c.dead) continue;
                if (evs[i].events & (EPOLLERR | EPOLLHUP)) {
                    kill(c);
                    continue;
                }
                if (evs[i].events & EPOLLIN) on_read(c);
                if (!c.dead && (evs[i].events & EPOLLOUT)) flush(c);
            }
            if (rate_per_ns_ > 0) release_waiting();
        }
        res_.measured_s = static_cast<double>(end - measure_from_) / 1e9;
        for (auto& c : conns_)
            if (c->fd >= 0) ::close(c->fd);
        ::close(epfd_);
    }

private:
    void open_conn() {
        auto c = std::make_unique<Conn>(&pool_);
        c->fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (c->fd < 0) {
            ++res_.connect_failed;
            c->dead = true;
            conns_.push_back(std::move(c));
            return;
        }
        int one = 1;
        ::setsockopt(c->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        int r = ::connect(c->fd, reinterpret_cast<const sockaddr*>(&addr_), sizeof addr_);
        if (r < 0 && errno != EINPROGRESS) {
            ++res_.connect_failed;
            ::close(c->fd);
            c->fd = -1;
            c->dead = true;
            conns_.push_back(std::move(c));
            return;
        }
        epoll_event ev{};
        // Registered once, never modified: with edge triggering an always-on
        // EPOLLOUT costs nothing until the socket goes from full to writable.
        ev.events = EPOLLIN | EPOLLOUT | EPOLLET;
        ev.data.ptr = c.get();
        ::epoll_ctl(epfd_, EPOLL_CTL_ADD, c->fd, &ev);
        if (r == 0) {
            c->connected = true;
            ++res_.connected;
        }
        conns_.push_back(std::move(c));
    }

    void connect_phase() {
        const std::uint64_t deadline = now_ns() + to_ns(o_.connect_timeout);
        auto pending = [&] {
            unsigned p = 0;
            for (auto& c : conns_) p += (!c->connected && !c->dead);
            return p;
        };
        epoll_event evs[512];
        while (pending() > 0 && now_ns() < deadline) {
            const int n = ::epoll_wait(epfd_, evs, 512, 50);
            for (int i = 0; i < n; ++i) {
                Conn& c = *static_cast<Conn*>(evs[i].data.ptr);
                if (c.connected || c.dead) continue;
                int err = 0;
                socklen_t len = sizeof err;
                ::getsockopt(c.fd, SOL_SOCKET, SO_ERROR, &err, &len);
                if (err != 0 || (evs[i].events & (EPOLLERR | EPOLLHUP))) {
                    ++res_.connect_failed;
                    kill(c, /*count_error=*/false);
                } else if (evs[i].events & EPOLLOUT) {
                    c.connected = true;
                    ++res_.connected;
                }
            }
        }
        for (auto& c : conns_)
            if (!c->connected && !c->dead) {
                ++res_.connect_failed;
                kill(*c, false);
            }
    }

    // --- rate limit: a token bucket per thread -------------------------------------
    void refill() {
        const std::uint64_t now = now_ns();
        tokens_ = std::min(burst_, tokens_ + static_cast<double>(now - refill_ns_) * rate_per_ns_);
        refill_ns_ = now;
    }

    bool take_token() {
        refill();
        if (tokens_ < 1.0) return false;
        tokens_ -= 1.0;
        return true;
    }

    // Lets queued connections send, oldest first, as far as the bucket allows.
    void release_waiting() {
        while (!waiting_.empty()) {
            refill();
            if (tokens_ < 1.0) return;
            Conn* c = waiting_.front();
            waiting_.pop_front();
            c->waiting = false;
            if (!c->dead) fill(*c);
        }
    }

    // How long epoll may sleep: until the next token is due when connections are waiting.
    int wait_ms() const {
        if (rate_per_ns_ <= 0 || waiting_.empty()) return 20;
        const double ns = std::max(0.0, 1.0 - tokens_) / rate_per_ns_;
        return std::clamp(static_cast<int>(std::ceil(ns / 1e6)), 1, 20);
    }

    void fill(Conn& c) {
        const std::size_t frame = kHeaderSize + o_.size;
        while (c.outstanding < o_.pipeline) {
            if (rate_per_ns_ > 0 && !take_token()) {
                if (!c.waiting) {
                    c.waiting = true;
                    waiting_.push_back(&c);
                }
                break;
            }
            c.out.ensure_writable(frame);
            char* p = c.out.write_ptr();
            put_u32(p, o_.size);
            put_u64(p + 4, now_ns());
            put_u64(p + 12, c.seq++);
            std::memset(p + 20, 'x', o_.size - 16);
            c.out.commit(frame);
            ++c.outstanding;
        }
        flush(c);
    }

    void flush(Conn& c) {
        while (c.out.readable() > 0) {
            const ssize_t n = ::send(c.fd, c.out.peek(), c.out.readable(), MSG_NOSIGNAL);
            if (n > 0) {
                c.out.consume(static_cast<std::size_t>(n));
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
            kill(c);
            return;
        }
        c.out.shrink_if_empty();
    }

    void on_read(Conn& c) {
        for (;;) {
            c.in.ensure_writable(4096);
            const std::size_t want = c.in.writable();
            const ssize_t n = ::recv(c.fd, c.in.write_ptr(), want, 0);
            if (n > 0) {
                c.in.commit(static_cast<std::size_t>(n));
                if (static_cast<std::size_t>(n) < want) break;
                continue;
            }
            if (n == 0) {
                kill(c);
                return;
            }
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            kill(c);
            return;
        }
        const std::uint64_t now = now_ns();
        bool got_any = false;
        for (;;) {
            std::string_view payload;
            std::size_t consumed = 0;
            const auto r = parse_frame(c.in.peek(), c.in.readable(), kDefaultMaxFrame, payload, consumed);
            if (r != ParseResult::kFrame) break;
            if (payload.size() != o_.size) {
                ++res_.bad_responses;
            } else {
                const std::uint64_t sent = get_u64(payload.data());
                if (sent >= measure_from_) {  // only count requests *sent* after warmup
                    res_.hist.record(now - sent);
                    ++res_.completed;
                    res_.bytes += consumed;
                }
            }
            c.in.consume(consumed);
            if (c.outstanding > 0) --c.outstanding;
            got_any = true;
        }
        c.in.shrink_if_empty();
        if (got_any) fill(c);
    }

    void kill(Conn& c, bool count_error = true) {
        if (c.dead) return;
        if (count_error) ++res_.errors;
        c.dead = true;
        ::epoll_ctl(epfd_, EPOLL_CTL_DEL, c.fd, nullptr);
        ::close(c.fd);
        c.fd = -1;
    }

    const Options& o_;
    unsigned nconns_;
    sockaddr_in addr_;
    std::latch& ready_;
    WorkerResult& res_;
    ChunkPool pool_;
    int epfd_ = -1;
    std::uint64_t measure_from_ = 0;
    std::vector<std::unique_ptr<Conn>> conns_;
    double rate_per_ns_ = 0;  // 0 = no rate limit
    double burst_ = 1;
    double tokens_ = 0;
    std::uint64_t refill_ns_ = 0;
    std::deque<Conn*> waiting_;
};

// What the sampler thread measured over the same window the workers count.
struct Sample {
    bool server_ok = false;
    double server_cpu_s = 0;
    std::uint64_t server_peak_rss_kb = 0;
    std::uint64_t server_threads = 0;
    double client_cpu_s = 0;
    double window_s = 0;
    std::vector<std::pair<int, double>> mhz;  // CPU, mean clock in MHz
};

double self_cpu_seconds() {
    rusage ru{};
    ::getrusage(RUSAGE_SELF, &ru);
    auto sec = [](const timeval& tv) { return static_cast<double>(tv.tv_sec) + static_cast<double>(tv.tv_usec) / 1e6; };
    return sec(ru.ru_utime) + sec(ru.ru_stime);
}

void sleep_until_ns(std::uint64_t t) {
    const std::uint64_t now = now_ns();
    if (t > now) std::this_thread::sleep_for(std::chrono::nanoseconds(t - now));
}

// Joins the start rendezvous like a worker, then samples at the start and end of the
// measured window (and the CPU clocks every 100 ms in between).
void sample_window(const Options& o, std::latch& ready, Sample& out) {
    ready.arrive_and_wait();
    const std::uint64_t from = now_ns() + to_ns(o.warmup);
    const std::uint64_t to = from + to_ns(o.duration);
    sleep_until_ns(from);

    const std::optional<double> s0 = o.server_pid > 0 ? process_cpu_seconds(o.server_pid) : std::nullopt;
    const double c0 = self_cpu_seconds();
    std::vector<double> sum(o.sample_cpus.size(), 0.0);
    std::vector<unsigned> count(o.sample_cpus.size(), 0);
    for (;;) {
        for (std::size_t i = 0; i < o.sample_cpus.size(); ++i)
            if (const auto f = cpu_freq_mhz(o.sample_cpus[i])) {
                sum[i] += *f;
                ++count[i];
            }
        const std::uint64_t now = now_ns();
        if (now >= to) break;
        sleep_until_ns(std::min<std::uint64_t>(to, now + 100'000'000));
    }
    const std::optional<double> s1 = o.server_pid > 0 ? process_cpu_seconds(o.server_pid) : std::nullopt;
    out.client_cpu_s = self_cpu_seconds() - c0;
    out.window_s = o.duration;
    if (s0 && s1) {
        out.server_ok = true;
        out.server_cpu_s = *s1 - *s0;
        out.server_peak_rss_kb = process_status_value(o.server_pid, "VmHWM").value_or(0);
        out.server_threads = process_status_value(o.server_pid, "Threads").value_or(0);
    }
    for (std::size_t i = 0; i < o.sample_cpus.size(); ++i)
        if (count[i] > 0) out.mhz.emplace_back(o.sample_cpus[i], sum[i] / count[i]);
}

double mean_mhz(const Sample& s) {
    double total = 0;
    for (const auto& [cpu, mhz] : s.mhz) total += mhz;
    return s.mhz.empty() ? 0 : total / static_cast<double>(s.mhz.size());
}

void usage(const char* a) {
    std::fprintf(stderr,
                 "usage: %s [--host H] [--port N] [--conns N] [--threads N] [--duration S]\n"
                 "          [--warmup S] [--size BYTES>=16] [--pipeline N] [--rate REQ_PER_S]\n"
                 "          [--cpus LIST] [--server-pid PID] [--sample-cpus LIST] [--json] [--label TEXT]\n",
                 a);
}

void print_pretty(const Options& o, const WorkerResult& t, const Sample& s, double secs, double rps, double mbps,
                  bool color) {
    using term::fixed;
    using term::group;
    const term::Painter p(color);
    const Histogram& h = t.hist;
    auto us = [&](std::uint64_t ns) { return p.num(fixed(static_cast<double>(ns) / 1000.0, 1)); };
    auto kv = [&](std::string_view key, const std::string& v) { return p.label(term::pad_right(key, 13)) + v; };
    const std::string dot = p.muted("  ·  ");
    std::vector<std::string> lines;
    lines.push_back(kv("connections", p.num(group(t.connected)) + p.muted(" established") + dot +
                                          p.num(group(t.connect_failed)) + p.muted(" failed") + dot +
                                          p.num(group(t.errors)) + p.muted(" errors") + dot +
                                          p.num(group(t.bad_responses)) + p.muted(" bad")));
    lines.push_back(kv("requests", p.num(group(t.completed)) + p.muted(" in ") + p.num(fixed(secs, 2)) +
                                       p.muted(" s") + dot + p.num(group(o.size)) + p.muted(" B payload") + dot +
                                       p.muted("pipeline ") + p.num(group(o.pipeline))));
    lines.push_back(kv("throughput", p.num(fixed(rps, 0)) + p.muted(" req/s") + dot + p.num(fixed(mbps, 2)) +
                                         p.muted(" MB/s each way") +
                                         (o.rate > 0 ? dot + p.muted("capped at ") + p.num(fixed(o.rate, 0)) : "")));
    lines.push_back(kv("latency µs", p.muted("p50 ") + us(h.percentile(0.50)) + dot + p.muted("p90 ") +
                                         us(h.percentile(0.90)) + dot + p.muted("p99 ") + us(h.percentile(0.99)) +
                                         dot + p.muted("p99.9 ") + us(h.percentile(0.999))));
    lines.push_back(kv("", p.muted("min ") + us(h.min()) + dot + p.muted("mean ") +
                               p.num(fixed(h.mean() / 1000.0, 1)) + dot + p.muted("max ") + us(h.max())));
    if (s.server_ok && s.server_cpu_s > 0)
        lines.push_back(kv("server cpu", p.num(fixed(s.server_cpu_s / s.window_s, 2)) + p.muted(" cores") + dot +
                                             p.num(fixed(t.completed / s.server_cpu_s, 0)) +
                                             p.muted(" req per CPU-second") + dot +
                                             p.num(fixed(s.server_peak_rss_kb / 1024.0, 1)) + p.muted(" MB peak")));
    if (!s.mhz.empty())
        lines.push_back(kv("cpu clock", p.num(fixed(mean_mhz(s), 0)) + p.muted(" MHz mean on CPUs ") +
                                            p.num(format_cpu_list(o.sample_cpus))));
    const std::string title = "load test · " + o.host + ":" + std::to_string(o.port);
    std::fputs(term::box(p, title, lines).c_str(), stdout);
}

std::vector<int> cpu_list_arg(const char* flag, const char* text) {
    const auto cpus = parse_cpu_list(text);
    if (!cpus) {
        std::fprintf(stderr, "bad %s list '%s' (expected e.g. 4-7 or 0,2)\n", flag, text);
        std::exit(2);
    }
    return *cpus;
}

}  // namespace

int main(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> const char* {
            if (i + 1 >= argc) {
                usage(argv[0]);
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--host") o.host = next();
        else if (a == "--port") o.port = static_cast<std::uint16_t>(std::atoi(next()));
        else if (a == "--conns") o.conns = static_cast<unsigned>(std::atoi(next()));
        else if (a == "--threads") o.threads = static_cast<unsigned>(std::atoi(next()));
        else if (a == "--duration") o.duration = std::atof(next());
        else if (a == "--warmup") o.warmup = std::atof(next());
        else if (a == "--size") o.size = static_cast<unsigned>(std::atoi(next()));
        else if (a == "--pipeline") o.pipeline = static_cast<unsigned>(std::atoi(next()));
        else if (a == "--rate") o.rate = std::max(0.0, std::atof(next()));
        else if (a == "--cpus") o.cpus = cpu_list_arg("--cpus", next());
        else if (a == "--server-pid") o.server_pid = std::atoi(next());
        else if (a == "--sample-cpus") o.sample_cpus = cpu_list_arg("--sample-cpus", next());
        else if (a == "--label") o.label = next();
        else if (a == "--json") o.json = true;
        else {
            usage(argv[0]);
            return 2;
        }
    }
    o.size = std::max(o.size, 16u);
    o.threads = std::max(1u, std::min(o.threads, o.conns));
    o.pipeline = std::max(1u, o.pipeline);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(o.port);
    if (::inet_pton(AF_INET, o.host.c_str(), &addr.sin_addr) != 1) {
        std::fprintf(stderr, "bad host %s\n", o.host.c_str());
        return 2;
    }

    // Pin before any thread exists, so every worker inherits the mask.
    if (!o.cpus.empty()) {
        const std::vector<int> got = pin_to_cpus(o.cpus);
        if (got.empty()) {
            std::fprintf(stderr, "cannot run on CPUs %s: %s\n", format_cpu_list(o.cpus).c_str(), std::strerror(errno));
            return 1;
        }
        if (got != o.cpus)
            std::fprintf(stderr, "note: running on CPUs %s; the others are outside this process's cpuset\n",
                         format_cpu_list(got).c_str());
    }
    if (o.server_pid > 0 && !process_cpu_seconds(o.server_pid))
        std::fprintf(stderr, "warning: cannot read /proc/%d/stat; server CPU will not be reported\n", o.server_pid);
    const bool sampling = o.server_pid > 0 || !o.sample_cpus.empty();

    std::vector<WorkerResult> results(o.threads);
    std::vector<std::unique_ptr<Worker>> workers;
    std::latch ready(static_cast<std::ptrdiff_t>(o.threads + (sampling ? 1 : 0)));
    for (unsigned t = 0; t < o.threads; ++t) {
        const unsigned n = o.conns / o.threads + (t < o.conns % o.threads ? 1 : 0);
        workers.push_back(std::make_unique<Worker>(o, n, addr, ready, results[t]));
    }
    Sample sample;
    std::vector<std::thread> threads;
    for (auto& w : workers) threads.emplace_back([&w] { w->run(); });
    if (sampling) threads.emplace_back([&] { sample_window(o, ready, sample); });
    for (auto& t : threads) t.join();

    WorkerResult total;
    for (auto& r : results) {
        total.hist.merge(r.hist);
        total.completed += r.completed;
        total.bytes += r.bytes;
        total.connected += r.connected;
        total.connect_failed += r.connect_failed;
        total.errors += r.errors;
        total.bad_responses += r.bad_responses;
        total.measured_s = std::max(total.measured_s, r.measured_s);
    }
    const double secs = total.measured_s > 0 ? total.measured_s : 1;
    const double rps = total.completed / secs;
    const double mbps = total.bytes / secs / 1e6;
    const Histogram& h = total.hist;
    auto us = [](std::uint64_t ns) { return ns / 1000.0; };
    const std::string client_cpus = format_cpu_list(current_affinity());

    const term::Mode mode = term::detect(stdout);
    if (o.json) {
        std::string j;
        char buf[1024];
        std::snprintf(
            buf, sizeof buf,
            "{\"label\":\"%s\",\"conns\":%u,\"threads\":%u,\"size\":%u,\"pipeline\":%u,\"rate\":%.1f,"
            "\"cpus\":\"%s\",\"connected\":%lu,\"connect_failed\":%lu,\"errors\":%lu,\"bad\":%lu,\"requests\":%lu,"
            "\"seconds\":%.3f,\"rps\":%.1f,\"mb_per_s\":%.2f,\"lat_us\":{\"min\":%.1f,\"mean\":%.1f,\"p50\":%.1f,"
            "\"p90\":%.1f,\"p99\":%.1f,\"p999\":%.1f,\"max\":%.1f}",
            o.label.c_str(), o.conns, o.threads, o.size, o.pipeline, o.rate, client_cpus.c_str(), total.connected,
            total.connect_failed, total.errors, total.bad_responses, total.completed, secs, rps, mbps, us(h.min()),
            h.mean() / 1000.0, us(h.percentile(0.50)), us(h.percentile(0.90)), us(h.percentile(0.99)),
            us(h.percentile(0.999)), us(h.max()));
        j += buf;
        if (sampling) {
            std::snprintf(buf, sizeof buf, ",\"client_cpu_s\":%.3f", sample.client_cpu_s);
            j += buf;
        }
        if (sample.server_ok) {
            const double per_cpu_s = sample.server_cpu_s > 0 ? total.completed / sample.server_cpu_s : 0;
            std::snprintf(buf, sizeof buf,
                          ",\"server\":{\"pid\":%d,\"cpu_s\":%.3f,\"cpu_util\":%.4f,\"req_per_cpu_s\":%.1f,"
                          "\"peak_rss_kb\":%lu,\"threads\":%lu}",
                          o.server_pid, sample.server_cpu_s, sample.server_cpu_s / sample.window_s, per_cpu_s,
                          static_cast<unsigned long>(sample.server_peak_rss_kb),
                          static_cast<unsigned long>(sample.server_threads));
            j += buf;
        }
        if (!sample.mhz.empty()) {
            std::snprintf(buf, sizeof buf, ",\"mhz\":{\"mean\":%.1f,\"cpus\":{", mean_mhz(sample));
            j += buf;
            for (std::size_t i = 0; i < sample.mhz.size(); ++i) {
                std::snprintf(buf, sizeof buf, "%s\"%d\":%.1f", i ? "," : "", sample.mhz[i].first,
                              sample.mhz[i].second);
                j += buf;
            }
            j += "}}";
        }
        j += "}\n";
        std::fputs(j.c_str(), stdout);
    } else if (mode.pretty) {
        print_pretty(o, total, sample, secs, rps, mbps, mode.color);
    } else {
        std::printf("connections : %lu established, %lu failed, %lu errors, %lu bad responses\n", total.connected,
                    total.connect_failed, total.errors, total.bad_responses);
        std::printf("requests    : %lu in %.2fs  (%u B payload, pipeline %u)\n", total.completed, secs, o.size,
                    o.pipeline);
        std::printf("throughput  : %.0f req/s, %.2f MB/s (one direction)\n", rps, mbps);
        std::printf("latency (us): min %.1f  mean %.1f  p50 %.1f  p90 %.1f  p99 %.1f  p99.9 %.1f  max %.1f\n",
                    us(h.min()), h.mean() / 1000.0, us(h.percentile(0.50)), us(h.percentile(0.90)),
                    us(h.percentile(0.99)), us(h.percentile(0.999)), us(h.max()));
        if (sample.server_ok && sample.server_cpu_s > 0)
            std::printf("server cpu  : %.2f cores, %.0f req per CPU-second, peak RSS %.1f MB\n",
                        sample.server_cpu_s / sample.window_s, total.completed / sample.server_cpu_s,
                        sample.server_peak_rss_kb / 1024.0);
        if (!sample.mhz.empty())
            std::printf("cpu clock   : %.0f MHz mean on CPUs %s\n", mean_mhz(sample),
                        format_cpu_list(o.sample_cpus).c_str());
    }
    return (total.connected == 0 || total.bad_responses > 0) ? 1 : 0;
}
