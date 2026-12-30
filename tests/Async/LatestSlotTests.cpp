#include <ORGModuleServices/Async/LatestSlot.h>

#include <cassert>
#include <memory>
#include <thread>

namespace {
using Slot = org::async::LatestSlot<int>;

void Replaces() {
    Slot slot;
    slot.Post(std::make_unique<int>(1));
    slot.Post(std::make_unique<int>(2));
    const auto newest = slot.Take();
    assert(newest && *newest == 2);  // A value replaces the one before
    assert(!slot.Take());            // A take empties the slot
    int held = 0;
    slot.Post(std::make_unique<int>(3));
    assert(slot.TakeInto(held) && held == 3);
    assert(!slot.TakeInto(held) && held == 3);  // An empty slot leaves the held value
}

void Threads() {
    constexpr int kCount = 20000;
    Slot slot;
    std::thread poster([&] {
        for (int step = 1; step <= kCount; ++step)
            slot.Post(std::make_unique<int>(step));
    });
    int seen = 0;
    while (seen < kCount)
        if (const auto some = slot.Take()) {
            assert(*some > seen);  // A consumer beside the poster never goes back, and gets the last value
            seen = *some;
        }
    poster.join();
}
} // namespace

int main() {
    Replaces();
    Threads();
    return 0;
}
