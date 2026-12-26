// SchedulerTaskService: OpenRenderGraph's ITaskService over a PoolScheduler.
#include <ORGModuleServices/Async/SchedulerTaskService.h>

#include <algorithm>
#include <atomic>
#include <exception>
#include <string>
#include <utility>

namespace org::async {

namespace {

// One of the graph's scopes. It counts its tasks, queued or running. Cancel drops those not yet started, delayed ones at once,
// and Wait returns once every one has left. A task leaves when the scheduler drops it, run or not.
class CountingScope final : public runtime::ITaskScope {
public:
    explicit CountingScope(Scope a_tasks) : tasks(std::move(a_tasks)) {}
    void Cancel() noexcept override {
        cancelled.store(true, std::memory_order_release);
        tasks->Cancel();
    }
    void Wait() override {
        for (auto value = pending.load(std::memory_order_acquire); value != 0; value = pending.load(std::memory_order_acquire))
            pending.wait(value);
    }
    void CancelAndWait() override {
        Cancel();
        Wait();
    }
    bool Idle() const noexcept override { return pending.load(std::memory_order_acquire) == 0; }
    bool Cancelled() const noexcept { return cancelled.load(std::memory_order_acquire); }
    void Enter() { pending.fetch_add(1, std::memory_order_acq_rel); }
    void Leave() {
        if (pending.fetch_sub(1, std::memory_order_acq_rel) == 1)
            pending.notify_all();
    }

    const Scope tasks;  // the scheduler's scope its tasks run in, never waited on: Wait counts here

private:
    std::atomic_bool cancelled{false};
    std::atomic<std::size_t> pending{0};
};

// A task's work and its hold on its scope, released when the last copy of the task goes, run or not.
struct ScopeTicket {
    std::shared_ptr<CountingScope> scope;
    std::function<void()> work;
    ~ScopeTicket() {
        // The work's captures go before its scope is left.
        work = nullptr;
        if (scope)
            scope->Leave();
    }
};

class SchedulerTaskService final : public runtime::ITaskService {
public:
    SchedulerTaskService(PoolScheduler& a_scheduler, SchedulerTaskServiceDesc a_desc) :
        scheduler(a_scheduler), desc(std::move(a_desc)), schedulerScope(scheduler.CreateScope("ORG")) {}

    void ParallelFor(std::string_view a_name, std::size_t a_count, std::function<void(std::size_t)> a_body) override {
        ParallelForLimited(a_name, a_count, a_count, std::move(a_body));
    }

    void ParallelForLimited(std::string_view a_name, std::size_t a_count, std::size_t a_concurrency,
        std::function<void(std::size_t)> a_body) override {
        if (!a_count)
            return;
        // At most a_concurrency chunks, so at most that many run at once. The caller takes part.
        const std::size_t chunks = std::clamp<std::size_t>(a_concurrency, 1, a_count);
        scheduler.ParallelFor(a_name, a_count, (a_count + chunks - 1) / chunks, [&a_body](std::size_t a_begin, std::size_t a_end) {
            for (std::size_t i = a_begin; i < a_end; ++i)
                a_body(i);
        });
    }

    std::shared_ptr<runtime::ITaskScope> CreateScope(std::string_view a_name) override {
        return std::make_shared<CountingScope>(scheduler.CreateScope(a_name));
    }

    bool Submit(const std::shared_ptr<runtime::ITaskScope>& a_scope, runtime::TaskPriority a_priority, std::string_view a_name,
        std::function<void()>&& a_task) override {
        return Enqueue(a_scope, a_priority, {}, a_name, std::move(a_task));
    }

    bool ScheduleAfter(const std::shared_ptr<runtime::ITaskScope>& a_scope, std::chrono::steady_clock::duration a_delay,
        runtime::TaskPriority a_priority, std::string_view a_name, std::function<void()>&& a_task) override {
        return Enqueue(a_scope, a_priority, a_delay, a_name, std::move(a_task));
    }

private:
    bool Enqueue(const std::shared_ptr<runtime::ITaskScope>& a_scope, runtime::TaskPriority a_priority,
        std::chrono::steady_clock::duration a_delay, std::string_view a_name, std::function<void()>&& a_task) {
        auto scope = std::dynamic_pointer_cast<CountingScope>(a_scope);
        if ((a_scope && !scope) || (scope && scope->Cancelled()) || !a_task)
            return false;
        if (scope)
            scope->Enter();
        const Scope tasks = scope ? scope->tasks : schedulerScope;
        auto ticket = std::make_shared<ScopeTicket>();
        ticket->scope = std::move(scope);
        ticket->work = std::move(a_task);
        // The service outlives its tasks, so the task may point at its error callback.
        const auto* onTaskError = &desc.onTaskError;
        PoolScheduler::Task task = [ticket = std::move(ticket), name = std::string(a_name), onTaskError](const TaskContext&) mutable {
            std::exception_ptr unreported;
            if (!ticket->scope || !ticket->scope->Cancelled()) {
                try {
                    ticket->work();
                } catch (const std::exception& e) {
                    if (*onTaskError)
                        (*onTaskError)(name + " threw: " + e.what());
                    else
                        unreported = std::current_exception();
                } catch (...) {
                    if (*onTaskError)
                        (*onTaskError)(name + " threw");
                    else
                        unreported = std::current_exception();
                }
            }
            // The work's captures go before its scope is left.
            ticket->work = nullptr;
            ticket.reset();
            if (unreported)
                std::rethrow_exception(unreported);
        };
        const bool critical = a_priority == runtime::TaskPriority::FrameCritical;
        // Every other priority goes to Preparation, never to the blocking lane: blocking jobs may wait on locks the graph
        // holds, and a graph task queued behind them could deadlock a thread that waits for that task.
        if (critical && a_delay <= std::chrono::steady_clock::duration::zero())
            return scheduler.DispatchFrameCritical(tasks, a_name, std::move(task));
        return scheduler.DispatchAfter(tasks, (std::max)(a_delay, std::chrono::steady_clock::duration::zero()),
            PoolScheduler::Preparation, a_name, std::move(task));
    }

    PoolScheduler& scheduler;
    SchedulerTaskServiceDesc desc;
    Scope schedulerScope;  // of the tasks without a scope, never waited on
};

} // namespace

std::shared_ptr<runtime::ITaskService> CreateSchedulerTaskService(PoolScheduler& a_scheduler, SchedulerTaskServiceDesc a_desc) {
    return std::make_shared<SchedulerTaskService>(a_scheduler, std::move(a_desc));
}

} // namespace org::async
