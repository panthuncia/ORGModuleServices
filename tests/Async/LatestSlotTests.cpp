#include <ORGModuleServices/Async/JoiningSlot.h>

#include <cassert>
#include <memory>
#include <thread>
#include <vector>

namespace {
using Steps = std::vector<int>;
constexpr auto kInFront = [](const Steps& a_older, Steps& a_newer) { a_newer.insert(a_newer.begin(), a_older.begin(), a_older.end()); };
using JoinedSlot = org::async::JoiningSlot<Steps, kInFront>;

std::unique_ptr<Steps> Of(int a_step) { return std::make_unique<Steps>(Steps{a_step}); }

void Joins() {
    JoinedSlot slot;
    slot.Post(Of(1));
    slot.Post(Of(2));
    slot.Post(Of(3));
    const auto all = slot.Take();
    assert(all && *all == (Steps{1, 2, 3}));  // Values nobody took join, older before newer
    assert(!slot.Take());  // A take empties the slot
    slot.Post(Of(4));
    Steps held{0};
    assert(slot.TakeInto(held) && held == Steps{4});  // After a take the next value stands alone
    assert(!slot.TakeInto(held) && held == Steps{4});  // An empty slot leaves the held value
}

void Replaces() {
    org::async::LatestSlot<Steps> slot;
    slot.Post(Of(1));
    slot.Post(Of(2));
    const auto newest = slot.Take();
    assert(newest && *newest == Steps{2});  // A value value replaces the one before
}

void Threads() {
    constexpr int kCount = 20000;
    JoinedSlot slot;
    std::thread poster([&] {
        for (int step = 0; step < kCount; ++step)
            slot.Post(Of(step));
    });
    Steps seen;
    while (seen.size() < kCount)
        if (const auto some = slot.Take())
            seen.insert(seen.end(), some->begin(), some->end());
    poster.join();
    bool inOrder = seen.size() == kCount;
    for (int step = 0; inOrder && step < kCount; ++step)
        inOrder = seen[step] == step;
    assert(inOrder);  // A consumer beside the poster gets every step once, in order
}
} // namespace

int main() {
    Joins();
    Replaces();
    Threads();
    return 0;
}
