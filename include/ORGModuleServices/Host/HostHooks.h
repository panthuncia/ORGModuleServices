#pragma once

// What a host application gives the host services (Host/): its graph host, which thread owns rendering, how it fails and logs.
// Every service takes these in its Desc and reaches the host only through them, so a service made at static init captures nothing.

#include <cstdint>
#include <exception>
#include <functional>
#include <string>
#include <string_view>

namespace org {
class GraphHost;
}

namespace org::services::host {

enum class LogLevel : std::uint8_t { Info, Warning, Error, Critical };

struct HostHooks {
    /** @brief The live graph host, or null while the graph is inactive. Empty: there is never one. */
    std::function<org::GraphHost*()> host;
    /** @brief Whether the calling thread owns rendering. Empty: the host's owner thread (GraphHost::IsOwnerThread). */
    std::function<bool()> isRenderOwner;
    /** @brief Reports a broken rule. It should not return; when it does, the service terminates. Empty: terminate. */
    std::function<void(std::string_view area, const std::string& message)> fatal;
    /** @brief The services' log lines. Empty: silent. */
    std::function<void(LogLevel level, std::string_view line)> log;
    /** @brief The host's frame counter, for logs and per-frame caches. Empty: 0. */
    std::function<std::uint64_t()> frameNumber;

    /** @brief The live host, or null. */
    [[nodiscard]] org::GraphHost* Host() const { return host ? host() : nullptr; }
    /** @brief The current frame, or 0. */
    [[nodiscard]] std::uint64_t Frame() const { return frameNumber ? frameNumber() : 0; }
    /** @brief Logs a_line when a log hook is set. */
    void Log(LogLevel level, std::string_view line) const {
        if (log)
            log(level, line);
    }
    /** @brief Whether the calling thread owns rendering (isRenderOwner, else the host's owner thread; false without a host). */
    [[nodiscard]] bool IsRenderOwner() const;
    /** @brief Calls the fatal hook and never returns. */
    [[noreturn]] void Fail(std::string_view area, const std::string& message) const;
};

}  // namespace org::services::host
