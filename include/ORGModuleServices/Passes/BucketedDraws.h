#pragma once

#include <rhi.h>

#include <cstdint>
#include <iterator>

// Counted indirect draws per bucket for GPU-culled draws. A cull pass appends each visible draw's record into its bucket's
// range of an arguments buffer and counts it in the bucket's count word. The draw pass then records one counted indirect
// draw per bucket, bound to the bucket's pipeline. The recording does not depend on how many draws the cull keeps, so it
// can be kept across frames while the buckets' ranges hold.
namespace org::services {

/** @brief Where bucketed draws are: the signature, the records and their layout, and the count words. */
struct BucketedDrawSource {
    rhi::CommandSignatureHandle signature{};
    rhi::ResourceHandle arguments{};
    std::uint64_t stride = 0;           // bytes per draw record
    std::uint64_t argumentsOffset = 0;  // where a record's arguments start within it
    rhi::ResourceHandle counts{};
    std::uint64_t countWordBase = 0;    // the first bucket's count word; bucket b reads word countWordBase + b
};

/**
 * @brief Records one counted indirect draw per bucket. Bucket b draws up to b.capacity records starting at record
 * firstRecord + b.first, counted by its count word. bind(list, bucket, record) binds the bucket's pipeline and pushes its
 * words, given the index of its first record. It returns false to skip the bucket. A bucket of capacity 0 is skipped
 * without asking. Buckets: a sized range (a span, vector or array) of anything with std::uint32_t `first` and
 * `capacity`. List: anything with ExecuteIndirect as rhi::CommandList has it. Returns the indirect draws recorded.
 */
template <class List, class Buckets, class Bind>
std::uint32_t RecordBuckets(List& list, const BucketedDrawSource& source, std::uint64_t firstRecord, const Buckets& buckets, Bind&& bind) {
    std::uint32_t recorded = 0;
    for (std::uint32_t b = 0; b < std::size(buckets); ++b) {
        const auto& bucket = buckets[b];
        if (!bucket.capacity) continue;
        const std::uint64_t record = firstRecord + bucket.first;
        if (!bind(list, bucket, record)) continue;
        list.ExecuteIndirect(source.signature, source.arguments, record * source.stride + source.argumentsOffset, source.counts,
            (source.countWordBase + b) * sizeof(std::uint32_t), bucket.capacity);
        ++recorded;
    }
    return recorded;
}

} // namespace org::services
