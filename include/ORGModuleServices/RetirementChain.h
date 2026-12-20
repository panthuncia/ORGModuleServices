#pragma once

#include <Render/Runtime/EventQueue.h>

#include <atomic>
#include <cstddef>
#include <memory>
#include <utility>

namespace org::services {

/**
 * @brief Deferred reclamation by ownership: nothing is freed while a published version that may name it lives.
 * The owner retires into the open node, and each publication holds the node opened with it. Each node holds the next newer one.
 * When the last publication up to a node goes, on whatever thread, the batch returns and the owner Drains it. An owner that drains
 * only when woken passes a_returned, which that thread calls after the batch is queued: a node may die after the owner's last drain.
 * Batch must be movable, with Empty().
 */
template <class Batch>
class RetirementChain {
    struct Returned {
        Batch batch;
        Returned* next = nullptr;
    };
    struct Node {
        explicit Node(RetirementChain* a_chain) : chain(a_chain) { chain->liveNodes.fetch_add(1, std::memory_order_relaxed); }
        Node(const Node&) = delete;
        Node& operator=(const Node&) = delete;
        ~Node() {
            chain->liveNodes.fetch_sub(1, std::memory_order_relaxed);
            if (!batch.Empty()) chain->Return(std::move(batch));
            // Newer nodes go with this one when nothing else holds them. Done iteratively, not by recursion through the chain.
            auto newer = std::move(next);
            while (newer && newer.use_count() == 1) {
                auto after = std::move(newer->next);
                newer.reset();
                newer = std::move(after);
            }
        }
        RetirementChain* chain;
        Batch batch;
        std::shared_ptr<Node> next;
    };

public:
    using ReturnNotify = void (*)();
    explicit RetirementChain(ReturnNotify a_returned = nullptr) : open(std::make_shared<Node>(this)), returnedNotify(a_returned) {}
    RetirementChain(const RetirementChain&) = delete;
    RetirementChain& operator=(const RetirementChain&) = delete;
    ~RetirementChain() {
        returnedNotify = nullptr;
        open.reset();
        Drain([](Batch&&) {});
    }

    /** @brief Owner thread. Where things retired now go. */
    Batch& Open() { return open->batch; }
    /** @brief Owner thread, with a publication made now. The node it holds. */
    std::shared_ptr<const void> Publish() {
        auto node = std::make_shared<Node>(this);
        open->next = node;
        open = std::move(node);
        return open;
    }
    /** @brief Owner thread. Calls a_take(batch) for batches returned since, oldest first. Returns how many. */
    template <class F>
    std::size_t Drain(F&& a_take) {
        Returned* list = returned.exchange(nullptr, std::memory_order_acquire);
        Returned* ordered = nullptr;
        while (list) {
            auto* next = list->next;
            list->next = ordered;
            ordered = list;
            list = next;
        }
        std::size_t count = 0;
        while (ordered) {
            auto* next = ordered->next;
            a_take(std::move(ordered->batch));
            delete ordered;
            returnedCount.fetch_sub(1, std::memory_order_relaxed);
            ordered = next;
            ++count;
        }
        return count;
    }

    struct Stats {
        std::size_t liveNodes = 0;  // nodes a publication still holds, the open one not counted
        std::size_t returned = 0;   // batches returned and not drained yet
    };
    /** @brief Any thread. The chain's census: what it still holds. */
    Stats GetStats() const {
        const auto live = liveNodes.load(std::memory_order_relaxed);
        return {live > 0 ? live - 1 : 0, returnedCount.load(std::memory_order_relaxed)};
    }

private:
    void Return(Batch&& a_batch) {
        auto* node = new Returned{std::move(a_batch)};
        node->next = returned.load(std::memory_order_relaxed);
        returnedCount.fetch_add(1, std::memory_order_relaxed);
        while (!returned.compare_exchange_weak(node->next, node, std::memory_order_release, std::memory_order_relaxed)) {}
        if (returnedNotify) returnedNotify();
    }

    // Declared before open, so they outlive the nodes the destructor lets go of.
    std::atomic<std::size_t> liveNodes{0};
    std::atomic<std::size_t> returnedCount{0};
    std::shared_ptr<Node> open;
    std::atomic<Returned*> returned{nullptr};
    ReturnNotify returnedNotify;
};

/**
 * @brief Immutable publications one thread lets go of for another to drop, so a thread that must not free them never drops them.
 * Any thread pushes, and one thread drops. Teardown and Capacity are the queue's (org::runtime::EventQueue). A queue that lives
 * as long as the process and holds objects that must not be released at its end uses QueueTeardown::Leak.
 */
template <class T, org::runtime::QueueTeardown Teardown = org::runtime::QueueTeardown::Free, std::size_t Capacity = 64>
class Retired {
public:
    void Push(std::shared_ptr<const T>&& a_retired) {
        if (a_retired) queue.Push(std::move(a_retired));
    }
    /** @brief The dropping thread. Lets go of everything pushed so far. */
    void Drop() {
        queue.Drain([](std::shared_ptr<const T>&& a_retired) { const auto dropped = std::move(a_retired); });
    }

private:
    org::runtime::EventQueue<std::shared_ptr<const T>, Capacity, Teardown> queue;
};

} // namespace org::services
