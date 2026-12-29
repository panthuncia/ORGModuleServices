#pragma once

#include "LatestSlot.h"

#include <memory>
#include <type_traits>
#include <utility>

namespace org::async {

/**
 * @brief A LatestSlot whose values hold what changed since the one before, so none may be lost. a_join(older, newer) puts a value nobody
 * took in front of the newer one, on the posting thread. One thread posts at a time, or the joins would not follow the order the values were
 * made in.
 */
template <class T, auto a_join>
struct JoiningSlot : private LatestSlot<T> {
    using LatestSlot<T>::Take;
    using LatestSlot<T>::TakeInto;

    void Post(std::unique_ptr<T> a_value) {
        static_assert(std::is_invocable_v<decltype(a_join), const T&, T&>);
        // The consumer only empties the slot, so what this takes is all that is waiting.
        if (const auto older = Take()) a_join(std::as_const(*older), *a_value);
        LatestSlot<T>::Post(std::move(a_value));
    }
};

} // namespace org::async
