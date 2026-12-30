#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <ORGModuleServices/Memory/BudgetTarget.h>

namespace org::services::memory {

/** @brief What a client has of video memory, in bytes. The parts of `held` do not overlap. */
struct MemoryFigures {
    std::uint64_t held = 0;
    /** @brief Of held: empty, and on its way back. Nobody is asked for it again. */
    std::uint64_t leaving = 0;
    /** @brief Of held: contents that nothing has used for about a second or longer. */
    std::uint64_t idle = 0;
    /** @brief What the client would hold on top if there were room. */
    std::uint64_t missing = 0;
    /** @brief It still has contents older than the age it was last told, and is letting them go. */
    bool busy = false;
};

/**
 * @brief Who gives back video memory first when the process comes near its budget.
 *
 * Large holders of memory register here and report their figures. The order in which they give back:
 *
 *   1. what is empty goes by itself, and counts as gone;
 *   2. idle contents of caches, the longest idle first across all of them: every cache lets go of what was idle for longer than
 *      IdleMs(), and that falls step by step, to Desc::leastIdleMs at the least, while memory is short;
 *   3. the content of the flexible client (texture streaming), which fits what it holds to Allowance(). Idle and leaving memory of
 *      the others counts as room there, so it gives up nothing while they still have some.
 *
 * Once per step at most, and not while a cache is still busy with the last one, so nobody is asked twice for the same bytes. The age
 * rises again only after a calm time, and only if twice the idle memory would still fit, so memory does not go back and forth.
 *
 * It measures nothing and knows no GPU objects: the host gives it the process's use and the driver's budget. Its cost follows the
 * clients. Update is for one thread at a time, everything else for any thread.
 */
class MemoryShares {
public:
    struct Desc {
        /** @brief How long idle contents may stay while there is memory, and what that falls to. */
        std::uint64_t mostIdleMs = 60000;
        /** @brief Not less: some contents are needed every few seconds only, and would be dropped and made again without end. */
        std::uint64_t leastIdleMs = 5000;
        /** @brief Update looks at the figures this often, and lowers the age this often at most. */
        double lookSeconds = 0.25;
        double stepSeconds = 0.5;
        /** @brief A busy cache is waited for this long before the age falls further. */
        double patienceSeconds = 3.0;
        /** @brief How long memory must not have been short before the age doubles. */
        double calmSeconds = 10.0;
    };

    struct ClientDesc {
        std::string name;
        /** @brief It fits what it holds to Allowance(). Meant for one client: two would share one allowance without knowing of each other. */
        bool flexible = false;
        /** @brief The least that Allowance() says, as a share of the budget. */
        float minimumShare = 0.0f;
    };

    /** @brief A registration. The client is known as long as it holds this. */
    class Client {
    public:
        explicit Client(ClientDesc a_desc) : m_desc(std::move(a_desc)) {}
        void Report(const MemoryFigures& a_figures);
        MemoryFigures Figures() const;
        const ClientDesc& Desc() const { return m_desc; }

    private:
        ClientDesc m_desc;
        mutable std::mutex m_mutex;
        MemoryFigures m_figures;
    };

    /** @brief The target says which share of the budget the process may use, and holds a test's budget. */
    explicit MemoryShares(const BudgetTarget& a_target) : MemoryShares(a_target, Desc{}) {}
    MemoryShares(const BudgetTarget& a_target, const Desc& a_desc);

    std::shared_ptr<Client> Register(ClientDesc a_desc);

    /** @brief Once a frame, or as often as the host likes. a_driverBudget 0: not known, and nothing is asked of anybody. */
    void Update(std::uint64_t a_usage, std::uint64_t a_driverBudget, double a_seconds);

    /** @brief Caches let go of what was idle for longer. */
    std::uint64_t IdleMs() const { return m_idleMs.load(std::memory_order_relaxed); }
    /** @brief Use, with what is missing and without what is leaving, went over the target's limit and has not come down to its aim. */
    bool Short() const { return m_short.load(std::memory_order_relaxed); }
    /** @brief What the flexible client may hold. Nothing before the first Update that knew the budget. */
    std::optional<std::uint64_t> Allowance() const;

    struct Figures {
        std::uint64_t budget = 0;
        std::uint64_t usage = 0;
        /** @brief What the allowance leaves to others: their memory without what is idle or leaving, smoothed. */
        std::uint64_t others = 0;
        std::uint64_t allowance = 0;
        MemoryFigures clients;  // summed, without the flexible one's held
        std::uint64_t idleMs = 0;
        bool isShort = false;
    };
    Figures Last() const;
    /** @brief One log line: when the age changed or memory became short or not since the last one, and once a minute. */
    std::optional<std::string> Report(double a_seconds);

private:
    const BudgetTarget& m_target;
    Desc m_desc;
    std::atomic<std::uint64_t> m_idleMs;
    std::atomic<bool> m_short{ false };

    mutable std::mutex m_mutex;  // the clients and the figures
    std::vector<std::weak_ptr<Client>> m_clients;
    Figures m_figures;
    std::string m_clientText;

    bool m_measured = false;
    double m_lookedAt = -1.0e9;
    double m_changedAt = -1.0e9;  // the age, last
    double m_shortAt = -1.0e9;    // memory was short, last
    double m_reportedAt = -1.0e9;
    std::uint64_t m_reportedIdleMs = 0;
    bool m_reportedShort = false;
};

}  // namespace org::services::memory
