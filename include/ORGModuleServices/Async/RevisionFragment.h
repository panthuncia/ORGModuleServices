#pragma once

#include <atomic>
#include <cstdint>
#include <exception>
#include <memory>
#include <stdexcept>
#include <typeinfo>
#include <utility>

namespace org::async {

// One exact artifact version that a revision names. It settles once, from any thread, to an immutable value or an error.
// Readers ask its state. Nothing waits for it.
class RevisionFragment {
public:
    enum class State : std::uint8_t { Pending, Ready, Failed };

    RevisionFragment() = default;
    template <class T>
    [[nodiscard]] static std::shared_ptr<RevisionFragment> MakeReady(std::shared_ptr<T> value) {
        auto fragment = std::make_shared<RevisionFragment>();
        (void)fragment->Resolve(std::move(value));
        return fragment;
    }
    RevisionFragment(const RevisionFragment&) = delete;
    RevisionFragment& operator=(const RevisionFragment&) = delete;

    // False if already settled.
    template <class T>
    bool Resolve(std::shared_ptr<T> value) {
        if (!value) throw std::invalid_argument("RevisionFragment::Resolve: null value");
        return Settle(std::shared_ptr<const void>(std::move(value)), &typeid(T), {});
    }
    bool Fail(std::exception_ptr error) {
        if (!error) error = std::make_exception_ptr(std::runtime_error("revision fragment failed"));
        return Settle({}, nullptr, std::move(error));
    }

    [[nodiscard]] State GetState() const noexcept { return m_state.load(std::memory_order_acquire); }
    // Null until Ready, or when T is not the resolved type.
    template <class T>
    [[nodiscard]] std::shared_ptr<const T> Value() const noexcept {
        if (GetState() != State::Ready || *m_type != typeid(T)) return {};
        return std::static_pointer_cast<const T>(m_value);
    }
    [[nodiscard]] std::exception_ptr Error() const noexcept {
        return GetState() == State::Failed ? m_error : std::exception_ptr{};
    }

private:
    bool Settle(std::shared_ptr<const void> value, const std::type_info* type, std::exception_ptr error) {
        if (m_claimed.exchange(true, std::memory_order_acq_rel)) return false;
        m_value = std::move(value);
        m_type = type;
        m_error = std::move(error);
        m_state.store(m_value ? State::Ready : State::Failed, std::memory_order_release);
        return true;
    }

    std::atomic<bool> m_claimed{false};
    std::atomic<State> m_state{State::Pending};
    std::shared_ptr<const void> m_value;
    const std::type_info* m_type = nullptr;
    std::exception_ptr m_error;
};

} // namespace org::async
