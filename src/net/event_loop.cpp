#include "net/event_loop.hpp"

#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <thread>

#include "net/protocol.hpp"

namespace net {

namespace {
constexpr int kMaxEvents = 256;
constexpr std::size_t kMinReadSpace = 2048;
constexpr std::size_t kConnSlab = 256;

// Stand-in for real request handling.
//  * work_us : burn CPU (parsing, risk checks, compression...)
//  * block_us: block the thread (a synchronous DB / RPC / disk call)
// Returns a value so the CPU loop isn't optimized away.
std::uint64_t simulate_work(unsigned us, unsigned block_us, std::string_view data) {
    if (block_us) std::this_thread::sleep_for(std::chrono::microseconds(block_us));
    if (us == 0) return 0;
    const std::uint64_t deadline = now_ns() + us * 1000ull;
    std::uint64_t h = 1469598103934665603ull;  // FNV-1a
    do {
        for (unsigned char ch : data.substr(0, 64)) h = (h ^ ch) * 1099511628211ull;
    } while (now_ns() < deadline);
    return h;
}
}  // namespace

Connection* ConnectionPool::acquire() {
    if (!free_) {
        for (std::size_t i = 0; i < kConnSlab; ++i) {
            storage_.push_back(std::make_unique<Connection>(chunks_));
            release(storage_.back().get());
        }
    }
    Connection* c = free_;
    free_ = c->next_free;
    c->next_free = nullptr;
    return c;
}

EventLoop::EventLoop(unsigned index, const ServerConfig& cfg, ThreadPool* workers)
    : index_(index), cfg_(cfg), workers_(workers), chunks_(cfg.chunk_size), conns_(&chunks_) {
    epfd_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (epfd_ < 0) die("epoll_create1");
    wakefd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wakefd_ < 0) die("eventfd");
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.ptr = nullptr;  // nullptr tags the wakeup fd; connections are never null
    if (::epoll_ctl(epfd_, EPOLL_CTL_ADD, wakefd_, &ev) < 0) die("epoll_ctl(wakefd)");
}

EventLoop::~EventLoop() {
    join();
    // Close anything still open (shutdown path) and fds that were never set up.
    for (int fd : pending_fds_) ::close(fd);
    if (wakefd_ >= 0) ::close(wakefd_);
    if (epfd_ >= 0) ::close(epfd_);
}

void EventLoop::start() {
    thread_ = std::thread([this] { run(); });
}

void EventLoop::stop() {
    quit_.store(true, std::memory_order_release);
    std::uint64_t one = 1;
    [[maybe_unused]] auto r = ::write(wakefd_, &one, sizeof one);
}

void EventLoop::join() {
    if (thread_.joinable()) thread_.join();
}

void EventLoop::wakeup() {
    std::uint64_t one = 1;
    [[maybe_unused]] auto r = ::write(wakefd_, &one, sizeof one);
}

void EventLoop::add_connection(int fd) {
    bool need_wake;
    {
        std::lock_guard<std::mutex> lk(mu_);
        pending_fds_.push_back(fd);
        need_wake = !wakeup_pending_;
        wakeup_pending_ = true;
    }
    if (need_wake) wakeup();
}

void EventLoop::post_completion(Completion&& done) {
    bool need_wake;
    {
        std::lock_guard<std::mutex> lk(mu_);
        pending_done_.push_back(std::move(done));
        need_wake = !wakeup_pending_;
        wakeup_pending_ = true;
    }
    if (need_wake) wakeup();  // one syscall per batch, not per completion
}

void EventLoop::run() {
    epoll_event events[kMaxEvents];
    std::vector<int> fds;
    std::vector<Completion> done;

    while (!quit_.load(std::memory_order_acquire)) {
        const int n = ::epoll_wait(epfd_, events, kMaxEvents, -1);
        if (n < 0) {
            if (errno == EINTR) continue;
            std::perror("epoll_wait");
            break;
        }
        for (int i = 0; i < n; ++i) {
            void* tag = events[i].data.ptr;
            if (tag == nullptr) {  // cross-thread inbox
                std::uint64_t v;
                [[maybe_unused]] auto r = ::read(wakefd_, &v, sizeof v);
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    fds.swap(pending_fds_);
                    done.swap(pending_done_);
                    wakeup_pending_ = false;
                }
                for (int fd : fds) setup_connection(fd);
                fds.clear();
                for (Completion& d : done) {
                    Connection* c = d.conn;
                    if (c->id != d.id || c->closing) continue;  // connection died meanwhile
                    char hdr[kHeaderSize];
                    put_u32(hdr, static_cast<std::uint32_t>(d.payload.size()));
                    c->out.append(hdr, sizeof hdr);
                    c->out.append(d.payload.data(), d.payload.size());
                    c->inflight = false;
                    process_input(c);  // next pipelined request may already be buffered
                    if (!c->closing) flush(c);
                }
                done.clear();
                continue;
            }

            auto* c = static_cast<Connection*>(tag);
            if (c->closing) continue;  // closed earlier in this same batch
            const std::uint32_t ev = events[i].events;
            if (ev & EPOLLERR) {
                close_connection(c);
                continue;
            }
            if (ev & (EPOLLIN | EPOLLRDHUP | EPOLLHUP)) on_readable(c, ev & (EPOLLRDHUP | EPOLLHUP));
            if (!c->closing && (ev & EPOLLOUT)) flush(c);
        }

        // Deferred release: an fd closed in this batch may still have events
        // later in `events[]` pointing at its Connection. Recycling only after
        // the batch means those pointers can never alias a *new* connection.
        for (Connection* c : to_free_) conns_.release(c);
        to_free_.clear();
        publish_memory_stats();
    }

    // Shutdown: close every connection this loop still owns.
    conns_.for_each([this](Connection* c) {
        if (c->fd >= 0 && !c->closing) close_connection(c);
    });
    to_free_.clear();
}

void EventLoop::publish_memory_stats() {
    stats_.chunks_in_use.store(chunks_.in_use(), std::memory_order_relaxed);
    stats_.chunk_bytes_reserved.store(chunks_.reserved_bytes(), std::memory_order_relaxed);
}

void EventLoop::setup_connection(int fd) {
    Connection* c = conns_.acquire();
    c->fd = fd;
    c->id = ++next_id_;
    c->closing = false;
    c->peer_closed = false;
    c->inflight = false;
    c->interest = EPOLLIN | EPOLLRDHUP | EPOLLET;
    epoll_event ev{};
    ev.events = c->interest;
    ev.data.ptr = c;
    if (::epoll_ctl(epfd_, EPOLL_CTL_ADD, fd, &ev) < 0) {
        ::close(fd);
        c->id = 0;
        c->fd = -1;
        conns_.release(c);
        return;
    }
    stats_.accepted.fetch_add(1, std::memory_order_relaxed);
    stats_.active.fetch_add(1, std::memory_order_relaxed);
}

void EventLoop::on_readable(Connection* c, bool rdhup) {
    // Edge-triggered: we must consume until EAGAIN (or a short read, which for
    // stream sockets means the receive queue is drained -- see epoll(7)), or
    // we will never be notified about the remaining bytes. If RDHUP is set we
    // keep reading until recv() returns 0 so we observe EOF.
    //
    // We read at most `high_water` bytes per round, process them, then go
    // again, so one fast client cannot balloon its input buffer.
    while (!c->closing && !c->peer_closed && (c->interest & EPOLLIN)) {
        bool drained = false;
        std::uint64_t got = 0;
        for (;;) {
            c->in.ensure_writable(kMinReadSpace);
            const std::size_t want = c->in.writable();
            const ssize_t n = ::recv(c->fd, c->in.write_ptr(), want, 0);
            if (n > 0) {
                c->in.commit(static_cast<std::size_t>(n));
                got += static_cast<std::uint64_t>(n);
                if (static_cast<std::size_t>(n) < want && !rdhup) {
                    drained = true;
                    break;
                }
                if (c->in.readable() >= cfg_.high_water) break;  // round budget used up
                continue;
            }
            if (n == 0) {
                c->peer_closed = true;
                drained = true;
                break;
            }
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                drained = true;
                break;
            }
            close_connection(c);  // ECONNRESET etc.
            return;
        }
        stats_.bytes_in.fetch_add(got, std::memory_order_relaxed);
        process_input(c);
        if (c->closing) return;
        c->in.shrink_if_empty();
        flush(c);  // may pause reading (backpressure) or close after peer EOF
        if (drained) return;
    }
}

void EventLoop::process_input(Connection* c) {
    for (;;) {
        if (c->inflight) return;  // preserve per-connection ordering in worker mode
        std::string_view payload;
        std::size_t consumed = 0;
        const ParseResult r = parse_frame(c->in.peek(), c->in.readable(), cfg_.max_frame, payload, consumed);
        if (r == ParseResult::kNeedMore) return;
        if (r == ParseResult::kError) {
            stats_.protocol_errors.fetch_add(1, std::memory_order_relaxed);
            close_connection(c);
            return;
        }
        stats_.messages.fetch_add(1, std::memory_order_relaxed);

        if (workers_) {
            dispatch_to_worker(c, payload);
            if (c->inflight) {
                c->in.consume(consumed);
                return;
            }
            // Pool full: fall through and serve inline (graceful degradation).
        }
        simulate_work(cfg_.work_us, cfg_.block_us, payload);
        char hdr[kHeaderSize];
        put_u32(hdr, static_cast<std::uint32_t>(payload.size()));
        c->out.ensure_writable(kHeaderSize + payload.size());  // one reservation, two copies
        c->out.append(hdr, sizeof hdr);
        c->out.append(payload.data(), payload.size());
        c->in.consume(consumed);
    }
}

void EventLoop::dispatch_to_worker(Connection* c, std::string_view payload) {
    Connection* conn = c;
    const std::uint64_t id = c->id;
    const unsigned work_us = cfg_.work_us;
    const unsigned block_us = cfg_.block_us;
    bool ok = workers_->submit([this, conn, id, work_us, block_us, data = std::string(payload)]() mutable {
        simulate_work(work_us, block_us, data);
        post_completion(Completion{conn, id, std::move(data)});
    });
    if (ok)
        c->inflight = true;
    else
        stats_.pool_rejections.fetch_add(1, std::memory_order_relaxed);
}

void EventLoop::flush(Connection* c) {
    std::uint64_t sent = 0;
    while (c->out.readable() > 0) {
        // MSG_NOSIGNAL: a peer that vanished gives EPIPE instead of killing us with SIGPIPE.
        const ssize_t n = ::send(c->fd, c->out.peek(), c->out.readable(), MSG_NOSIGNAL);
        if (n > 0) {
            c->out.consume(static_cast<std::size_t>(n));
            sent += static_cast<std::uint64_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        stats_.bytes_out.fetch_add(sent, std::memory_order_relaxed);
        close_connection(c);
        return;
    }
    stats_.bytes_out.fetch_add(sent, std::memory_order_relaxed);
    c->out.shrink_if_empty();
    update_interest(c);
    maybe_close(c);
}

void EventLoop::update_interest(Connection* c) {
    std::uint32_t want = EPOLLRDHUP | EPOLLET;
    if (c->out.readable() > 0) want |= EPOLLOUT;
    const bool backlogged = c->out.readable() >= cfg_.high_water || c->in.readable() >= cfg_.high_water;
    if (!backlogged && !c->peer_closed) want |= EPOLLIN;
    if (want == c->interest) return;
    if ((c->interest & EPOLLIN) && !(want & EPOLLIN) && !c->peer_closed)
        stats_.read_pauses.fetch_add(1, std::memory_order_relaxed);
    c->interest = want;
    epoll_event ev{};
    ev.events = want;
    ev.data.ptr = c;
    // EPOLL_CTL_MOD re-evaluates readiness, so re-enabling EPOLLIN will fire an
    // event if data arrived while we were paused.
    if (::epoll_ctl(epfd_, EPOLL_CTL_MOD, c->fd, &ev) < 0) {
        close_connection(c);
    }
}

void EventLoop::maybe_close(Connection* c) {
    if (!c->closing && c->peer_closed && c->out.readable() == 0 && !c->inflight) close_connection(c);
}

void EventLoop::close_connection(Connection* c) {
    if (c->closing) return;
    c->closing = true;
    ::epoll_ctl(epfd_, EPOLL_CTL_DEL, c->fd, nullptr);
    ::close(c->fd);
    c->fd = -1;
    c->id = 0;  // invalidates any in-flight worker completion
    c->in.reset();
    c->out.reset();
    to_free_.push_back(c);
    stats_.active.fetch_sub(1, std::memory_order_relaxed);
    stats_.closed.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace net
