#pragma once

#include <ORGModuleServices/Async/PoolScheduler.h>

#include <Render/Runtime/ITaskService.h>

#include <functional>
#include <memory>
#include <string_view>

namespace org::async {

// OpenRenderGraph's task service (org::runtime::ITaskService) over a PoolScheduler, so the graph starts no threads of its own.
//
// Frame-critical work without a delay goes to the scheduler's frame arena. Everything else, streaming and background work and
// delayed frame-critical work, goes to Preparation (the normal arena), never to the blocking lane. ParallelFor runs on the
// scheduler's ParallelFor, with the caller taking part.
//
// Its scopes count their tasks, queued or running. Cancel drops those not yet started, and Wait returns once every one
// has left. A task leaves when the scheduler drops it, run or not.
struct SchedulerTaskServiceDesc {
    // Called on the worker when a task throws, with "<task name> threw: <what>". The task then counts as finished.
    // Empty: the exception goes to the scheduler, which counts the task as failed.
    std::function<void(std::string_view)> onTaskError;
};

// The service and the scheduler must both outlive every task the service took. A host that never shuts its scheduler
// down keeps the service for the process's life too.
[[nodiscard]] std::shared_ptr<runtime::ITaskService> CreateSchedulerTaskService(PoolScheduler& a_scheduler,
    SchedulerTaskServiceDesc a_desc = {});

} // namespace org::async
