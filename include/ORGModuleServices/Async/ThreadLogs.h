#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <span>
#include <type_traits>
#include <utility>

namespace org::async {

// Where the tests stop a thread between two steps. Nothing otherwise.
struct NoLogStops {
    static void At() noexcept {}
};

// One log per thread for many small records that one consumer at a time reads. Appending copies the record to the end of the thread's own log,
// so writers share nothing: no lock, no loop and, once the log has its memory, no allocation. Records of one thread come out in the order they
// went in. Between threads there is no order: a record carries a number where that matters. A log outlives its thread, and a later thread goes
// on with it.
//
// Records are the types a log takes, all trivially copyable. Each can bring bytes of any length with it. Tag makes two sets of logs of the
// same records two types: there is one set for a type in the process, and it is never destroyed.
template <class Tag, class Points, class... Records>
class BasicThreadLogs {
    static_assert((std::is_trivially_copyable_v<Records> && ...) && ((alignof(Records) <= 16) && ...));

public:
    // Any thread. Whether the log just began a new piece of memory: about a chunk of records waits for the consumer then.
    template <class Record>
    static bool Append(const Record& a_record, std::span<const std::byte> a_bytes = {}) {
        static_assert((std::is_same_v<Record, Records> || ...));
        Log& log = *Mine().log;
        const std::uint32_t size = Rounded(sizeof(Head)) + Rounded(sizeof(Record)) + Rounded(a_bytes.size());
        Chunk* chunk = log.writing;
        // Relaxed: only this thread writes it.
        auto at = chunk->filled.load(std::memory_order_relaxed);
        const bool full = chunk->capacity - at < size;
        Chunk* const before = chunk;
        if (full) {
            // Acquire: pairs with the consumer's release when it gave the chunk back, after its last read of it.
            chunk = size <= kCapacity ? log.spare.exchange(nullptr, std::memory_order_acquire) : nullptr;
            if (chunk)
                chunk->Reset();
            else
                chunk = Chunk::Make((std::max)(size, kCapacity));
            at = 0;
        }
        std::byte* to = chunk->Bytes() + at;
        new (to) Head{TypeOf<Record>(), static_cast<std::uint32_t>(a_bytes.size())};
        std::memcpy(to + Rounded(sizeof(Head)), &a_record, sizeof(Record));
        if (!a_bytes.empty())
            std::memcpy(to + Rounded(sizeof(Head)) + Rounded(sizeof(Record)), a_bytes.data(), a_bytes.size());
        Points::At();
        // Release: pairs with the consumer's acquire, so it reads the whole record.
        chunk->filled.store(at + size, std::memory_order_release);
        if (full) {
            Points::At();
            // Release: pairs with the consumer's acquire. The chunk before is done: its count doesn't change after this.
            before->next.store(chunk, std::memory_order_release);
            log.writing = chunk;
        }
        return full;
    }

    // The consumer: notes where each log ends. Whatever was appended before the call is before that end.
    static void Mark() {
        // Acquire: pairs with the release of the log's push.
        marked = logs.load(std::memory_order_acquire);
        for (Log* log = marked; log; log = log->next) {
            Chunk* chunk = log->reading;
            while (Chunk* const next = chunk->next.load(std::memory_order_acquire))
                chunk = next;
            Points::At();
            log->endChunk = chunk;
            // Acquire: pairs with the append's release, so whole records are before the end.
            log->end = chunk->filled.load(std::memory_order_acquire);
        }
    }

    // The consumer: a_take(const Record&, std::span<const std::byte>) for each record before the ends of the last Mark that no call has taken
    // yet. Returns how many. They are the consumer's only during the call of a_take.
    template <class Take>
    static std::size_t TakeMarked(Take&& a_take) {
        std::size_t count = 0;
        for (Log* log = marked; log; log = log->next) {
            for (;;) {
                Chunk* const chunk = log->reading;
                const bool last = chunk == log->endChunk;
                // Another chunk follows this one, and its link came after its last record.
                const auto filled = last ? log->end : chunk->filled.load(std::memory_order_acquire);
                for (; log->read < filled; ++count) {
                    const std::byte* const from = chunk->Bytes() + log->read;
                    const auto head = *std::launder(reinterpret_cast<const Head*>(from));
                    log->read += TakeOne(head, from + Rounded(sizeof(Head)), a_take, std::index_sequence_for<Records...>{});
                }
                if (last)
                    break;
                log->reading = chunk->next.load(std::memory_order_acquire);
                log->read = 0;
                Chunk* gone = chunk;
                if (gone->capacity == kCapacity)
                    gone = log->spare.exchange(gone, std::memory_order_acq_rel);
                if (gone)
                    Chunk::Free(gone);
            }
        }
        return count;
    }

    // Both: every record that was appended before the call, and maybe some that come meanwhile.
    template <class Take>
    static std::size_t TakeAll(Take&& a_take) {
        Mark();
        return TakeMarked(a_take);
    }

    // How many threads ever had a log at once.
    static std::size_t Logs() {
        std::size_t count = 0;
        for (Log* log = logs.load(std::memory_order_acquire); log; log = log->next)
            ++count;
        return count;
    }

private:
    struct Head {
        std::uint32_t type;
        std::uint32_t bytes;
    };
    struct alignas(16) Chunk {
        std::atomic<Chunk*> next{nullptr};
        std::atomic<std::uint32_t> filled{0};
        std::uint32_t capacity = 0;
        std::byte* Bytes() { return reinterpret_cast<std::byte*>(this + 1); }
        void Reset() {
            next.store(nullptr, std::memory_order_relaxed);
            filled.store(0, std::memory_order_relaxed);
        }
        static Chunk* Make(std::uint32_t a_capacity) {
            auto* chunk = new (::operator new(sizeof(Chunk) + a_capacity, std::align_val_t{alignof(Chunk)})) Chunk;
            chunk->capacity = a_capacity;
            return chunk;
        }
        static void Free(Chunk* a_chunk) { ::operator delete(a_chunk, std::align_val_t{alignof(Chunk)}); }
    };
    static constexpr std::uint32_t kCapacity = 16 * 1024 - sizeof(Chunk);
    struct Log {
        Chunk* writing = Chunk::Make(kCapacity);  // its thread's
        std::atomic<bool> used{true};
        std::byte apart[64 - sizeof(void*) - sizeof(std::atomic<bool>)]{};  // what the thread writes from what the consumer does
        // The consumer's.
        Chunk* reading = writing;
        std::uint32_t read = 0;
        Chunk* endChunk = nullptr;
        std::uint32_t end = 0;
        std::atomic<Chunk*> spare{nullptr};
        Log* next = nullptr;
    };
    struct Own {
        Log* log = Claim();
        // Release: pairs with Claim's exchange, so the next thread goes on where this one stopped.
        ~Own() { log->used.store(false, std::memory_order_release); }
    };
    // Pushed to and never taken from, so the consumer walks it at any time.
    static inline std::atomic<Log*> logs{nullptr};
    static inline Log* marked = nullptr;  // the consumer's

    static constexpr std::uint32_t Rounded(std::size_t a_size) { return static_cast<std::uint32_t>((a_size + 15) & ~std::size_t{15}); }
    template <class Record>
    static constexpr std::uint32_t TypeOf() {
        std::uint32_t at = 0;
        (void)((std::is_same_v<Record, Records> || (++at, false)) || ...);
        return at;
    }
    template <class Take, std::size_t... At>
    static std::uint32_t TakeOne(const Head& a_head, const std::byte* a_from, Take& a_take, std::index_sequence<At...>) {
        std::uint32_t size = 0;
        const auto take = [&]<class Record>(std::type_identity<Record>) {
            const auto& record = *std::launder(reinterpret_cast<const Record*>(a_from));
            a_take(record, std::span<const std::byte>(a_from + Rounded(sizeof(Record)), a_head.bytes));
            size = Rounded(sizeof(Head)) + Rounded(sizeof(Record)) + Rounded(a_head.bytes);
        };
        (void)((a_head.type == At && (take(std::type_identity<Records>{}), true)) || ...);
        return size;
    }
    static Log* Claim() {
        for (auto* log = logs.load(std::memory_order_acquire); log; log = log->next)
            if (!log->used.load(std::memory_order_relaxed) && !log->used.exchange(true, std::memory_order_acq_rel))
                return log;
        auto* log = new Log();
        log->next = logs.load(std::memory_order_relaxed);
        while (!logs.compare_exchange_weak(log->next, log, std::memory_order_release, std::memory_order_relaxed)) {}
        return log;
    }
    static Own& Mine() {
        thread_local Own own;
        return own;
    }
};

template <class Tag, class... Records>
using ThreadLogs = BasicThreadLogs<Tag, NoLogStops, Records...>;

} // namespace org::async
