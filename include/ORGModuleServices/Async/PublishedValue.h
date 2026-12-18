#pragma once

#include <ORGModuleServices/Async/PinnedVersions.h>

#include <cstddef>
#include <memory>
#include <mutex>
#include <type_traits>
#include <utility>

namespace org::async {

/**
 * @brief The newest value of a shared_ptr that any thread publishes and any thread reads without a lock. MSVC's
 * std::atomic<std::shared_ptr> takes a spin lock on every load.
 *
 * A read pins (PinnedVersions.h) and either looks at the value in place (Read) or copies the shared_ptr out (Load). A replaced
 * value goes at once when no read is in; otherwise it waits until no pin can have it, and its reference goes at a later Publish
 * or Collect, on that thread. Publishes take a short lock among themselves; reads take none.
 *
 * Compare LatestSlot.h, a mailbox that one consumer empties, and PinnedVersion, for an owner that keeps its versions itself.
 */
template <class T, class Points = NoPinStops>
class PublishedValue {
    using Version = PinnedVersion<std::shared_ptr<T>, Points>;

public:
    /** @brief The value that was newest when the read began, held for as long as this lives. Not to be kept: see the Pin. */
    class Reader {
    public:
        explicit operator bool() const { return value != nullptr; }
        std::add_lvalue_reference_t<T> operator*() const { return *value; }  // T may be const void
        T* operator->() const { return value; }
        T* get() const { return value; }
        /** @brief A reference of its own, to keep the value past this read. */
        std::shared_ptr<T> Share() const { return held ? *held : nullptr; }

        Reader(const Reader&) = delete;
        Reader& operator=(const Reader&) = delete;
        static void* operator new(std::size_t) = delete;

    private:
        friend class PublishedValue;
        explicit Reader(const Version& a_version) : held(a_version.Read()), value(held ? held->get() : nullptr) {}
        typename Version::Reader held;
        T* value;
    };

    PublishedValue() = default;
    explicit PublishedValue(std::shared_ptr<T> a_initial) { Publish(std::move(a_initial)); }
    PublishedValue(const PublishedValue&) = delete;
    PublishedValue& operator=(const PublishedValue&) = delete;

    /** @brief Reads the newest value in place. Any thread. */
    Reader Read() const { return Reader(version); }

    /** @brief A reference to the newest value, or null. Any thread. */
    std::shared_ptr<T> Load() const { return Read().Share(); }

    /** @brief a_value is the newest from now on (null clears). Frees what no reader can have any more. Any thread. */
    void Publish(std::shared_ptr<T> a_value) {
        std::lock_guard lock(publishing);
        PublishLocked(std::move(a_value));
    }

    /**
     * @brief The newest value, or, when there is none, a_make()'s, published. Callers that race all get the one that was published.
     * Any thread. a_make runs under the publishers' lock.
     */
    template <class Make>
    std::shared_ptr<T> LoadOrPublish(Make&& a_make) {
        if (auto loaded = Load())
            return loaded;
        std::lock_guard lock(publishing);
        if (newest)
            return *newest;
        std::shared_ptr<T> made = a_make();
        PublishLocked(made);
        return made;
    }

    /** @brief Frees what no reader can have any more, for a publisher that may not publish again for a while. Any thread. */
    std::size_t Collect() {
        std::lock_guard lock(publishing);
        return retired.Collect([](std::unique_ptr<std::shared_ptr<T>>&&) {});
    }

    /** @brief Replaced values still waiting for their readers. */
    std::size_t Waiting() const {
        std::lock_guard lock(publishing);
        return retired.Size();
    }

private:
    void PublishLocked(std::shared_ptr<T> a_value) {
        auto next = a_value ? std::make_unique<std::shared_ptr<T>>(std::move(a_value)) : nullptr;
        const auto epoch = version.Publish(next.get());
        if (newest)
            retired.Add(epoch, std::move(newest));
        newest = std::move(next);
        retired.Collect([](std::unique_ptr<std::shared_ptr<T>>&&) {});
    }

    Version version;
    mutable std::mutex publishing;
    std::unique_ptr<std::shared_ptr<T>> newest;  // what version points at
    Retired<std::unique_ptr<std::shared_ptr<T>>, Points> retired;
};

} // namespace org::async
