// linksim: a userspace link emulator. A TCP proxy that sits between a client and
// a server and makes the path between them behave like a wireless link: fixed
// round-trip delay, jitter, a shared bandwidth cap per direction, and packet loss.
//
//   ./linksim --listen-port 9100 --target-port 9000 --rtt-ms 25 --jitter-ms 8
//             --loss-pct 0.3 --up-mbit 40 --down-mbit 150
//
// Why a proxy and not `tc netem`: netem is the right tool, and scripts/netem_profiles.sh
// uses it where the kernel has it, but it needs root and the sch_netem module, which
// many VMs, containers and CI sandboxes lack. This tool runs anywhere, deterministically
// (--seed), and is the same code on x86-64 and ARM.
//
// Model (deliberately simple, and documented in the README):
//   * One-way delay = rtt/2 plus a random jitter in [-jitter/2, +jitter/2].
//   * Bandwidth is a single shared link per direction (a radio is shared by every
//     connection): each chunk occupies the link for bytes*8/rate seconds.
//   * Delivery stays in order per connection, like TCP, so a late chunk delays
//     everything behind it (head-of-line blocking).
//   * Loss: a chunk of n bytes spans ceil(n/1460) packets; if any is lost, delivery is
//     delayed by a retransmission penalty of max(3*RTT, 30 ms), capped at 200 ms. That sits
//     between a fast retransmit (about 1-2 RTT) and a retransmission timeout (>= 200 ms).
//     The proxy cannot drop real packets, because it terminates both TCP connections.
//   * The TCP handshake is not delayed (the kernel completes it with the proxy).
//
// Single-threaded epoll loop. Per-connection records are kept until exit (a test tool,
// a few hundred bytes each); their buffers and sockets are released when the connection closes.

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <queue>
#include <random>
#include <string>
#include <vector>

#include "net/common.hpp"

using namespace net;

namespace {

volatile std::sig_atomic_t g_stop = 0;
void on_signal(int) { g_stop = 1; }

struct Options {
    std::uint16_t listen_port = 9100;
    std::string target_host = "127.0.0.1";
    std::uint16_t target_port = 9000;
    double rtt_ms = 0;
    double jitter_ms = 0;
    double loss_pct = 0;
    double up_mbit = 0;    // client -> server; 0 = unlimited
    double down_mbit = 0;  // server -> client; 0 = unlimited
    unsigned seed = 1;
};

struct Chunk {
    std::uint64_t release_ns;
    std::string data;
};

struct Pair;

// One direction of one proxied connection.
struct Dir {
    Pair* owner = nullptr;
    int src = -1;
    int dst = -1;
    int dst_side = 0;  // index of dst in Pair::fd
    bool up = false;   // true = client -> server
    std::deque<Chunk> q;
    std::string pending;  // due for delivery, not yet written to dst
    std::uint64_t last_release = 0;
    bool src_eof = false;
    bool out_armed = false;
    bool half_closed = false;
};

struct EpTag {
    Pair* pair = nullptr;
    int side = 0;  // 0 = client fd, 1 = server fd
};

struct Pair {
    int fd[2] = {-1, -1};
    EpTag tag[2];
    Dir dir[2];  // dir[0]: client -> server (src fd[0]); dir[1]: server -> client (src fd[1])
    bool dead = false;
};

struct Due {
    std::uint64_t t;
    Dir* dir;
    bool operator>(const Due& o) const noexcept { return t > o.t; }
};

void set_nonblock(int fd) {
    const int fl = ::fcntl(fd, F_GETFL, 0);
    if (fl < 0 || ::fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) die("fcntl");
}

void nodelay(int fd) {
    int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
}

class Sim {
public:
    explicit Sim(const Options& o) : o_(o), rng_(o.seed) {}
    void run();

private:
    void accept_all();
    void on_event(EpTag* tag, std::uint32_t ev);
    void on_readable(Dir& d);
    void flush(Dir& d);
    void update_interest(Pair& p, int side);
    void close_pair(Pair& p);
    std::uint64_t schedule(Dir& d, std::size_t n);

    Options o_;
    std::mt19937_64 rng_;
    int ep_ = -1;
    int lfd_ = -1;
    std::vector<std::unique_ptr<Pair>> pairs_;
    std::priority_queue<Due, std::vector<Due>, std::greater<>> heap_;
    int tfd_ = -1;
    EpTag timer_tag_;  // epoll tag of the timerfd (identified by address)
    std::uint64_t free_up_ = 0;
    std::uint64_t free_down_ = 0;
    std::uint64_t bytes_up_ = 0, bytes_down_ = 0, lost_chunks_ = 0, chunks_ = 0, conns_ = 0;
};

// Monotonic time at which this chunk reaches the far end.
std::uint64_t Sim::schedule(Dir& d, std::size_t n) {
    const std::uint64_t now = now_ns();
    const double mbit = d.up ? o_.up_mbit : o_.down_mbit;
    std::uint64_t& link_free = d.up ? free_up_ : free_down_;

    std::uint64_t ser_ns = 0;
    if (mbit > 0) ser_ns = static_cast<std::uint64_t>(static_cast<double>(n) * 8.0 * 1e3 / mbit);
    link_free = std::max(now, link_free) + ser_ns;

    double delay_ms = o_.rtt_ms / 2.0;
    if (o_.jitter_ms > 0) {
        std::uniform_real_distribution<double> j(-o_.jitter_ms / 2.0, o_.jitter_ms / 2.0);
        delay_ms = std::max(0.0, delay_ms + j(rng_));
    }
    if (o_.loss_pct > 0) {
        const double packets = std::ceil(static_cast<double>(n) / 1460.0);
        const double p_chunk = 1.0 - std::pow(1.0 - o_.loss_pct / 100.0, packets);
        if (std::uniform_real_distribution<double>(0.0, 1.0)(rng_) < p_chunk) {
            delay_ms += std::min(200.0, std::max(30.0, 3.0 * o_.rtt_ms));
            ++lost_chunks_;
        }
    }
    std::uint64_t release = link_free + static_cast<std::uint64_t>(delay_ms * 1e6);
    release = std::max(release, d.last_release);  // TCP delivers in order
    d.last_release = release;
    return release;
}

// Re-register fd[side] with the events it currently needs: input while its own direction
// is still open, output while the direction that writes into it has unsent data.
void Sim::update_interest(Pair& p, int side) {
    if (p.dead) return;
    const Dir& reading = p.dir[side];       // src is fd[side]
    const Dir& writing = p.dir[1 - side];   // dst is fd[side]
    epoll_event ev{};
    ev.events = (reading.src_eof ? 0u : static_cast<std::uint32_t>(EPOLLIN)) |
                (writing.out_armed ? static_cast<std::uint32_t>(EPOLLOUT) : 0u);
    ev.data.ptr = &p.tag[side];
    ::epoll_ctl(ep_, EPOLL_CTL_MOD, p.fd[side], &ev);
}

void Sim::close_pair(Pair& p) {
    if (p.dead) return;
    p.dead = true;
    for (int i = 0; i < 2; ++i) {
        if (p.fd[i] >= 0) {
            ::epoll_ctl(ep_, EPOLL_CTL_DEL, p.fd[i], nullptr);
            ::close(p.fd[i]);
            p.fd[i] = -1;
        }
        p.dir[i].q.clear();
        p.dir[i].q.shrink_to_fit();
        std::string().swap(p.dir[i].pending);
    }
}

void Sim::flush(Dir& d) {
    Pair& p = *d.owner;
    if (p.dead) return;
    const std::uint64_t now = now_ns();
    while (!d.q.empty() && d.q.front().release_ns <= now) {
        d.pending += d.q.front().data;
        d.q.pop_front();
    }
    while (!d.pending.empty()) {
        const ssize_t w = ::send(d.dst, d.pending.data(), d.pending.size(), MSG_NOSIGNAL);
        if (w > 0) {
            d.pending.erase(0, static_cast<std::size_t>(w));
            continue;
        }
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (!d.out_armed) {
                d.out_armed = true;
                update_interest(p, d.dst_side);
            }
            return;
        }
        if (w < 0 && errno == EINTR) continue;
        close_pair(p);
        return;
    }
    if (d.out_armed) {
        d.out_armed = false;
        update_interest(p, d.dst_side);
    }
    if (d.src_eof && d.q.empty() && !d.half_closed) {
        ::shutdown(d.dst, SHUT_WR);
        d.half_closed = true;
        if (p.dir[0].half_closed && p.dir[1].half_closed) close_pair(p);
    }
}

void Sim::on_readable(Dir& d) {
    Pair& p = *d.owner;
    char buf[65536];
    for (int round = 0; round < 4 && !p.dead; ++round) {
        const ssize_t n = ::recv(d.src, buf, sizeof buf, 0);
        if (n > 0) {
            (d.up ? bytes_up_ : bytes_down_) += static_cast<std::uint64_t>(n);
            ++chunks_;
            const std::uint64_t release = schedule(d, static_cast<std::size_t>(n));
            d.q.push_back({release, std::string(buf, static_cast<std::size_t>(n))});
            heap_.push({release, &d});
            if (static_cast<std::size_t>(n) < sizeof buf) break;
            continue;
        }
        if (n == 0) {
            d.src_eof = true;
            heap_.push({std::max(d.last_release, now_ns()), &d});  // wake to deliver FIN in order
            update_interest(p, d.up ? 0 : 1);
            return;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) return;
        if (errno == EINTR) continue;
        close_pair(p);
        return;
    }
}

void Sim::on_event(EpTag* tag, std::uint32_t ev) {
    Pair& p = *tag->pair;
    if (p.dead) return;
    const int side = tag->side;
    if (ev & EPOLLERR) {
        close_pair(p);
        return;
    }
    if (ev & EPOLLOUT) flush(p.dir[1 - side]);
    if (!p.dead && (ev & (EPOLLIN | EPOLLHUP | EPOLLRDHUP)) && !p.dir[side].src_eof)
        on_readable(p.dir[side]);
}

void Sim::accept_all() {
    for (;;) {
        const int cfd = ::accept4(lfd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (cfd < 0) return;  // EAGAIN (or a transient error): try again on the next event

        const int sfd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(o_.target_port);
        if (sfd < 0 || ::inet_pton(AF_INET, o_.target_host.c_str(), &a.sin_addr) != 1 ||
            ::connect(sfd, reinterpret_cast<sockaddr*>(&a), sizeof a) < 0) {
            std::fprintf(stderr, "linksim: cannot reach target %s:%u: %s\n", o_.target_host.c_str(),
                         o_.target_port, std::strerror(errno));
            if (sfd >= 0) ::close(sfd);
            ::close(cfd);
            continue;
        }
        set_nonblock(sfd);
        nodelay(cfd);
        nodelay(sfd);

        auto pr = std::make_unique<Pair>();
        Pair& p = *pr;
        p.fd[0] = cfd;
        p.fd[1] = sfd;
        for (int i = 0; i < 2; ++i) {
            p.tag[i] = {&p, i};
            Dir& d = p.dir[i];
            d.owner = &p;
            d.up = (i == 0);
            d.src = p.fd[i];
            d.dst = p.fd[1 - i];
            d.dst_side = 1 - i;
            epoll_event ev{};
            ev.events = EPOLLIN;
            ev.data.ptr = &p.tag[i];
            if (::epoll_ctl(ep_, EPOLL_CTL_ADD, p.fd[i], &ev) < 0) die("epoll_ctl add");
        }
        pairs_.push_back(std::move(pr));
        ++conns_;
    }
}

void Sim::run() {
    lfd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (lfd_ < 0) die("socket");
    int one = 1;
    ::setsockopt(lfd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(o_.listen_port);
    if (::bind(lfd_, reinterpret_cast<sockaddr*>(&a), sizeof a) < 0) die("bind");
    if (::listen(lfd_, 4096) < 0) die("listen");

    ep_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (ep_ < 0) die("epoll_create1");
    epoll_event lev{};
    lev.events = EPOLLIN;
    lev.data.ptr = nullptr;  // null tag = the listener
    if (::epoll_ctl(ep_, EPOLL_CTL_ADD, lfd_, &lev) < 0) die("epoll_ctl listen");

    std::fprintf(stderr,
                 "linksim: 127.0.0.1:%u -> %s:%u  rtt %.1f ms  jitter %.1f ms  loss %.2f%%  "
                 "up %.1f Mbit/s  down %.1f Mbit/s\n",
                 o_.listen_port, o_.target_host.c_str(), o_.target_port, o_.rtt_ms, o_.jitter_ms,
                 o_.loss_pct, o_.up_mbit, o_.down_mbit);

    // Delivery times are kept with nanosecond precision by one timerfd armed for the
    // earliest due chunk, so a plain epoll_wait works on every Linux and Android
    // kernel (epoll_pwait2 needs Linux 5.11 and is missing from older Android libcs).
    tfd_ = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (tfd_ < 0) die("timerfd_create");
    epoll_event tev{};
    tev.events = EPOLLIN;
    tev.data.ptr = &timer_tag_;
    if (::epoll_ctl(ep_, EPOLL_CTL_ADD, tfd_, &tev) < 0) die("epoll_ctl timer");
    std::uint64_t armed_for = 0;  // 0 = disarmed

    epoll_event evs[256];
    while (!g_stop) {
        const std::uint64_t due = heap_.empty() ? 0 : std::max<std::uint64_t>(heap_.top().t, 1);
        if (due != armed_for) {
            itimerspec its{};  // all zero disarms the timer
            its.it_value.tv_sec = static_cast<time_t>(due / 1'000'000'000ull);
            its.it_value.tv_nsec = static_cast<long>(due % 1'000'000'000ull);
            if (::timerfd_settime(tfd_, TFD_TIMER_ABSTIME, &its, nullptr) < 0) die("timerfd_settime");
            armed_for = due;
        }
        const int n = ::epoll_wait(ep_, evs, 256, -1);
        if (n < 0 && errno != EINTR) die("epoll_wait");
        if (n < 0) continue;
        for (int i = 0; i < n; ++i) {
            auto* tag = static_cast<EpTag*>(evs[i].data.ptr);
            if (tag == nullptr) {
                accept_all();
            } else if (tag == &timer_tag_) {
                std::uint64_t expirations = 0;
                [[maybe_unused]] const ssize_t r = ::read(tfd_, &expirations, sizeof expirations);
                armed_for = 0;  // a fired absolute timer is spent; re-arm on the next pass
            } else {
                on_event(tag, evs[i].events);
            }
        }
        while (!heap_.empty() && heap_.top().t <= now_ns()) {
            Dir* d = heap_.top().dir;
            heap_.pop();
            flush(*d);
        }
    }
    std::fprintf(stderr,
                 "linksim: %llu connections, %llu B up, %llu B down, %llu chunks, %llu delayed by loss\n",
                 static_cast<unsigned long long>(conns_), static_cast<unsigned long long>(bytes_up_),
                 static_cast<unsigned long long>(bytes_down_), static_cast<unsigned long long>(chunks_),
                 static_cast<unsigned long long>(lost_chunks_));
    for (auto& p : pairs_) close_pair(*p);
    ::close(lfd_);
    ::close(tfd_);
    ::close(ep_);
}

void usage(const char* argv0) {
    std::fprintf(stderr,
                 "usage: %s [--listen-port N] [--target-host H] [--target-port N] [--rtt-ms X]\n"
                 "          [--jitter-ms X] [--loss-pct X] [--up-mbit X] [--down-mbit X] [--seed N]\n"
                 "up = client to server, down = server to client; 0 Mbit/s means unlimited.\n",
                 argv0);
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
        if (a == "--listen-port") o.listen_port = static_cast<std::uint16_t>(std::atoi(next()));
        else if (a == "--target-host") o.target_host = next();
        else if (a == "--target-port") o.target_port = static_cast<std::uint16_t>(std::atoi(next()));
        else if (a == "--rtt-ms") o.rtt_ms = std::atof(next());
        else if (a == "--jitter-ms") o.jitter_ms = std::atof(next());
        else if (a == "--loss-pct") o.loss_pct = std::atof(next());
        else if (a == "--up-mbit") o.up_mbit = std::atof(next());
        else if (a == "--down-mbit") o.down_mbit = std::atof(next());
        else if (a == "--seed") o.seed = static_cast<unsigned>(std::atoi(next()));
        else {
            usage(argv[0]);
            return a == "--help" ? 0 : 2;
        }
    }
    struct sigaction sa{};
    sa.sa_handler = on_signal;
    ::sigemptyset(&sa.sa_mask);
    ::sigaction(SIGINT, &sa, nullptr);
    ::sigaction(SIGTERM, &sa, nullptr);
    ::signal(SIGPIPE, SIG_IGN);

    Sim sim(o);
    sim.run();
    return 0;
}
