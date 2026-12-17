#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <utility>

namespace org::async {

// Versions that one owner publishes and any thread reads, with no lock and no count on the version. A reader pins: it writes the epoch into
// a slot of its thread's own, and clears it when done. The owner lets go of what a version no longer needs once no slot holds an epoch
// from before that version. A reader that is held up in between delays memory, never a thread.

// Where the tests stop a thread between two steps. Nothing otherwise.
struct NoPinStops {
    static void At() noexcept {}
};

// The epochs of every PinnedVersion in the process, and one slot per reading thread.
template <class Points = NoPinStops>
class BasicReaderEpochs {
public:
    static constexpr std::uint64_t kNone = ~std::uint64_t{0};

    // Keeps every version that is current from now on, and the pages it names, until it goes. A pin belongs to a scope of one thread: it can't
    // be copied, moved or put on the heap. A pin inside another costs nothing and keeps what the outer one keeps.
    class Pin {
    public:
        Pin() : slot(Mine()) {
            if (slot.depth++)
                return;
            const auto at = epoch.load(std::memory_order_seq_cst);
            Points::At();
            // Sequentially consistent, as are the reader's load of the current version after it, the owner's publish before Advance and
            // its look at the slots in Oldest. Either Oldest sees this epoch, or the load that follows sees the owner's new version.
            slot.slot->pinned.store(at, std::memory_order_seq_cst);
            Points::At();
        }
        ~Pin() {
            if (--slot.depth)
                return;
            // Release: what the reader read happens before the owner reuses it.
            slot.slot->pinned.store(kNone, std::memory_order_release);
        }
        Pin(const Pin&) = delete;
        Pin& operator=(const Pin&) = delete;
        static void* operator new(std::size_t) = delete;
        static void* operator new[](std::size_t) = delete;

    private:
        struct ThreadSlot;
        friend class BasicReaderEpochs;
        ThreadSlot& slot;
    };

    // The owner, after it published a version: the epoch that what the version before had alone may go at.
    static std::uint64_t Advance() noexcept { return epoch.fetch_add(1, std::memory_order_seq_cst) + 1; }

    // The oldest epoch pinned, or the present one. What may go at this epoch or an earlier one has no reader left.
    static std::uint64_t Oldest() noexcept {
        std::uint64_t oldest = epoch.load(std::memory_order_seq_cst);
        // Sequentially consistent as well: a slot that isn't here yet is stored to, and the version loaded, after this.
        for (auto* slot = slots.load(std::memory_order_seq_cst); slot; slot = slot->next) {
            const auto pinned = slot->pinned.load(std::memory_order_seq_cst);
            if (pinned < oldest)
                oldest = pinned;
        }
        return oldest;
    }

private:
    struct Slot {
        std::atomic<std::uint64_t> pinned{kNone};
        std::atomic<bool> used{true};
        Slot* next = nullptr;
    };
    static inline std::atomic<std::uint64_t> epoch{1};
    // Pushed to and never taken from, so the owner walks it at any time. A thread that ends leaves its slot to a later one.
    static inline std::atomic<Slot*> slots{nullptr};

    static Slot* Claim() {
        for (auto* slot = slots.load(std::memory_order_acquire); slot; slot = slot->next)
            if (!slot->used.load(std::memory_order_relaxed) && !slot->used.exchange(true, std::memory_order_acq_rel))
                return slot;
        auto* slot = new Slot();
        slot->next = slots.load(std::memory_order_relaxed);
        while (!slots.compare_exchange_weak(slot->next, slot, std::memory_order_seq_cst, std::memory_order_relaxed)) {}
        return slot;
    }
    static typename Pin::ThreadSlot& Mine() {
        thread_local typename Pin::ThreadSlot slot;
        return slot;
    }
};

template <class Points>
struct BasicReaderEpochs<Points>::Pin::ThreadSlot {
    Slot* slot = Claim();
    std::uint32_t depth = 0;
    ~ThreadSlot() { slot->used.store(false, std::memory_order_release); }
};

using ReaderEpochs = BasicReaderEpochs<>;

// The version that is current. The owner publishes, any thread reads.
template <class Version, class Points = NoPinStops>
class PinnedVersion {
public:
    using Epochs = BasicReaderEpochs<Points>;

    // The current version for as long as this lives. Not to be kept: see Pin.
    class Reader {
    public:
        explicit operator bool() const { return version != nullptr; }
        const Version& operator*() const { return *version; }
        const Version* operator->() const { return version; }
        Reader(const Reader&) = delete;
        Reader& operator=(const Reader&) = delete;
        static void* operator new(std::size_t) = delete;

    private:
        friend class PinnedVersion;
        explicit Reader(const std::atomic<const Version*>& a_current) : version(a_current.load(std::memory_order_seq_cst)) {}
        typename Epochs::Pin pin;  // before version: the epoch is in the slot when the version is loaded
        const Version* version;
    };

    PinnedVersion() = default;
    PinnedVersion(const PinnedVersion&) = delete;
    PinnedVersion& operator=(const PinnedVersion&) = delete;

    Reader Read() const { return Reader(current); }

    // The owner: a_next is current from now on. Returns the epoch that the one before may go at (Retired).
    std::uint64_t Publish(const Version* a_next) {
        current.store(a_next, std::memory_order_seq_cst);
        Points::At();
        return Epochs::Advance();
    }

private:
    std::atomic<const Version*> current{nullptr};
};

// The owner's: what waits until no reader can have it.
template <class T, class Points = NoPinStops>
class Retired {
public:
    void Add(std::uint64_t a_epoch, T a_value) { waiting.emplace_back(a_epoch, std::move(a_value)); }
    // a_free(T&&) for what no reader can have any more.
    template <class Free>
    std::size_t Collect(Free&& a_free) {
        if (waiting.empty())
            return 0;
        const auto oldest = BasicReaderEpochs<Points>::Oldest();
        std::size_t count = 0;
        for (; !waiting.empty() && waiting.front().first <= oldest; waiting.pop_front(), ++count)
            a_free(std::move(waiting.front().second));
        return count;
    }
    std::size_t Size() const { return waiting.size(); }

private:
    std::deque<std::pair<std::uint64_t, T>> waiting;  // by epoch, oldest first
};

} // namespace org::async
