#pragma once
// Log-linear latency histogram (HdrHistogram-style).
//
// Values below 64 get exact buckets; above that, each power of two is split
// into 64 linear sub-buckets, so any recorded value is reported within ~1.6%.
// Fixed memory (~22 KiB), O(1) record with no allocation, and histograms from
// different threads merge by adding counts -- so each load-generator thread
// records into its own copy and nothing is shared on the hot path.

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <limits>

namespace net {

class Histogram {
public:
    static constexpr int kSubBits = 6;
    static constexpr std::uint64_t kSub = 1ull << kSubBits;  // 64
    static constexpr int kMaxExp = 47;                        // up to ~1.4e14 ns
    static constexpr std::size_t kBuckets = (kMaxExp - kSubBits + 2) * kSub;

    void record(std::uint64_t v) noexcept {
        ++counts_[index_of(v)];
        ++total_;
        sum_ += v;
        min_ = std::min(min_, v);
        max_ = std::max(max_, v);
    }

    void merge(const Histogram& o) noexcept {
        for (std::size_t i = 0; i < kBuckets; ++i) counts_[i] += o.counts_[i];
        total_ += o.total_;
        sum_ += o.sum_;
        min_ = std::min(min_, o.min_);
        max_ = std::max(max_, o.max_);
    }

    void reset() noexcept { *this = Histogram{}; }

    std::uint64_t count() const noexcept { return total_; }
    std::uint64_t min() const noexcept { return total_ ? min_ : 0; }
    std::uint64_t max() const noexcept { return max_; }
    double mean() const noexcept { return total_ ? static_cast<double>(sum_) / total_ : 0.0; }

    // q in [0, 1]. Returns the upper edge of the bucket holding the q-quantile
    // (clamped to the true max), i.e. a slightly pessimistic estimate.
    std::uint64_t percentile(double q) const noexcept {
        if (total_ == 0) return 0;
        const auto target = static_cast<std::uint64_t>(q * static_cast<double>(total_ - 1)) + 1;
        std::uint64_t seen = 0;
        for (std::size_t i = 0; i < kBuckets; ++i) {
            seen += counts_[i];
            if (seen >= target) return std::min(upper_edge(i), max_);
        }
        return max_;
    }

    static std::size_t index_of(std::uint64_t v) noexcept {
        if (v < kSub * 2) return static_cast<std::size_t>(v);
        int e = 63 - std::countl_zero(v);  // floor(log2 v), >= 7 here
        if (e > kMaxExp) return kBuckets - 1;
        const std::uint64_t sub = (v >> (e - kSubBits)) & (kSub - 1);
        return static_cast<std::size_t>((e - kSubBits + 1) * kSub + sub);
    }

    static std::uint64_t lower_edge(std::size_t i) noexcept {
        if (i < kSub * 2) return i;
        const int e = static_cast<int>(i / kSub) + kSubBits - 1;
        const std::uint64_t sub = i % kSub;
        return (kSub + sub) << (e - kSubBits);
    }
    static std::uint64_t upper_edge(std::size_t i) noexcept {
        if (i + 1 >= kBuckets) return std::numeric_limits<std::uint64_t>::max();
        return lower_edge(i + 1) - 1;
    }

private:
    std::array<std::uint64_t, kBuckets> counts_{};
    std::uint64_t total_ = 0;
    std::uint64_t sum_ = 0;
    std::uint64_t min_ = std::numeric_limits<std::uint64_t>::max();
    std::uint64_t max_ = 0;
};

}  // namespace net
