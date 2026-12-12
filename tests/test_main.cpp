// Unit + integration tests. No framework: each TEST is a function, CHECK
// failures are counted and reported, and the process exits non-zero on failure.
// Built normally and under ASan/UBSan and TSan (see README).

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <cerrno>
#include <thread>
#include <vector>

#include "dashboard_html.hpp"
#include "net/chunk_pool.hpp"
#include "net/cpu.hpp"
#include "net/platform.hpp"
#include "net/histogram.hpp"
#include "net/protocol.hpp"
#include "net/server.hpp"
#include "net/term.hpp"
#include "net/thread_pool.hpp"

namespace {
int g_failures = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "  CHECK failed %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

using TestFn = void (*)();
struct TestCase {
    const char* name;
    TestFn fn;
};
std::vector<TestCase>& registry() {
    static std::vector<TestCase> r;
    return r;
}
struct Registrar {
    Registrar(const char* n, TestFn f) { registry().push_back({n, f}); }
};
#define TEST(name)                                  \
    void name();                                    \
    Registrar reg_##name(#name, name);              \
    void name()

constexpr auto npos = std::string::npos;

// ---------------------------------------------------------------- cpu
TEST(cpu_list_parse_and_format) {
    using net::parse_cpu_list;
    CHECK(parse_cpu_list("0-3,6") == std::vector<int>({0, 1, 2, 3, 6}));
    CHECK(parse_cpu_list(" 7 ") == std::vector<int>({7}));
    CHECK(parse_cpu_list("4-5,2,4") == std::vector<int>({2, 4, 5}));  // sorted, duplicates dropped
    CHECK(!parse_cpu_list(""));
    CHECK(!parse_cpu_list("3-1"));
    CHECK(!parse_cpu_list("1,"));
    CHECK(!parse_cpu_list("a"));
    CHECK(!parse_cpu_list("-2"));
    CHECK(!parse_cpu_list("5000"));
    CHECK(net::format_cpu_list({6, 0, 1, 2, 3}) == "0-3,6");
    CHECK(net::format_cpu_list({4}) == "4");
    CHECK(net::format_cpu_list({}).empty());
}

TEST(cpu_pinning_and_process_accounting) {
    const std::vector<int> allowed = net::current_affinity();
    CHECK(!allowed.empty());
#if defined(__linux__)
    // Pin a fresh thread (the mask is per thread) to one allowed CPU and read it back.
    std::vector<int> pinned;
    std::thread([&] { pinned = net::pin_to_cpus({allowed.back()}); }).join();
    CHECK(pinned == std::vector<int>({allowed.back()}));
    CHECK(net::current_affinity() == allowed);  // the main thread is untouched
#else
    // Apple platforms have no affinity API: pinning must fail cleanly, not pretend.
    errno = 0;
    CHECK(net::pin_to_cpus({allowed.front()}).empty() && errno == ENOTSUP);
#endif
    CHECK(net::pin_to_cpus({}).empty());

    const auto before = net::process_cpu_seconds(static_cast<int>(::getpid()));
    CHECK(before.has_value());
    volatile std::uint64_t spin = 0;
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(60);
    while (std::chrono::steady_clock::now() < until) spin = spin + 1;
    const auto after = net::process_cpu_seconds(static_cast<int>(::getpid()));
    CHECK(after && before && *after >= *before);
    CHECK(net::process_status_value(static_cast<int>(::getpid()), "VmHWM").value_or(0) > 0);
    CHECK(net::process_status_value(static_cast<int>(::getpid()), "Threads").value_or(0) >= 1);
    CHECK(!net::process_status_value(static_cast<int>(::getpid()), "NoSuchField"));
    CHECK(!net::process_cpu_seconds(-1));
    (void)net::cpu_freq_mhz(allowed.front());  // may be absent (VMs); must not crash
}

// ---------------------------------------------------------------- protocol
TEST(protocol_roundtrip_and_partial) {
    std::string wire(4, '\0');
    net::put_u32(wire.data(), 5);
    wire += "hello";
    std::string_view p;
    std::size_t used = 0;
    for (std::size_t cut = 0; cut < wire.size(); ++cut)
        CHECK(net::parse_frame(wire.data(), cut, 1024, p, used) == net::ParseResult::kNeedMore);
    CHECK(net::parse_frame(wire.data(), wire.size(), 1024, p, used) == net::ParseResult::kFrame);
    CHECK(p == "hello");
    CHECK(used == 9);
}

TEST(protocol_rejects_oversized) {
    char hdr[4];
    net::put_u32(hdr, 2000);
    std::string_view p;
    std::size_t used;
    CHECK(net::parse_frame(hdr, 4, 1024, p, used) == net::ParseResult::kError);
}

// ---------------------------------------------------------------- memory
TEST(chunk_pool_reuses_chunks) {
    net::ChunkPool pool(1024, 4);
    std::vector<char*> got;
    for (int i = 0; i < 10; ++i) got.push_back(pool.acquire());
    CHECK(pool.in_use() == 10);
    CHECK(pool.slabs() == 3);  // 4 per slab
    for (char* c : got) CHECK(reinterpret_cast<std::uintptr_t>(c) % 64 == 0);
    char* first = got.back();
    for (char* c : got) pool.release(c);
    CHECK(pool.in_use() == 0);
    CHECK(pool.acquire() == first);  // LIFO free list: hottest chunk comes back first
    CHECK(pool.slabs() == 3);        // no new allocation
}

TEST(buffer_lazy_acquire_and_release) {
    net::ChunkPool pool(1024, 4);
    net::Buffer b(&pool);
    CHECK(b.capacity() == 0);
    b.append("abc", 3);
    CHECK(pool.in_use() == 1);
    CHECK(!b.on_heap());
    b.consume(3);
    b.shrink_if_empty();
    CHECK(pool.in_use() == 0);
    CHECK(b.capacity() == 0);
}

TEST(buffer_grows_to_heap_and_preserves_data) {
    net::ChunkPool pool(1024, 4);
    net::Buffer b(&pool);
    std::string expect;
    for (int i = 0; i < 5000; ++i) {
        char c = static_cast<char>('a' + i % 26);
        b.append(&c, 1);
        expect.push_back(c);
    }
    CHECK(b.on_heap());
    CHECK(pool.in_use() == 0);  // chunk handed back when we moved to heap
    CHECK(std::string(b.peek(), b.readable()) == expect);
    b.consume(1000);
    b.ensure_writable(10);  // compaction must keep the unread bytes
    CHECK(std::string(b.peek(), b.readable()) == expect.substr(1000));
}

// ---------------------------------------------------------------- histogram
TEST(histogram_percentiles_within_error) {
    net::Histogram h;
    for (std::uint64_t v = 1; v <= 100000; ++v) h.record(v);
    CHECK(h.count() == 100000);
    CHECK(h.min() == 1);
    CHECK(h.max() == 100000);
    auto close = [](double got, double want) { return got >= want && got <= want * 1.02; };
    CHECK(close(static_cast<double>(h.percentile(0.5)), 50000));
    CHECK(close(static_cast<double>(h.percentile(0.99)), 99000));
    for (std::size_t i = 1; i < net::Histogram::kBuckets; ++i)
        CHECK(net::Histogram::lower_edge(i) > net::Histogram::lower_edge(i - 1));
    for (std::uint64_t v : {0ull, 1ull, 127ull, 128ull, 1000ull, 123456789ull}) {
        auto i = net::Histogram::index_of(v);
        CHECK(net::Histogram::lower_edge(i) <= v && v <= net::Histogram::upper_edge(i));
    }
}

TEST(histogram_merge) {
    net::Histogram a, b;
    a.record(10);
    b.record(1000);
    a.merge(b);
    CHECK(a.count() == 2 && a.min() == 10 && a.max() == 1000);
}

// ---------------------------------------------------------------- thread pool
TEST(thread_pool_runs_everything) {
    std::atomic<int> sum{0};
    {
        net::ThreadPool pool(4);
        for (int i = 1; i <= 10000; ++i)
            while (!pool.submit([&sum, i] { sum.fetch_add(i, std::memory_order_relaxed); })) std::this_thread::yield();
        pool.shutdown();  // drains the queue before joining
    }
    CHECK(sum.load() == 10000 * 10001 / 2);
}

TEST(thread_pool_bounded_queue_rejects) {
    // Declared before the pool so they outlive it: the pool's destructor joins
    // the worker, which may still be reading `release` until it exits.
    std::atomic<bool> release{false};
    std::atomic<int> started{0};
    net::ThreadPool pool(1, 2);
    CHECK(pool.submit([&] {
        started = 1;
        while (!release) std::this_thread::yield();
    }));
    while (!started) std::this_thread::yield();
    CHECK(pool.submit([] {}));
    CHECK(pool.submit([] {}));
    CHECK(!pool.submit([] {}));  // queue bound reached -> caller gets backpressure
    release = true;
}

// ---------------------------------------------------------------- terminal
TEST(term_number_formatting) {
    using net::term::fixed;
    using net::term::group;
    CHECK(group(0) == "0");
    CHECK(group(999) == "999");
    CHECK(group(1000) == "1,000");
    CHECK(group(1234567) == "1,234,567");
    CHECK(fixed(1234.56, 1) == "1,234.6");
    CHECK(fixed(0.5, 2) == "0.50");
    CHECK(fixed(-12345.0, 0) == "-12,345");
}

TEST(term_visible_width_ignores_ansi) {
    const net::term::Painter colored(true), plain(false);
    const std::string s = colored.num("1,000") + colored.muted(" µs ·");
    CHECK(net::term::visible_width(s) == 10);  // "1,000" + " µs ·"
    CHECK(s.size() > 10);                      // escapes and multi-byte chars are really there
    CHECK(plain.num("1,000") == "1,000");      // no escapes when color is off
}

TEST(term_box_lines_align) {
    for (bool color : {false, true}) {
        const net::term::Painter p(color);
        const std::string b =
            net::term::box(p, "title", {p.num("12,345") + " req/s", "x", p.label("latency µs") + " p99"});
        std::size_t width = 0;
        int rows = 0;
        for (std::size_t start = 0; start < b.size();) {
            const std::size_t nl = b.find('\n', start);
            const std::size_t w = net::term::visible_width(std::string_view(b).substr(start, nl - start));
            if (rows++ == 0) width = w;
            CHECK(w == width);
            start = nl + 1;
        }
        CHECK(rows == 5);  // top border, three lines, bottom border
    }
}

// ---------------------------------------------------------------- integration
int connect_to(std::uint16_t port) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    net::set_nosigpipe(fd);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
        ::close(fd);
        return -1;
    }
    int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    timeval tv{5, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    return fd;
}

bool send_all(int fd, const char* p, std::size_t n) {
    while (n) {
        ssize_t r = ::send(fd, p, n, net::kSendFlags);
        if (r <= 0) return false;
        p += r;
        n -= static_cast<std::size_t>(r);
    }
    return true;
}

bool recv_all(int fd, char* p, std::size_t n) {
    while (n) {
        ssize_t r = ::recv(fd, p, n, 0);
        if (r <= 0) return false;
        p += r;
        n -= static_cast<std::size_t>(r);
    }
    return true;
}

std::string frame(const std::string& s) {
    std::string f(4, '\0');
    net::put_u32(f.data(), static_cast<std::uint32_t>(s.size()));
    return f + s;
}

struct RunningServer {
    explicit RunningServer(net::ServerConfig cfg) : server(prepare(cfg)) {
        server.start();
        thread = std::thread([this] { server.run(); });
    }
    ~RunningServer() {
        server.stop();
        thread.join();
    }
    static net::ServerConfig prepare(net::ServerConfig c) {
        c.port = 0;
        c.bind_addr = "127.0.0.1";
        c.http_port = 0;
        c.http_bind = "127.0.0.1";
        c.handle_signals = false;
        return c;
    }
    net::TcpServer server;
    std::thread thread;
};

void echo_suite(net::ServerConfig cfg) {
    RunningServer rs(cfg);
    const std::uint16_t port = rs.server.port();

    // 1. Byte-at-a-time writes: the server must reassemble frames.
    {
        int fd = connect_to(port);
        CHECK(fd >= 0);
        std::string f = frame("fragmented-hello");
        for (char c : f) CHECK(send_all(fd, &c, 1));
        std::string got(f.size(), '\0');
        CHECK(recv_all(fd, got.data(), got.size()));
        CHECK(got == f);
        ::close(fd);
    }
    // 2. Many pipelined frames in one write, varied sizes incl. empty and > chunk size.
    {
        int fd = connect_to(port);
        std::mt19937 rng(42);
        std::string wire;
        for (int i = 0; i < 300; ++i) {
            std::size_t n = (i % 50 == 0) ? 100000 : rng() % 300;
            std::string s(n, static_cast<char>('A' + i % 26));
            wire += frame(s);
        }
        CHECK(send_all(fd, wire.data(), wire.size()));
        std::string got(wire.size(), '\0');
        CHECK(recv_all(fd, got.data(), got.size()));
        CHECK(got == wire);  // also proves responses come back in order
        ::close(fd);
    }
    // 3. Many concurrent clients from many threads.
    {
        std::atomic<int> ok{0};
        std::vector<std::thread> ts;
        for (int t = 0; t < 16; ++t)
            ts.emplace_back([&, t] {
                std::vector<int> fds;
                for (int i = 0; i < 25; ++i) fds.push_back(connect_to(port));
                for (int round = 0; round < 20; ++round)
                    for (int fd : fds) {
                        std::string f = frame("t" + std::to_string(t) + "r" + std::to_string(round));
                        std::string got(f.size(), '\0');
                        if (send_all(fd, f.data(), f.size()) && recv_all(fd, got.data(), got.size()) && got == f)
                            ok.fetch_add(1);
                    }
                for (int fd : fds) ::close(fd);
            });
        for (auto& t : ts) t.join();
        CHECK(ok.load() == 16 * 25 * 20);
    }
    // 4. Oversized length prefix -> server closes the connection.
    {
        int fd = connect_to(port);
        char hdr[4];
        net::put_u32(hdr, 0x7fffffff);
        CHECK(send_all(fd, hdr, 4));
        char c;
        CHECK(::recv(fd, &c, 1, 0) == 0);  // orderly close
        ::close(fd);
    }
    // 5. Half-close: client sends then shuts down its write side; reply must still arrive.
    {
        int fd = connect_to(port);
        std::string f = frame("bye");
        CHECK(send_all(fd, f.data(), f.size()));
        ::shutdown(fd, SHUT_WR);
        std::string got(f.size(), '\0');
        CHECK(recv_all(fd, got.data(), got.size()));
        CHECK(got == f);
        ::close(fd);
    }
    // Let loops observe the closes, then check accounting.
    for (int i = 0; i < 100 && rs.server.snapshot().active != 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    auto s = rs.server.snapshot();
    CHECK(s.active == 0);
    CHECK(s.protocol_errors == 1);
    CHECK(s.chunks_in_use == 0);  // every buffer chunk returned to its pool
}

TEST(integration_inline_mode) {
    net::ServerConfig cfg;
    cfg.io_threads = 3;
    echo_suite(cfg);
}

TEST(integration_worker_pool_mode) {
    net::ServerConfig cfg;
    cfg.io_threads = 2;
    cfg.worker_threads = 4;
    cfg.work_us = 5;
    echo_suite(cfg);
}

// ---------------------------------------------------------------- HTTP dashboard endpoint
struct HttpResponse {
    int status = 0;
    std::string headers;
    std::string body;
};

HttpResponse http_request(std::uint16_t port, const std::string& raw) {
    HttpResponse r;
    const int fd = connect_to(port);
    if (fd < 0) return r;
    send_all(fd, raw.data(), raw.size());
    std::string all;
    char buf[4096];
    for (;;) {
        const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
        if (n <= 0) break;
        all.append(buf, static_cast<std::size_t>(n));
    }
    ::close(fd);
    const std::size_t sep = all.find("\r\n\r\n");
    if (sep == npos || all.size() < 12) return r;
    r.status = std::atoi(all.c_str() + 9);  // "HTTP/1.1 200 OK"
    r.headers = all.substr(0, sep);
    r.body = all.substr(sep + 4);
    return r;
}

HttpResponse http_get(std::uint16_t port, const std::string& path) {
    return http_request(port, "GET " + path + " HTTP/1.1\r\nHost: localhost\r\n\r\n");
}

// Numeric value of "key" inside the JSON object named "section".
long json_field(const std::string& body, const std::string& section, const std::string& key) {
    const std::size_t s = body.find("\"" + section + "\":");
    if (s == npos) return -1;
    const std::size_t k = body.find("\"" + key + "\":", s);
    if (k == npos) return -1;
    return std::atol(body.c_str() + k + key.size() + 3);
}

TEST(integration_dashboard_and_stats_endpoint) {
    net::ServerConfig cfg;
    cfg.io_threads = 2;
    cfg.http_enabled = true;
    RunningServer rs(cfg);
    const std::uint16_t hp = rs.server.http_port();
    CHECK(hp != 0);

    // An idle connection (like a browser's speculative pre-connect) must not
    // hold up other requests.
    const int idle = connect_to(hp);
    CHECK(idle >= 0);

    // Two live echo connections, one message each.
    const int a = connect_to(rs.server.port());
    const int b = connect_to(rs.server.port());
    for (int fd : {a, b}) {
        const std::string f = frame("ping");
        std::string got(f.size(), '\0');
        CHECK(send_all(fd, f.data(), f.size()) && recv_all(fd, got.data(), got.size()) && got == f);
    }

    const auto t0 = std::chrono::steady_clock::now();
    const HttpResponse st = http_get(hp, "/api/stats?t=1");
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(1000));
    CHECK(st.status == 200);
    CHECK(st.headers.find("application/json") != npos);
    CHECK(json_field(st.body, "totals", "active") == 2);
    CHECK(json_field(st.body, "totals", "messages") == 2);
    CHECK(json_field(st.body, "config", "io_threads") == 2);
    CHECK(st.body.find("\"loops\":[{") != npos);
    CHECK(st.body.back() == '}');

    const HttpResponse page = http_get(hp, "/");
    CHECK(page.status == 200);
    CHECK(page.body == net::kDashboardHtml);  // byte-identical to web/dashboard.html
    CHECK(page.headers.find("Content-Security-Policy") != npos);

    CHECK(http_get(hp, "/healthz").body == "ok\n");
    CHECK(http_get(hp, "/nope").status == 404);
    CHECK(http_request(hp, "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 0\r\n\r\n").status == 405);
    const HttpResponse head = http_request(hp, "HEAD /api/stats HTTP/1.1\r\nHost: x\r\n\r\n");
    CHECK(head.status == 200 && head.body.empty());
    CHECK(http_request(hp, "garbage\r\n\r\n").status == 400);

    ::close(idle);
    ::close(a);
    ::close(b);
}

}  // namespace

int main() {
    net::raise_fd_limit();  // the integration tests open a few hundred sockets at once
    for (auto& t : registry()) {
        const int before = g_failures;
        std::fprintf(stderr, "[ RUN  ] %s\n", t.name);
        t.fn();
        std::fprintf(stderr, "[ %s ] %s\n", g_failures == before ? " OK " : "FAIL", t.name);
    }
    std::fprintf(stderr, "%s: %d failure(s)\n", g_failures ? "FAILED" : "PASSED", g_failures);
    return g_failures ? 1 : 0;
}
