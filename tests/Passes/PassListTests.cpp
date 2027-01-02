// Passes made from descriptions (ORGModuleServices/Passes/PassList.h).
//
// Without a device: the layout check of constants, the push word count, and what a list refuses. On WARP (D3D12), for the frame
// arena behind latches and gates: where Finish puts each pass's constants and gate entries, and what a run's prepares write.
// Last, a pass of several dispatches runs in a graph host and is read back; that part needs the shader compiler.
// Exit code 77: the last part was skipped.

#include <ORGModuleServices/Passes/PassList.h>
#include <ORGModuleServices/PipelineRegistry.h>
#include <ORGModuleServices/Programs/ComputeProgram.h>
#include <ORGModuleServices/Programs/ProgramBuild.h>
#include <ORGModuleServices/ShaderCompiler.h>

#include "OpenRenderGraph/GraphHost.h"
#include "OpenRenderGraph/Runtime.h"
#include "Render/LatchBlock.h"
#include "Render/PassBuilders.h"
#include "Render/RenderGraph/RenderGraph.h"
#include "Render/RunGate.h"
#include "RenderPasses/Base/TypedRenderGraphPass.h"
#include "Resources/Buffers/Buffer.h"
#include "Resources/PixelBuffer.h"

#include <rhi.h>
#include <directx/d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// ORG's test assertions and task service (OpenRenderGraph/tests).
#include "TestSupport.h"
#include "TestTaskService.h"

#ifndef ORG_SERVICES_TEST_SHADER_DIR
#error "ORG_SERVICES_TEST_SHADER_DIR must name ORGModuleServices/tests/Passes"
#endif

namespace {

using namespace org::services::passes;
namespace layout = org::services::constant_layout;

constexpr int kSkipped = 77;

struct Row {
    float x, y, z, w;
};
struct Packed {
    float a[1];  // no whole row: refused as an array
};
struct Rows {
    uint32_t count;
    float scale;
    uint32_t pad[2];
};
struct Scalars {
    uint32_t count;
    float scale;
    int32_t bias;
    float pad;
};
struct Nested {
    Scalars head;
    Scalars rows[2];
    float tail;
};
struct NestedOffRow {
    float head;
    Scalars rows;
};
struct WithBool {
    bool on;
};
struct Gap {
    uint32_t first;
    std::array<uint32_t, 4> second;
};

}  // namespace

template<>
inline constexpr std::size_t org::services::constant_layout::kHlslBytes<Row> = 16;

namespace {

struct CrossesRow {
    float first;
    Row second;
};
struct Whole {
    Row rows[2];
    float a, b;
};

static_assert(layout::Packed<Scalars>() && layout::Packed<Nested>() && layout::Packed<Whole>());
static_assert(!layout::Packed<Packed>() && !layout::Packed<Rows>() && !layout::Packed<CrossesRow>() && !layout::Packed<NestedOffRow>());
static_assert(!layout::Packed<WithBool>() && !layout::Packed<Gap>());
static_assert(layout::MatchCbuffer({ { 0, 4, 0 }, { 4, 8, 0 }, { 16, 8, 0 }, { 32, 16, 2 } }, 64));
static_assert(!layout::MatchCbuffer({ { 0, 12, 0 }, { 12, 8, 0 } }, 32));  // crosses a row
static_assert(!layout::MatchCbuffer({ { 0, 4, 4 } }, 16));                 // elements smaller than a row
static_assert(!layout::MatchCbuffer({ { 0, 4, 0 } }, 32));                 // a struct larger than its fields

struct Fatal : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct Harness {
    std::vector<std::function<void()>> afterSubmit;
    std::shared_ptr<PassListHost> host = std::make_shared<PassListHost>();

    Harness() {
        host->hooks.fatal = [](std::string_view area, const std::string& message) { throw Fatal(std::string(area) + ": " + message); };
        host->afterSubmit = [this](std::function<void()> done) { afterSubmit.push_back(std::move(done)); };
        host->isPublished = [](std::string_view id) { return id == "known"; };
        host->sharedWords = 3;
        host->declareShared = [](org::RenderPassBuilder&) { return std::vector<org::DeclaredViewToken>(3); };
    }
};

std::string FatalOf(auto&& body) {
    try {
        body();
    } catch (const Fatal& error) {
        return error.what();
    }
    return {};
}

std::shared_ptr<const org::services::ComputeProgram> Program(uint32_t words) {
    auto program = std::make_shared<org::services::ComputeProgram>();
    program->constantWords = words;
    return program;
}

struct Small {
    uint32_t value;
};
struct Large {
    std::array<Row, 17> rows;  // 272 bytes: more than one constant buffer view's alignment
};

int TestWords() {
    CHECK(WordCount({}) == 0);
    CHECK(WordCount({ Bind::Unused(), Bind::Latch(0), Bind::Constants(0), Bind::Table(), Bind::ConstantTable(), Bind::Step() }) == 8);
    CHECK(WordCount({ Bind::Shared(), Bind::Handle(1) }, 3) == 4);
    CHECK(WordCount({ Bind::PerStep({ Bind::Handle(1), Bind::Handle(2) }) }) == 1);
    CHECK(Bind::Handle(1) == Bind::Handle(1) && !(Bind::Handle(1) == Bind::Handle(2)));
    CHECK(!(Bind::Constants<Small>() == Bind::Constants<Large>()));
    return 0;
}

// What a list says of one pass, or nothing when it takes the pass.
std::string Refusal(auto step) {
    const Harness harness;
    PassList list(harness.host, "test");
    list.Add(std::move(step));
    if (list.Failed()) {
        // The failure is Finish's too.
        if (FatalOf([&] { list.Finish(); }) != "test: " + list.Failure()) return "Finish did not fail";
    }
    return list.Failure();
}

int TestRefusals() {
    const auto oneDispatch = [](Run<Small>& run) { run.Dispatch({ 1 }, 1); };
    CHECK(Refusal(Dispatch{ .name = "ok", .program = Program(1), .bindings = { Bind::Constants<Small>() }, .prepare = oneDispatch }).empty());
    CHECK(Refusal(Dispatch{ .name = "none" }) == "test: none: a program is missing");
    CHECK(Refusal(Dispatch{ .name = "words", .program = Program(3), .bindings = { Bind::Unused() } }) == "test: words: 1 push words, the program takes 3");
    CHECK(Refusal(Dispatch{ .name = "type", .program = Program(1), .bindings = { Bind::Constants<Large>() }, .prepare = oneDispatch }).starts_with("test: type: the constants entry is a "));
    CHECK(Refusal(Dispatch{ .name = "unread", .program = Program(1), .bindings = { Bind::Unused() }, .prepare = oneDispatch }).starts_with("test: unread: prepare gives a "));
    CHECK(Refusal(Dispatch{ .name = "ungiven", .program = Program(1), .bindings = { Bind::Constants<Small>() } }) == "test: ungiven: a constants entry, and no prepare that gives constants");
    CHECK(Refusal(Dispatch{ .name = "both", .program = Program(1), .bindings = { Bind::Constants<Small>() }, .gate = 0, .prepare = oneDispatch }).starts_with("test: both: a pass with a prepare takes no gate"));
    CHECK(Refusal(Dispatch{ .name = "gate", .program = Program(0), .gate = 2 }) == "test: gate: gate entry 2 is not one of the list's gate");
    CHECK(Refusal(Dispatch{ .name = "latch", .program = Program(2), .bindings = { Bind::Latch(0) } }) == "test: latch: a latch entry, and the list has no latch");
    CHECK(Refusal(Dispatch{ .name = "input", .program = Program(1), .bindings = { Bind::Srv({}) } }) == "test: input: an input is missing");
    CHECK(Refusal(Dispatch{ .name = "known", .program = Program(1), .bindings = { Bind::Published("known") } }).empty());
    CHECK(Refusal(Dispatch{ .name = "unknown", .program = Program(1), .bindings = { Bind::Published("other") } }) == "test: unknown: other is not published");
    CHECK(Refusal(Dispatch{ .name = "table", .program = Program(2), .bindings = { Bind::Table() } }).starts_with("test: table: 1 table entries"));
    CHECK(Refusal(Dispatch{ .name = "steps", .program = Program(1), .bindings = { Bind::PerStep({ Bind::Handle(1) }) }, .steps = 2, .prepare = [](Run<>&) {} }) == "test: steps: an entry for 1 steps, the pass has 2");
    CHECK(Refusal(Dispatch{ .name = "ungated", .program = Program(0), .steps = 2 }) == "test: ungated: 2 dispatches need as many gate entries");
    CHECK(Refusal(Copy{ .name = "copy" }) == "test: copy: the copy's textures or size are missing");
    CHECK(Refusal(Clear{ .name = "clear" }) == "test: clear: the texture to clear is missing");
    CHECK(Refusal(Draw{ .name = "draw" }) == "test: draw: a program or target is missing");
    // A Custom that is kept, or takes a size, says so in one way only.
    const auto declare = [](org::RenderPassBuilder&) { return 0; };
    const auto withData = [](RecordRun<Small>& run) { run.Record({ 1 }); };
    const auto recordData = [](int, const Small&, org::RecordingContext&) {};
    const auto recordSize = [](int, const Small&, const PassResource::Size&, org::RecordingContext&) {};
    CHECK(Refusal(Custom{ .name = "data", .declare = declare, .prepare = withData, .record = recordData }).empty());
    CHECK(Refusal(Custom{ .name = "kept", .declare = declare, .prepare = withData, .record = recordData, .kept = true }).starts_with("test: kept: a kept pass takes no data"));
    CHECK(Refusal(Custom{ .name = "size", .declare = declare, .prepare = withData, .record = recordSize }).starts_with("test: size: record takes a size"));
    // The first reason stays.
    const Harness harness;
    PassList list(harness.host, "test");
    list.Fail("first");
    list.Fail("second");
    CHECK(list.Failure() == "test: first");
    // Take is for a list whose values the host writes itself.
    PassList prepared(harness.host, "taken");
    prepared.Add(Dispatch{ .name = "a", .program = Program(1), .bindings = { Bind::Constants<Small>() }, .prepare = oneDispatch });
    CHECK(FatalOf([&] { prepared.Take(); }) == "taken: a pass has a prepare, so the list needs Finish");
    PassList fixed(harness.host, "fixed", 10);
    fixed.Add(Dispatch{ .name = "a", .program = Program(0) });
    fixed.Add("own", PassKind::Copy, [] { return std::shared_ptr<org::RenderPass>(); }, true);
    const auto taken = fixed.Take();
    CHECK(taken.size() == 2 && taken[0].name == "fixed.a" && taken[0].order == 10 && taken[0].kind == PassKind::Compute && !taken[0].atExecution);
    CHECK(taken[1].name == "fixed.own" && taken[1].order == 11 && taken[1].kind == PassKind::Copy && taken[1].atExecution);
    return 0;
}

// The words one run holds in the latch and the gate that a finished list made.
struct RunWords {
    std::vector<uint32_t> latch, gate;

    uint32_t Latch(uint32_t byte) const { return byte / 4 < latch.size() ? latch[byte / 4] : 0; }
    std::array<uint32_t, 4> Entry(uint32_t entry) const {
        std::array<uint32_t, 4> words{};
        for (uint32_t i = 0; i < 4 && entry * 4 + i < gate.size(); ++i) words[i] = gate[entry * 4 + i];
        return words;
    }
};

RunWords WordsOf(const std::string& prefix, const org::RunRef& run) {
    RunWords words;
    const bool visited = org::LatchBlock::TryVisitRun(run, [&](const org::LatchBlock& block, std::span<const std::byte> bytes) {
        const bool latch = block.Name() == prefix + ".prepared";
        if (!latch && block.Name() != prefix + ".prepared.gate") return;
        auto& target = latch ? words.latch : words.gate;
        target.resize(bytes.size() / 4);
        std::memcpy(target.data(), bytes.data(), target.size() * 4);
    });
    ENSURE(visited);
    return words;
}

// A stable run that only this test uses, cleared as a host clears one before each run.
struct TestRun {
    org::RunRef run = org::RunRef::Unleased(3000);
    org::LatchBlock::WriteScope window{ run.lease };

    void Begin() const {
        org::LatchBlock::ZeroStableRun(run.lease);
        org::RunGate::ClearOpenAll(run);
    }
};

using Entry = std::array<uint32_t, 4>;

int TestNumbering() {
    Harness harness;
    int made = 0, submitted = 0;
    bool work = true, many = false;
    PassList list(harness.host, "numbering");
    const auto shared = list.EachRun([&]() -> std::optional<uint32_t> {
        ++made;
        return work ? std::optional(7u) : std::nullopt;
    });
    // Latch entries are aligned to a row, constant buffers to a view.
    list.Add(Dispatch{ .name = "latch", .program = Program(2), .bindings = { Bind::Latch<Small>() }, .prepare = [shared](Run<Small>& run) { run.Dispatch({ *shared }, { 4, 5, 6 }); } });
    list.Add(Dispatch{ .name = "fixed", .program = Program(0), .groups = { 2, 3, 1 } });
    list.Add(Dispatch{ .name = "steps", .program = Program(1), .bindings = { Bind::Constants<Large>() }, .steps = 3, .prepare = [&many](Run<Large>& run) {
                          Large values{};
                          for (uint32_t i = 0; i < (many ? 4u : 2u); ++i) {
                              values.rows[16].w = static_cast<float>(i + 1);
                              run.Dispatch(values, { i + 1, 1 });
                          }
                      } });
    list.Add(Dispatch{ .name = "last", .program = Program(2), .bindings = { Bind::Latch<Small>() }, .prepare = [&submitted](Run<Small>& run) {
                          run.Dispatch({ 9 }, 1);
                          run.AfterSubmit([&submitted] { ++submitted; });
                      } });
    CHECK(list.NeedsPrepare() && !list.ReadsShared());
    const auto finished = list.Finish();
    CHECK(finished.passes.size() == 4 && finished.prepare && finished.resources.empty());
    CHECK(finished.passes[2].name == "numbering.steps" && finished.passes[3].order == 3);

    const TestRun test;
    test.Begin();
    finished.prepare(test.run);
    CHECK(made == 1 && submitted == 0 && harness.afterSubmit.size() == 1);
    harness.afterSubmit.front()();
    CHECK(submitted == 1);
    // latch at 0; steps from 256, 512 bytes each; last after its three.
    constexpr uint32_t kSteps = 256, kStride = 512, kLast = kSteps + 3 * kStride;
    const auto words = WordsOf("numbering", test.run);
    CHECK(words.Latch(0) == 7);
    const auto asFloat = [](uint32_t bits) { return std::bit_cast<float>(bits); };
    CHECK(asFloat(words.Latch(kSteps + 268)) == 1.0f && asFloat(words.Latch(kSteps + kStride + 268)) == 2.0f && words.Latch(kSteps + 2 * kStride + 268) == 0);
    CHECK(words.Latch(kLast) == 9);
    // One entry per dispatch a pass has room for.
    CHECK((words.Entry(0) == Entry{ 4, 5, 6, 0 }) && (words.Entry(1) == Entry{ 2, 3, 1, 0 }));
    CHECK((words.Entry(2) == Entry{ 1, 1, 1, 0 }) && (words.Entry(3) == Entry{ 2, 1, 1, 0 }) && (words.Entry(4) == Entry{}));
    CHECK((words.Entry(5) == Entry{ 1, 1, 1, 0 }));

    // Without the shared value no pass has work.
    work = false;
    test.Begin();
    finished.prepare(test.run);
    CHECK(made == 2 && harness.afterSubmit.size() == 1);
    const auto idle = WordsOf("numbering", test.run);
    for (uint32_t entry = 0; entry < 6; ++entry) CHECK(idle.Entry(entry) == Entry{});

    // More dispatches than the pass has steps.
    work = many = true;
    test.Begin();
    CHECK(FatalOf([&] { finished.prepare(test.run); }) == "numbering.steps: prepare asked for more work than the pass has room for (3, Dispatch::steps)");
    test.Begin();
    return 0;
}

// Passes the host feeds itself beside passes with a prepare: each has its own latch and gate.
int TestBothForms() {
    const Harness harness;
    const std::shared_ptr<const org::LatchBlock> latch = org::LatchBlock::Create("both.host", 512);
    const std::shared_ptr<const org::RunGate> gate = org::RunGate::Create("both.host.gate", 3);
    PassList list(harness.host, "both", 0, latch, gate);
    list.Add(Dispatch{ .name = "own", .program = Program(1), .bindings = { Bind::Constants(256) }, .gate = 1, .steps = 2 });
    CHECK(!list.NeedsPrepare());
    list.Add(Dispatch{ .name = "prepared", .program = Program(1), .bindings = { Bind::Constants<Small>() }, .prepare = [](Run<Small>& run) { run.Dispatch({ 5 }, 8); } });
    CHECK(!list.Failed());
    const auto finished = list.Finish();
    const TestRun test;
    test.Begin();
    finished.prepare(test.run);
    const auto words = WordsOf("both", test.run);
    CHECK(words.Latch(0) == 5 && (words.Entry(0) == Entry{ 8, 1, 1, 0 }));
    for (uint32_t entry = 0; entry < 3; ++entry) CHECK(!gate->IsOpen(test.run, entry));

    const auto refuse = [&](Dispatch step) {
        PassList refused(harness.host, "refused", 0, latch, gate);
        refused.Add(std::move(step));
        return refused.Failure();
    };
    CHECK(refuse({ .name = "past", .program = Program(2), .bindings = { Bind::Latch(512) } }) == "refused: past: byte 512 is past the latch's end");
    CHECK(refuse({ .name = "off", .program = Program(1), .bindings = { Bind::Constants(16) } }) == "refused: off: a constant buffer cannot start at byte 16 of the latch");
    CHECK(refuse({ .name = "entries", .program = Program(0), .gate = 2, .steps = 2 }) == "refused: entries: 2 dispatches need as many gate entries");
    test.Begin();
    return 0;
}

// A Custom's entry opens with its data, or without any.
int TestCustom() {
    const Harness harness;
    bool work = true;
    PassList list(harness.host, "custom");
    list.Add(Custom{ .name = "data", .declare = [](org::RenderPassBuilder&) { return 0; }, .prepare = [&work](RecordRun<Small>& run) { if (work) run.Record({ 3 }); },
        .record = [](int, const Small&, org::RecordingContext&) {} });
    list.Add(Custom{ .name = "plain", .kind = PassKind::Render, .declare = [](org::RenderPassBuilder&) { return 0; }, .prepare = [](RecordRun<>& run) { run.Record(); },
        .record = [](int, org::RecordingContext&) {}, .kept = true });
    const auto finished = list.Finish();
    CHECK(finished.passes.size() == 2 && finished.passes[0].atExecution && finished.passes[1].atExecution && finished.passes[1].kind == PassKind::Render);
    CHECK(finished.passes[0].make() && finished.passes[1].make());
    const TestRun test;
    test.Begin();
    finished.prepare(test.run);
    auto words = WordsOf("custom", test.run);
    CHECK(words.Entry(0)[0] == 1 && words.Entry(1)[0] == 1);
    work = false;
    test.Begin();
    finished.prepare(test.run);
    words = WordsOf("custom", test.run);
    CHECK(words.Entry(0)[0] == 0 && words.Entry(1)[0] == 1);
    test.Begin();
    return 0;
}

struct ReadbackBindings {
    org::ResourceBindingToken texture, buffer;
};
struct ReadbackFrame {
    rhi::CopyableFootprint footprint{};
};

class ReadbackPass final : public org::TypedRenderGraphPass<ReadbackPass, ReadbackFrame, ReadbackBindings> {
public:
    ReadbackPass(std::shared_ptr<org::Resource> texture, std::shared_ptr<org::Resource> buffer, const rhi::CopyableFootprint& footprint)
        : m_texture(std::move(texture)), m_buffer(std::move(buffer)), m_footprint(footprint) {}
    ReadbackBindings Declare(org::PassBuilder& builder) {
        builder.PreferQueue(org::QueueKind::Graphics);
        return { builder.CopySource(m_texture), builder.CopyDestination(m_buffer) };
    }
    ReadbackFrame Prepare(const ReadbackBindings&, const org::PassPrepareContext&) const { return { m_footprint }; }
    static void Record(const ReadbackBindings& bindings, const ReadbackFrame& frame, org::PassRecordContext& recording) {
        rhi::BufferTextureCopyFootprint copy{};
        copy.texture = recording.Resolve(bindings.texture).GetHandle();
        copy.buffer = recording.Resolve(bindings.buffer).GetHandle();
        copy.footprint = frame.footprint;
        recording.Commands().CopyTextureToBuffer(copy);
    }

private:
    std::shared_ptr<org::Resource> m_texture, m_buffer;
    rhi::CopyableFootprint m_footprint{};
};

class ListExtension final : public org::RenderGraph::IRenderGraphExtension {
public:
    ListExtension(const std::vector<ListedPass>& listed, std::shared_ptr<org::RenderPass> readback) : m_listed(listed), m_readback(std::move(readback)) {}
    void GatherStructuralPasses(org::RenderGraph&, std::vector<org::RenderGraph::ExternalPassDesc>& out) override {
        for (const auto& pass : m_listed) out.push_back(org::RenderGraph::ExternalPassDesc::Compute(pass.name, pass.make()));
        out.push_back(org::RenderGraph::ExternalPassDesc::Copy("readback", m_readback).PreferQueue(org::QueueKind::Graphics));
    }

private:
    const std::vector<ListedPass>& m_listed;
    std::shared_ptr<org::RenderPass> m_readback;
};

struct Pair {
    uint32_t first, second;
};

// Three frames of a pass of up to three dispatches. A frame's prepare decides how many there are and what they are given.
[[maybe_unused]] int TestFrames(rhi::Device device, const std::shared_ptr<org::Runtime>& runtime, const std::shared_ptr<const org::services::ComputeProgram>& program) {
    constexpr uint32_t kSteps = 3;
    org::TextureDescription description{};
    description.contentLifetime = rhi::ContentLifetime::Persistent;
    description.format = description.uavFormat = rhi::Format::R32G32B32A32_UInt;
    description.channels = 4;
    description.hasUAV = true;
    description.imageDimensions.push_back({ .width = kSteps, .height = 1 });
    auto output = org::PixelBuffer::CreateShared(description);
    output->SetName("PassListTests output");
    rhi::CopyableFootprint footprint{};
    rhi::FootprintRangeDesc range{};
    range.texture = output->GetAPIResource().GetHandle();
    const uint64_t bytes = device.GetCopyableFootprints(range, &footprint, 1).totalBytes;
    auto readback = org::Buffer::CreateShared(rhi::ContentLifetime::Transient, rhi::HeapType::Readback, bytes);

    const Harness harness;
    uint32_t dispatches = 0, base = 0;
    PassList list(harness.host, "frames");
    list.Add(Dispatch{ .name = "steps",
        .program = program,
        .bindings = { Bind::Uav(output), Bind::Constants<Pair>(), Bind::Latch<Pair>(), Bind::Step(), Bind::PerStep({ Bind::Handle(70), Bind::Handle(71), Bind::Handle(72) }) },
        .steps = kSteps,
        .prepare = [&](Run<Pair>& run) {
            for (uint32_t i = 0; i < dispatches; ++i) run.Dispatch({ base + i, base * 2 + i }, 1);
        } });
    const auto finished = list.Finish();

    org::GraphHost host({ .runtime = runtime });
    host.AddExtension("test.frames", [&] { return std::make_unique<ListExtension>(finished.passes, std::make_shared<ReadbackPass>(output, readback, footprint)); });
    std::array<Entry, kSteps> expected{};
    const auto frame = [&](uint32_t count, uint32_t value) {
        dispatches = count;
        base = value;
        for (uint32_t i = 0; i < count; ++i) expected[i] = { value + i, value * 2 + i, i, 70 + i };
        host.ExecuteFrame(nullptr, [&](org::RenderGraph&) { finished.prepare(host.CurrentRun()); });
        ENSURE(device.WaitIdle() == rhi::Result::Ok);
        std::array<Entry, kSteps> read{};
        void* mapped = nullptr;
        readback->GetAPIResource().Map(&mapped, 0, bytes);
        ENSURE(mapped);
        std::memcpy(read.data(), static_cast<const std::byte*>(mapped) + footprint.offset, sizeof(read));
        readback->GetAPIResource().Unmap(0, 0);
        return read;
    };
    // The first frame writes every texel, the next two only what they dispatch.
    CHECK(frame(3, 100) == expected);
    CHECK(frame(2, 200) == expected);
    CHECK(frame(0, 300) == expected);
    CHECK(frame(1, 400) == expected);
    return 0;
}

int RunTests() {
    if (const int line = TestWords()) return line;
    if (const int line = TestRefusals()) return line;

    Microsoft::WRL::ComPtr<IDXGIFactory6> factory;
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    CHECK(SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))));
    CHECK(SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))));
    rhi::DeviceCreateInfo create{};
    create.framesInFlight = 2;
    create.backend = rhi::Backend::D3D12;
    create.nativeAdapter = adapter.Get();
    rhi::DevicePtr device;
    CHECK(!rhi::Failed(rhi::CreateD3D12Device(create, device)) && device);
    auto runtime = org::Runtime::Create({ .device = device.Get(), .backend = create.backend, .tasks = std::make_shared<org::test::TestTaskService>(2) });
    CHECK(runtime);
    if (const int line = TestNumbering()) return line;
    if (const int line = TestBothForms()) return line;
    if (const int line = TestCustom()) return line;

    ShaderFeatureInfo shaders{};
    if (device->QueryFeatureInfo(&shaders.header) != rhi::Result::Ok || shaders.maxShaderModel < ShaderModel::SM_6_6) {
        std::puts("SKIP: the device lacks shader model 6.6");
        return kSkipped;
    }
#if !defined(ORG_MODULE_SERVICES_HAS_DXC)
    std::puts("SKIP: built without the module's shader compiler");
    return kSkipped;
#else
    org::services::ShaderCompiler compiler({}, {});
    if (!compiler.Available()) {
        std::puts("SKIP: no shader compiler");
        return kSkipped;
    }
    org::services::PipelineRegistry registry;
    compiler.Configure([](org::services::ServiceTask task) { task(); return true; });
    registry.Configure([](org::services::ServiceTask task) { task(); return true; });
    org::services::ProgramEnvironment environment;
    environment.shaderRoot = ORG_SERVICES_TEST_SHADER_DIR;
    environment.backend = [] { return rhi::Backend::D3D12; };
    environment.compiler = [&compiler] { return &compiler; };
    environment.registry = [&registry] { return &registry; };
    environment.log = [](org::services::ProgramLogLevel, std::string_view message) {
        std::fprintf(stderr, "%.*s\n", static_cast<int>(message.size()), message.data());
    };
    org::services::SetProgramEnvironment(std::move(environment));
    int result = 0;
    {
        const auto program = org::services::ComputeProgram::Load(device.Get(), { .source = "PassListTests.hlsl", .constantWords = 6, .commonDefines = false });
        if (program)
            result = TestFrames(device.Get(), runtime, program);
        else {
            ORG_TEST_REPORT("the test shader did not build");
            result = 1;
        }
    }
    org::services::SetProgramEnvironment({});
    runtime.reset();
    if (result == 0) std::puts("PASS: PassListTests");
    return result;
#endif
}

}  // namespace

int main() {
    try {
        return RunTests();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL: %s\n", error.what());
        return 1;
    }
}
