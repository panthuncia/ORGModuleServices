#pragma once

// Graph build requests kept to the frame's adoption point.
//
// Any thread asks for builds; the request is kept until the host's adoption point, where the render owner makes every kept
// request in arrival order on StagedBuilds. Before the first frame, and inside the adoption point, a request is made at once.
// While there are no staged builds (the graph is inactive) nothing is built, and a change runs at once.

#include <ORGModuleServices/Host/HostHooks.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <source_location>
#include <string>
#include <string_view>
#include <vector>

namespace org::services {
class StagedBuilds;
}

namespace org::services::host {

class BuildRequests {
public:
    /** @brief What Ask asks for. The fields add up: the epochs, the graphs that looked an id up, or every epoch. */
    struct Wanted {
        std::vector<std::string> ids;       // the graphs that looked these ids up are built again (GraphHost::RequestRebuildFor)
        std::vector<std::uint32_t> epochs;  // these epochs' graphs are built again
        bool all = false;                   // every epoch's graph is built again
        // A resource identity no version covers changed, such as a replaced import. Logged as a structural rebuild, and told to
        // Desc::lateChange.
        bool structural = false;
        // Runs on the owner thread at the first poll after the request that finds no build running, then every epoch is built.
        // For a change to what a graph captures at its build. Runs at once while the graph is inactive.
        std::function<void()> change;
    };

    struct Desc {
        /** @brief log (the structural rebuild lines). */
        HostHooks hooks;
        /** @brief The staged builds requests are made on, or null while the graph is inactive. Required. */
        std::function<org::services::StagedBuilds*()> builds;
        /** @brief Whether the calling thread is inside the host's adoption point. Required. */
        std::function<bool()> inAdoptionPoint;
        /**
         * @brief A structural request, at Ask. The returned object is held until Ask returns, so a request made at once is made
         * inside it. Optional.
         */
        std::function<std::shared_ptr<void>(std::string_view why, const std::source_location& where)> lateChange;
    };

    explicit BuildRequests(Desc desc);
    BuildRequests(const BuildRequests&) = delete;
    BuildRequests& operator=(const BuildRequests&) = delete;

    /**
     * @brief Any thread. Asks for graph builds. The request is kept until the adoption point (IssueAdoptionRequests) and made
     * there. Before the first adoption point, and inside one, it is made at once. why is logged with the builds.
     */
    void Ask(Wanted wanted, std::string_view why, const std::source_location& where = std::source_location::current());

    /** @brief Inside the adoption point, on the render owner: makes every request Ask kept, in arrival order. */
    void IssueAdoptionRequests();

    /**
     * @brief Inside an extension's build, what it is made from (BuildContext::input). The host's own builds on the owner thread
     * read StagedBuilds::OwnerInput. Null elsewhere.
     */
    [[nodiscard]] std::shared_ptr<const void> Input() const;

private:
    /** @brief A request Ask keeps for the next adoption point. */
    struct Asked {
        Wanted wanted;
        std::string why;
    };

    /** @brief Makes a request: before the first adoption point, or inside one. */
    void Issue(Wanted wanted, std::string_view why);

    Desc m_desc;
    std::mutex m_mutex;
    std::vector<Asked> m_kept;
    bool m_framesBegun = false;
    std::atomic<std::uint64_t> m_structuralBuilds{0};
};

}  // namespace org::services::host
