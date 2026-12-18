#pragma once

#include <cstddef>
#include <utility>

#include <Render/Runtime/PushStack.h>

namespace org::async {

// An unbounded queue with one consumer at a time. Push links a node onto a stack and never waits. The consumer takes everything that was
// pushed in one exchange, so neither side has a lock. A push that has returned is seen by every later TakeAll, whatever the other threads
// are doing. For consumers that may overlap see InboxQueue.
// OpenRenderGraph's PushStack under the name and method this library uses. Teardown says what destruction does with the values left in it.
template <class T, org::runtime::QueueTeardown Teardown = org::runtime::QueueTeardown::Free>
class SingleConsumerInbox {
public:
    // Any thread.
    void Push(T a_value) { stack.Push(std::move(a_value)); }

    // The consumer: a_take(T&&) for each value that was pushed before the call, oldest first. Returns how many. What a_take pushes waits for
    // the next call.
    template <class Take>
    std::size_t TakeAll(Take&& a_take) {
        return stack.Drain(std::forward<Take>(a_take));
    }

    // Any thread. A hint: a push may come right after it.
    bool Empty() const { return stack.Empty(); }

private:
    org::runtime::PushStack<T, Teardown> stack;
};

}  // namespace org::async
