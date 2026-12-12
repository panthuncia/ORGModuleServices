#pragma once

#include <concepts>
#include <functional>
#include <string_view>
#include <utility>

// What a host offers the modules it runs (a render graph extension shipped outside the host: hair, CLod). A module asks
// for each service it uses by id and keeps working without one it does not get: a missing service is nullptr, never an
// error. The services are small abstract classes in this directory; BasicRenderer implements them over its own managers,
// and DefaultModuleHost.h is an in-memory host for plain-ORG hosts and tests.
//
// These C++ services never cross a DLL boundary: a module and its host are compiled together from source, so a service
// carries no version and changes in place with every implementation in the same commit, and a change of meaning changes a
// signature so a stale caller fails to compile. The binary boundary is ORG's C contributor ABI (ContributorAPI.h), which
// keeps its API version, structSize/apiVersion and C service versions.
namespace org::modules {

// A service class: abstract, with its id.
template<class T>
concept ModuleService = requires {
    { T::kId } -> std::convertible_to<std::string_view>;
};

class IModuleHost {
public:
    virtual ~IModuleHost() = default;

    // The service with this id, or nullptr. The pointer is the service's T subobject converted to void*
    // (static_cast<T*>(impl) first), so GetService can cast it back. It stays valid for as long as the host does.
    virtual void* QueryService(std::string_view id) = 0;

    template<ModuleService T>
    T* GetService() {
        return static_cast<T*>(QueryService(T::kId));
    }
};

// Something a module registered with a service (a command, a panel, a setting subscription), undone when this goes.
// Move-only. The service's cancel must be safe to run after the service itself went away (capture a weak reference).
class Registration {
public:
    Registration() = default;
    explicit Registration(std::function<void()> cancel) : m_cancel(std::move(cancel)) {}
    Registration(Registration&& other) noexcept : m_cancel(std::exchange(other.m_cancel, nullptr)) {}
    Registration& operator=(Registration&& other) noexcept {
        if (this != &other) {
            Reset();
            m_cancel = std::exchange(other.m_cancel, nullptr);
        }
        return *this;
    }
    Registration(const Registration&) = delete;
    Registration& operator=(const Registration&) = delete;
    ~Registration() { Reset(); }

    // Undoes the registration now.
    void Reset() {
        if (auto cancel = std::exchange(m_cancel, nullptr)) cancel();
    }
    explicit operator bool() const noexcept { return static_cast<bool>(m_cancel); }

private:
    std::function<void()> m_cancel;
};

} // namespace org::modules
