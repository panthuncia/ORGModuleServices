#pragma once

// What a pass's prepare is given (PassList.h). It runs on the thread that writes the run's values, before the run is
// submitted, on every run the host prepares the list for. A pass whose prepare asks for no work does nothing in that run.
//
// A prepare may not wait or lock. It outlives the function that made it, so capture by value, or pointers to what lives as long
// as the list's passes.

#include <ORGModuleServices/Passes/ConstantLayout.h>

#include <concepts>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <type_traits>
#include <typeinfo>
#include <utility>

namespace org {
struct RunRef;
}

namespace org::services::passes {

// For a pass that takes no constants or data.
struct NoConstants {};

// Thread groups. Also made from anything with an x and a y.
struct Groups {
    constexpr Groups(uint32_t x, uint32_t y = 1, uint32_t z = 1) : x(x), y(y), z(z) {}

    template<class T>
        requires requires(const T& count) { { count.x } -> std::convertible_to<uint32_t>; { count.y } -> std::convertible_to<uint32_t>; }
    constexpr Groups(const T& count) : x(count.x), y(count.y), z(1) {}

    uint32_t x, y, z;
};

namespace detail {

// A pass's place in the latch and gate that its list owns. Opaque outside PassList.cpp.
struct PassState;

template<class Constants>
consteval uint32_t ConstantsBytes() {
    if constexpr (std::same_as<Constants, NoConstants>) {
        return 0;
    } else {
#if defined(ORG_SERVICES_HAS_PACKED_CHECK)
        static_assert(constant_layout::Packed<Constants>(),
            "HLSL would lay this constants struct out differently. Order or pad its fields so that none crosses a 16-byte row, and use only "
            "types with a constant_layout::kHlslBytes, arrays of whole rows and structs of whole rows");
#else
        static_assert(sizeof(Constants) == 0, "constants need a compiler with structured binding packs, to check their layout");
#endif
        return sizeof(Constants);
    }
}

class RunBase {
public:
    RunBase(const PassState& state, const RunRef& run) : m_state(state), m_run(run) {}
    RunBase(const RunBase&) = delete;
    RunBase& operator=(const RunBase&) = delete;

    // done runs once this run was submitted, and never when its work is dropped. A change that must not be lost with the work
    // goes here, not in prepare itself.
    void AfterSubmit(std::function<void()> done) const;

protected:
    void OpenDispatch(const Groups& groups, const void* constants = nullptr, uint32_t bytes = 0);
    void OpenDraw(const void* constants = nullptr, uint32_t bytes = 0);
    void OpenOnce(std::shared_ptr<const void> data = {});

private:
    // The gate entry of the next dispatch, draw or copy. Fatal past those the pass has.
    uint32_t Next(const void* constants, uint32_t bytes);

    const PassState& m_state;
    const RunRef& m_run;
    uint32_t m_used = 0;
};

}  // namespace detail

// A Dispatch's. Each call is one more dispatch with constants of its own, up to Dispatch::steps.
template<class Constants = NoConstants>
class Run : public detail::RunBase {
public:
    using RunBase::RunBase;
    void Dispatch(const Constants& constants, const Groups& groups) { OpenDispatch(groups, &constants, sizeof(Constants)); }
};

template<>
class Run<NoConstants> : public detail::RunBase {
public:
    using RunBase::RunBase;
    void Dispatch(const Groups& groups) { OpenDispatch(groups); }
};

// A Draw's.
template<class Constants = NoConstants>
class DrawRun : public detail::RunBase {
public:
    using RunBase::RunBase;
    void Draw(const Constants& constants) { OpenDraw(&constants, sizeof(Constants)); }
};

template<>
class DrawRun<NoConstants> : public detail::RunBase {
public:
    using RunBase::RunBase;
    void Draw() { OpenDraw(); }
};

// A Copy's.
class CopyRun : public detail::RunBase {
public:
    using RunBase::RunBase;
    void Copy() { OpenOnce(); }
};

// A Clear's.
class ClearRun : public detail::RunBase {
public:
    using RunBase::RunBase;
    void Clear() { OpenOnce(); }
};

// A Custom's. The data is handed to its record, which may run on another thread, so it holds no pointer to what changes.
template<class Data = NoConstants>
class RecordRun : public detail::RunBase {
public:
    using RunBase::RunBase;
    void Record(Data data) { OpenOnce(std::make_shared<const Data>(std::move(data))); }
};

template<>
class RecordRun<NoConstants> : public detail::RunBase {
public:
    using RunBase::RunBase;
    void Record() { OpenOnce(); }
};

namespace detail {

using PrepareFunction = std::function<void(const PassState&, const RunRef&)>;

template<template<class> class RunOf, class F, class T>
std::type_identity<T> RunTypeOf(void (F::*)(RunOf<T>&) const);
template<template<class> class RunOf, class F, class T>
std::type_identity<T> RunTypeOf(void (F::*)(RunOf<T>&));

// The T of a function that takes RunOf<T>&.
template<template<class> class RunOf, class F>
using RunType = typename decltype(RunTypeOf<RunOf>(&F::operator()))::type;

template<class F, template<class> class RunOf>
concept TakesRun = requires { typename RunType<RunOf, F>; };

}  // namespace detail

// A lambda that takes RunOf<Constants>&, or RunOf<>& for a pass without constants.
template<template<class> class RunOf>
class Prepare {
public:
    Prepare() = default;

    template<class F>
        requires detail::TakesRun<F, RunOf>
    Prepare(F function) {
        using Constants = detail::RunType<RunOf, F>;
        bytes = detail::ConstantsBytes<Constants>();
        if constexpr (!std::same_as<Constants, NoConstants>) type = &typeid(Constants);
        call = [function = std::move(function)](const detail::PassState& state, const RunRef& current) mutable {
            RunOf<Constants> run(state, current);
            function(run);
        };
    }

    explicit operator bool() const { return static_cast<bool>(call); }

    detail::PrepareFunction call;
    const std::type_info* type = nullptr;  // null without constants
    uint32_t bytes = 0;
};

// A value PassList::EachRun makes on every run, for the prepares of the same list. Copy it into them.
template<class T>
class PerRun {
public:
    explicit PerRun(std::shared_ptr<const std::optional<T>> value) : m_value(std::move(value)) {}

    const T& operator*() const { return **m_value; }
    const T* operator->() const { return &**m_value; }

private:
    std::shared_ptr<const std::optional<T>> m_value;
};

}  // namespace org::services::passes
