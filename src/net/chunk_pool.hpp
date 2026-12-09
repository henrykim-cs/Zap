#pragma once
// Memory management for socket buffers.
//
// ChunkPool: a slab allocator handing out fixed-size, cache-line-aligned
// chunks from an intrusive free list. It is deliberately NOT thread-safe:
// every event loop owns one, so acquire/release are a couple of pointer moves
// with no locks or atomics, and memory stays local to the thread (and NUMA
// node) that uses it.
//
// Buffer: a read/write-index byte buffer that borrows a chunk lazily and gives
// it back as soon as it is empty. An idle connection therefore holds zero
// buffer memory, which is what lets 10k mostly-idle connections stay cheap.
// Frames larger than a chunk spill to a heap allocation that doubles.

#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <new>
#include <vector>

namespace net {

class ChunkPool {
public:
    explicit ChunkPool(std::size_t chunk_size = 16 * 1024, std::size_t chunks_per_slab = 64)
        : chunk_size_(round_up(chunk_size)), per_slab_(chunks_per_slab) {}

    ~ChunkPool() {
        for (void* s : slabs_) std::free(s);
    }
    ChunkPool(const ChunkPool&) = delete;
    ChunkPool& operator=(const ChunkPool&) = delete;

    char* acquire() {
        if (!free_) grow();
        FreeNode* n = free_;
        free_ = n->next;
        ++in_use_;
        ++acquires_;
        if (in_use_ > peak_in_use_) peak_in_use_ = in_use_;
        return reinterpret_cast<char*>(n);
    }

    void release(char* p) noexcept {
        auto* n = reinterpret_cast<FreeNode*>(p);
        n->next = free_;
        free_ = n;
        --in_use_;
    }

    std::size_t chunk_size() const noexcept { return chunk_size_; }
    std::size_t in_use() const noexcept { return in_use_; }
    std::size_t peak_in_use() const noexcept { return peak_in_use_; }
    std::size_t slabs() const noexcept { return slabs_.size(); }
    std::size_t reserved_bytes() const noexcept { return slabs_.size() * per_slab_ * chunk_size_; }
    std::size_t acquires() const noexcept { return acquires_; }

private:
    struct FreeNode {
        FreeNode* next;
    };

    static std::size_t round_up(std::size_t n) { return (n + 63) & ~std::size_t{63}; }

    void grow() {
        void* slab = std::aligned_alloc(64, chunk_size_ * per_slab_);
        if (!slab) throw std::bad_alloc();
        slabs_.push_back(slab);
        char* base = static_cast<char*>(slab);
        // Thread the new chunks onto the free list (in address order).
        for (std::size_t i = per_slab_; i-- > 0;) {
            auto* n = reinterpret_cast<FreeNode*>(base + i * chunk_size_);
            n->next = free_;
            free_ = n;
        }
    }

    std::size_t chunk_size_;
    std::size_t per_slab_;
    FreeNode* free_ = nullptr;
    std::vector<void*> slabs_;
    std::size_t in_use_ = 0;
    std::size_t peak_in_use_ = 0;
    std::size_t acquires_ = 0;
};

class Buffer {
public:
    explicit Buffer(ChunkPool* pool = nullptr) noexcept : pool_(pool) {}
    ~Buffer() { release_storage(); }
    Buffer(const Buffer&) = delete;
    Buffer& operator=(const Buffer&) = delete;

    const char* peek() const noexcept { return data_ + r_; }
    std::size_t readable() const noexcept { return w_ - r_; }
    char* write_ptr() noexcept { return data_ + w_; }
    std::size_t writable() const noexcept { return cap_ - w_; }
    std::size_t capacity() const noexcept { return cap_; }
    bool on_heap() const noexcept { return heap_; }

    void commit(std::size_t n) noexcept { w_ += n; }
    void consume(std::size_t n) noexcept {
        r_ += n;
        if (r_ == w_) r_ = w_ = 0;  // cheap rewind when fully drained
    }

    // Guarantee at least n contiguous writable bytes.
    void ensure_writable(std::size_t n) {
        if (writable() >= n) return;
        if (!data_) {
            if (pool_ && n <= pool_->chunk_size()) {
                data_ = pool_->acquire();
                cap_ = pool_->chunk_size();
                heap_ = false;
            } else {
                allocate_heap(n < 4096 ? 4096 : n);
            }
            r_ = w_ = 0;
            return;
        }
        const std::size_t live = readable();
        if (cap_ - live >= n) {  // enough room if we slide data to the front
            std::memmove(data_, data_ + r_, live);
            r_ = 0;
            w_ = live;
            return;
        }
        std::size_t new_cap = cap_ * 2;
        if (new_cap < live + n) new_cap = live + n;
        char* nd = static_cast<char*>(std::malloc(new_cap));
        if (!nd) throw std::bad_alloc();
        std::memcpy(nd, data_ + r_, live);
        release_storage();
        data_ = nd;
        cap_ = new_cap;
        heap_ = true;
        r_ = 0;
        w_ = live;
    }

    void append(const void* p, std::size_t n) {
        ensure_writable(n);
        std::memcpy(data_ + w_, p, n);
        w_ += n;
    }

    // Return storage to the pool/heap when there is nothing buffered.
    void shrink_if_empty() noexcept {
        if (data_ && r_ == w_) {
            release_storage();
            r_ = w_ = 0;
        }
    }

    void reset() noexcept {
        release_storage();
        r_ = w_ = 0;
    }

private:
    void allocate_heap(std::size_t n) {
        data_ = static_cast<char*>(std::malloc(n));
        if (!data_) throw std::bad_alloc();
        cap_ = n;
        heap_ = true;
    }
    void release_storage() noexcept {
        if (!data_) return;
        if (heap_)
            std::free(data_);
        else
            pool_->release(data_);
        data_ = nullptr;
        cap_ = 0;
        heap_ = false;
    }

    ChunkPool* pool_;
    char* data_ = nullptr;
    std::size_t cap_ = 0;
    std::size_t r_ = 0;
    std::size_t w_ = 0;
    bool heap_ = false;
};

}  // namespace net
