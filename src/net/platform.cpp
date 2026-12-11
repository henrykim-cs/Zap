#include "net/platform.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <ctime>

#include "net/common.hpp"

#if ZAP_EPOLL
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#endif
#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

namespace net {

namespace {

[[maybe_unused]] bool set_flags(int fd, bool nonblocking) {
    const int fl = ::fcntl(fd, F_GETFL, 0);
    if (fl < 0) return false;
    if (nonblocking && ::fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) return false;
    const int fdfl = ::fcntl(fd, F_GETFD, 0);
    return fdfl >= 0 && ::fcntl(fd, F_SETFD, fdfl | FD_CLOEXEC) == 0;
}

}  // namespace

void set_nosigpipe([[maybe_unused]] int fd) {
#if defined(SO_NOSIGPIPE)
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
}

std::uint64_t raise_fd_limit() {
    rlimit rl{};
    if (::getrlimit(RLIMIT_NOFILE, &rl) != 0) return 0;
    rlim_t want = rl.rlim_max == RLIM_INFINITY ? 1'048'576 : rl.rlim_max;
#if defined(__APPLE__)
    // macOS rejects values above kern.maxfilesperproc even when the hard limit is
    // "unlimited", so ask the kernel for that ceiling first.
    int per_proc = 0;
    std::size_t len = sizeof per_proc;
    if (::sysctlbyname("kern.maxfilesperproc", &per_proc, &len, nullptr, 0) == 0 && per_proc > 0)
        want = std::min<rlim_t>(want, static_cast<rlim_t>(per_proc));
#endif
    if (rl.rlim_cur < want) {
        rlimit next = rl;
        next.rlim_cur = want;
        // If that is still refused, OPEN_MAX (10240) is accepted everywhere.
        if (::setrlimit(RLIMIT_NOFILE, &next) != 0) {
            next.rlim_cur = std::min<rlim_t>(want, 10'240);
            if (next.rlim_cur > rl.rlim_cur) ::setrlimit(RLIMIT_NOFILE, &next);
        }
        ::getrlimit(RLIMIT_NOFILE, &rl);
    }
    return static_cast<std::uint64_t>(rl.rlim_cur);
}

int tcp_socket(bool nonblocking) {
#if ZAP_EPOLL
    return ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | (nonblocking ? SOCK_NONBLOCK : 0), 0);
#else
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    if (!set_flags(fd, nonblocking)) {
        const int saved = errno;
        ::close(fd);
        errno = saved;
        return -1;
    }
    set_nosigpipe(fd);
    return fd;
#endif
}

int accept_nonblocking(int listen_fd) {
#if ZAP_EPOLL
    return ::accept4(listen_fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
#else
    const int fd = ::accept(listen_fd, nullptr, nullptr);
    if (fd < 0) return -1;
    set_flags(fd, true);  // BSD sockets do not inherit O_NONBLOCK reliably; set it explicitly
    set_nosigpipe(fd);
    return fd;
#endif
}

int accept_blocking(int listen_fd) {
#if ZAP_EPOLL
    return ::accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
#else
    const int fd = ::accept(listen_fd, nullptr, nullptr);
    if (fd < 0) return -1;
    // Clear O_NONBLOCK in case the listening socket had it, then set close-on-exec.
    const int fl = ::fcntl(fd, F_GETFL, 0);
    if (fl >= 0) ::fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
    set_flags(fd, false);
    set_nosigpipe(fd);
    return fd;
#endif
}

// ------------------------------------------------------------------------- WakeFd

WakeFd::WakeFd() {
#if ZAP_EPOLL
    read_fd_ = write_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (read_fd_ < 0) die("eventfd");
#else
    int p[2];
    if (::pipe(p) != 0 || !set_flags(p[0], true) || !set_flags(p[1], true)) die("pipe");
    read_fd_ = p[0];
    write_fd_ = p[1];
#endif
}

WakeFd::~WakeFd() {
    if (read_fd_ >= 0) ::close(read_fd_);
    if (write_fd_ >= 0 && write_fd_ != read_fd_) ::close(write_fd_);
}

void WakeFd::signal() noexcept {
#if ZAP_EPOLL
    const std::uint64_t one = 1;
    [[maybe_unused]] const ssize_t r = ::write(write_fd_, &one, sizeof one);
#else
    const char b = 1;
    [[maybe_unused]] const ssize_t r = ::write(write_fd_, &b, 1);  // EAGAIN means already signalled
#endif
}

void WakeFd::drain() noexcept {
#if ZAP_EPOLL
    std::uint64_t v;
    [[maybe_unused]] const ssize_t r = ::read(read_fd_, &v, sizeof v);
#else
    char buf[64];
    while (::read(read_fd_, buf, sizeof buf) == static_cast<ssize_t>(sizeof buf)) {
    }
#endif
}

// ------------------------------------------------------------------------- Poller

#if ZAP_EPOLL

Poller::Poller(int max_events) : evs_(static_cast<std::size_t>(max_events)) {
    fd_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (fd_ < 0) die("epoll_create1");
}

Poller::~Poller() {
    if (sigfd_ >= 0) ::close(sigfd_);
    if (fd_ >= 0) ::close(fd_);
}

bool Poller::add(int fd, std::uint32_t interest, void* tag) {
    epoll_event e{};
    e.events = interest;
    e.data.ptr = tag;
    return ::epoll_ctl(fd_, EPOLL_CTL_ADD, fd, &e) == 0;
}

bool Poller::modify(int fd, std::uint32_t, std::uint32_t to, void* tag) {
    epoll_event e{};
    e.events = to;
    e.data.ptr = tag;
    return ::epoll_ctl(fd_, EPOLL_CTL_MOD, fd, &e) == 0;
}

void Poller::remove(int fd) { ::epoll_ctl(fd_, EPOLL_CTL_DEL, fd, nullptr); }

bool Poller::watch_signals(std::initializer_list<int> signals, void* tag) {
    sigset_t mask;
    sigemptyset(&mask);
    for (int s : signals) sigaddset(&mask, s);
    if (pthread_sigmask(SIG_BLOCK, &mask, nullptr) != 0) return false;
    sigfd_ = ::signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (sigfd_ < 0) return false;
    sig_tag_ = tag;
    epoll_event e{};
    e.events = EPOLLIN;
    e.data.ptr = &sigfd_;  // internal marker, replaced by `tag` in wait()
    return ::epoll_ctl(fd_, EPOLL_CTL_ADD, sigfd_, &e) == 0;
}

int Poller::wait(int timeout_ms) {
    const int n = ::epoll_wait(fd_, evs_.data(), static_cast<int>(evs_.size()), timeout_ms);
    for (int i = 0; i < n; ++i) {
        epoll_event& e = evs_[static_cast<std::size_t>(i)];
        if (e.data.ptr != &sigfd_) continue;
        signalfd_siginfo si{};
        while (::read(sigfd_, &si, sizeof si) == static_cast<ssize_t>(sizeof si)) last_signal_ = static_cast<int>(si.ssi_signo);
        e.data.ptr = sig_tag_;
    }
    return n;
}

#else  // kqueue

Poller::Poller(int max_events) : evs_(static_cast<std::size_t>(max_events)) {
    fd_ = ::kqueue();
    if (fd_ < 0) die("kqueue");
    const int fdfl = ::fcntl(fd_, F_GETFD, 0);
    if (fdfl >= 0) ::fcntl(fd_, F_SETFD, fdfl | FD_CLOEXEC);
}

Poller::~Poller() {
    if (fd_ >= 0) ::close(fd_);
}

bool Poller::add(int fd, std::uint32_t interest, void* tag) {
    struct kevent ch[2];
    int n = 0;
    const unsigned short clear = (interest & ev::kEdge) ? EV_CLEAR : 0;
    // EV_SET is a macro; give it a plain lvalue rather than an expression with side effects.
    const auto push = [&](short filter) {
        struct kevent& k = ch[n++];
        EV_SET(&k, fd, filter, EV_ADD | EV_ENABLE | clear, 0, 0, tag);
    };
    if (interest & ev::kRead) push(EVFILT_READ);
    if (interest & ev::kWrite) push(EVFILT_WRITE);
    return n == 0 || ::kevent(fd_, ch, n, nullptr, 0, nullptr) == 0;
}

bool Poller::modify(int fd, std::uint32_t from, std::uint32_t to, void* tag) {
    struct kevent ch[2];
    int n = 0;
    const unsigned short clear = (to & ev::kEdge) ? EV_CLEAR : 0;
    // A filter that was never added cannot be disabled, but one that was added and
    // disabled is re-enabled with EV_ADD | EV_ENABLE, which also re-checks readiness.
    const auto change = [&](std::uint32_t bit, short filter) {
        if ((to & bit) == (from & bit)) return;
        struct kevent& k = ch[n++];
        if (to & bit)
            EV_SET(&k, fd, filter, EV_ADD | EV_ENABLE | clear, 0, 0, tag);
        else
            EV_SET(&k, fd, filter, EV_DISABLE, 0, 0, tag);
    };
    change(ev::kRead, EVFILT_READ);
    change(ev::kWrite, EVFILT_WRITE);
    return n == 0 || ::kevent(fd_, ch, n, nullptr, 0, nullptr) == 0;
}

void Poller::remove(int fd) {
    // macOS and FreeBSD drop a descriptor's filters when it is closed, but not every
    // kqueue does (libkqueue cannot see close()), and a stale filter on a reused fd
    // number would swallow the next connection's events. Delete both explicitly.
    // EV_RECEIPT reports each change separately, so a filter that was never added
    // (ENOENT) does not stop the other from being deleted.
    struct kevent ch[2];
    struct kevent out[2];
    EV_SET(&ch[0], fd, EVFILT_READ, EV_DELETE | EV_RECEIPT, 0, 0, nullptr);
    EV_SET(&ch[1], fd, EVFILT_WRITE, EV_DELETE | EV_RECEIPT, 0, 0, nullptr);
    const timespec no_wait{};
    ::kevent(fd_, ch, 2, out, 2, &no_wait);
}

bool Poller::watch_signals(std::initializer_list<int> signals, void* tag) {
    for (int s : signals) {
        // kqueue records a signal even when it is ignored, and ignoring it keeps the
        // default action (terminate) from running.
        ::signal(s, SIG_IGN);
        struct kevent k;
        EV_SET(&k, static_cast<uintptr_t>(s), EVFILT_SIGNAL, EV_ADD | EV_ENABLE, 0, 0, tag);
        if (::kevent(fd_, &k, 1, nullptr, 0, nullptr) != 0) return false;
    }
    return true;
}

int Poller::wait(int timeout_ms) {
    timespec ts{};
    const timespec* tp = nullptr;
    if (timeout_ms >= 0) {
        ts.tv_sec = timeout_ms / 1000;
        ts.tv_nsec = static_cast<long>(timeout_ms % 1000) * 1'000'000L;
        tp = &ts;
    }
    const int n = ::kevent(fd_, nullptr, 0, evs_.data(), static_cast<int>(evs_.size()), tp);
    for (int i = 0; i < n; ++i)
        if (evs_[static_cast<std::size_t>(i)].filter == EVFILT_SIGNAL)
            last_signal_ = static_cast<int>(evs_[static_cast<std::size_t>(i)].ident);
    return n;
}

#endif

}  // namespace net
