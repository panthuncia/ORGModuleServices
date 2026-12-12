#pragma once

#include <atomic>
#include <cstddef>
#include <utility>

namespace org::async {

// An unbounded queue with one consumer at a time. Push links a node onto a stack and never waits. The consumer takes everything that was
// pushed in one exchange, so neither side has a lock. For consumers that may overlap see InboxQueue.
template <class T>
class SingleConsumerInbox {
public:
    SingleConsumerInbox() = default;
    SingleConsumerInbox(const SingleConsumerInbox&) = delete;
    SingleConsumerInbox& operator=(const SingleConsumerInbox&) = delete;
    ~SingleConsumerInbox() {
        for (Node* node = head.load(std::memory_order_acquire); node;)
            delete std::exchange(node, node->next);
    }

    // Any thread.
    void Push(T a_value) {
        auto* node = new Node{std::move(a_value), head.load(std::memory_order_relaxed)};
        // Release: pairs with TakeAll's exchange, which reads the node.
        while (!head.compare_exchange_weak(node->next, node, std::memory_order_release, std::memory_order_relaxed)) {}
    }

    // The consumer: a_take(T&&) for each value that was pushed before the call, oldest first. Returns how many. What a_take pushes waits for
    // the next call.
    template <class Take>
    std::size_t TakeAll(Take&& a_take) {
        Node* oldest = nullptr;
        for (Node* node = head.exchange(nullptr, std::memory_order_acquire); node;) {
            Node* const next = std::exchange(node->next, oldest);
            oldest = std::exchange(node, next);
        }
        std::size_t count = 0;
        while (oldest) {
            a_take(std::move(oldest->value));
            delete std::exchange(oldest, oldest->next);
            ++count;
        }
        return count;
    }

    // Any thread. A hint: a push may come right after it.
    bool Empty() const { return !head.load(std::memory_order_acquire); }

private:
    struct Node {
        T value;
        Node* next = nullptr;
    };
    std::atomic<Node*> head{nullptr};  // newest first
};

} // namespace org::async
