#pragma once

#include <atomic>
#include <functional>
#include <utility>

namespace org::async {

/**
 * @brief Opens once and stays open. What waits for it runs in the order it came, on the thread that opens it, or at once when it is
 * open. Lock-free: no thread waits for another.
 */
class OnceGate {
public:
    OnceGate() = default;
    OnceGate(const OnceGate&) = delete;
    OnceGate& operator=(const OnceGate&) = delete;
    ~OnceGate()
    {
        for (auto* waiter = m_head.load(std::memory_order_acquire); waiter && waiter != &m_open;)
            delete std::exchange(waiter, waiter->next);
    }

    bool IsOpen() const { return m_head.load(std::memory_order_acquire) == &m_open; }

    /** @brief Any thread. */
    void Then(std::function<void()> then)
    {
        auto* waiter = new Waiter{std::move(then), m_head.load(std::memory_order_acquire)};
        do {
            if (waiter->next == &m_open) {
                const auto run = std::move(waiter->then);
                delete waiter;
                run();
                return;
            }
        } while (!m_head.compare_exchange_weak(waiter->next, waiter, std::memory_order_acq_rel, std::memory_order_acquire));
    }

    /** @brief One thread, once. */
    void Open()
    {
        Waiter* first = nullptr;
        for (auto* waiter = m_head.exchange(&m_open, std::memory_order_acq_rel); waiter && waiter != &m_open;) {
            auto* const next = std::exchange(waiter->next, first);
            first = std::exchange(waiter, next);
        }
        while (first) {
            first->then();
            delete std::exchange(first, first->next);
        }
    }

private:
    struct Waiter {
        std::function<void()> then;
        Waiter* next = nullptr;
    };
    Waiter m_open;  // only its address is used: m_head points at it once the gate is open
    std::atomic<Waiter*> m_head{nullptr};
};

} // namespace org::async
