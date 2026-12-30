#pragma once

#include <OpenRenderGraph/ExternalClient.h>

#include <rhi.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>

namespace org {
class Resource;
}

namespace org::services {

/**
 * @brief The present tail of a host that renders into a graph resource and shows it in a swap chain.
 *
 * Each present copies the source into the swap chain's current image through an external client, so the source's barriers
 * come from the graph's ledgers, then presents. It owns:
 * - the swap chain and its size, which a present remakes at the window's client size after a mode change or failure;
 * - a present timeline with one value per present, shown or not: a slot is reused once its last copy finished on the GPU;
 * - on D3D12, the wait on the swap chain's frame latency object (Vulkan's Present blocks by itself);
 * - result handling: ModeChanged and other failures remake the swap chain at the next present (unless BasicRHI's Present has
 *   made it again already), a lost, removed or hung device
 *   stops presenting for good (Lost), and a swap chain that cannot be remade as it is waits for the host to replace it
 *   (ColorSpaceLost, SurfaceLost);
 * - an optional GPU timer around each copy.
 *
 * The host adds its own steps through Hooks: logging, fatal errors, timing readouts and its work around the Present call.
 * Pacing presents queued on another thread stays the host's: it waits on Timeline() for PaceValue().
 *
 * One thread at a time: the host serializes every call (its present lock). Lost(), MarkLost() and NoteOutputChanged() are for any thread.
 */
class Presenter {
public:
    /** @brief Present slots: how many presents' copies may be in flight on the GPU. */
    static constexpr uint32_t kSlots = 3;

    enum class LogLevel : uint8_t { Info, Warning, Error };

    /** @brief What a call did. */
    enum class Outcome : uint8_t {
        Done,
        // Nothing to do now: no source, a window without a client area, or a client that no longer submits.
        Skipped,
        // The window can have no swap chain now: it is minimized, or changed while one was made. After Resize the next present remakes
        // the swap chain. After Replace the caller asks again, at the first present with WindowDrawable().
        Deferred,
        // The output no longer takes the swap chain's colour space (HDR was switched off, or the HDR monitor is gone). Nothing is
        // shown until the host replaces the swap chain with one in a colour space the output takes, or the output takes it again.
        ColorSpaceLost,
        // The window's surface is lost, and with it the swap chain. Nothing is shown until the host replaces the swap chain.
        SurfaceLost,
        // The device is lost, or a present's copy never finished: nothing more is shown.
        Lost,
        // The swap chain could not be made.
        Failed,
    };

    /**
     * @brief Submits the present's copy: `accesses` lists the source, `record` records the copy, `signals` must be signalled when
     * it finishes. False when the client takes no more work (its host shut down): the present is skipped.
     */
    using CopySubmit = std::function<bool(std::span<const ExternalClient::Access> accesses, const std::function<void(rhi::CommandList&)>& record,
        std::shared_ptr<const void> keepAlive, std::span<const rhi::TimelinePoint> signals)>;

    /** @brief One swap chain Present: the count of presents so far (1 for the first), its result and how long the call took. */
    struct Presented {
        uint64_t presents = 0;
        rhi::Result result = rhi::Result::Ok;
        std::chrono::steady_clock::duration call{};
        // How long the present waited for the image to copy into. Vulkan acquires it no later than here.
        std::chrono::steady_clock::duration acquire{};
    };

    struct Hooks {
        // Lines for the host's log. Null: nothing is logged.
        std::function<void(LogLevel, const std::string&)> log;
        // A failure the presenter cannot go on from (a swap chain that cannot be resized). It must not return. Null: throws
        // std::runtime_error.
        std::function<void(const std::string&)> fatal;
        // The present's own waits are over (its slot, the frame latency wait): the copy is recorded next.
        std::function<void()> waitsDone;
        // Just after the swap chain's Present, before its result is handled.
        std::function<void(const Presented&)> afterPresent;
        // A copy's GPU time, read when its slot comes round again (Desc::timeCopies).
        std::function<void(uint64_t beginTick, uint64_t endTick, double ms)> copyTimed;
    };

    struct Desc {
        rhi::Device device;
        // The queue the copies run on and the swap chain presents from.
        rhi::Queue queue;
        // The window (HWND) the swap chain shows in.
        void* window = nullptr;
        // Made by the host. Its size and image count as asked for; Vulkan may make the images at another size.
        rhi::SwapchainPtr swapchain;
        uint32_t width = 0, height = 0, bufferCount = 2;
        rhi::Format format = rhi::Format::R8G8B8A8_UNorm;
        // D3D12: wait on the swap chain's frame latency object before each copy.
        bool frameLatencyWait = false;
        // A timestamp pair around each copy (Hooks::copyTimed).
        bool timeCopies = false;
        // Names the timeline ("<name>"), the timer's query pool ("<name> copy") and its readback ("<name> copy timestamps").
        std::string name = "present";
        CopySubmit submit;
        Hooks hooks;
    };

    /** @brief Null, logged, when the present timeline cannot be made. A timer that cannot be made leaves copies untimed (logged). */
    static std::unique_ptr<Presenter> Create(Desc desc);

    ~Presenter();
    Presenter(const Presenter&) = delete;
    Presenter& operator=(const Presenter&) = delete;

    /**
     * @brief Copies `source` (`width` by `height`, null: nothing to show) into the current image and presents it. A swap chain
     * whose last present asked for it is remade first. The copy covers the smaller of the source and the images. `vsync` is the
     * caller's; a swap chain made for a presentation layer keeps the vsync it was made with (Replace).
     * @return Done once presented (a failed Present included: its result is handled); Skipped, Lost, ColorSpaceLost or SurfaceLost
     * when nothing was shown. The timeline gets a value either way, unless Lost.
     */
    Outcome Present(Resource* source, std::shared_ptr<const void> keepAlive, uint32_t width, uint32_t height, bool vsync);

    /** @brief Shows nothing and leaves the window's picture, but signals the timeline as a present does, after the work submitted so far. */
    void Hold();

    /** @brief Waits until every present's copy finished on the GPU. False, logged, when one never does: the presenter is Lost. */
    bool WaitPresents();

    /**
     * @brief Resizes the swap chain once its images are free: Deferred while the window has no client area (the next present
     * remakes it), Lost when lost, ColorSpaceLost or SurfaceLost when only Replace can help. Any other failure is fatal
     * (Hooks::fatal).
     */
    Outcome Resize(uint32_t bufferCount, uint32_t width, uint32_t height);

    /**
     * @brief Replaces the swap chain: drops it, runs `tornDown` (a presentation layer's step between the two), and makes one from
     * `desc` (its size and format are the presenter's, and its image count too when `desc` has none). `layerVsync`: the vsync a presentation layer was made for,
     * which its presents keep. Call WaitPresents first.
     * @return Done, or Lost. Deferred when the window can have no swap chain now: a window that was already minimized keeps the old
     * one, but one that changed in between has none until a later Replace, and presents show nothing meanwhile. ColorSpaceLost when
     * the output does not take the colour space asked for: there is no swap chain, so ask again with another. Failed for the rest.
     * `created` is BasicRHI's result, for the host's message. A later Replace runs `tornDown` again.
     */
    Outcome Replace(const rhi::SwapchainDesc& desc, std::optional<bool> layerVsync, const std::function<void()>& tornDown, rhi::Result* created = nullptr);

    /** @brief Whether the window can show anything: not minimized and with a client area. */
    bool WindowDrawable() const;

    /**
     * @brief Whether HDR10 (ST.2084) can be shown: the output takes it and the format is 10-bit (the copy is bit for bit). Read when the
     * swap chain is made and when the output changed. False once the output refused HDR10, even if it still offers it, until it changes.
     */
    bool TakesHdr10() const noexcept { return m_takesHdr10; }
    /** @brief The window is on another monitor, or a display's mode changed: TakesHdr10 follows with the next call. Any thread. */
    void NoteOutputChanged() noexcept { m_outputChanged.store(true, std::memory_order_release); }

    /** @brief Stops presenting for good. Any thread. */
    void MarkLost() noexcept { m_lost.store(true, std::memory_order_relaxed); }
    bool Lost() const noexcept { return m_lost.load(std::memory_order_relaxed); }

    /** @brief Null after a Replace that dropped the old swap chain and could not make the new one yet. */
    rhi::SwapchainPtr& Swapchain() noexcept { return m_swapchain; }
    /** @brief How often the swap chain was resized, remade or replaced. */
    uint64_t Remakes() const noexcept { return m_remakes; }
    /** @brief The swap chain's size and image count as last made. */
    uint32_t Width() const noexcept { return m_width; }
    uint32_t Height() const noexcept { return m_height; }
    uint32_t BufferCount() const noexcept { return m_bufferCount; }

    /** @brief The presents' timeline, and the value the newest one signals (0 before the first). */
    rhi::TimelinePtr& Timeline() noexcept { return m_timeline; }
    uint64_t PresentValue() const noexcept { return m_presentValue; }
    /** @brief What to wait for before the next frame, so that at most `latency` presents are unfinished on the GPU. 0: nothing. */
    uint64_t PaceValue(uint32_t latency) const noexcept { return m_presentValue > latency ? m_presentValue - latency : 0; }
    /** @brief Swap chain Presents so far. */
    uint64_t Presents() const noexcept { return m_presents; }
    /** @brief Whether copies are timed (Desc::timeCopies, and the timer could be made). */
    bool CopiesTimed() const noexcept { return static_cast<bool>(m_timer.pool); }

private:
    explicit Presenter(Desc desc);
    void Log(LogLevel level, const std::string& text) const;
    [[noreturn]] void Fatal(const std::string& text) const;
    void MakeTimer();
    void BeginTimer(rhi::CommandList& list, uint32_t slot);
    void EndTimer(rhi::CommandList& list, uint32_t slot);
    void ReadTimer(uint32_t slot);
    Outcome Recreate();
    Outcome Remake(uint32_t bufferCount, uint32_t width, uint32_t height);
    Outcome Make(const rhi::SwapchainDesc& desc, std::optional<bool> layerVsync, const std::function<void()>& tornDown, rhi::Result* created);
    Outcome ReadOutput(Outcome outcome);
    Outcome NotMade(rhi::Result result, rhi::SwapchainColorSpace colorSpace) const;
    Outcome Show(Resource* source, std::shared_ptr<const void> keepAlive, uint32_t width, uint32_t height, bool vsync);
    Outcome Copy(Resource& source, std::shared_ptr<const void> keepAlive, uint32_t width, uint32_t height, uint32_t slot, rhi::ResourceHandle target, bool vsync);
    void Finish(const rhi::TimelinePoint& signal, bool vsync);

    // The current present's wait for its image.
    std::chrono::steady_clock::duration m_acquire{};

    Desc m_desc;
    rhi::SwapchainPtr m_swapchain;
    uint32_t m_width = 0, m_height = 0, m_bufferCount = 2;
    rhi::Format m_format = rhi::Format::R8G8B8A8_UNorm;
    std::optional<bool> m_layerVsync;
    // The next present remakes the swap chain (a mode change, a failed Present, a resize deferred for the window).
    bool m_recreate = false;
    uint64_t m_remakes = 0;
    bool m_takesHdr10 = false;
    // The output refused HDR10 although it may still offer it. Without this a host would switch back and forth.
    bool m_hdr10Refused = false;
    // m_remakes when the output was last read: with new images it may be another one.
    uint64_t m_outputReadAt = 0;
    std::atomic<bool> m_outputChanged = true;
    std::atomic<bool> m_lost = false;
    rhi::TimelinePtr m_timeline;
    uint64_t m_presentValue = 0;
    uint64_t m_presents = 0;
    // Each slot's copy value on the timeline.
    std::array<uint64_t, kSlots> m_slotValues{};
    struct Timer {
        rhi::QueryPoolPtr pool;
        rhi::ResourcePtr readback;
        uint64_t stride = 8;
        double msPerTick = 0.0;
        std::array<bool, kSlots> pending{};
    } m_timer;
};

} // namespace org::services
