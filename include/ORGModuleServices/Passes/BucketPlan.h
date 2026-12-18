#pragma once

#include <algorithm>
#include <bit>
#include <cstdint>
#include <span>
#include <vector>

// Planning the buckets of GPU-culled draws (Passes/BucketedDraws.h). Slots (a host's pipeline slots, material keys and
// the like) that bind the same pipeline share a bucket. Each bucket gets a range of the arguments buffer big enough for
// every draw its slots can produce. Ranges sit back to back, so a bucket's range only moves when an earlier one grows.
// A recording made against the ranges holds while they do; sticky capacities keep them still while the draw counts move.
namespace org::services {

/** @brief A bucket's range of records: the first record and how many it holds. */
struct BucketRange {
    std::uint32_t first = 0;
    std::uint32_t capacity = 0;
    bool operator==(const BucketRange&) const = default;
};

/**
 * @brief Gives each distinct key a bucket index, in the order keys are first seen. Key: anything equality-comparable,
 * such as a pipeline handle or a pair of them. A linear search, for the few dozen buckets a view draws.
 */
template <class Key>
class BucketGrouping {
public:
    /** @brief The key's bucket, a new one if the key is new. */
    std::uint32_t Add(const Key& key) {
        const auto it = std::find(m_keys.begin(), m_keys.end(), key);
        if (it != m_keys.end()) return static_cast<std::uint32_t>(it - m_keys.begin());
        m_keys.push_back(key);
        return static_cast<std::uint32_t>(m_keys.size() - 1);
    }
    [[nodiscard]] std::span<const Key> Keys() const { return m_keys; }
    [[nodiscard]] std::uint32_t Count() const { return static_cast<std::uint32_t>(m_keys.size()); }

private:
    std::vector<Key> m_keys;
};

/**
 * @brief Lays out buckets back to back from record 0, in order. Bucket: anything with std::uint32_t `first` and
 * `capacity`. Returns the records they span.
 */
template <class Bucket>
std::uint32_t LayOutBuckets(std::span<Bucket> buckets) {
    std::uint32_t first = 0;
    for (Bucket& bucket : buckets) {
        bucket.first = first;
        first += bucket.capacity;
    }
    return first;
}

/** @brief What SizeBuckets decided. */
struct BucketSizing {
    std::uint64_t exact = 0;     // the draws the buckets need
    std::uint64_t total = 0;     // the records the capacities span
    bool fitted = true;          // false when the sticky capacities did not fit the bound and fell back to exact ones
};

/**
 * @brief Sizes buckets for `need` draws each. A bucket keeps its previous capacity while its need fits it and otherwise
 * grows to the next power of two, so its range changes only on growth. Pass `previous` empty when the buckets are not
 * the same ones as last time (their keys changed); every bucket is then sized fresh. When the sticky sizes pass
 * `bound` records, every bucket takes its exact need instead. Writes each bucket's capacity, then lays them out back to
 * back. `out` holds need.size() buckets.
 */
inline BucketSizing SizeBuckets(std::span<const std::uint64_t> need, std::span<const std::uint32_t> previous, std::uint64_t bound, std::span<BucketRange> out) {
    BucketSizing sizing;
    for (std::size_t b = 0; b < need.size() && b < out.size(); ++b) {
        const std::uint64_t kept = b < previous.size() ? previous[b] : 0;
        const std::uint64_t capacity = need[b] <= kept ? kept : std::bit_ceil(need[b]);
        out[b].capacity = static_cast<std::uint32_t>(std::min<std::uint64_t>(capacity, UINT32_MAX));
        sizing.total += out[b].capacity;
        sizing.exact += need[b];
    }
    if (sizing.total > bound) {
        sizing.fitted = false;
        for (std::size_t b = 0; b < need.size() && b < out.size(); ++b) out[b].capacity = static_cast<std::uint32_t>(need[b]);
    }
    LayOutBuckets(out);
    return sizing;
}

} // namespace org::services
