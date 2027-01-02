// First fit, coalescing on both sides, the top coming down or not, and a range returned twice.

#include <ORGModuleServices/Buffers/RangeAllocator.h>

#include <cassert>
#include <cstdio>

int main() {
    using namespace org::buffers;
    FreeRuns free;
    std::uint32_t top = 0;
    const std::uint32_t a = AllocateRange(free, top, 4), b = AllocateRange(free, top, 2), c = AllocateRange(free, top, 3);
    assert(a == 0 && b == 4 && c == 6 && top == 9);
    assert(ReturnRange(free, top, a, 4) && free.size() == 1);
    assert(!ReturnRange(free, top, a, 4));
    // The first run that fits, split.
    assert(AllocateRange(free, top, 1) == 0 && free.at(1) == 3);
    // b joins the run before it.
    assert(ReturnRange(free, top, b, 2) && free.size() == 1 && free.at(1) == 5);
    // c joins the run before it, which then reaches the top and goes.
    assert(ReturnRange(free, top, c, 3) && free.empty() && top == 1);
    // Past the limit.
    assert(AllocateRange(free, top, 8, 8) == kNoRange && top == 1);

    // Keep: the top only grows.
    FreeRuns kept;
    std::uint32_t end = 0;
    const std::uint32_t d = AllocateRange(kept, end, 5);
    assert(ReturnRange(kept, end, d, 5, TopShrink::Keep) && end == 5 && kept.at(0) == 5);
    // A run that joins one after it.
    assert(AllocateRange(kept, end, 5) == 0);
    assert(ReturnRange(kept, end, 3, 2, TopShrink::Keep) && ReturnRange(kept, end, 0, 3, TopShrink::Keep) && kept.size() == 1 && kept.at(0) == 5);

    // A given range out of the free ones: inside a run, at both ends of one, and a whole one.
    FreeRuns runs{ { 10, 10 }, { 30, 5 } };
    assert(TakeRange(runs, 13, 4) && runs == (FreeRuns{ { 10, 3 }, { 17, 3 }, { 30, 5 } }));
    assert(TakeRange(runs, 10, 1) && TakeRange(runs, 19, 1) && runs == (FreeRuns{ { 11, 2 }, { 17, 2 }, { 30, 5 } }));
    assert(TakeRange(runs, 30, 5) && runs == (FreeRuns{ { 11, 2 }, { 17, 2 } }));
    // Not free, or not all of it.
    assert(!TakeRange(runs, 5, 1) && !TakeRange(runs, 12, 2) && !TakeRange(runs, 13, 1) && !TakeRange(runs, 30, 1) && TakeRange(runs, 0, 0));
    assert(runs == (FreeRuns{ { 11, 2 }, { 17, 2 } }));
    std::puts("range allocator: ok");
    return 0;
}
