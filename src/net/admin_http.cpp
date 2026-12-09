#include "net/admin_http.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdio>
#include <stdexcept>

#include "net/common.hpp"

namespace net {

namespace {
constexpr std::size_t kMaxRequest = 8 * 1024;
constexpr std::size_t kMaxClients = 64;
constexpr std::uint64_t kIdleTimeoutNs = 3'000'000'000ull;

constexpr std::string_view kText = "text/plain; charset=utf-8";
constexpr std::string_view kJson = "application/json";
constexpr std::string_view kHtml = "text/html; charset=utf-8";
// The page is fully self-contained, so it may load nothing from anywhere and
// may only fetch from this origin.
constexpr std::string_view kHtmlCsp =
    "Content-Security-Policy: default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; "
    "img-src data:; connect-src 'self'; base-uri 'none'; form-action 'none'; frame-ancestors 'none'\r\n";

void write_response(int fd, int status, std::string_view reason, std::string_view type, std::string_view body,
                    bool head, std::string_view extra_headers = {}) {
    char hdr[512];
    const int n = std::snprintf(hdr, sizeof hdr,
                                "HTTP/1.1 %d %.*s\r\n"
                                "Content-Type: %.*s\r\n"
                                "Content-Length: %zu\r\n"
                                "Cache-Control: no-store\r\n"
                                "X-Content-Type-Options: nosniff\r\n"
                                "Connection: close\r\n",
                                status, static_cast<int>(reason.size()), reason.data(),
                                static_cast<int>(type.size()), type.data(), body.size());
    std::string out(hdr, static_cast<std::size_t>(n));
    out.append(extra_headers).append("\r\n");
    if (!head) out.append(body);

    // Responses are small; send them with a bounded blocking write.
    ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) & ~O_NONBLOCK);
    timeval tv{2, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    std::size_t off = 0;
    while (off < out.size()) {
        const ssize_t w = ::send(fd, out.data() + off, out.size() - off, MSG_NOSIGNAL);
        if (w > 0) {
            off += static_cast<std::size_t>(w);
        } else if (w < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
    // Send FIN after the body, then discard anything unread so close() does
    // not turn into a RST that could cut the response short on the client.
    ::shutdown(fd, SHUT_WR);
    ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
    char sink[1024];
    while (::recv(fd, sink, sizeof sink, 0) > 0) {
    }
}
}  // namespace

AdminHttpServer::AdminHttpServer(std::string bind_addr, std::uint16_t port, std::string_view html,
                                 JsonFn stats_json)
    : bind_addr_(std::move(bind_addr)), port_(port), html_(html), stats_json_(std::move(stats_json)) {}

AdminHttpServer::~AdminHttpServer() {
    stop();
    if (listen_fd_ >= 0) ::close(listen_fd_);
    if (stop_fd_ >= 0) ::close(stop_fd_);
}

void AdminHttpServer::start() {
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listen_fd_ < 0) die("socket(http)");
    int one = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port_);
    if (::inet_pton(AF_INET, bind_addr_.c_str(), &addr.sin_addr) != 1)
        throw std::invalid_argument("bad http bind address: " + bind_addr_);
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) < 0) die("bind(http)");
    if (::listen(listen_fd_, 64) < 0) die("listen(http)");
    socklen_t len = sizeof addr;
    ::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len);
    port_ = ntohs(addr.sin_port);
    stop_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (stop_fd_ < 0) die("eventfd(http)");
    thread_ = std::thread([this] { run(); });
}

void AdminHttpServer::stop() {
    if (!thread_.joinable()) return;
    std::uint64_t one = 1;
    [[maybe_unused]] auto r = ::write(stop_fd_, &one, sizeof one);
    thread_.join();
}

void AdminHttpServer::run() {
    std::vector<pollfd> pfds;
    for (;;) {
        pfds.clear();
        pfds.push_back({stop_fd_, POLLIN, 0});
        pfds.push_back({listen_fd_, POLLIN, 0});
        for (const Client& c : clients_) pfds.push_back({c.fd, POLLIN, 0});
        const std::size_t polled = clients_.size();

        if (::poll(pfds.data(), pfds.size(), 250) < 0 && errno != EINTR) break;
        if (pfds[0].revents & POLLIN) break;
        if (pfds[1].revents & POLLIN) accept_all();  // appends after the polled clients

        const std::uint64_t now = now_ns();
        std::vector<Client> keep;
        keep.reserve(clients_.size());
        for (std::size_t i = 0; i < clients_.size(); ++i) {
            Client& c = clients_[i];
            bool done = false;
            if (i < polled && (pfds[i + 2].revents & (POLLIN | POLLHUP | POLLERR))) done = on_readable(c);
            if (!done && now > c.deadline_ns) done = true;  // idle pre-connect or slow client
            if (done)
                ::close(c.fd);
            else
                keep.push_back(std::move(c));
        }
        clients_.swap(keep);
    }
    for (const Client& c : clients_) ::close(c.fd);
    clients_.clear();
}

void AdminHttpServer::accept_all() {
    for (;;) {
        const int fd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR) continue;
            return;  // EAGAIN, or a transient error: try again on the next poll
        }
        if (clients_.size() >= kMaxClients) {
            ::close(fd);
            continue;
        }
        clients_.push_back(Client{fd, now_ns() + kIdleTimeoutNs, {}});
    }
}

bool AdminHttpServer::on_readable(Client& c) {
    char buf[2048];
    for (;;) {
        const ssize_t r = ::recv(c.fd, buf, sizeof buf, 0);
        if (r > 0) {
            c.request.append(buf, static_cast<std::size_t>(r));
            if (c.request.find("\r\n\r\n") != std::string::npos) {
                respond(c.fd, c.request);
                return true;
            }
            if (c.request.size() > kMaxRequest) {
                write_response(c.fd, 431, "Request Header Fields Too Large", kText, "headers too large\n", false);
                return true;
            }
            continue;
        }
        if (r == 0) return true;  // closed before sending a full request
        if (errno == EINTR) continue;
        return !(errno == EAGAIN || errno == EWOULDBLOCK);
    }
}

void AdminHttpServer::respond(int fd, std::string_view req) {
    const std::string_view line = req.substr(0, req.find("\r\n"));
    const std::size_t sp1 = line.find(' ');
    const std::size_t sp2 = sp1 == std::string_view::npos ? sp1 : line.find(' ', sp1 + 1);
    if (sp2 == std::string_view::npos) {
        write_response(fd, 400, "Bad Request", kText, "bad request\n", false);
        return;
    }
    const std::string_view method = line.substr(0, sp1);
    std::string_view target = line.substr(sp1 + 1, sp2 - sp1 - 1);
    if (const std::size_t q = target.find('?'); q != std::string_view::npos) target = target.substr(0, q);

    const bool head = method == "HEAD";
    if (method != "GET" && !head) {
        write_response(fd, 405, "Method Not Allowed", kText, "method not allowed\n", false, "Allow: GET, HEAD\r\n");
        return;
    }
    if (target == "/" || target == "/index.html") {
        write_response(fd, 200, "OK", kHtml, html_, head, kHtmlCsp);
    } else if (target == "/api/stats") {
        write_response(fd, 200, "OK", kJson, stats_json_(), head);
    } else if (target == "/healthz") {
        write_response(fd, 200, "OK", kText, "ok\n", head);
    } else {
        write_response(fd, 404, "Not Found", kText, "not found\n", head);
    }
}

}  // namespace net
