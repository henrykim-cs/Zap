#pragma once
// One reactor per I/O thread ("one loop per thread"): epoll on Linux and Android,
// kqueue on macOS and iOS (see platform.hpp).
//
// A connection is owned by exactly one loop for its whole life, so its
// buffers and state are touched by one thread only and need no locks. The
// only cross-thread traffic is:
//   * acceptor  -> loop : new file descriptors      (mutex + WakeFd wakeup)
//   * worker    -> loop : finished request results (mutex + WakeFd wakeup)

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "net/chunk_pool.hpp"
#include "net/common.hpp"
#include "net/platform.hpp"
#include "net/thread_pool.hpp"

namespace net {

struct ServerConfig {
    std::string bind_addr = "0.0.0.0";
    std::uint16_t port = 9000;
    unsigned io_threads = 0;           // 0 => hardware_concurrency
    unsigned worker_threads = 0;       // 0 => handle requests inline on the I/O thread
    unsigned work_us = 0;              // simulated CPU cost per request (for worker-pool demos)
    unsigned block_us = 0;             // simulated blocking call per request (sleep)
    std::size_t worker_queue = 65536;  // bounded worker queue
    std::uint32_t max_frame = 1u << 20;
    std::size_t high_water = 4u << 20;  // pause reading a connection above this many buffered bytes
    std::size_t chunk_size = 16 * 1024;
    int backlog = 4096;
    double stats_interval_s = 0;  // 0 => no periodic stats
    bool handle_signals = true;   // SIGINT/SIGTERM trigger graceful shutdown
    // Dashboard + /api/stats over HTTP (off the hot path, see admin_http.hpp).
    bool http_enabled = false;
    std::string http_bind = "127.0.0.1";
    std::uint16_t http_port = 9080;  // 0 => ephemeral
};

// Per-loop counters. Each loop writes only its own (relaxed atomics, padded
// to a cache line) so the stats thread can read them without contention.
struct alignas(kCacheLine) LoopStats {
    std::atomic<std::uint64_t> accepted{0};
    std::atomic<std::uint64_t> closed{0};
    std::atomic<std::uint64_t> active{0};
    std::atomic<std::uint64_t> messages{0};
    std::atomic<std::uint64_t> bytes_in{0};
    std::atomic<std::uint64_t> bytes_out{0};
    std::atomic<std::uint64_t> protocol_errors{0};
    std::atomic<std::uint64_t> pool_rejections{0};
    std::atomic<std::uint64_t> read_pauses{0};
    std::atomic<std::uint64_t> chunks_in_use{0};
    std::atomic<std::uint64_t> chunk_bytes_reserved{0};
};

struct Connection {
    explicit Connection(ChunkPool* pool) : in(pool), out(pool) {}
    int fd = -1;
    std::uint64_t id = 0;  // generation; 0 = dead. Guards against stale worker completions.
    std::uint32_t interest = 0;  // ev:: bits currently registered with the poller
    bool closing = false;
    bool peer_closed = false;
    bool inflight = false;  // a request is with the worker pool
    Buffer in;
    Buffer out;
    Connection* next_free = nullptr;
};

// Slab-allocated, never-freed-until-shutdown Connection objects. Because the
// memory of a Connection is never returned while the loop is alive, a stale
// Connection* from a worker is always safe to dereference; `id` tells us
// whether it still refers to the same logical connection.
class ConnectionPool {
public:
    explicit ConnectionPool(ChunkPool* chunks) : chunks_(chunks) {}
    Connection* acquire();
    void release(Connection* c) noexcept {
        c->next_free = free_;
        free_ = c;
    }
    std::size_t allocated() const noexcept { return storage_.size(); }
    template <class F>
    void for_each(F&& f) {
        for (auto& c : storage_) f(c.get());
    }

private:
    ChunkPool* chunks_;
    std::vector<std::unique_ptr<Connection>> storage_;
    Connection* free_ = nullptr;
};

class EventLoop {
public:
    EventLoop(unsigned index, const ServerConfig& cfg, ThreadPool* workers);
    ~EventLoop();
    EventLoop(const EventLoop&) = delete;
    EventLoop& operator=(const EventLoop&) = delete;

    void start();
    void stop();  // thread-safe
    void join();

    // Thread-safe: hand a freshly accepted, non-blocking fd to this loop.
    void add_connection(int fd);

    const LoopStats& stats() const noexcept { return stats_; }
    unsigned index() const noexcept { return index_; }

private:
    struct Completion {
        Connection* conn;
        std::uint64_t id;
        std::string payload;
    };

    void run();
    void wakeup();
    void drain_wakeups();
    void setup_connection(int fd);
    void on_readable(Connection* c, bool rdhup);
    void process_input(Connection* c);
    void dispatch_to_worker(Connection* c, std::string_view payload);
    void flush(Connection* c);
    void update_interest(Connection* c);
    void maybe_close(Connection* c);
    void close_connection(Connection* c);
    void post_completion(Completion&& done);  // called from worker threads
    void publish_memory_stats();

    unsigned index_;
    const ServerConfig& cfg_;
    ThreadPool* workers_;
    Poller poller_;
    WakeFd wake_;
    std::thread thread_;
    std::atomic<bool> quit_{false};

    // Cross-thread inboxes (guarded by mu_).
    std::mutex mu_;
    std::vector<int> pending_fds_;
    std::vector<Completion> pending_done_;
    bool wakeup_pending_ = false;  // coalesce wakeups: one signal per batch

    // Loop-thread-only state.
    ChunkPool chunks_;
    ConnectionPool conns_;
    std::vector<Connection*> to_free_;  // released after each batch of events
    std::uint64_t next_id_ = 0;

    LoopStats stats_;
};

}  // namespace net
