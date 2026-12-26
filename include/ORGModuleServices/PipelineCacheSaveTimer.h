#pragma once

#include <chrono>
#include <cstdint>

namespace org::services {

/**
 * @brief When PipelineCacheSaver saves: once pipelines stop coming for kQuiet, every kBurstSave during a burst that does not stop,
 * and at once when asked. std only, one thread.
 *
 * Changes count what a save writes: pipelines the cache missed plus the pipeline binary store's entries added or first used.
 */
class PipelineCacheSaveTimer {
public:
    using Clock = std::chrono::steady_clock;
    // Pipelines come in bursts after a load, so a save waits until a burst has gone quiet for this long.
    static constexpr auto kQuiet = std::chrono::seconds(5);
    // A long burst still saves this often, so a process ended during a cold startup step keeps what it built. A cold start can
    // build for minutes with a pipeline every few hundred milliseconds, which never goes quiet.
    static constexpr auto kBurstSave = std::chrono::seconds(30);

    enum class Due {
        No,          // nothing to do this tick
        NothingNew,  // nothing changed since the last save
        Yes,         // save now
    };

    /** @brief One tick: a_changes is the running change count, a_asked whether a save was asked for. */
    Due Check(Clock::time_point a_now, std::uint64_t a_changes, bool a_asked) {
        if (a_changes != m_savedChanges && m_firstUnsaved == Clock::time_point{}) {
            m_firstUnsaved = a_now;
        }
        const bool burstDue = m_firstUnsaved != Clock::time_point{} && a_now - m_firstUnsaved >= kBurstSave;
        if (a_changes != m_lastChanges) {
            m_lastChanges = a_changes;
            m_lastAdded = a_now;
            if (!a_asked && !burstDue) {
                return Due::No;
            }
        }
        if (a_changes == m_savedChanges) {
            return Due::NothingNew;
        }
        if (!a_asked && !burstDue && a_now - m_lastAdded < kQuiet) {
            return Due::No;
        }
        return Due::Yes;
    }

    /** @brief A save of a_changes started: changes after it count towards the next. */
    void Saved(std::uint64_t a_changes) {
        m_previousSaved = m_savedChanges;
        m_savedChanges = a_changes;
        m_firstUnsaved = {};
    }

    /**
     * @brief The save of the last Saved call wrote nothing: its changes are unsaved again. They are tried again after kBurstSave
     * (a save that keeps failing is not made every tick), or as usual when more pipelines come or a save is asked for.
     */
    void Failed(Clock::time_point a_now) {
        m_savedChanges = m_previousSaved;
        m_firstUnsaved = a_now;
        m_lastAdded = a_now + (kBurstSave - kQuiet);
    }

private:
    std::uint64_t m_savedChanges = 0;  // changes at the last save
    std::uint64_t m_previousSaved = 0;  // changes at the save before it (Failed)
    std::uint64_t m_lastChanges = 0;   // changes at the last tick
    Clock::time_point m_lastAdded{};
    Clock::time_point m_firstUnsaved{};  // the first change after the last save; zero while nothing is unsaved
};

}  // namespace org::services
