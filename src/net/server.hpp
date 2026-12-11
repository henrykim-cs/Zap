#pragma once
// TcpServer: an acceptor thread + N EventLoops + optional worker ThreadPool,
// plus an optional HTTP endpoint for the dashboard and /api/stats.
//
//            accept()             round-robin        epoll / kqueue (ET)
//   clients ----------> acceptor ------------> loop[0..N-1] <-----> sockets
//                                                  |    ^
//                                    submit(task)  v    | post_completion
//                                               ThreadPool (M workers)

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "net/admin_http.hpp"
#include "net/event_loop.hpp"
#include "net/platform.hpp"
#include "net/thread_pool.hpp"

namespace net {

struct ServerSnapshot {
    std::uint64_t accepted = 0, closed = 0, active = 0, messages = 0;
    std::uint64_t bytes_in = 0, bytes_out = 0, protocol_errors = 0;
    std::uint64_t pool_rejections = 0, read_pauses = 0, accept_errors = 0;
    std::uint64_t chunks_in_use = 0, chunk_bytes_reserved = 0;
    std::size_t worker_queue_depth = 0;
    std::size_t rss_bytes = 0;
    std::size_t peak_rss_bytes = 0;
    std::size_t threads = 0;
};

class TcpServer {
public:
    explicit TcpServer(ServerConfig cfg);
    ~TcpServer();
    TcpServer(const TcpServer&) = delete;
    TcpServer& operator=(const TcpServer&) = delete;

    // Bind + listen and start the I/O, worker and HTTP threads. Call before run().
    void start();
    // Run the accept loop on the calling thread until stop() or SIGINT/SIGTERM.
    void run();
    // Thread-safe stop request.
    void stop();

    std::uint16_t port() const noexcept { return bound_port_; }
    std::uint16_t http_port() const noexcept { return admin_ ? admin_->port() : 0; }
    ServerSnapshot snapshot() const;
    std::string stats_json() const;  // what GET /api/stats returns
    const ServerConfig& config() const noexcept { return cfg_; }

private:
    void accept_all();
    void print_banner() const;
    void print_stats(const ServerSnapshot& now, const ServerSnapshot& prev, double dt) const;
    void print_final(const ServerSnapshot& s) const;
    void shutdown_threads();

    ServerConfig cfg_;
    int listen_fd_ = -1;
    std::unique_ptr<Poller> poller_;  // the acceptor's: listen socket, stop wakeup, signals
    std::unique_ptr<WakeFd> stop_;
    int reserve_fd_ = -1;  // spare fd for graceful EMFILE handling
    std::uint16_t bound_port_ = 0;
    std::uint64_t start_ns_ = 0;
    std::unique_ptr<ThreadPool> workers_;
    std::vector<std::unique_ptr<EventLoop>> loops_;
    std::unique_ptr<AdminHttpServer> admin_;
    std::size_t next_loop_ = 0;
    std::atomic<std::uint64_t> accept_errors_{0};
    bool started_ = false;
};

}  // namespace net
