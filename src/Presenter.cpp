#include <ORGModuleServices/Presenter.h>

#include <OpenRenderGraph/ExternalClient.h>
#include "Resources/Resource.h"

#include <BasicTelemetry/Tracy.h>
#include <rhi_helpers.h>

#ifdef _WIN32
#include <Windows.h>
#endif

#include <algorithm>
#include <cstring>
#include <format>
#include <stdexcept>
#include <utility>

namespace org::services {

namespace {

// The window's client size; false when it has none.
bool ClientSize(void* window, uint32_t& width, uint32_t& height) {
#ifdef _WIN32
    RECT client{};
    if (!window || !::GetClientRect(static_cast<HWND>(window), &client) || client.right <= client.left || client.bottom <= client.top) return false;
    width = static_cast<uint32_t>(client.right - client.left);
    height = static_cast<uint32_t>(client.bottom - client.top);
    return true;
#else
    (void)window;
    (void)width;
    (void)height;
    return false;
#endif
}

} // namespace

Presenter::Presenter(Desc desc)
    : m_desc(std::move(desc)), m_swapchain(std::move(m_desc.swapchain)), m_width(m_desc.width), m_height(m_desc.height),
      m_bufferCount(m_desc.bufferCount), m_format(m_desc.format) {}

Presenter::~Presenter() = default;

std::unique_ptr<Presenter> Presenter::Create(Desc desc) {
    std::unique_ptr<Presenter> presenter(new Presenter(std::move(desc)));
    if (presenter->m_desc.device.CreateTimeline(presenter->m_timeline, 0, presenter->m_desc.name.c_str()) != rhi::Result::Ok || !presenter->m_timeline) {
        presenter->Log(LogLevel::Error, "the present's timeline could not be made");
        return nullptr;
    }
    if (presenter->m_desc.timeCopies) presenter->MakeTimer();
    (void)presenter->ReadOutput(Outcome::Done);
    return presenter;
}

void Presenter::Log(LogLevel level, const std::string& text) const {
    if (m_desc.hooks.log) m_desc.hooks.log(level, text);
}

void Presenter::Fatal(const std::string& text) const {
    if (m_desc.hooks.fatal) m_desc.hooks.fatal(text);
    throw std::runtime_error(text);
}

void Presenter::MakeTimer() {
    rhi::QueryPoolDesc desc{};
    desc.type = rhi::QueryType::Timestamp;
    desc.count = kSlots * 2;
    const uint64_t ticksPerSecond = m_desc.device.GetTimestampCalibration(rhi::QueueKind::Graphics).ticksPerSecond;
    if (!ticksPerSecond || m_desc.device.CreateQueryPool(desc, m_timer.pool) != rhi::Result::Ok || !m_timer.pool) {
        Log(LogLevel::Warning, "the present copy has no GPU timer: the timestamp queries could not be made");
        m_timer = {};
        return;
    }
    m_timer.pool->SetName((m_desc.name + " copy").c_str());
    m_timer.stride = (std::max)(m_timer.pool->GetQueryResultInfo().elementSize, 8u);
    const std::string bufferName = m_desc.name + " copy timestamps";
    const rhi::ResourceDesc bufferDesc =
        rhi::helpers::ResourceDesc::Buffer(rhi::ContentLifetime::Transient, m_timer.stride * desc.count, rhi::HeapType::Readback, {}, bufferName.c_str());
    if (m_desc.device.CreateCommittedResource(bufferDesc, m_timer.readback) != rhi::Result::Ok || !m_timer.readback) {
        Log(LogLevel::Warning, "the present copy has no GPU timer: the timestamp readback could not be made");
        m_timer = {};
        return;
    }
    m_timer.msPerTick = 1000.0 / static_cast<double>(ticksPerSecond);
}

void Presenter::BeginTimer(rhi::CommandList& list, uint32_t slot) {
    if (!m_timer.pool) return;
    list.ResetQueries(m_timer.pool->GetHandle(), slot * 2, 2);
    list.WriteTimestamp(m_timer.pool->GetHandle(), slot * 2, rhi::Stage::Top);
}

void Presenter::EndTimer(rhi::CommandList& list, uint32_t slot) {
    if (!m_timer.pool) return;
    list.WriteTimestamp(m_timer.pool->GetHandle(), slot * 2 + 1, rhi::Stage::Bottom);
    list.ResolveQueryData(m_timer.pool->GetHandle(), slot * 2, 2, m_timer.readback->GetHandle(), m_timer.stride * slot * 2);
}

void Presenter::ReadTimer(uint32_t slot) {
    if (!m_timer.pool || !std::exchange(m_timer.pending[slot], false)) return;
    void* mapped = nullptr;
    m_timer.readback->Map(&mapped, m_timer.stride * slot * 2, m_timer.stride * 2);
    if (!mapped) return;
    uint64_t ticks[2]{};
    std::memcpy(&ticks[0], static_cast<const std::byte*>(mapped), sizeof(uint64_t));
    std::memcpy(&ticks[1], static_cast<const std::byte*>(mapped) + m_timer.stride, sizeof(uint64_t));
    m_timer.readback->Unmap(0, 0);
    if (!ticks[0] || ticks[1] < ticks[0]) return;
    if (m_desc.hooks.copyTimed) m_desc.hooks.copyTimed(ticks[0], ticks[1], static_cast<double>(ticks[1] - ticks[0]) * m_timer.msPerTick);
}

bool Presenter::WaitPresents() {
    if (!m_presentValue || m_timeline->HostWait(m_presentValue) == rhi::Result::Ok) return true;
    MarkLost();
    Log(LogLevel::Error, "the presents' copies never finished on the GPU; nothing more is shown");
    return false;
}

bool Presenter::WindowDrawable() const {
#ifdef _WIN32
    RECT client{};
    const HWND window = static_cast<HWND>(m_desc.window);
    return !::IsIconic(window) && ::GetClientRect(window, &client) && client.right > client.left && client.bottom > client.top;
#else
    return true;
#endif
}

// Brings TakesHdr10 up to date after a call that ended with `outcome`, which it returns.
Presenter::Outcome Presenter::ReadOutput(Outcome outcome) {
    if (outcome == Outcome::ColorSpaceLost) {
        m_hdr10Refused = true;
        m_takesHdr10 = false;
        return outcome;
    }
    if (!m_swapchain || !WindowDrawable()) return outcome;
    const bool changed = m_outputChanged.exchange(false, std::memory_order_acq_rel);
    if (!changed && m_remakes == m_outputReadAt) return outcome;
    m_outputReadAt = m_remakes;
    constexpr auto kHdr10 = rhi::SwapchainColorSpace::Hdr10St2084;
    if (changed || m_swapchain->ColorSpace() == kHdr10) m_hdr10Refused = false;
    m_takesHdr10 = !m_hdr10Refused && m_format == rhi::Format::R10G10B10A2_UNorm && m_swapchain->IsColorSpaceSupported(kHdr10);
    return outcome;
}

Presenter::Outcome Presenter::Resize(uint32_t bufferCount, uint32_t width, uint32_t height) {
    return ReadOutput(Remake(bufferCount, width, height));
}

Presenter::Outcome Presenter::Remake(uint32_t bufferCount, uint32_t width, uint32_t height) {
    BT_ZONE_SCOPE("OMS.Present.Resize");
    if (Lost()) return Outcome::Lost;
    m_bufferCount = bufferCount;
    // Cleared once the images are made. The next present, or a Replace, then takes the window's size of that moment.
    m_recreate = true;
    // A minimized window's surface has no size: the resize waits for the restore, whose present remakes the swap chain.
    if (!WindowDrawable()) {
        Log(LogLevel::Info, std::format("the swap chain resize to {}x{} waits for the window to have a client area", width, height));
        return Outcome::Deferred;
    }
    // Replace has yet to make one.
    if (!m_swapchain) return Outcome::Deferred;
    if (!WaitPresents()) return Outcome::Lost;
    const rhi::Result resized = m_swapchain->ResizeBuffers(bufferCount, width, height, m_format, 0);
    if (resized != rhi::Result::Ok) {
        const Outcome outcome = NotMade(resized, m_swapchain->ColorSpace());
        if (outcome == Outcome::Failed)
            Fatal(std::format("the swap chain could not be resized to {}x{} with {} images (BasicRHI result {})", width, height, bufferCount, static_cast<int>(resized)));
        return outcome;
    }
    m_width = width;
    m_height = height;
    // Vulkan makes the images at the surface's size, which can differ from the size asked for.
    m_swapchain->Extent(m_width, m_height);
    // The resize remade the images, so a mode change reported before it is served.
    m_recreate = false;
    ++m_remakes;
    Log(LogLevel::Info, std::format("swap chain resized to {}x{}", m_width, m_height));
    return Outcome::Done;
}

Presenter::Outcome Presenter::Recreate() {
    uint32_t width = m_width, height = m_height;
    (void)ClientSize(m_desc.window, width, height);
    return Remake(m_bufferCount, width, height);
}

// What a create or a resize that failed with `result` means for the host.
Presenter::Outcome Presenter::NotMade(rhi::Result result, rhi::SwapchainColorSpace colorSpace) const {
    switch (result) {
    case rhi::Result::Unsupported:
        // Every output takes SDR, so there it has another cause.
        return colorSpace == rhi::SwapchainColorSpace::SrgbNonlinear ? Outcome::Failed : Outcome::ColorSpaceLost;
    case rhi::Result::PresentationLost:
        return Outcome::SurfaceLost;
    // Minimized since the caller looked, or the surface changed between reading its size and making the images.
    case rhi::Result::PresentOccluded:
    case rhi::Result::ModeChanged:
    case rhi::Result::ModeChangeInProgress:
    case rhi::Result::ModeChangeBlocked:
        return Outcome::Deferred;
    case rhi::Result::DeviceLost:
    case rhi::Result::DeviceRemoved:
    case rhi::Result::DeviceHung:
        return Outcome::Failed;
    default:
        // Drivers answer a create that names a size the window no longer has with errors of their own.
        return WindowDrawable() ? Outcome::Failed : Outcome::Deferred;
    }
}

Presenter::Outcome Presenter::Replace(const rhi::SwapchainDesc& desc, std::optional<bool> layerVsync, const std::function<void()>& tornDown, rhi::Result* created) {
    return ReadOutput(Make(desc, layerVsync, tornDown, created));
}

Presenter::Outcome Presenter::Make(const rhi::SwapchainDesc& desc, std::optional<bool> layerVsync, const std::function<void()>& tornDown, rhi::Result* created) {
    if (Lost()) return Outcome::Lost;
    // Asked before the old swap chain goes: a minimized Vulkan window can have no new one.
    if (!WindowDrawable()) {
        Log(LogLevel::Info, "the swap chain's replacement waits for the window to have a client area");
        return Outcome::Deferred;
    }
    // A resize that waited for the window is served by this swap chain.
    if (m_recreate) (void)ClientSize(m_desc.window, m_width, m_height);
    m_swapchain.Reset();
    if (tornDown) tornDown();
    rhi::SwapchainDesc made = desc;
    made.hwnd = m_desc.window;
    made.width = m_width;
    made.height = m_height;
    made.format = m_format;
    if (desc.bufferCount) m_bufferCount = desc.bufferCount;
    made.bufferCount = m_bufferCount;
    const rhi::Result result = m_desc.device.CreateSwapchain(made, m_swapchain);
    if (created) *created = result;
    if (result != rhi::Result::Ok || !m_swapchain) {
        m_swapchain.Reset();
        const Outcome outcome = NotMade(result, desc.colorSpace);
        if (outcome == Outcome::SurfaceLost || outcome == Outcome::Deferred) {
            Log(LogLevel::Warning, std::format("the window changed while its swap chain was made (BasicRHI result {}); it is made again at the next present",
                static_cast<int>(result)));
            // Each try makes a surface of its own.
            return Outcome::Deferred;
        }
        return outcome;
    }
    // Vulkan makes the images at the surface's size.
    m_swapchain->Extent(m_width, m_height);
    // A fresh swap chain has no mode change pending.
    m_recreate = false;
    ++m_remakes;
    m_layerVsync = layerVsync;
    return Outcome::Done;
}

Presenter::Outcome Presenter::Present(Resource* source, std::shared_ptr<const void> keepAlive, uint32_t width, uint32_t height, bool vsync) {
    if (Lost()) return Outcome::Lost;
    const Outcome outcome = Show(source, std::move(keepAlive), width, height, vsync);
    if (outcome != Outcome::Done) Hold();
    return ReadOutput(outcome);
}

void Presenter::Hold() {
    if (Lost()) return;
    const rhi::TimelinePoint signal{m_timeline->GetHandle(), m_presentValue + 1};
    if (m_desc.submit && m_desc.submit({}, [](rhi::CommandList&) {}, {}, {&signal, 1})) ++m_presentValue;
}

Presenter::Outcome Presenter::Show(Resource* source, std::shared_ptr<const void> keepAlive, uint32_t width, uint32_t height, bool vsync) {
    // A minimized window shows nothing. A pending recreate stays pending until the window has a client area again.
    if (!WindowDrawable()) return Outcome::Skipped;
    // No swap chain: Replace has yet to make one.
    if (!m_swapchain) return Outcome::Skipped;
    const auto remade = [&]() -> std::optional<Outcome> {
        const Outcome outcome = Recreate();
        if (outcome == Outcome::Done) return std::nullopt;
        return outcome == Outcome::Deferred ? Outcome::Skipped : outcome;
    };
    if (m_recreate)
        if (const auto stop = remade()) return *stop;
    if (!source) return Outcome::Skipped;
    const uint32_t slot = static_cast<uint32_t>(m_presents % kSlots);
    bool slotLost = false;
    if (m_slotValues[slot]) {
        BT_ZONE_SCOPE("OMS.Present.SlotWait");
        slotLost = m_timeline->HostWait(m_slotValues[slot]) != rhi::Result::Ok;
    }
    if (slotLost) {
        MarkLost();
        Log(LogLevel::Error, "a present's copy never finished on the GPU; nothing more is shown");
        return Outcome::Lost;
    }
    ReadTimer(slot);

    // D3D12 Present does not block for frame latency, so pace on the swap chain's waitable object. Vulkan's Present blocks itself.
    if (m_desc.frameLatencyWait) {
        const auto paced = m_swapchain->WaitForFrameLatency(1'000'000'000ull);
        if (paced != rhi::Result::Ok && paced != rhi::Result::Unsupported) {
            static std::atomic_flag logged;
            if (!logged.test_and_set())
                Log(LogLevel::Warning, std::format("the swap chain's frame latency wait returned {} (logged once)", static_cast<int>(paced)));
        }
    }
    // The first question about the image finishes its acquire.
    const auto acquireStart = std::chrono::steady_clock::now();
    const rhi::Result acquired = m_swapchain->ImageStatus();
    m_acquire = std::chrono::steady_clock::now() - acquireStart;
    // Out of date at the acquire: there is no image to copy into, and copying into the last one would touch what the display holds.
    if (acquired == rhi::Result::ModeChanged)
        if (const auto stop = remade()) return *stop;
    if (const rhi::Result status = m_swapchain->ImageStatus(); status == rhi::Result::ModeChanged || status == rhi::Result::PresentationLost) {
        m_recreate = true;
        return status == rhi::Result::ModeChanged ? Outcome::Skipped : Outcome::SurfaceLost;
    }
    const uint32_t index = m_swapchain->CurrentImageIndex();
    const rhi::ResourceHandle target = m_swapchain->Image(index);
    if (m_desc.hooks.waitsDone) m_desc.hooks.waitsDone();
    return Copy(*source, std::move(keepAlive), width, height, slot, target, vsync);
}

Presenter::Outcome Presenter::Copy(Resource& source, std::shared_ptr<const void> keepAlive, uint32_t width, uint32_t height, uint32_t slot,
    rhi::ResourceHandle target, bool vsync) {
    const auto sourceHandle = source.GetAPIResource().GetHandle();
    // A mode change can remake the swap chain alone, and a resize can land before the source's, so copy the smaller size.
    // Vulkan makes the images at the surface's size, which a window still being dragged has changed since the request, so the
    // images' own size bounds the copy.
    uint32_t imageWidth = m_width, imageHeight = m_height;
    m_swapchain->Extent(imageWidth, imageHeight);
    const uint32_t copyWidth = (std::min)(width, imageWidth), copyHeight = (std::min)(height, imageHeight);
    const std::array accesses{ExternalClient::Access::CopySource(source)};
    const rhi::TimelinePoint signal{m_timeline->GetHandle(), m_presentValue + 1};
    const bool submitted = m_desc.submit && m_desc.submit(accesses,
        [&](rhi::CommandList& list) {
            BeginTimer(list, slot);
            rhi::TextureBarrier before{};
            before.texture = target;
            before.beforeSync = rhi::ResourceSyncState::None;
            before.afterSync = rhi::ResourceSyncState::Copy;
            before.beforeAccess = rhi::ResourceAccessType::None;
            before.afterAccess = rhi::ResourceAccessType::CopyDest;
            before.beforeLayout = rhi::ResourceLayout::Undefined;
            before.afterLayout = rhi::ResourceLayout::CopyDest;
            before.discard = true;
            list.Barriers({{&before, 1}, {}, {}});
            rhi::TextureCopyRegion to{};
            to.texture = target;
            to.width = copyWidth;
            to.height = copyHeight;
            rhi::TextureCopyRegion from{};
            from.texture = sourceHandle;
            from.width = copyWidth;
            from.height = copyHeight;
            list.CopyTextureRegion(to, from);
            EndTimer(list, slot);
            rhi::TextureBarrier after = before;
            after.beforeSync = rhi::ResourceSyncState::Copy;
            after.afterSync = rhi::ResourceSyncState::None;
            after.beforeAccess = rhi::ResourceAccessType::CopyDest;
            after.afterAccess = rhi::ResourceAccessType::Present;
            after.beforeLayout = rhi::ResourceLayout::CopyDest;
            after.afterLayout = rhi::ResourceLayout::Present;
            after.discard = false;
            list.Barriers({{&after, 1}, {}, {}});
        },
        std::move(keepAlive), {&signal, 1});
    if (!submitted) return Outcome::Skipped;
    m_slotValues[slot] = ++m_presentValue;
    m_timer.pending[slot] = static_cast<bool>(m_timer.pool);
    Finish(signal, vsync);
    return Outcome::Done;
}

void Presenter::Finish(const rhi::TimelinePoint& signal, bool vsync) {
    ++m_presents;
    rhi::PresentSyncDesc sync{};
    sync.queue = m_desc.queue;
    sync.wait = signal;
    // A presentation layer keeps the vsync it was made with. A change is a replacement, never a recreate inside the present,
    // which would skip the replacement's torn-down step.
    Presented presented{m_presents};
    presented.acquire = m_acquire;
    const rhi::ResourceHandle firstImage = m_swapchain->Image(0);
    {
        BT_ZONE_SCOPE("OMS.Present.SwapchainPresent");
        const auto start = std::chrono::steady_clock::now();
        presented.result = m_swapchain->Present(m_layerVsync.value_or(vsync), sync);
        presented.call = std::chrono::steady_clock::now() - start;
    }
    if (m_desc.hooks.afterPresent) m_desc.hooks.afterPresent(presented);
    if (presented.result == rhi::Result::ModeChanged) {
        // Vulkan makes an out-of-date swap chain again inside the present. Making it once more would only stop the GPU again.
        if (m_swapchain->Image(0) == firstImage) {
            m_recreate = true;
        } else {
            m_swapchain->Extent(m_width, m_height);
            ++m_remakes;
        }
    } else if (presented.result != rhi::Result::Ok && presented.result != rhi::Result::PresentOccluded) {
        static std::atomic_flag logged;
        if (!logged.test_and_set()) Log(LogLevel::Error, std::format("Present failed ({})", static_cast<int>(presented.result)));
        if (presented.result == rhi::Result::DeviceLost || presented.result == rhi::Result::DeviceRemoved || presented.result == rhi::Result::DeviceHung)
            MarkLost();
        else
            m_recreate = true;
    }
}

} // namespace org::services
