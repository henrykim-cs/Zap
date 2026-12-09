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

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <latch>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "net/chunk_pool.hpp"
#include "net/common.hpp"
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
    bool json = false;
    std::string label;
};

struct Conn {
    explicit Conn(ChunkPool* p) : in(p), out(p) {}
    int fd = -1;
    bool connected = false;
    bool dead = false;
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
        : o_(o), nconns_(nconns), addr_(addr), ready_(ready), res_(res), pool_(16 * 1024) {}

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
        measure_from_ = start + static_cast<std::uint64_t>(o_.warmup * 1e9);
        const std::uint64_t end = measure_from_ + static_cast<std::uint64_t>(o_.duration * 1e9);
        for (auto& c : conns_)
            if (c->connected && !c->dead) fill(*c);

        epoll_event evs[512];
        for (;;) {
            const std::uint64_t now = now_ns();
            if (now >= end) break;
            const int n = ::epoll_wait(epfd_, evs, 512, 20);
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
        const std::uint64_t deadline = now_ns() + static_cast<std::uint64_t>(o_.connect_timeout * 1e9);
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

    void fill(Conn& c) {
        const std::size_t frame = kHeaderSize + o_.size;
        while (c.outstanding < o_.pipeline) {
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
};

void usage(const char* a) {
    std::fprintf(stderr,
                 "usage: %s [--host H] [--port N] [--conns N] [--threads N] [--duration S]\n"
                 "          [--warmup S] [--size BYTES>=16] [--pipeline N] [--json] [--label TEXT]\n",
                 a);
}

void print_pretty(const Options& o, const WorkerResult& t, double secs, double rps, double mbps, bool color) {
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
                                         p.muted(" MB/s each way")));
    lines.push_back(kv("latency µs", p.muted("p50 ") + us(h.percentile(0.50)) + dot + p.muted("p90 ") +
                                         us(h.percentile(0.90)) + dot + p.muted("p99 ") + us(h.percentile(0.99)) +
                                         dot + p.muted("p99.9 ") + us(h.percentile(0.999))));
    lines.push_back(kv("", p.muted("min ") + us(h.min()) + dot + p.muted("mean ") +
                               p.num(fixed(h.mean() / 1000.0, 1)) + dot + p.muted("max ") + us(h.max())));
    const std::string title = "load test · " + o.host + ":" + std::to_string(o.port);
    std::fputs(term::box(p, title, lines).c_str(), stdout);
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

    std::vector<WorkerResult> results(o.threads);
    std::vector<std::unique_ptr<Worker>> workers;
    std::latch ready(o.threads);
    for (unsigned t = 0; t < o.threads; ++t) {
        const unsigned n = o.conns / o.threads + (t < o.conns % o.threads ? 1 : 0);
        workers.push_back(std::make_unique<Worker>(o, n, addr, ready, results[t]));
    }
    std::vector<std::thread> threads;
    for (auto& w : workers) threads.emplace_back([&w] { w->run(); });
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

    const term::Mode mode = term::detect(stdout);
    if (o.json) {
        std::printf(
            "{\"label\":\"%s\",\"conns\":%u,\"threads\":%u,\"size\":%u,\"pipeline\":%u,\"connected\":%lu,"
            "\"connect_failed\":%lu,\"errors\":%lu,\"bad\":%lu,\"requests\":%lu,\"seconds\":%.3f,"
            "\"rps\":%.1f,\"mb_per_s\":%.2f,\"lat_us\":{\"min\":%.1f,\"mean\":%.1f,\"p50\":%.1f,"
            "\"p90\":%.1f,\"p99\":%.1f,\"p999\":%.1f,\"max\":%.1f}}\n",
            o.label.c_str(), o.conns, o.threads, o.size, o.pipeline, total.connected, total.connect_failed,
            total.errors, total.bad_responses, total.completed, secs, rps, mbps, us(h.min()), h.mean() / 1000.0,
            us(h.percentile(0.50)), us(h.percentile(0.90)), us(h.percentile(0.99)), us(h.percentile(0.999)),
            us(h.max()));
    } else if (mode.pretty) {
        print_pretty(o, total, secs, rps, mbps, mode.color);
    } else {
        std::printf("connections : %lu established, %lu failed, %lu errors, %lu bad responses\n", total.connected,
                    total.connect_failed, total.errors, total.bad_responses);
        std::printf("requests    : %lu in %.2fs  (%u B payload, pipeline %u)\n", total.completed, secs, o.size,
                    o.pipeline);
        std::printf("throughput  : %.0f req/s, %.2f MB/s (one direction)\n", rps, mbps);
        std::printf("latency (us): min %.1f  mean %.1f  p50 %.1f  p90 %.1f  p99 %.1f  p99.9 %.1f  max %.1f\n",
                    us(h.min()), h.mean() / 1000.0, us(h.percentile(0.50)), us(h.percentile(0.90)),
                    us(h.percentile(0.99)), us(h.percentile(0.999)), us(h.max()));
    }
    return (total.connected == 0 || total.bad_responses > 0) ? 1 : 0;
}
