// Lanes: serial passes and job queues on a PoolScheduler.
#include <ORGModuleServices/Async/Lanes.h>

#include <algorithm>

namespace org::async {

Lane::Lane(PoolScheduler& a_scheduler, LaneDesc a_desc, std::function<void()> a_drain) :
    scheduler(a_scheduler), desc(std::move(a_desc)), scope(scheduler.CreateScope(desc.name)) {
    pump.Configure(
        [this](SerializedTaskPump::Task a_task) {
            return scheduler.Dispatch(scope, desc.taskClass, desc.dispatch, desc.name,
                [task = std::move(a_task)](const TaskContext&) { task(); });
        },
        std::move(a_drain),
        [this] {
            if (stopped.load(std::memory_order_acquire))
                return;
            if (desc.refused)
                desc.refused();
        });
}

Lane::~Lane() {
    Stop();
}

void Lane::Stop() {
    if (stopped.exchange(true, std::memory_order_acq_rel))
        return;
    pump.Stop();
    scope->CancelAndWait();
}

SerializedTaskPump& MakeLane(PoolScheduler& a_scheduler, LaneDesc a_desc, std::function<void()> a_drain) {
    // Never destroyed: a completion may still wake it while the process tears down.
    auto* lane = new Lane(a_scheduler, std::move(a_desc), std::move(a_drain));
    return lane->Pump();
}

WaitingPoolPlan PlanWaitingPool(const PoolScheduler& scheduler, TaskClass runOn, std::uint32_t waitsOnDomain, TaskClass fallback) {
    const unsigned workers = scheduler.Workers(runOn.domain);
    if (runOn.domain != waitsOnDomain)
        return {runOn, (std::max)(workers, 1u), false};
    if (workers >= 2)
        return {runOn, workers / 2, true};
    return {fallback, 1u, false};
}

} // namespace org::async
