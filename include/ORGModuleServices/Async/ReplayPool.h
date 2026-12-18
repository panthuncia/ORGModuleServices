#pragma once

#include <algorithm>
#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace org::async {

/**
 * @brief One catch-up of a pooled snapshot off the owner thread. A new one per dispatch, so a job that finds it claimed does
 * nothing. Derive from it to carry what the catch-up reports back.
 */
struct ReplaySpare {
    std::atomic<bool> claimed{false};  // taken by the job or by the owner, whichever runs the catch-up first
    std::atomic<bool> busy{false};     // the catch-up isn't done; stored with release once it is, after its writes
};

/** @brief Traits with a catch-up: `static void CatchUp(T& a_snapshot, const T& a_source, Spare& a_spare)`. */
template <class Traits, class T>
concept ReplayCatchUp = requires(T& a_snapshot, const T& a_source, typename Traits::Spare& a_spare) {
    Traits::CatchUp(a_snapshot, a_source, a_spare);
};

/**
 * @brief Pooled snapshots of a writer's state that readers hold by shared_ptr. Each publication takes an entry no reader holds,
 * the one with the least to replay, and the owner brings it up to date (from its logs, or whole). A spare entry can be caught up
 * on a worker meanwhile, so the next publication has less to replay. The pool knows nothing of the logs: a reach callback ranks
 * entries (higher has less to replay) and the traits' CatchUp replays.
 *
 * Traits: `using Payload` (what the owner keeps per entry, such as a log cursor), `using Spare` (ReplaySpare or derived from it),
 * and, for spares, `static void CatchUp(T&, const T&, Spare&)`, which runs on a worker or on the owner and is the only writer
 * of its snapshot meanwhile.
 *
 * Owner thread only, except the spare's job. An entry is free when the pool holds its snapshot's only reference. use_count reads
 * relaxed, so taking an entry puts an acquire fence after it: every reader's last use happens before the owner writes.
 */
template <class T, class Traits>
class ReplayPool {
public:
    using Payload = typename Traits::Payload;
    using Spare = typename Traits::Spare;

    struct Entry {
        std::shared_ptr<T> snapshot = std::make_shared<T>();
        Payload payload{};
        std::shared_ptr<Spare> spare = std::make_shared<Spare>();
        std::shared_ptr<const T> source;  // what the spare's job reads by address, held until the owner finishes it
    };

    enum class Finished : std::uint8_t {
        None,     // no catch-up was pending
        RunHere,  // the job had not started, so the owner ran it
        Waited,   // the job was running, and the owner waited for it
    };

    struct Taken {
        std::size_t index = 0;
        bool grew = false;  // a new entry: every one was held
        Finished finished = Finished::None;
    };

    ReplayPool() = default;
    ReplayPool(const ReplayPool&) = delete;
    ReplayPool& operator=(const ReplayPool&) = delete;
    /** @brief Finishes every spare, since its job reads the pool's snapshots by address. */
    ~ReplayPool() {
        for (auto& entry : entries)
            FinishSpare(entry);
    }

    std::size_t size() const { return entries.size(); }
    Entry& operator[](std::size_t a_index) { return entries[a_index]; }
    const Entry& operator[](std::size_t a_index) const { return entries[a_index]; }
    auto begin() { return entries.begin(); }
    auto end() { return entries.end(); }
    auto begin() const { return entries.begin(); }
    auto end() const { return entries.end(); }

    /** @brief Whether no reader holds a_entry's snapshot. A busy spare is free: taking it finishes it first. */
    static bool Free(const Entry& a_entry) { return a_entry.snapshot.use_count() == 1; }
    static bool Busy(const Entry& a_entry) { return a_entry.spare->busy.load(std::memory_order_acquire); }

    /**
     * @brief The free entry with the highest a_reach(const Entry&) (std::uint64_t; the first of equals), or a new one. Its spare is
     * finished and its source let go, so the owner may write the snapshot.
     */
    template <class Reach>
    Taken Take(Reach&& a_reach) {
        Taken taken{entries.size()};
        std::uint64_t best = 0;
        for (std::size_t i = 0; i < entries.size(); ++i) {
            if (!Free(entries[i]))
                continue;
            const std::uint64_t reach = a_reach(std::as_const(entries[i]));
            if (taken.index == entries.size() || reach > best) {
                taken.index = i;
                best = reach;
            }
        }
        if (taken.index == entries.size()) {
            entries.emplace_back();
            taken.grew = true;
            return taken;
        }
        std::atomic_thread_fence(std::memory_order_acquire);  // after the last holder's release
        auto& entry = entries[taken.index];
        taken.finished = FinishSpare(entry);
        entry.source.reset();
        return taken;
    }

    /**
     * @brief Catches up a spare to a_source on a worker. The spare is the free, idle entry other than a_published with the highest
     * a_reach(const Entry&) (std::optional<std::uint64_t>; nullopt: not a spare), or, with a_grow, a new one; without, none is
     * dispatched. a_prepare(Entry&, Spare& a_next) runs on the owner before the job and fills the new spare from the entry's.
     * a_dispatch(std::function<void()>) hands the job to a worker and returns false when it couldn't, and then the job runs here.
     * Returns the spare's index and whether it grew the pool.
     */
    template <class Reach, class Prepare, class Dispatch>
        requires ReplayCatchUp<Traits, T>
    std::optional<Taken> DispatchSpare(std::size_t a_published, std::shared_ptr<const T> a_source, bool a_grow, Reach&& a_reach, Prepare&& a_prepare,
                                       Dispatch&& a_dispatch) {
        Taken taken{entries.size()};
        std::uint64_t best = 0;
        for (std::size_t i = 0; i < entries.size(); ++i) {
            if (i == a_published || !Free(entries[i]) || Busy(entries[i]))
                continue;
            const std::optional<std::uint64_t> reach = a_reach(std::as_const(entries[i]));
            if (!reach)
                continue;
            if (taken.index == entries.size() || *reach > best) {
                taken.index = i;
                best = *reach;
            }
        }
        if (taken.index == entries.size()) {
            if (!a_grow)
                return std::nullopt;
            entries.emplace_back();
            taken.grew = true;
        } else {
            std::atomic_thread_fence(std::memory_order_acquire);  // after the last holder's release
        }
        auto& entry = entries[taken.index];
        entry.source = std::move(a_source);
        auto next = std::make_shared<Spare>();
        a_prepare(entry, *next);
        next->busy.store(true, std::memory_order_relaxed);
        entry.spare = next;
        // The job reads the snapshots by address. The pool and entry.source hold them until the owner finishes it.
        auto job = [snapshot = entry.snapshot.get(), source = entry.source.get(), spare = std::move(next)]() {
            if (spare->claimed.exchange(true, std::memory_order_acq_rel))
                return;
            Traits::CatchUp(*snapshot, *source, *spare);
            spare->busy.store(false, std::memory_order_release);
            spare->busy.notify_all();
        };
        if (!a_dispatch(std::function<void()>(job)))
            job();
        return taken;
    }

    /** @brief Runs a_entry's catch-up here if its job hasn't started, else waits for it. */
    static Finished FinishSpare(Entry& a_entry) {
        auto& spare = *a_entry.spare;
        if (!spare.busy.load(std::memory_order_acquire))
            return Finished::None;
        if (!spare.claimed.exchange(true, std::memory_order_acq_rel)) {
            if constexpr (ReplayCatchUp<Traits, T>)
                Traits::CatchUp(*a_entry.snapshot, *a_entry.source, spare);
            spare.busy.store(false, std::memory_order_relaxed);
            return Finished::RunHere;
        }
        spare.busy.wait(true, std::memory_order_acquire);
        return Finished::Waited;
    }

    /**
     * @brief Lets go of free, idle entries past a_keepFree, keeping those with the highest a_reach(const Entry&) (std::uint64_t).
     * A free entry is only memory. Returns how many went.
     */
    template <class Reach>
    std::size_t Trim(std::size_t a_keepFree, Reach&& a_reach) {
        std::vector<std::size_t> idle;
        for (std::size_t i = 0; i < entries.size(); ++i)
            if (Free(entries[i]) && !Busy(entries[i]))
                idle.push_back(i);
        if (idle.size() <= a_keepFree)
            return 0;
        std::vector<std::uint64_t> reach(entries.size(), 0);
        for (const std::size_t i : idle)
            reach[i] = a_reach(std::as_const(entries[i]));
        std::stable_sort(idle.begin(), idle.end(), [&](std::size_t a_left, std::size_t a_right) { return reach[a_left] > reach[a_right]; });
        std::vector<std::uint8_t> drop(entries.size(), 0);
        for (std::size_t k = a_keepFree; k < idle.size(); ++k)
            drop[idle[k]] = 1;
        // A busy spare's job reads its objects by address, which moving its Entry leaves in place.
        std::size_t i = 0;
        std::erase_if(entries, [&](const Entry&) { return drop[i++] != 0; });
        return idle.size() - a_keepFree;
    }

private:
    std::vector<Entry> entries;
};

} // namespace org::async
