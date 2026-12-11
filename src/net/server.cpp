#include "net/server.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdio>
#include <stdexcept>
#include <thread>

#include "dashboard_html.hpp"  // generated from web/dashboard.html by CMake
#include "net/common.hpp"
#include "net/cpu.hpp"
#include "net/term.hpp"

namespace net {

namespace {
enum Tag : std::uintptr_t { kListen = 1, kStop = 2, kSignal = 3 };

void* tag(Tag t) { return reinterpret_cast<void*>(static_cast<std::uintptr_t>(t)); }

std::string kv(const term::Painter& p, std::string_view key, const std::string& value) {
    return p.label(term::pad_right(key, 13)) + value;
}
}  // namespace

TcpServer::TcpServer(ServerConfig cfg) : cfg_(std::move(cfg)) {
    if (cfg_.io_threads == 0) {
        // One loop per CPU this process may run on, which respects --cpus and cpusets
        // (hardware_concurrency counts every online CPU, pinned or not).
        const std::size_t allowed = current_affinity().size();
        cfg_.io_threads = allowed > 0 ? static_cast<unsigned>(allowed) : std::max(1u, std::thread::hardware_concurrency());
    }
    // A partially received frame must fit under the backpressure threshold,
    // otherwise pausing reads would deadlock the connection.
    if (cfg_.high_water < 2ull * cfg_.max_frame + 8) cfg_.high_water = 2ull * cfg_.max_frame + 8;
}

TcpServer::~TcpServer() {
    shutdown_threads();
    for (int fd : {listen_fd_, epfd_, stopfd_, sigfd_, reserve_fd_})
        if (fd >= 0) ::close(fd);
}

void TcpServer::start() {
    if (started_) return;
    started_ = true;
    start_ns_ = now_ns();

    listen_fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listen_fd_ < 0) die("socket");
    int one = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(cfg_.port);
    if (::inet_pton(AF_INET, cfg_.bind_addr.c_str(), &addr.sin_addr) != 1)
        throw std::invalid_argument("bad bind address: " + cfg_.bind_addr);
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) < 0) die("bind");
    if (::listen(listen_fd_, cfg_.backlog) < 0) die("listen");
    socklen_t len = sizeof addr;
    ::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len);
    bound_port_ = ntohs(addr.sin_port);

    reserve_fd_ = ::open("/dev/null", O_RDONLY | O_CLOEXEC);

    epfd_ = ::epoll_create1(EPOLL_CLOEXEC);
    stopfd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (epfd_ < 0 || stopfd_ < 0) die("epoll/eventfd");
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.ptr = tag(kListen);
    ::epoll_ctl(epfd_, EPOLL_CTL_ADD, listen_fd_, &ev);
    ev.data.ptr = tag(kStop);
    ::epoll_ctl(epfd_, EPOLL_CTL_ADD, stopfd_, &ev);

    if (cfg_.handle_signals) {
        // Block SIGINT/SIGTERM in *this* thread before spawning any others so
        // every thread inherits the mask; the acceptor reads them via signalfd
        // instead of running code in an async signal handler.
        sigset_t mask;
        sigemptyset(&mask);
        sigaddset(&mask, SIGINT);
        sigaddset(&mask, SIGTERM);
        pthread_sigmask(SIG_BLOCK, &mask, nullptr);
        sigfd_ = ::signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
        if (sigfd_ < 0) die("signalfd");
        ev.data.ptr = tag(kSignal);
        ::epoll_ctl(epfd_, EPOLL_CTL_ADD, sigfd_, &ev);
    }
    ::signal(SIGPIPE, SIG_IGN);

    if (cfg_.worker_threads > 0) workers_ = std::make_unique<ThreadPool>(cfg_.worker_threads, cfg_.worker_queue);
    for (unsigned i = 0; i < cfg_.io_threads; ++i) {
        loops_.push_back(std::make_unique<EventLoop>(i, cfg_, workers_.get()));
        loops_.back()->start();
    }
    if (cfg_.http_enabled) {
        admin_ = std::make_unique<AdminHttpServer>(cfg_.http_bind, cfg_.http_port, kDashboardHtml,
                                                   [this] { return stats_json(); });
        admin_->start();
    }
}

void TcpServer::stop() {
    std::uint64_t one = 1;
    if (stopfd_ >= 0) [[maybe_unused]] auto r = ::write(stopfd_, &one, sizeof one);
}

void TcpServer::accept_all() {
    for (;;) {
        const int fd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd >= 0) {
            int one = 1;
            // Small request/response messages: disable Nagle so replies aren't held back.
            ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
            loops_[next_loop_]->add_connection(fd);
            next_loop_ = (next_loop_ + 1) % loops_.size();
            continue;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return;
        accept_errors_.fetch_add(1, std::memory_order_relaxed);
        if (errno == EMFILE || errno == ENFILE) {
            // Out of fds: the pending connection would keep the listen socket
            // readable forever (busy loop). Free our spare fd, accept and drop
            // the client so it gets a clean close, then re-reserve.
            ::close(reserve_fd_);
            int victim = ::accept(listen_fd_, nullptr, nullptr);
            if (victim >= 0) ::close(victim);
            reserve_fd_ = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
            return;
        }
        if (errno == ECONNABORTED || errno == EPROTO) continue;
        std::perror("accept4");
        return;
    }
}

void TcpServer::run() {
    print_banner();
    const int timeout_ms = cfg_.stats_interval_s > 0 ? static_cast<int>(cfg_.stats_interval_s * 1000) : -1;
    ServerSnapshot prev = snapshot();
    std::uint64_t prev_t = now_ns();
    bool running = true;
    epoll_event events[8];

    while (running) {
        const int n = ::epoll_wait(epfd_, events, 8, timeout_ms);
        if (n < 0 && errno != EINTR) die("epoll_wait(acceptor)");
        for (int i = 0; i < n; ++i) {
            const auto t = static_cast<Tag>(reinterpret_cast<std::uintptr_t>(events[i].data.ptr));
            if (t == kListen) {
                accept_all();
            } else if (t == kStop) {
                running = false;
            } else if (t == kSignal) {
                signalfd_siginfo si{};
                [[maybe_unused]] auto r = ::read(sigfd_, &si, sizeof si);
                const term::Mode m = term::detect(stderr);
                const term::Painter p(m.color);
                std::fprintf(stderr, "\n%s%s%s\n", p.label("●").c_str(),
                             p.muted(" signal ").c_str(),
                             (p.num(std::to_string(si.ssi_signo)) + p.muted(" received, shutting down")).c_str());
                running = false;
            }
        }
        if (cfg_.stats_interval_s > 0) {
            const std::uint64_t t = now_ns();
            const double dt = static_cast<double>(t - prev_t) / 1e9;
            if (dt >= cfg_.stats_interval_s) {
                ServerSnapshot cur = snapshot();
                print_stats(cur, prev, dt);
                prev = cur;
                prev_t = t;
            }
        }
    }
    ::close(listen_fd_);
    listen_fd_ = -1;
    shutdown_threads();
    print_final(snapshot());
}

void TcpServer::shutdown_threads() {
    // Order matters: the HTTP thread reads loop stats, workers post into
    // loops, so stop HTTP first, then drain workers, then stop the loops.
    if (admin_) admin_->stop();
    if (workers_) workers_->shutdown();
    for (auto& l : loops_) l->stop();
    for (auto& l : loops_) l->join();
}

ServerSnapshot TcpServer::snapshot() const {
    ServerSnapshot s;
    constexpr auto r = std::memory_order_relaxed;
    for (const auto& l : loops_) {
        const LoopStats& ls = l->stats();
        s.accepted += ls.accepted.load(r);
        s.closed += ls.closed.load(r);
        s.active += ls.active.load(r);
        s.messages += ls.messages.load(r);
        s.bytes_in += ls.bytes_in.load(r);
        s.bytes_out += ls.bytes_out.load(r);
        s.protocol_errors += ls.protocol_errors.load(r);
        s.pool_rejections += ls.pool_rejections.load(r);
        s.read_pauses += ls.read_pauses.load(r);
        s.chunks_in_use += ls.chunks_in_use.load(r);
        s.chunk_bytes_reserved += ls.chunk_bytes_reserved.load(r);
    }
    s.accept_errors = accept_errors_.load(r);
    s.worker_queue_depth = workers_ ? workers_->queue_depth() : 0;
    s.rss_bytes = current_rss_bytes();
    s.peak_rss_bytes = peak_rss_bytes();
    s.threads = thread_count();
    return s;
}

std::string TcpServer::stats_json() const {
    // Every value is a number or a validated IPv4 address, so no escaping is needed.
    const ServerSnapshot s = snapshot();
    const std::uint64_t now = now_ns();
    std::string j;
    j.reserve(1024 + 160 * loops_.size());
    char buf[1024];
    std::snprintf(buf, sizeof buf,
                  "{\"name\":\"tcp_server\",\"mono_ms\":%.3f,\"uptime_s\":%.3f,\"pid\":%d,\"listen\":\"%s:%u\","
                  "\"config\":{\"io_threads\":%u,\"workers\":%u,\"work_us\":%u,\"block_us\":%u,\"max_frame\":%u,"
                  "\"high_water\":%zu,\"chunk_size\":%zu,\"worker_queue\":%zu},",
                  static_cast<double>(now) / 1e6, static_cast<double>(now - start_ns_) / 1e9, ::getpid(),
                  cfg_.bind_addr.c_str(), bound_port_, cfg_.io_threads, cfg_.worker_threads, cfg_.work_us,
                  cfg_.block_us, cfg_.max_frame, cfg_.high_water, cfg_.chunk_size, cfg_.worker_queue);
    j += buf;
    std::snprintf(buf, sizeof buf,
                  "\"totals\":{\"accepted\":%lu,\"closed\":%lu,\"active\":%lu,\"messages\":%lu,\"bytes_in\":%lu,"
                  "\"bytes_out\":%lu,\"protocol_errors\":%lu,\"pool_rejections\":%lu,\"read_pauses\":%lu,"
                  "\"accept_errors\":%lu,\"chunks_in_use\":%lu,\"chunk_bytes_reserved\":%lu,"
                  "\"worker_queue_depth\":%zu,\"rss_bytes\":%zu,\"peak_rss_bytes\":%zu,\"threads\":%zu},",
                  s.accepted, s.closed, s.active, s.messages, s.bytes_in, s.bytes_out, s.protocol_errors,
                  s.pool_rejections, s.read_pauses, s.accept_errors, s.chunks_in_use, s.chunk_bytes_reserved,
                  s.worker_queue_depth, s.rss_bytes, s.peak_rss_bytes, s.threads);
    j += buf;
    j += "\"loops\":[";
    constexpr auto r = std::memory_order_relaxed;
    for (std::size_t i = 0; i < loops_.size(); ++i) {
        const LoopStats& ls = loops_[i]->stats();
        std::snprintf(buf, sizeof buf,
                      "%s{\"active\":%lu,\"messages\":%lu,\"bytes_in\":%lu,\"bytes_out\":%lu,\"chunks_in_use\":%lu}",
                      i ? "," : "", ls.active.load(r), ls.messages.load(r), ls.bytes_in.load(r),
                      ls.bytes_out.load(r), ls.chunks_in_use.load(r));
        j += buf;
    }
    j += "]}";
    return j;
}

void TcpServer::print_banner() const {
    const term::Mode m = term::detect(stderr);
    const std::string host = cfg_.http_bind == "0.0.0.0" ? "localhost" : cfg_.http_bind;
    if (!m.pretty) {
        std::fprintf(stderr, "listening on %s:%u  io_threads=%u workers=%u work_us=%u block_us=%u cpus=%s\n",
                     cfg_.bind_addr.c_str(), bound_port_, cfg_.io_threads, cfg_.worker_threads, cfg_.work_us,
                     cfg_.block_us, format_cpu_list(current_affinity()).c_str());
        if (admin_) std::fprintf(stderr, "dashboard on http://%s:%u/\n", host.c_str(), admin_->port());
        return;
    }
    const term::Painter p(m.color);
    const std::string dot = p.muted("  ·  ");
    std::vector<std::string> lines;
    lines.push_back(kv(p, "listening", p.accent(cfg_.bind_addr + ":" + std::to_string(bound_port_))));
    lines.push_back(kv(p, "threads", p.num(std::to_string(cfg_.io_threads)) + p.muted(" event loops") + dot +
                                         p.num(std::to_string(cfg_.worker_threads)) + p.muted(" workers") + dot +
                                         p.muted("cpus ") + p.num(format_cpu_list(current_affinity()))));
    if (cfg_.work_us || cfg_.block_us)
        lines.push_back(kv(p, "simulated", p.num(std::to_string(cfg_.work_us)) + p.muted(" µs CPU") + dot +
                                               p.num(std::to_string(cfg_.block_us)) + p.muted(" µs blocking")));
    if (admin_)
        lines.push_back(kv(p, "dashboard", p.accent("http://" + host + ":" + std::to_string(admin_->port()) + "/")));
    lines.push_back(kv(p, "stop", p.muted("Ctrl-C drains connections and exits")));
    std::fputs(term::box(p, "tcp_server", lines).c_str(), stderr);
}

void TcpServer::print_stats(const ServerSnapshot& c, const ServerSnapshot& prev, double dt) const {
    const term::Mode m = term::detect(stderr);
    const double msgs = static_cast<double>(c.messages - prev.messages) / dt;
    const double in = static_cast<double>(c.bytes_in - prev.bytes_in) / dt;
    const double out = static_cast<double>(c.bytes_out - prev.bytes_out) / dt;
    if (!m.pretty) {
        std::fprintf(stderr,
                     "[stats] conns=%lu msgs/s=%.0f in=%.1fMB/s out=%.1fMB/s chunks=%lu (reserved %.1fMB) "
                     "queue=%zu rss=%.1fMB\n",
                     c.active, msgs, in / 1e6, out / 1e6, c.chunks_in_use, c.chunk_bytes_reserved / 1e6,
                     c.worker_queue_depth, c.rss_bytes / 1e6);
        return;
    }
    const term::Painter p(m.color);
    const std::string gap = "   ";
    std::string line = "  " + p.label("●") + " " + p.num(term::group(c.active)) + p.muted(" conns") + gap +
                       p.num(term::fixed(msgs, 0)) + p.muted(" msg/s") + gap + p.muted("in ") +
                       p.num(term::fixed(in / 1e6, 1)) + p.muted(" MB/s") + gap + p.muted("out ") +
                       p.num(term::fixed(out / 1e6, 1)) + p.muted(" MB/s") + gap + p.muted("rss ") +
                       p.num(term::fixed(c.rss_bytes / 1e6, 1)) + p.muted(" MB") + gap + p.muted("buffers ") +
                       p.num(term::group(c.chunks_in_use)) + p.muted(" in use") + gap + p.muted("queue ") +
                       p.num(term::group(c.worker_queue_depth));
    std::fprintf(stderr, "%s\n", line.c_str());
}

void TcpServer::print_final(const ServerSnapshot& s) const {
    const term::Mode m = term::detect(stderr);
    if (!m.pretty) {
        std::fprintf(stderr,
                     "final: accepted=%lu messages=%lu in=%.1fMB out=%.1fMB proto_err=%lu pool_reject=%lu "
                     "read_pauses=%lu accept_err=%lu peak_rss=%.1fMB\n",
                     s.accepted, s.messages, s.bytes_in / 1e6, s.bytes_out / 1e6, s.protocol_errors,
                     s.pool_rejections, s.read_pauses, s.accept_errors, s.peak_rss_bytes / 1e6);
        return;
    }
    const term::Painter p(m.color);
    const std::string dot = p.muted("  ·  ");
    std::vector<std::string> lines;
    lines.push_back(kv(p, "accepted", p.num(term::group(s.accepted)) + p.muted(" connections")));
    lines.push_back(kv(p, "messages", p.num(term::group(s.messages)) + dot + p.num(term::fixed(s.bytes_in / 1e6, 1)) +
                                          p.muted(" MB in") + dot + p.num(term::fixed(s.bytes_out / 1e6, 1)) +
                                          p.muted(" MB out")));
    lines.push_back(kv(p, "errors", p.num(term::group(s.protocol_errors)) + p.muted(" protocol") + dot +
                                        p.num(term::group(s.accept_errors)) + p.muted(" accept") + dot +
                                        p.num(term::group(s.pool_rejections)) + p.muted(" pool rejections")));
    lines.push_back(kv(p, "backpressure", p.num(term::group(s.read_pauses)) + p.muted(" read pauses")));
    lines.push_back(kv(p, "peak memory", p.num(term::fixed(s.peak_rss_bytes / 1e6, 1)) + p.muted(" MB RSS")));
    std::fputs(term::box(p, "shutdown", lines).c_str(), stderr);
}

}  // namespace net
