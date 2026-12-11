#pragma once
// The operating-system layer. Everything that differs between Linux/Android and
// macOS/iOS lives behind these few wrappers:
//
//                       Linux, Android                 macOS, iOS
//   readiness           epoll (EPOLLET)                kqueue (EV_CLEAR)
//   cross-thread wake   eventfd                        non-blocking pipe
//   signals             signalfd + blocked mask        EVFILT_SIGNAL + SIG_IGN
//   accept              accept4(SOCK_NONBLOCK)         accept + fcntl
//   no SIGPIPE on send  MSG_NOSIGNAL                   SO_NOSIGPIPE on the socket
//
// The backend is chosen at compile time, so the Linux build makes exactly the same
// system calls it would without the wrapper, and on Linux the event bits are the
// epoll bits themselves. Define ZAP_FORCE_KQUEUE to build the kqueue backend on Linux
// against libkqueue, which lets it run in Linux CI and sanitizers.

#include <sys/socket.h>

#include <cstdint>
#include <initializer_list>
#include <vector>

#if defined(__linux__) && !defined(ZAP_FORCE_KQUEUE)
#define ZAP_EPOLL 1
#include <sys/epoll.h>
#else
#define ZAP_KQUEUE 1
#include <sys/event.h>
#endif

namespace net {

// Flags for send(): a vanished peer must give EPIPE, not a process-killing SIGPIPE.
// Apple has no MSG_NOSIGNAL; the socket helpers below set SO_NOSIGPIPE there instead.
#if defined(MSG_NOSIGNAL)
inline constexpr int kSendFlags = MSG_NOSIGNAL;
#else
inline constexpr int kSendFlags = 0;
#endif

// A close-on-exec TCP socket, non-blocking unless asked otherwise, with SO_NOSIGPIPE
// where the platform has it. -1 with errno on failure.
int tcp_socket(bool nonblocking = true);

// Accepts one pending connection as a non-blocking, close-on-exec socket.
// -1 with errno (EAGAIN when nothing is pending).
int accept_nonblocking(int listen_fd);

// Accepts one connection for a blocking server: close-on-exec, otherwise blocking.
int accept_blocking(int listen_fd);

// Makes send() on `fd` return EPIPE instead of raising SIGPIPE (Apple). No-op elsewhere.
void set_nosigpipe(int fd);

// Raises the soft limit on open files towards the hard limit (macOS starts processes at
// 256, far too few for thousands of connections). Returns the new soft limit.
std::uint64_t raise_fd_limit();

// A descriptor that becomes readable when signalled from any thread: an eventfd on
// Linux, a non-blocking pipe elsewhere. Usable with the Poller and with poll().
class WakeFd {
public:
    WakeFd();
    ~WakeFd();
    WakeFd(const WakeFd&) = delete;
    WakeFd& operator=(const WakeFd&) = delete;

    int fd() const noexcept { return read_fd_; }
    void signal() noexcept;  // thread-safe
    void drain() noexcept;   // consumes every pending signal

private:
    int read_fd_ = -1;
    int write_fd_ = -1;  // the same descriptor for an eventfd
};

// Event bits, shared by both backends (the epoll values on Linux).
namespace ev {
#if ZAP_EPOLL
inline constexpr std::uint32_t kRead = EPOLLIN;
inline constexpr std::uint32_t kWrite = EPOLLOUT;
inline constexpr std::uint32_t kPeerClosed = EPOLLRDHUP;  // the peer shut down its sending side
inline constexpr std::uint32_t kHangup = EPOLLHUP;
inline constexpr std::uint32_t kError = EPOLLERR;
inline constexpr std::uint32_t kEdge = EPOLLET;  // edge-triggered registration
#else
inline constexpr std::uint32_t kRead = 1u << 0;
inline constexpr std::uint32_t kWrite = 1u << 1;
inline constexpr std::uint32_t kPeerClosed = 1u << 2;
inline constexpr std::uint32_t kHangup = 1u << 3;
inline constexpr std::uint32_t kError = 1u << 4;
inline constexpr std::uint32_t kEdge = 1u << 5;
#endif
}  // namespace ev

// One readiness queue (an epoll instance or a kqueue). Owned and used by one thread,
// except that registrations may come from the thread that created it beforehand.
class Poller {
public:
    explicit Poller(int max_events = 256);
    ~Poller();
    Poller(const Poller&) = delete;
    Poller& operator=(const Poller&) = delete;

    // `interest` mixes ev::kRead, ev::kWrite, ev::kPeerClosed and ev::kEdge. `tag` comes
    // back with every event for this descriptor.
    bool add(int fd, std::uint32_t interest, void* tag);

    // Changes the interest from `from` (what is registered now) to `to`. On kqueue only
    // the filters that change are touched, and no system call is made if none do.
    // Like EPOLL_CTL_MOD, re-enabling a filter reports readiness that already exists.
    bool modify(int fd, std::uint32_t from, std::uint32_t to, void* tag);

    // Unregisters `fd`. Call before close(fd).
    void remove(int fd);

    // Reports these signals as events tagged `tag` instead of running a handler or
    // killing the process. Call before other threads start: on Linux the signals are
    // blocked in the calling thread, and threads started later inherit the mask.
    bool watch_signals(std::initializer_list<int> signals, void* tag);

    // Waits up to `timeout_ms` (-1 = forever). Returns how many events are ready, or -1
    // with errno. Read them with tag(i) and events(i) before the next wait().
    int wait(int timeout_ms);
    void* tag(int i) const noexcept;
    std::uint32_t events(int i) const noexcept;
    int last_signal() const noexcept { return last_signal_; }  // the most recent signal event

private:
    int fd_ = -1;
    int last_signal_ = 0;
#if ZAP_EPOLL
    std::vector<epoll_event> evs_;
    int sigfd_ = -1;
    void* sig_tag_ = nullptr;
#else
    std::vector<struct kevent> evs_;
#endif
};

#if ZAP_EPOLL
inline void* Poller::tag(int i) const noexcept { return evs_[static_cast<std::size_t>(i)].data.ptr; }
inline std::uint32_t Poller::events(int i) const noexcept { return evs_[static_cast<std::size_t>(i)].events; }
#else
inline void* Poller::tag(int i) const noexcept {
    return reinterpret_cast<void*>(evs_[static_cast<std::size_t>(i)].udata);
}
inline std::uint32_t Poller::events(int i) const noexcept {
    const struct kevent& k = evs_[static_cast<std::size_t>(i)];
    if (k.flags & EV_ERROR) return ev::kError;
    const bool eof = (k.flags & EV_EOF) != 0;
    const std::uint32_t failed = (eof && k.fflags != 0) ? ev::kError : 0;  // fflags holds the socket error
    if (k.filter == EVFILT_READ) return ev::kRead | (eof ? ev::kPeerClosed : 0) | failed;
    if (k.filter == EVFILT_WRITE) return ev::kWrite | (eof ? ev::kHangup : 0) | failed;
    return ev::kRead;  // EVFILT_SIGNAL
}
#endif

}  // namespace net
