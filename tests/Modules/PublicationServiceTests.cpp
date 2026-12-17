// The default publication service (DefaultPublicationService.h) on WARP (D3D12), with a module that exports its families
// through ORG's resource ownership (ModuleManifest::exports).
//
// - A family grows while frames run: each frame posts a larger version, and every frame binds a version it accepted. The
//   module's pass copies the bound version into a readback, and the readback holds that version's contents.
// - A group of two families publishes as one set: a frame never binds versions of two different posts.
// - Writes over the previous version, and a GPU-written family.
// - The module host answers IModulePublicationService once publication is enabled.
// - Refusals: an intent of the wrong size, a grouped family posted alone, a group post that misses a family.

#include <ORGModuleServices/Modules/DefaultModuleHost.h>
#include <ORGModuleServices/Modules/DefaultPublicationService.h>

#include "Interfaces/IResourceProvider.h"
#include "OpenRenderGraph/GraphHost.h"
#include "OpenRenderGraph/Runtime.h"
#include "Render/PassBuilders.h"
#include "Render/RenderGraph/ModuleBindings.h"
#include "Render/RenderGraph/RenderGraph.h"
#include "RenderPasses/Base/TypedRenderGraphPass.h"
#include "Resources/Buffers/Buffer.h"

#include <rhi.h>
#include <rhi_interop_dx12.h>
#include <directx/d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

// ORG's test task service (OpenRenderGraph/tests).
#include "TestTaskService.h"

#define CHECK(...)                                                                          \
    do {                                                                                    \
        if (!(__VA_ARGS__)) {                                                               \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #__VA_ARGS__);     \
            return __LINE__;                                                                \
        }                                                                                   \
    } while (false)

namespace {

using org::modules::BufferFamilyDesc;
using org::modules::BufferIntent;
using org::modules::DefaultModulePublicationService;
using org::modules::IModulePublicationService;

// The pass copies this much of each family: every version holds at least the policy's minimum of 64 words.
constexpr uint32_t kWords = 64;
constexpr uint64_t kBytes = kWords * sizeof(uint32_t);

// The value every word of the readback holds, or 0 when they differ.
uint32_t Read(org::Buffer& buffer) {
    void* mapped = nullptr;
    buffer.GetAPIResource().Map(&mapped, 0, kBytes);
    if (!mapped) return 0;
    const auto* words = static_cast<const uint32_t*>(mapped);
    uint32_t value = words[0];
    for (uint32_t i = 1; i < kWords; ++i) if (words[i] != value) value = 0;
    buffer.GetAPIResource().Unmap(0, 0);
    return value;
}

std::vector<std::byte> Image(uint64_t words, uint32_t value) {
    std::vector<std::byte> bytes(words * sizeof(uint32_t));
    for (uint64_t i = 0; i < words; ++i) std::memcpy(bytes.data() + i * sizeof(uint32_t), &value, sizeof(uint32_t));
    return bytes;
}

BufferIntent Whole(uint64_t words, uint32_t value) {
    BufferIntent intent;
    intent.elementCount = words;
    intent.image = Image(words, value);
    return intent;
}

constexpr const char* kTable = "Pub::Table";
constexpr const char* kRows = "Pub::Rows";
constexpr const char* kSpans = "Pub::Spans";

struct CopyBindings { org::ResourceBindingToken table, rows, spans, tableOut, rowsOut, spansOut; };

// Copies the first kWords of each family, declared by its export name, into the readbacks.
class CopyOutPass final : public org::TypedRenderGraphPass<CopyOutPass, org::EmptyPassFrameData, CopyBindings> {
public:
    explicit CopyOutPass(std::vector<std::shared_ptr<org::Buffer>> out) : m_out(std::move(out)) {}
    CopyBindings Declare(org::PassBuilder& builder) {
        builder.PreferQueue(org::QueueKind::Graphics);
        return {builder.CopySource(org::ResourceIdentifier{kTable}), builder.CopySource(org::ResourceIdentifier{kRows}),
            builder.CopySource(org::ResourceIdentifier{kSpans}), builder.CopyDestination(m_out[0]), builder.CopyDestination(m_out[1]),
            builder.CopyDestination(m_out[2])};
    }
    static void Record(const CopyBindings& bindings, org::PassRecordContext& recording) {
        const auto copy = [&](org::ResourceBindingToken from, org::ResourceBindingToken to) {
            recording.Commands().CopyBufferRegion(recording.Resolve(to).GetHandle(), 0, recording.Resolve(from).GetHandle(), 0, kBytes);
        };
        copy(bindings.table, bindings.tableOut);
        copy(bindings.rows, bindings.rowsOut);
        copy(bindings.spans, bindings.spansOut);
    }
private:
    std::vector<std::shared_ptr<org::Buffer>> m_out;
};

// The module: it exports its three families as Published resources and provides their resolvers. The graph registers it as
// their provider (it does not register itself).
struct ModuleState {
    IModulePublicationService* publication = nullptr;
    IModulePublicationService::FamilyId table = 0, rows = 0, spans = 0;
    std::vector<std::shared_ptr<org::Buffer>> out;
    org::ModuleManifest manifest;
};

class PublishingModule final : public org::IRenderGraphExtension, public org::IResourceProvider {
public:
    explicit PublishingModule(std::shared_ptr<ModuleState> state) : m_state(std::move(state)) {}
    const org::ModuleManifest* GetManifest() const override { return &m_state->manifest; }
    void GatherStructuralPasses(org::RenderGraph&, std::vector<org::ExternalPassDesc>& out) override {
        out.push_back(org::ExternalPassDesc::Copy("Pub::CopyOut", std::make_shared<CopyOutPass>(m_state->out)).PreferQueue(org::QueueKind::Graphics));
    }
    std::shared_ptr<org::Resource> ProvideResource(org::ResourceIdentifier const&) override { return nullptr; }
    std::vector<org::ResourceIdentifier> GetSupportedKeys() override { return {}; }
    std::shared_ptr<org::IResourceResolver> ProvideResolver(org::ResourceIdentifier const& key) override {
        if (key == org::ResourceIdentifier{kTable}) return m_state->publication->Resolver(m_state->table);
        if (key == org::ResourceIdentifier{kRows}) return m_state->publication->Resolver(m_state->rows);
        if (key == org::ResourceIdentifier{kSpans}) return m_state->publication->Resolver(m_state->spans);
        return nullptr;
    }
    std::vector<org::ResourceIdentifier> GetSupportedResolverKeys() override {
        return {org::ResourceIdentifier{kTable}, org::ResourceIdentifier{kRows}, org::ResourceIdentifier{kSpans}};
    }
private:
    std::shared_ptr<ModuleState> m_state;
};

uint32_t TableValue(uint64_t revision) { return 0x1000u + static_cast<uint32_t>(revision); }
uint32_t RowsValue(uint64_t revision) { return 0x2000u + static_cast<uint32_t>(revision); }
uint32_t SpansValue(uint64_t revision) { return 0x3000u + static_cast<uint32_t>(revision); }

int Run(rhi::Device device, const std::shared_ptr<org::Runtime>& runtime) {
    org::modules::DefaultModuleHost moduleHost;
    CHECK(moduleHost.GetService<IModulePublicationService>() == nullptr);
    auto& publication = moduleHost.EnablePublication({.uploads = runtime->Uploads()});
    CHECK(moduleHost.GetService<IModulePublicationService>() == &publication);

    auto state = std::make_shared<ModuleState>();
    state->publication = moduleHost.GetService<IModulePublicationService>();
    state->table = publication.RegisterFamily({.name = kTable, .elementStride = sizeof(uint32_t)});
    const auto group = publication.CreateGroup("Pub::Program");
    state->rows = publication.RegisterFamily({.name = kRows, .elementStride = sizeof(uint32_t)}, group);
    state->spans = publication.RegisterFamily({.name = kSpans, .elementStride = sizeof(uint32_t)}, group);
    for (int i = 0; i < 3; ++i) {
        state->out.push_back(org::Buffer::CreateShared(rhi::ContentLifetime::Transient, rhi::HeapType::Readback, kBytes));
        state->out.back()->SetName("publication.readback");
    }
    state->manifest.module = "Pub";
    for (const char* name : {kTable, kRows, kSpans})
        state->manifest.exports.push_back({.logical = name, .kind = org::ResourceKind::Buffer, .lifetime = org::ResourceLifetime::Published});

    // Refusals.
    const auto throws = [](auto&& call) {
        try { call(); } catch (const std::invalid_argument&) { return true; }
        return false;
    };
    CHECK(throws([&] { BufferIntent wrong = Whole(64, 1); wrong.elementCount = 65; publication.Post(state->table, std::move(wrong)); }));
    CHECK(throws([&] { publication.Post(state->rows, Whole(64, 1)); }));
    CHECK(throws([&] { publication.PostGroup(group, {{state->rows, Whole(64, 1)}}); }));
    CHECK(throws([&] { (void)publication.RegisterFamily({.name = "Pub::NoStride"}); }));

    org::GraphHost graphHost({.runtime = runtime});
    graphHost.AddExtension("test.publishing", [state] { return std::make_unique<PublishingModule>(state); });
    uint64_t frame = 0;
    std::set<uint64_t> tableRevisions;
    std::set<uint64_t> tableCapacities;
    // One frame: accept, execute, then check that every family's readback holds the version the frame accepted.
    const auto runFrame = [&]() -> int {
        publication.AcceptPublished();
        const auto table = publication.CurrentVersion(state->table);
        const auto rows = publication.CurrentVersion(state->rows);
        const auto spans = publication.CurrentVersion(state->spans);
        graphHost.ExecuteFrame(nullptr, [](org::RenderGraph&) {});
        CHECK(device.WaitIdle() == rhi::Result::Ok);
        publication.FramesCompleted(++frame);
        // Before a family's first version, frames bind its empty first buffer: nothing to compare.
        if (table.revision) {
            CHECK(Read(*state->out[0]) == TableValue(table.revision));
            tableRevisions.insert(table.revision);
            tableCapacities.insert(table.capacity);
        }
        // The group's two families are always of one post.
        CHECK(rows.revision == spans.revision);
        if (rows.revision) {
            CHECK(Read(*state->out[1]) == RowsValue(rows.revision));
            CHECK(Read(*state->out[2]) == SpansValue(spans.revision));
        }
        return 0;
    };
    // Frames until every posted version is accepted or dropped.
    const auto settle = [&]() -> int {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (publication.Pending() != 0) {
            CHECK(std::chrono::steady_clock::now() < deadline);
            if (const int line = runFrame()) return line;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return runFrame();
    };

    // The table grows every frame while frames run: 64 words, then 128, ... 768. The group posts alongside it.
    constexpr uint64_t kPosts = 12;
    for (uint64_t post = 1; post <= kPosts; ++post) {
        publication.Post(state->table, Whole(64 * post, TableValue(post)));
        publication.PostGroup(group, {{state->rows, Whole(64 + 16 * post, RowsValue(post))}, {state->spans, Whole(64, SpansValue(post))}});
        if (const int line = runFrame()) return line;
    }
    if (const int line = settle()) return line;
    const auto grown = publication.CurrentVersion(state->table);
    CHECK(grown.revision == kPosts && grown.elementCount == 64 * kPosts && grown.capacity >= 64 * kPosts);
    CHECK(publication.CurrentVersion(state->rows).revision == kPosts);
    // The frames bound several versions and several capacities: the table grew while they ran.
    CHECK(tableRevisions.size() >= 2 && tableCapacities.size() >= 2);
    std::printf("table: %zu revisions and %zu capacities bound over %llu frames\n", tableRevisions.size(), tableCapacities.size(),
        static_cast<unsigned long long>(frame));

    // Writes over the previous version: the words the pass copies take the next revision's value (the frames check it).
    BufferIntent patch;
    patch.elementCount = 64 * kPosts;
    patch.writes.push_back({0, Image(kWords, TableValue(kPosts + 1))});
    publication.Post(state->table, std::move(patch));
    if (const int line = settle()) return line;
    CHECK(publication.CurrentVersion(state->table).revision == kPosts + 1);
    CHECK(throws([&] {
        BufferIntent past;
        past.elementCount = 1;
        past.writes.push_back({0, Image(2, 1)});
        publication.Post(state->table, std::move(past));
    }));

    // A GPU-written family: no contents, a capacity from its policy.
    const auto written = publication.RegisterFamily({.name = "Pub::Counts", .elementStride = 16, .gpuWritten = true});
    CHECK(throws([&] { publication.Post(written, Whole(4, 1)); }));
    BufferIntent counts;
    counts.elementCount = 300;
    publication.Post(written, std::move(counts));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (publication.CurrentVersion(written).revision == 0) {
        CHECK(std::chrono::steady_clock::now() < deadline);
        publication.AcceptPublished();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(publication.CurrentVersion(written).capacity >= 300);

    // A GPU-modified family: contents and an unordered access view; the same image again is still a new version (a reset).
    CHECK(throws([&] { publication.RegisterFamily({.name = "Pub::Both", .elementStride = 4, .gpuWritten = true, .gpuModified = true}); }));
    const auto modified = publication.RegisterFamily({.name = "Pub::Cursor", .elementStride = 4, .gpuModified = true});
    for (int post = 1; post <= 2; ++post) {
        publication.Post(modified, Whole(1, 0));
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (publication.CurrentVersion(modified).revision != static_cast<uint64_t>(post)) {
            CHECK(std::chrono::steady_clock::now() < until);
            publication.AcceptPublished();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    return 0;
}

} // namespace

int main() {
    rhi::DeviceCreateInfo create{};
    create.framesInFlight = 2;
    rhi::DevicePtr device;
    Microsoft::WRL::ComPtr<IDXGIFactory6> factory;
    Microsoft::WRL::ComPtr<IDXGIAdapter> warp;
    CHECK(SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))));
    CHECK(SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))));
    create.backend = rhi::Backend::D3D12;
    create.nativeAdapter = warp.Get();
    CHECK(!rhi::Failed(rhi::CreateD3D12Device(create, device)) && device);
    auto runtime = org::Runtime::Create({.device = device.Get(), .backend = create.backend, .tasks = std::make_shared<org::test::TestTaskService>(2)});
    CHECK(runtime && runtime->Uploads());
    if (const int line = Run(device.Get(), runtime)) return line;
    CHECK(device.Get().WaitIdle() == rhi::Result::Ok);
    std::puts("PASS: PublicationServiceTests");
    return 0;
}
