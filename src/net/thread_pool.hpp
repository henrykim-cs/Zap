#pragma once
// Bounded worker thread pool.
//
// I/O threads must never block, so submit() never waits: when the queue is
// full it returns false and the caller decides what to do (the server runs
// the request inline and counts a rejection). That turns overload into
// visible backpressure instead of unbounded memory growth.

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace net {

class ThreadPool {
public:
    using Task = std::function<void()>;

    explicit ThreadPool(std::size_t threads, std::size_t max_queue = 65536) : max_queue_(max_queue) {
        workers_.reserve(threads);
        for (std::size_t i = 0; i < threads; ++i) workers_.emplace_back([this] { worker_loop(); });
    }

    ~ThreadPool() { shutdown(); }
    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    // Non-blocking. Returns false if the pool is stopped or the queue is full.
    bool submit(Task task) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (stopping_ || queue_.size() >= max_queue_) return false;
            queue_.push_back(std::move(task));
        }
        not_empty_.notify_one();  // notify outside the lock: woken thread can take it immediately
        return true;
    }

    // Finish queued tasks, then join. Idempotent.
    void shutdown() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (stopping_ && workers_.empty()) return;
            stopping_ = true;
        }
        not_empty_.notify_all();
        for (auto& t : workers_)
            if (t.joinable()) t.join();
        workers_.clear();
    }

    std::size_t queue_depth() const {
        std::lock_guard<std::mutex> lk(mu_);
        return queue_.size();
    }
    std::size_t size() const noexcept { return workers_.size(); }

private:
    void worker_loop() {
        for (;;) {
            Task task;
            {
                std::unique_lock<std::mutex> lk(mu_);
                // Predicate form handles spurious wakeups.
                not_empty_.wait(lk, [this] { return stopping_ || !queue_.empty(); });
                if (queue_.empty()) return;  // stopping and drained
                task = std::move(queue_.front());
                queue_.pop_front();
            }
            task();  // run outside the lock
        }
    }

    mutable std::mutex mu_;
    std::condition_variable not_empty_;
    std::deque<Task> queue_;
    std::vector<std::thread> workers_;
    std::size_t max_queue_;
    bool stopping_ = false;
};

}  // namespace net
