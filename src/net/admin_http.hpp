#pragma once
// Minimal HTTP/1.1 endpoint that serves the dashboard and live metrics.
//
//   GET /            the dashboard (embedded in the binary at build time)
//   GET /api/stats   JSON snapshot of server counters
//   GET /healthz     "ok"
//
// It runs on its own thread with poll(), entirely off the event-loop hot path, and
// serves a fixed set of routes (no filesystem access). GET/HEAD only, one
// request per connection, 8 KiB header cap, 3 s idle timeout. Clients are
// multiplexed so an idle browser pre-connect can't hold up other requests.
// Binds to 127.0.0.1 by default: metrics are for the operator, not the world.

#include <cstdint>
#include <memory>
#include <functional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "net/platform.hpp"

namespace net {

class AdminHttpServer {
public:
    using JsonFn = std::function<std::string()>;

    AdminHttpServer(std::string bind_addr, std::uint16_t port, std::string_view html, JsonFn stats_json);
    ~AdminHttpServer();
    AdminHttpServer(const AdminHttpServer&) = delete;
    AdminHttpServer& operator=(const AdminHttpServer&) = delete;

    void start();  // bind, listen, spawn the thread
    void stop();   // idempotent
    std::uint16_t port() const noexcept { return port_; }

private:
    struct Client {
        int fd;
        std::uint64_t deadline_ns;
        std::string request;
    };

    void run();
    void accept_all();
    bool on_readable(Client& c);  // true when the client is finished
    void respond(int fd, std::string_view request);

    std::string bind_addr_;
    std::uint16_t port_;
    std::string_view html_;
    JsonFn stats_json_;
    int listen_fd_ = -1;
    std::unique_ptr<WakeFd> stop_;
    std::thread thread_;
    std::vector<Client> clients_;  // admin thread only
};

}  // namespace net
