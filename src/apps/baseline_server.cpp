// baseline_server: the naive design, kept for comparison.
//
// One blocking OS thread per connection. Simple and correct, but every
// connection costs a thread stack, a kernel task, and scheduler work, and
// every request involves a context switch. The benchmarks compare this with
// the epoll reactor in tcp_server at increasing connection counts.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "net/common.hpp"
#include "net/platform.hpp"
#include "net/protocol.hpp"

namespace {

std::atomic<long> g_threads{0};

bool read_full(int fd, char* p, std::size_t n) {
    while (n > 0) {
        const ssize_t r = ::recv(fd, p, n, 0);
        if (r > 0) {
            p += r;
            n -= static_cast<std::size_t>(r);
        } else if (r < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    return true;
}

bool write_full(int fd, const char* p, std::size_t n) {
    while (n > 0) {
        const ssize_t r = ::send(fd, p, n, net::kSendFlags);
        if (r > 0) {
            p += r;
            n -= static_cast<std::size_t>(r);
        } else if (r < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    return true;
}

void* serve(void* arg) {
    const int fd = static_cast<int>(reinterpret_cast<std::intptr_t>(arg));
    std::vector<char> buf(net::kHeaderSize + 4096);
    for (;;) {
        if (!read_full(fd, buf.data(), net::kHeaderSize)) break;
        const std::uint32_t n = net::get_u32(buf.data());
        if (n > net::kDefaultMaxFrame) break;
        if (buf.size() < net::kHeaderSize + n) buf.resize(net::kHeaderSize + n);
        if (!read_full(fd, buf.data() + net::kHeaderSize, n)) break;
        if (!write_full(fd, buf.data(), net::kHeaderSize + n)) break;
    }
    ::close(fd);
    g_threads.fetch_sub(1);
    return nullptr;
}

}  // namespace

int main(int argc, char** argv) {
    std::uint16_t port = 9001;
    std::size_t stack_kb = 256;  // smaller than the 8 MiB default so 10k threads fit in address space
    for (int i = 1; i + 1 < argc; i += 2) {
        if (std::strcmp(argv[i], "--port") == 0) port = static_cast<std::uint16_t>(std::atoi(argv[i + 1]));
        if (std::strcmp(argv[i], "--stack-kb") == 0) stack_kb = static_cast<std::size_t>(std::atol(argv[i + 1]));
    }
    ::signal(SIGPIPE, SIG_IGN);
    net::raise_fd_limit();  // one descriptor per connection
    const int lfd = net::tcp_socket(/*nonblocking=*/false);
    int one = 1;
    ::setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (::bind(lfd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) < 0) net::die("bind");
    if (::listen(lfd, 4096) < 0) net::die("listen");
    std::fprintf(stderr, "baseline thread-per-connection server on :%u (stack %zu KiB)\n", port, stack_kb);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, stack_kb * 1024);

    for (;;) {
        const int fd = net::accept_blocking(lfd);
        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            std::perror("accept");
            continue;
        }
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        pthread_t t;
        g_threads.fetch_add(1);
        if (pthread_create(&t, &attr, serve, reinterpret_cast<void*>(static_cast<std::intptr_t>(fd))) != 0) {
            g_threads.fetch_sub(1);
            ::close(fd);
        }
    }
}
