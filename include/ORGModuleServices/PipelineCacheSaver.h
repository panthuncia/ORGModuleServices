#pragma once

#include <ORGModuleServices/PipelineCacheSaveTimer.h>

#include <rhi.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>

namespace org::services {

/**
 * @brief Saves a device's on-disk pipeline cache (rhi::Device::SavePipelineCache) while the process runs, so a pipeline built in
 * one run is not compiled again in the next even when the process ends without destroying the device, which would save it too.
 *
 * Tick runs once a frame. It saves once pipelines stop coming for a few seconds, every 30 s during a burst that does not stop, and
 * at the next tick after RequestSave (PipelineCacheSaveTimer). The save runs off the ticking thread, through the host's post
 * function, since the driver's serialization and the file write take a while. Each file is replaced whole, so an ended process
 * leaves the last save. Logs the cache's state at the first tick and each save through spdlog.
 */
class PipelineCacheSaver {
public:
    /** @brief Runs a task on a thread that may block. Returns false when it refused the task. */
    using Post = std::function<bool(std::function<void()>)>;

    explicit PipelineCacheSaver(Post a_post) : m_post(std::move(a_post)) {}
    PipelineCacheSaver(const PipelineCacheSaver&) = delete;
    PipelineCacheSaver& operator=(const PipelineCacheSaver&) = delete;

    /** @brief Once a frame, on one thread. Does nothing while the device's cache is off or unsupported. */
    void Tick(const std::shared_ptr<rhi::DevicePtr>& a_device);

    /**
     * @brief Any thread. The next Tick saves without waiting for pipelines to stop coming, if any were added since the last save. A
     * save in progress delays it to the Tick after.
     */
    void RequestSave();

    /** @brief Any thread. Whether a save runs, or one RequestSave asked for has not started. False when no tick found the cache on. */
    bool SavePending() const;

    /** @brief Before the device goes: waits up to a_limit for a save in progress, which holds the device. */
    void WaitForSave(std::chrono::milliseconds a_limit = std::chrono::seconds(2)) const;

private:
    Post m_post;
    PipelineCacheSaveTimer m_timer;  // the ticking thread's
    bool m_reported = false;         // the ticking thread's
    std::atomic<bool> m_saving{ false };
    std::atomic<bool> m_saveFailed{ false };  // the last save wrote nothing: the next tick counts its pipelines as unsaved again
    std::atomic<bool> m_saveAsked{ false };  // RequestSave: the next tick saves without the quiet wait
    std::atomic<bool> m_ticking{ false };    // a Tick found the cache on: it serves RequestSave
};

}  // namespace org::services
