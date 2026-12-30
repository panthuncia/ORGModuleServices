// What a Presenter does when its swap chain cannot be made or resized: the window has no client area, the output no longer
// takes the colour space, the surface is lost, or the window changes size again meanwhile. A fake device answers with the result a case names, so no GPU is used. The
// window is never shown.
#include <ORGModuleServices/Presenter.h>

#include "Resources/Resource.h"

#include <Windows.h>

#include <cassert>
#include <cstdio>
#include <memory>

using org::services::Presenter;
using Outcome = Presenter::Outcome;

namespace {

struct Fake {
    rhi::Result create = rhi::Result::Ok;
    rhi::Result resize = rhi::Result::Ok;
    rhi::Result present = rhi::Result::Ok;
    // A present that answers ModeChanged has made the images again.
    bool presentRemakes = false;
    // The first acquires of the next images that are out of date.
    int outOfDate = 0;
    // The output takes HDR10.
    bool hdr10 = false;
    rhi::Result imageStatus = rhi::Result::Ok;
    uint32_t generation = 1;
    int creates = 0, resizes = 0, presents = 0, alive = 0;
    uint32_t width = 0, height = 0;
    rhi::SwapchainColorSpace colorSpace = rhi::SwapchainColorSpace::SrgbNonlinear;
} g_fake;

int g_object = 0;

void MakeImages() {
    ++g_fake.generation;
    g_fake.imageStatus = g_fake.outOfDate > 0 ? rhi::Result::ModeChanged : rhi::Result::Ok;
    if (g_fake.outOfDate > 0) --g_fake.outOfDate;
}

// What a present copies. The test's submit records nothing.
struct Source final : org::Resource {
    rhi::Resource GetAPIResource() override { return {}; }
    rhi::BarrierBatch GetEnhancedBarrierGroup(org::RangeSpec, rhi::ResourceAccessType, rhi::ResourceAccessType, rhi::ResourceLayout, rhi::ResourceLayout,
        rhi::ResourceSyncState, rhi::ResourceSyncState) override {
        return {};
    }
    org::SymbolicTracker* GetStateTracker() override { return nullptr; }
};

const rhi::SwapchainVTable& SwapchainTable() {
    static const rhi::SwapchainVTable table = [] {
        rhi::SwapchainVTable t{};
        t.abi_version = 7;
        t.resizeBuffers = [](rhi::Swapchain*, uint32_t, uint32_t width, uint32_t height, rhi::Format, uint32_t) noexcept {
            ++g_fake.resizes;
            if (g_fake.resize == rhi::Result::Ok) {
                g_fake.width = width;
                g_fake.height = height;
                MakeImages();
            }
            return g_fake.resize;
        };
        t.colorSpace = [](rhi::Swapchain*) noexcept { return g_fake.colorSpace; };
        t.isColorSpaceSupported = [](rhi::Swapchain*, rhi::SwapchainColorSpace) noexcept { return g_fake.hdr10; };
        t.extent = [](rhi::Swapchain*, uint32_t* width, uint32_t* height) noexcept {
            *width = g_fake.width;
            *height = g_fake.height;
        };
        t.imageStatus = [](rhi::Swapchain*) noexcept { return g_fake.imageStatus; };
        t.currentImageIndex = [](rhi::Swapchain*) noexcept { return 0u; };
        t.image = [](rhi::Swapchain*, uint32_t image) noexcept { return rhi::ResourceHandle{image, g_fake.generation}; };
        t.present = [](rhi::Swapchain*, bool, const rhi::PresentSyncDesc*) noexcept {
            assert(g_fake.imageStatus == rhi::Result::Ok);
            ++g_fake.presents;
            const rhi::Result result = std::exchange(g_fake.present, rhi::Result::Ok);
            if (result == rhi::Result::ModeChanged && g_fake.presentRemakes) MakeImages();
            return result;
        };
        return t;
    }();
    return table;
}

const rhi::DeviceVTable& DeviceTable() {
    static const rhi::DeviceVTable table = [] {
        static const rhi::TimelineVTable timeline = [] {
            rhi::TimelineVTable v{};
            v.getCompletedValue = [](rhi::Timeline*) noexcept { return UINT64_MAX; };
            v.hostWait = [](rhi::Timeline*, const uint64_t, uint32_t) noexcept { return rhi::Result::Ok; };
            return v;
        }();
        rhi::DeviceVTable t{};
        t.abi_version = 17;
        t.createTimeline = [](rhi::Device* device, uint64_t, const char*, bool, rhi::TimelinePtr& out) noexcept {
            rhi::Timeline made{};
            made.impl = &g_object;
            made.vt = &timeline;
            out = rhi::TimelinePtr(*device, made, [](rhi::Device&, rhi::Timeline&) noexcept {});
            return rhi::Result::Ok;
        };
        t.createSwapchainFromDesc = [](rhi::Device* device, const rhi::SwapchainDesc& desc, rhi::SwapchainPtr& out) noexcept {
            ++g_fake.creates;
            // A window takes one swap chain at a time.
            assert(g_fake.alive == 0);
            if (g_fake.create != rhi::Result::Ok) return g_fake.create;
            g_fake.width = desc.width;
            g_fake.height = desc.height;
            g_fake.colorSpace = desc.colorSpace;
            MakeImages();
            ++g_fake.alive;
            rhi::Swapchain made{};
            made.impl = &g_object;
            made.vt = &SwapchainTable();
            out = rhi::SwapchainPtr(*device, made, [](rhi::Device&, rhi::Swapchain&) noexcept { --g_fake.alive; });
            return rhi::Result::Ok;
        };
        return t;
    }();
    return table;
}

struct Rig {
    HWND window = nullptr;
    std::unique_ptr<Presenter> presenter;
    int tornDown = 0;
    Source source;

    Rig() {
        g_fake = {};
        window = ::CreateWindowExW(0, L"STATIC", L"presenter test", WS_POPUP, 0, 0, 64, 32, nullptr, nullptr, nullptr, nullptr);
        assert(window);
        Presenter::Desc desc{};
        desc.device.impl = &g_object;
        desc.device.vt = &DeviceTable();
        desc.window = window;
        desc.width = 64;
        desc.height = 32;
        desc.format = rhi::Format::R10G10B10A2_UNorm;
        rhi::SwapchainDesc first{};
        first.width = 64;
        first.height = 32;
        const rhi::Result made = desc.device.CreateSwapchain(first, desc.swapchain);
        assert(made == rhi::Result::Ok);
        (void)made;
        desc.submit = [](auto&&...) { return true; };
        presenter = Presenter::Create(std::move(desc));
        assert(presenter);
    }
    ~Rig() {
        presenter.reset();
        assert(g_fake.alive == 0);
        ::DestroyWindow(window);
    }

    void Size(int width, int height) const { ::SetWindowPos(window, nullptr, 0, 0, width, height, SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOMOVE); }
    Outcome Replace(rhi::SwapchainColorSpace colorSpace = rhi::SwapchainColorSpace::SrgbNonlinear, rhi::Result* created = nullptr) {
        rhi::SwapchainDesc desc{};
        desc.colorSpace = colorSpace;
        return presenter->Replace(desc, std::nullopt, [this] { ++tornDown; }, created);
    }
    Outcome Present() { return presenter->Present(nullptr, {}, 64, 32, false); }
    Outcome Show() { return presenter->Present(&source, {}, 64, 32, false); }
};

// A window without a client area keeps its swap chain, and the replacement works once it has one, at the new size.
void MinimizedBefore() {
    Rig rig;
    rig.Size(0, 0);
    assert(rig.Replace() == Outcome::Deferred);
    assert(rig.presenter->Swapchain() && rig.tornDown == 0 && g_fake.creates == 1);
    assert(rig.presenter->Resize(2, 80, 40) == Outcome::Deferred && g_fake.resizes == 0);
    assert(rig.Present() == Outcome::Skipped);
    rig.Size(100, 50);
    assert(rig.Replace() == Outcome::Done);
    assert(rig.presenter->Swapchain() && rig.tornDown == 1);
    assert(rig.presenter->Width() == 100 && rig.presenter->Height() == 50);
    // The replacement served the resize.
    assert(rig.Present() == Outcome::Skipped && g_fake.resizes == 0);
}

// Minimized between the presenter's look at the window and the creation, or a surface that was lost there: no swap chain, and
// everything goes on until the next try.
void ChangedDuring(rhi::Result result) {
    Rig rig;
    g_fake.create = result;
    rhi::Result created = rhi::Result::Ok;
    assert(rig.Replace(rhi::SwapchainColorSpace::SrgbNonlinear, &created) == Outcome::Deferred);
    assert(created == result && !rig.presenter->Swapchain() && rig.tornDown == 1);
    assert(rig.Present() == Outcome::Skipped);
    rig.Size(100, 50);
    assert(rig.presenter->Resize(2, 100, 50) == Outcome::Deferred);
    g_fake.create = rhi::Result::Ok;
    assert(rig.Replace() == Outcome::Done);
    assert(rig.presenter->Width() == 100 && rig.presenter->Height() == 50);
}

// Windows' HDR switch went off: neither a new swap chain nor a resize gets HDR10, and SDR works.
void HdrLost() {
    constexpr auto kHdr = rhi::SwapchainColorSpace::Hdr10St2084;
    Rig rig;
    g_fake.create = rhi::Result::Unsupported;
    assert(rig.Replace(kHdr) == Outcome::ColorSpaceLost);
    g_fake.create = rhi::Result::Ok;
    assert(rig.Replace(kHdr) == Outcome::Done);
    g_fake.resize = rhi::Result::Unsupported;
    assert(rig.presenter->Resize(2, 64, 32) == Outcome::ColorSpaceLost);
    // Each present asks again, so HDR that comes back needs no replacement.
    assert(rig.Present() == Outcome::ColorSpaceLost);
    g_fake.resize = rhi::Result::Ok;
    assert(rig.Present() == Outcome::Skipped && g_fake.resizes == 3);
    g_fake.resize = rhi::Result::Unsupported;
    assert(rig.presenter->Resize(2, 64, 32) == Outcome::ColorSpaceLost);
    assert(rig.Replace() == Outcome::Done);
    assert(rig.Present() == Outcome::Skipped);
}

// Whether the output takes HDR10 follows its changes and each new swap chain, and a refusal holds until the output changes.
void TakesHdr10() {
    constexpr auto kHdr = rhi::SwapchainColorSpace::Hdr10St2084;
    Rig rig;
    assert(!rig.presenter->TakesHdr10());
    g_fake.hdr10 = true;
    assert(rig.Present() == Outcome::Skipped && !rig.presenter->TakesHdr10());
    rig.presenter->NoteOutputChanged();
    assert(rig.Present() == Outcome::Skipped && rig.presenter->TakesHdr10());
    g_fake.create = rhi::Result::Unsupported;
    assert(rig.Replace(kHdr) == Outcome::ColorSpaceLost && !rig.presenter->TakesHdr10());
    g_fake.create = rhi::Result::Ok;
    assert(rig.Replace() == Outcome::Done && !rig.presenter->TakesHdr10());
    rig.presenter->NoteOutputChanged();
    assert(rig.Show() == Outcome::Done && rig.presenter->TakesHdr10());
    g_fake.hdr10 = false;
    assert(rig.presenter->Resize(2, 64, 32) == Outcome::Done && !rig.presenter->TakesHdr10());
}

void SurfaceLost() {
    Rig rig;
    g_fake.resize = rhi::Result::PresentationLost;
    assert(rig.presenter->Resize(2, 64, 32) == Outcome::SurfaceLost);
    assert(rig.Present() == Outcome::SurfaceLost);
    assert(rig.Replace() == Outcome::Done);
    assert(rig.Present() == Outcome::Skipped);
}

// The window changes size again while the images are made: they exist, but the first acquire is out of date. The next present
// makes them again and shows.
void ChangedAtFirstAcquire() {
    Rig rig;
    g_fake.outOfDate = 1;
    assert(rig.presenter->Resize(2, 64, 32) == Outcome::Done);
    assert(rig.Show() == Outcome::Done && g_fake.resizes == 2 && g_fake.presents == 1);
    g_fake.outOfDate = 1;
    assert(rig.Replace() == Outcome::Done);
    assert(rig.Show() == Outcome::Done && g_fake.resizes == 3 && g_fake.presents == 2);
    // It keeps changing: one remake a present, nothing shown, until it holds still.
    g_fake.outOfDate = 3;
    assert(rig.presenter->Resize(2, 64, 32) == Outcome::Done);
    assert(rig.Show() == Outcome::Skipped && g_fake.resizes == 5);
    assert(rig.Show() == Outcome::Done && g_fake.presents == 3);
    assert(rig.Show() == Outcome::Done && g_fake.presents == 4);
    // A backend that reports the change as the resize's own result.
    g_fake.resize = rhi::Result::ModeChanged;
    assert(rig.presenter->Resize(2, 64, 32) == Outcome::Deferred);
    assert(rig.Show() == Outcome::Skipped);
    g_fake.resize = rhi::Result::Ok;
    assert(rig.Show() == Outcome::Done);
}

// An out-of-date present made the images again itself, so the next one does not. A present that only reports the change does.
void RemadeInPresent() {
    Rig rig;
    g_fake.present = rhi::Result::ModeChanged;
    g_fake.presentRemakes = true;
    const uint64_t remakes = rig.presenter->Remakes();
    assert(rig.Show() == Outcome::Done && rig.presenter->Remakes() == remakes + 1);
    assert(rig.Show() == Outcome::Done && g_fake.resizes == 0);
    g_fake.present = rhi::Result::ModeChanged;
    g_fake.presentRemakes = false;
    assert(rig.Show() == Outcome::Done && g_fake.resizes == 0);
    assert(rig.Show() == Outcome::Done && g_fake.resizes == 1);
    assert(rig.Show() == Outcome::Done && g_fake.resizes == 1);
}

// Every present signals one value, also one that shows nothing, so a host can pace on them.
void PacedValues() {
    Rig rig;
    assert(rig.presenter->PaceValue(0) == 0);
    assert(rig.Show() == Outcome::Done && rig.Present() == Outcome::Skipped);
    rig.presenter->Hold();
    assert(rig.presenter->PresentValue() == 3 && rig.presenter->Presents() == 1);
    assert(rig.presenter->PaceValue(0) == 3 && rig.presenter->PaceValue(2) == 1 && rig.presenter->PaceValue(3) == 0);
    rig.presenter->MarkLost();
    assert(rig.Present() == Outcome::Lost && rig.presenter->PresentValue() == 3);
}

// SDR that a drawable window refuses is a real failure.
void RealFailure() {
    Rig rig;
    g_fake.create = rhi::Result::Unsupported;
    assert(rig.Replace() == Outcome::Failed);
    g_fake.create = rhi::Result::DeviceLost;
    assert(rig.Replace() == Outcome::Failed);
}

} // namespace

int main() {
    MinimizedBefore();
    ChangedDuring(rhi::Result::PresentOccluded);
    ChangedDuring(rhi::Result::ModeChanged);
    ChangedDuring(rhi::Result::PresentationLost);
    HdrLost();
    TakesHdr10();
    SurfaceLost();
    ChangedAtFirstAcquire();
    RemadeInPresent();
    PacedValues();
    RealFailure();
    std::puts("PresenterReplaceTests passed");
    return 0;
}
