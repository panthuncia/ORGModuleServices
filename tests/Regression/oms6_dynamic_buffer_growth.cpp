// Review round 6, area oms, F8: a DynamicBuffer whose logical range was extended on a worker (a view was handed out past the
// backing) and which is then asked to reserve more, hands out the worker's bytes again once the larger backing is published.
// Origin of the expected value: an allocator never returns a range that overlaps one still allocated.
// WARP only; no graph runs and nothing is recorded: the backings are created, and the uploads go to a service that drops them.
// Exit: 0 pass, 1 bug, 2 the control or the setup is broken, 77 no WARP adapter.
#include <ORGModuleServices/Buffers/DynamicBuffer.h>

#include <OpenRenderGraph/Runtime.h>

#include "TestTaskService.h"
#include "Render/Runtime/IUploadService.h"

#include <rhi.h>
#include <rhi_helpers.h>

#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory>
#include <span>
#include <vector>

namespace {

class DroppedUploads final : public org::runtime::IUploadService {
public:
    void PostTextureSubresources(org::runtime::UploadTarget, rhi::Format, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
        std::shared_ptr<const std::vector<rhi::helpers::SubresourceData>>, std::shared_ptr<const void>, const char*, int) override {}
    void Initialize() override {}
    void SetUploadResolveContext(org::runtime::UploadResolveContext) override {}
    std::shared_ptr<org::RenderPass> GetUploadPass() const override { return nullptr; }
    void UploadData(const void*, size_t, org::runtime::UploadTarget, size_t, const char*, int) override {}
    void UploadTextureSubresources(org::runtime::UploadTarget, rhi::Format, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
        const rhi::helpers::SubresourceData*, uint32_t, const char*, int) override {}
    void QueueResourceCopy(const std::shared_ptr<org::Resource>&, const std::shared_ptr<org::Resource>&, size_t) override {}
    void ProcessDeferredReleases(uint32_t) override {}
    std::shared_ptr<org::TrackedUploadTicket> QueueTrackedStreamingUploadSegments(std::span<const org::StreamingUploadSegment>, size_t,
        org::WorkerOwnedDestination, size_t) override { return nullptr; }
    void Cleanup() override {}
};

struct Range { std::uint64_t begin = 0, end = 0; };

// Fills the buffer, extends it by one allocation as a worker does (no backing mutation in scope) when `extended`, asks for more room,
// publishes the resizes as a frame boundary does, and allocates once more. Whether the ranges are apart. False in `made` when a step failed.
bool Apart(bool extended, bool& made) {
    constexpr std::size_t kElement = 16, kBlock = 4 * kElement;
    const auto uploads = std::make_shared<DroppedUploads>();
    const auto buffer = org::DynamicBuffer::CreateShared(kElement, 4, extended ? "oms_extended" : "oms_plain");
    buffer->ConfigureUploadService(uploads);
    std::vector<std::unique_ptr<org::BufferView>> views;
    std::vector<Range> ranges;
    made = false;
    const auto allocate = [&] {
        auto view = buffer->Allocate(kBlock, kElement);
        if (!view) return false;
        ranges.push_back({ view->GetOffset(), view->GetOffset() + kBlock });
        views.push_back(std::move(view));
        return true;
    };
    if (!allocate()) return false;
    if (extended && !allocate()) return false;
    buffer->RequestAsyncReserveBytes(kBlock);
    {
        org::BufferBase::ScopedBackingMutation frameBoundary;
        for (int i = 0; i < 8 && buffer->HasPendingBackingResize(); ++i) (void)buffer->PublishReadyAsyncResize(true);
    }
    if (buffer->HasPendingBackingResize() || !buffer->CanAllocateBytes(kBlock) || !allocate()) return false;
    made = true;
    const auto& last = ranges.back();
    bool apart = true;
    for (std::size_t i = 0; i + 1 < ranges.size(); ++i) {
        if (last.begin >= ranges[i].end || last.end <= ranges[i].begin) continue;
        apart = false;
        if (extended) std::printf("BUG oms-F8: expected a range apart from the live [%llu, %llu), got [%llu, %llu)\n",
            static_cast<unsigned long long>(ranges[i].begin), static_cast<unsigned long long>(ranges[i].end),
            static_cast<unsigned long long>(last.begin), static_cast<unsigned long long>(last.end));
    }
    return apart;
}

int Run(rhi::Device device) {
    const auto runtime = org::Runtime::Create({ .device = device, .backend = rhi::Backend::D3D12, .tasks = std::make_shared<org::test::TestTaskService>(2) });
    if (!runtime) { std::puts("CONTROL broken: no runtime"); return 2; }
    bool made = false;
    if (!Apart(false, made) || !made) { std::puts("CONTROL broken: a buffer that no worker extended does not grow"); return 2; }
    std::puts("CONTROL ok");
    const bool apart = Apart(true, made);
    if (!made) { std::puts("CONTROL broken: the extended buffer does not grow"); return 2; }
    if (apart) std::puts("PASS oms-F8");
    return apart ? 0 : 1;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> warp;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)))) {
        std::puts("SKIPPED: no WARP adapter");
        return 77;
    }
    rhi::DeviceCreateInfo create{};
    create.backend = rhi::Backend::D3D12;
    create.nativeAdapter = warp.Get();
    create.framesInFlight = 2;
    rhi::DevicePtr device;
    if (rhi::Failed(rhi::CreateD3D12Device(create, device)) || !device) { std::puts("CONTROL broken: no WARP device"); return 2; }
    int result = 2;
    try {
        result = Run(device.Get());
    } catch (const std::exception& error) {
        std::printf("CONTROL broken: %s\n", error.what());
    }
    // The verdict is known; static destruction in this order isn't what is tested.
    (void)device->WaitIdle();
    std::fflush(nullptr);
    std::_Exit(result);
}
