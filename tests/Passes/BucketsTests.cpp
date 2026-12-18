// Bucket planning and bucketed draw recording (ORGModuleServices/Passes/BucketPlan.h, BucketedDraws.h). No device.
#include <ORGModuleServices/Passes/BucketPlan.h>
#include <ORGModuleServices/Passes/BucketedDraws.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <span>
#include <vector>

#define CHECK(expression) do { if (!(expression)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expression); return __LINE__; } } while (false)

namespace {

using namespace org::services;

int TestGrouping() {
    BucketGrouping<int> grouping;
    CHECK(grouping.Add(7) == 0);
    CHECK(grouping.Add(3) == 1);
    CHECK(grouping.Add(7) == 0);
    CHECK(grouping.Count() == 2);
    CHECK(grouping.Keys()[1] == 3);
    return 0;
}

int TestSizing() {
    // Fresh: powers of two, back to back.
    const std::vector<std::uint64_t> need = { 3, 0, 5 };
    std::vector<BucketRange> out(need.size());
    auto sizing = SizeBuckets(need, {}, 1000, out);
    CHECK(sizing.exact == 8 && sizing.total == 12 && sizing.fitted);
    CHECK(out[0] == (BucketRange{ 0, 4 }) && out[1] == (BucketRange{ 4, 0 }) && out[2] == (BucketRange{ 4, 8 }));
    // Sticky: a need that fits keeps the previous capacity, a larger one grows.
    const std::vector<std::uint32_t> previous = { 4, 0, 8 };
    const std::vector<std::uint64_t> less = { 1, 2, 9 };
    sizing = SizeBuckets(less, previous, 1000, out);
    CHECK(out[0].capacity == 4 && out[1].capacity == 2 && out[2].capacity == 16);
    CHECK(out[2].first == 6);
    // Over the bound: exact needs.
    sizing = SizeBuckets(less, previous, 12, out);
    CHECK(!sizing.fitted && out[0].capacity == 1 && out[1].capacity == 2 && out[2].capacity == 9 && out[2].first == 3);
    return 0;
}

struct Execute {
    std::uint64_t offset, countOffset;
    std::uint32_t maxCount;
};

struct FakeList {
    std::vector<Execute> executes;
    void ExecuteIndirect(rhi::CommandSignatureHandle, rhi::ResourceHandle, std::uint64_t offset, rhi::ResourceHandle, std::uint64_t countOffset, std::uint32_t maxCount) {
        executes.push_back({ offset, countOffset, maxCount });
    }
};

int TestRecording() {
    const std::array<BucketRange, 4> buckets = { { { 0, 4 }, { 4, 0 }, { 4, 2 }, { 6, 8 } } };
    const BucketedDrawSource source{ {}, {}, 32, 8, {}, 10 };
    FakeList list;
    std::vector<std::uint64_t> bound;
    // Bucket 2 is skipped by its binder, bucket 1 for its capacity.
    const auto recorded = RecordBuckets(list, source, 100, std::span(buckets), [&](FakeList&, const BucketRange& bucket, std::uint64_t record) {
        bound.push_back(record);
        return bucket.first != 4 || bucket.capacity != 2;
    });
    CHECK(recorded == 2 && list.executes.size() == 2);
    CHECK(bound.size() == 3 && bound[0] == 100 && bound[1] == 104 && bound[2] == 106);
    CHECK(list.executes[0].offset == 100 * 32 + 8 && list.executes[0].countOffset == 10 * 4 && list.executes[0].maxCount == 4);
    CHECK(list.executes[1].offset == 106 * 32 + 8 && list.executes[1].countOffset == 13 * 4 && list.executes[1].maxCount == 8);
    return 0;
}

} // namespace

int main() {
    if (const int line = TestGrouping()) return line;
    if (const int line = TestSizing()) return line;
    if (const int line = TestRecording()) return line;
    std::puts("BucketsTests passed");
    return 0;
}
