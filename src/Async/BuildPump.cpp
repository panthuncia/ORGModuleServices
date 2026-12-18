#include <ORGModuleServices/Async/BuildPump.h>

#include <algorithm>
#include <utility>

namespace org::async {

BuildPump::BuildPump(Host a_host) : m_host(std::move(a_host)) {}

bool BuildPump::Submit(BuildKind a_kind, Task a_task) {
    m_tasks[static_cast<std::size_t>(a_kind)].Push({ std::move(a_task), Clock::now() });
    const std::int64_t depth = m_queued.fetch_add(1) + 1;
    const bool foregroundKind = a_kind != BuildKind::Background;
    if (foregroundKind) {
        m_foregroundQueued.fetch_add(1);
        const std::uint64_t before = m_foregroundSubmitted.fetch_add(1);
        // The first task with none in flight starts a batch: the progress counts from here.
        if (m_foregroundInFlight.fetch_add(1) == 0) {
            m_batchBase.store(before, std::memory_order_relaxed);
            m_batchStart.store(Clock::now().time_since_epoch().count(), std::memory_order_relaxed);
        }
    }
    if (Stats()) {
        std::scoped_lock lock(m_statsLock);
        m_deepest = (std::max)(m_deepest, depth);
    }
    if (foregroundKind && TakeRunner(m_foreground)) {
        Dispatch(m_foreground);
    } else if (TakeRunner(m_background)) {
        Dispatch(m_background);
    }
    return true;
}

std::function<bool(std::function<void()>)> BuildPump::Submitter(BuildKind a_kind) {
    return [this, a_kind](std::function<void()> a_task) { return Submit(a_kind, std::move(a_task)); };
}

bool BuildPump::TakeRunner(Pool& a_pool) {
    for (unsigned count = a_pool.runners.load(); count < Width(a_pool);) {
        if (a_pool.runners.compare_exchange_weak(count, count + 1)) {
            return true;
        }
    }
    return false;
}

void BuildPump::Dispatch(Pool& a_pool) {
    m_host.dispatch(a_pool.which, [this, pool = &a_pool] { Run(*pool); });
}

void BuildPump::Run(Pool& a_pool) {
    Item item;
    const std::size_t kinds = &a_pool == &m_foreground ? static_cast<std::size_t>(BuildKind::Background) : m_tasks.size();
    std::size_t kind = 0;
    while (kind < kinds && !m_tasks[kind].TryPop(item)) {
        ++kind;
    }
    if (kind < kinds) {
        m_queued.fetch_sub(1);
        if (kind != static_cast<std::size_t>(BuildKind::Background)) {
            m_foregroundQueued.fetch_sub(1);
        }
        const unsigned now = m_running.fetch_add(1) + 1;
        for (unsigned peak = m_peakRunning.load(); now > peak && !m_peakRunning.compare_exchange_weak(peak, now);) {
        }
        const auto start = Clock::now();
        // Tasks report failures through their own results. Nothing may stop the pump.
        try {
            item.task();
        } catch (...) {
        }
        const auto end = Clock::now();
        m_running.fetch_sub(1);
        if (kind != static_cast<std::size_t>(BuildKind::Background)) {
            m_foregroundFinished.fetch_add(1);
            m_foregroundInFlight.fetch_sub(1);
        }
        m_busyNanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count()));
        if (Stats()) {
            const auto ms = [](Clock::duration a_span) { return std::chrono::duration<float, std::milli>(a_span).count(); };
            std::scoped_lock lock(m_statsLock);
            m_waits[kind].push_back(ms(start - item.queued));
            m_runs[kind].push_back(ms(end - start));
        }
    }
    // A runner past the width, after the host narrowed its pool, gives its slot back. The others keep running.
    if (Queued(a_pool) > 0 && a_pool.runners.load() <= Width(a_pool)) {
        Dispatch(a_pool);  // keeps the slot, behind whatever the pool queued meanwhile
        return;
    }
    a_pool.runners.fetch_sub(1);
    // Catch a push that counted after the read above and found every slot taken.
    if (Queued(a_pool) > 0 && TakeRunner(a_pool)) {
        Dispatch(a_pool);
    }
}

ForegroundBuildProgress BuildPump::Progress() const {
    ForegroundBuildProgress progress;
    progress.active = m_foregroundInFlight.load(std::memory_order_relaxed) > 0;
    if (!progress.active) {
        return progress;
    }
    const std::uint64_t base = m_batchBase.load(std::memory_order_relaxed);
    const std::uint64_t submitted = m_foregroundSubmitted.load(std::memory_order_relaxed);
    const std::uint64_t finished = m_foregroundFinished.load(std::memory_order_relaxed);
    progress.total = submitted > base ? submitted - base : 0;
    progress.finished = (std::min)(finished > base ? finished - base : 0, progress.total);
    const auto start = Clock::time_point(Clock::duration(m_batchStart.load(std::memory_order_relaxed)));
    progress.seconds = std::chrono::duration<double>(Clock::now() - start).count();
    return progress;
}

BuildPumpStats BuildPump::TakeStats() {
    BuildPumpStats out;
    std::scoped_lock lock(m_statsLock);
    const auto summarize = [](std::vector<float>& a_ms, BuildPumpStats::Spread& a_out) {
        if (a_ms.empty()) {
            return;
        }
        std::sort(a_ms.begin(), a_ms.end());
        a_out.p50 = a_ms[a_ms.size() / 2];
        a_out.p95 = a_ms[(std::min)(a_ms.size() - 1, a_ms.size() * 95 / 100)];
        a_out.max = a_ms.back();
        for (const float ms : a_ms) {
            a_out.total += ms;
        }
        a_ms.clear();
    };
    for (std::size_t k = 0; k < out.kinds.size(); ++k) {
        out.kinds[k].tasks = static_cast<std::uint32_t>(m_runs[k].size());
        summarize(m_waits[k], out.kinds[k].wait);
        summarize(m_runs[k], out.kinds[k].run);
    }
    out.deepest = static_cast<std::uint32_t>((std::max<std::int64_t>)(std::exchange(m_deepest, 0), 0));
    out.width = Width(m_foreground);
    out.backgroundWidth = Width(m_background);
    out.peakRunning = m_peakRunning.exchange(0);
    return out;
}

struct BackgroundBuild::State {
    BuildPump* pump = nullptr;
    std::mutex lock;
    std::function<void()> task;
    bool submitted = false, promoted = false;
    std::atomic<bool> taken{ false };

    /** @brief The queued task: the first queue to reach it runs it, the other finds it taken. */
    static std::function<void()> Runner(const std::shared_ptr<State>& a_state) {
        return [a_state] {
            if (a_state->taken.exchange(true, std::memory_order_acq_rel)) {
                return;
            }
            std::function<void()> task;
            {
                std::scoped_lock guard(a_state->lock);
                task = std::move(a_state->task);
            }
            if (task) {
                task();
            }
        };
    }
};

void BackgroundBuild::Promote() {
    if (!state) {
        return;
    }
    {
        std::scoped_lock guard(state->lock);
        if (std::exchange(state->promoted, true) || !state->submitted) {
            return;  // promoted already, or the submitter queues it as a pipeline build
        }
    }
    if (!state->taken.load(std::memory_order_acquire)) {
        state->pump->Submit(BuildKind::Pipeline, State::Runner(state));
    }
}

std::function<bool(std::function<void()>)> BackgroundSubmitter(BuildPump& a_pump, std::shared_ptr<BackgroundBuild> a_handle) {
    a_handle->state = std::make_shared<BackgroundBuild::State>();
    a_handle->state->pump = &a_pump;
    return [state = a_handle->state](std::function<void()> a_task) {
        bool promoted = false;
        {
            std::scoped_lock guard(state->lock);
            state->task = std::move(a_task);
            state->submitted = true;
            promoted = state->promoted;
        }
        return state->pump->Submit(promoted ? BuildKind::Pipeline : BuildKind::Background, BackgroundBuild::State::Runner(state));
    };
}

}  // namespace org::async
