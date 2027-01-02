#pragma once

// First-fit placement of ranges in a growing space of units (rows, indices, slots), with the freed ranges coalesced.
// The state is the caller's: a map of free runs and a top. So a host that copies or replays its tables column by column keeps
// them as plain members. Header-only, standard library only.

#include <cstdint>
#include <iterator>
#include <map>

namespace org::buffers {

// Free runs below the top, first unit -> unit count. Neighbouring runs are always merged.
using FreeRuns = std::map<std::uint32_t, std::uint32_t>;

inline constexpr std::uint32_t kNoRange = ~0u;

// What returning the range just below the top does.
enum class TopShrink : std::uint8_t {
    Lower,  // the top comes down past it, so the space a host must back stays as small as it can
    Keep,   // it stays a free run, and the top only grows
};

// Places a_count units in the first free run that holds them, else at a_top, which grows. kNoRange when they would take the
// top past a_limit. A zero count changes nothing and returns the first run's start, or the top.
inline std::uint32_t AllocateRange(FreeRuns& a_free, std::uint32_t& a_top, std::uint32_t a_count, std::uint64_t a_limit = UINT64_MAX)
{
    for (auto run = a_free.begin(); run != a_free.end(); ++run) {
        if (run->second < a_count)
            continue;
        const std::uint32_t first = run->first, rest = run->second - a_count;
        if (a_count) {
            a_free.erase(run);
            if (rest)
                a_free.emplace(first + a_count, rest);
        }
        return first;
    }
    if (std::uint64_t(a_top) + a_count > a_limit)
        return kNoRange;
    const std::uint32_t first = a_top;
    a_top += a_count;
    return first;
}

// Returns a placed range and merges it with its free neighbours. False, changing nothing, when a_first already starts a free
// run, which is a range returned twice. A zero count returns true and changes nothing.
inline bool ReturnRange(FreeRuns& a_free, std::uint32_t& a_top, std::uint32_t a_first, std::uint32_t a_count, TopShrink a_shrink = TopShrink::Lower)
{
    if (!a_count)
        return true;
    auto [at, inserted] = a_free.emplace(a_first, a_count);
    if (!inserted)
        return false;
    if (auto next = std::next(at); next != a_free.end() && at->first + at->second == next->first) {
        at->second += next->second;
        a_free.erase(next);
    }
    if (at != a_free.begin()) {
        if (auto previous = std::prev(at); previous->first + previous->second == at->first) {
            previous->second += at->second;
            a_free.erase(at);
            at = previous;
        }
    }
    if (a_shrink == TopShrink::Lower && at->first + at->second == a_top) {
        a_top = at->first;
        a_free.erase(at);
    }
    return true;
}

// Takes a given range out of the free runs, for a host that gives the space behind it away. False, changing nothing, unless all of
// it is free. A zero count returns true and changes nothing.
inline bool TakeRange(FreeRuns& a_free, std::uint32_t a_first, std::uint32_t a_count)
{
    if (!a_count)
        return true;
    auto run = a_free.upper_bound(a_first);
    if (run == a_free.begin())
        return false;
    --run;
    const std::uint32_t before = a_first - run->first;
    if (run->second < before || run->second - before < a_count)
        return false;
    const std::uint32_t after = run->second - before - a_count;
    if (after)
        a_free.emplace_hint(std::next(run), a_first + a_count, after);
    if (before)
        run->second = before;
    else
        a_free.erase(run);
    return true;
}

}  // namespace org::buffers
