#pragma once

// Passes made from plain descriptions, so that a host's feature lists its steps instead of writing pass classes:
//
//     PassList list(host, "blur");
//     list.Add(Dispatch{ .name = "horizontal",
//         .program = program,
//         .bindings = { Bind::Srv(input), Bind::Uav(output), Bind::Constants<BlurConstants>() },  // in the order of the shader's push block
//         .prepare = [](Run<BlurConstants>& run) { run.Dispatch({ .radius = Radius() }, Groups(240, 135)); } });
//     auto finished = list.Finish();
//
// The host adds finished.passes to its graph, registers finished.resources with it, and calls finished.prepare before each
// submission. A pass's commands are recorded once and submitted again. What its prepare gives reaches them through a latch and a
// run gate that the list owns. A host can own these itself instead, with Bind::Latch(offset) and the gate fields, and then writes
// them for each run. One list may mix both, one form per pass.
//
// It fails through its host's hooks, so it is in ORGModuleServices::Host.
//
// Use DispatchPass.h instead for a dispatch whose kernel, constants or group counts come from the graph's preparation.

#include <ORGModuleServices/Host/HostHooks.h>
#include <ORGModuleServices/Passes/PassResource.h>
#include <ORGModuleServices/Passes/PassRuns.h>
#include <ORGModuleServices/Programs/RasterProgram.h>

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <typeinfo>
#include <utility>
#include <vector>

namespace org {
class LatchBlock;
class RecordingContext;
class RenderPass;
class RenderPassBuilder;
class RunGate;
struct DeclaredViewToken;
struct RunRef;
}

namespace org::services {
struct ComputeProgram;
}

namespace org::services::passes {

// Every mip of the texture: its default view.
inline constexpr uint32_t kAllMips = UINT32_MAX;

// One entry of a pass's push block, in the shader's order. Made with the functions below.
struct Bind {
    enum class Kind : uint8_t { Srv, Uav, Published, Handle, Latch, Constants, Shared, Table, ConstantTable, Step, ConstantBuffer, PerStep };

    Kind kind = Kind::Handle;
    PassResource resource;
    uint32_t value = 0;       // Handle: the descriptor index; Latch and Constants: the region's offset
    uint32_t mip = kAllMips;  // Srv and Uav: the one mip of the view
    std::string id;           // Published
    // Srv and Published: SRVViewType; Uav: UAVViewType. UINT32_MAX for the default view.
    uint32_t variant = UINT32_MAX;
    uint32_t stride = 0;                        // Latch and Constants: added to the offset for each of Dispatch::steps
    std::vector<Bind> perStep;                  // PerStep: the entry of each step
    const std::type_info* constants = nullptr;  // Latch and Constants: the pass's own, whose offset PassList::Finish sets

    bool operator==(const Bind&) const = default;

    static Bind Srv(PassResource resource, uint32_t mip = kAllMips) { return Of(Kind::Srv, std::move(resource), mip); }
    // The whole-array view, for a shader that declares Texture2DArray.
    static Bind SrvArray(PassResource texture, uint32_t mip = kAllMips);
    static Bind Uav(PassResource resource, uint32_t mip = kAllMips) { return Of(Kind::Uav, std::move(resource), mip); }
    // The whole-array view of an array or cube, for a shader that declares RWTexture2DArray.
    static Bind UavArray(PassResource texture, uint32_t mip = kAllMips);
    // For a shader that declares TextureCube.
    static Bind SrvCube(PassResource texture);
    // Another feature's resource, by the id its graph registers it under. The graph orders the read after its producer.
    static Bind Published(std::string_view id, uint32_t variant = UINT32_MAX) {
        Bind bind{ Kind::Published };
        bind.id = id;
        bind.variant = variant;
        return bind;
    }
    // Each recording reads the version bound for it.
    static Bind SrvBuffer(std::shared_ptr<VersionedBuffer> buffer) { return Of(Kind::Srv, std::move(buffer), kAllMips); }
    // A whole buffer, for a constant buffer's index.
    static Bind ConstantBuffer(std::shared_ptr<Resource> buffer) { return Of(Kind::ConstantBuffer, std::move(buffer), kAllMips); }
    static Bind Handle(uint32_t index) { return At(Kind::Handle, index, 0); }
    static Bind Unused() { return Handle(0); }
    // Two words: the index of the latch's buffer, and where the run's values start in it.
    static Bind Latch(uint32_t offset, uint32_t stride = 0) { return At(Kind::Latch, offset, stride); }
    // One word: a constant buffer at offset (as stride, a multiple of 256) of the latch. Reads cost less than a Latch entry's.
    static Bind Constants(uint32_t offset, uint32_t stride = 0) { return At(Kind::Constants, offset, stride); }
    // The constants that the pass's prepare gives with each dispatch or draw, as a constant buffer.
    template<class T>
    static Bind Constants() { return Own(Kind::Constants, typeid(T)); }
    // The same, as a Latch entry.
    template<class T>
    static Bind Latch() { return Own(Kind::Latch, typeid(T)); }
    // The host's shared constant buffers (PassListHost::declareShared).
    static Bind Shared() { return { Kind::Shared }; }
    // The pass's handle table (Dispatch::table), as a Latch entry.
    static Bind Table() { return { Kind::Table }; }
    // The same as a constant buffer. Faster for many full-screen passes on NVIDIA with D3D12, but not for all: measure.
    static Bind ConstantTable() { return { Kind::ConstantTable }; }
    // The dispatch's number among Dispatch::steps.
    static Bind Step() { return { Kind::Step }; }
    // One Srv, Uav or Handle for each of Dispatch::steps, such as the views of a texture's mips.
    static Bind PerStep(std::vector<Bind> steps) {
        Bind bind{ Kind::PerStep };
        bind.perStep = std::move(steps);
        return bind;
    }

private:
    static Bind Of(Kind kind, PassResource resource, uint32_t mip) { return { .kind = kind, .resource = std::move(resource), .mip = mip }; }
    static Bind At(Kind kind, uint32_t value, uint32_t stride) { return { .kind = kind, .value = value, .stride = stride }; }
    static Bind Own(Kind kind, const std::type_info& type) { return { .kind = kind, .constants = &type }; }
};

// A fullscreen raster pass into one target or mip, or into the depth alone when no target is given.
struct Draw {
    std::string name;  // the pass is "<prefix>.<name>"
    std::shared_ptr<const RasterProgram> program;
    std::vector<Bind> bindings;
    PassResource target;
    uint32_t mip = kAllMips;
    std::optional<uint32_t> slice;  // the one slice of an array target (its first mip)
    // SV_Target1 and up: whole textures, with the same load op.
    std::vector<PassResource> extraTargets;
    // The render area. With width and height 0, the whole target, mip or depth of the version each preparation binds.
    RasterProgram::Viewport viewport;
    rhi::LoadOp load = rhi::LoadOp::Load;
    std::array<float, 4> clear{};  // with LoadOp::Clear
    std::optional<uint32_t> gate;  // the draw happens only in runs that opened this entry of the list's run gate
    // Gated apart from the passes that read what it writes, so its writes are not guaranteed in a run (MayNotWrite). The alias
    // planners then keep a resource it writes first out of shared memory. Leave it off when the readers are gated with it.
    bool mayNotWrite = false;
    // Stored after the draw. Read-only unless the program's depth state writes depth or stencil.
    PassResource depth;
    bool depthReadOnly = true;
    rhi::LoadOp depthLoad = rhi::LoadOp::Load;
    bool clearStencil = false;      // with a depthLoad of Clear
    uint32_t stencilReference = 0;  // for the stencil test and REPLACE
    // The four indirect words, in a buffer a GPU pass wrote. The gate can't close such a draw, since a kept recording draws again
    // with the counts it finds. So write zero counts in a run without it.
    std::shared_ptr<Resource> arguments;
    uint32_t argumentsOffset = 0;
    // Read through the Bind::Table entry of bindings (see Dispatch::table).
    std::vector<Bind> table;
    // Another count than the fullscreen triangle's is for a draw with no gate and no arguments.
    uint32_t vertexCount = 3;
    std::optional<std::array<float, 4>> blendFactor;  // for a blend state that reads it
    // In place of gate. Without either, a finished list draws in every run it is prepared for. A load of Clear, or a depthLoad of
    // Clear, clears in every run all the same.
    Prepare<DrawRun> prepare{};
};

struct Dispatch {
    std::string name;
    std::shared_ptr<const ComputeProgram> program;
    std::vector<Bind> bindings;
    std::array<uint32_t, 3> groups{ 1, 1, 1 };
    std::optional<uint32_t> gate;  // the list's run gate entry, whose counts replace groups
    // The group counts, in a buffer a GPU pass wrote. As for Draw::arguments, write zeros in a run without the dispatch.
    std::shared_ptr<Resource> arguments;
    uint32_t argumentsOffset = 0;
    // The dispatches of the pass, numbered in Bind::Step: consecutive gate entries, or the most that prepare makes. There is no
    // barrier between them, so none may read or write what another writes.
    uint32_t steps = 1;
    bool mayNotWrite = false;  // as Draw::mayNotWrite
    // For a shader that reads more resources than the push block holds: one uint per entry, in the order of the shader's table
    // struct. Srv, Uav and Published entries hold their views' indices, Handle entries their value. The pass writes the table
    // when it is recorded. The bindings pass it as Bind::Table.
    std::vector<Bind> table;
    // In place of groups or gate. Without it and without a gate, a finished list dispatches groups in every run it is prepared for.
    Prepare<Run> prepare{};
};

// Copies a texture's first mips into another of the same size and format. A copy with a gate or a prepare is recorded at
// execution. One without copies in every run of its graph, prepared for or not.
struct Copy {
    std::string name;
    PassResource source, target;
    uint32_t width = 0, height = 0;  // both 0: the smaller of the two versions each preparation binds
    std::optional<uint32_t> gate;
    // The gate entry that leaves the copy out, for one that runs unless its run says otherwise.
    std::optional<uint32_t> skipGate;
    bool mayNotWrite = false;
    uint32_t depth = 1;                       // 0, with width and height 0: all of a volume, whose two versions then have one size
    uint32_t slices = 1;                      // of an array or cube, each copied in turn
    uint32_t mips = 1;                        // from the first, whose size is width and height
    std::function<void(CopyRun&)> prepare{};  // in place of gate
};

// Clears a whole texture through its UAV. As a Copy, it is recorded at execution with a gate or a prepare.
struct Clear {
    std::string name;
    PassResource target;
    std::array<float, 4> value{};
    std::optional<std::array<uint32_t, 4>> uintValue;  // for integer formats, in place of value
    std::optional<uint32_t> gate;
    std::function<void(ClearRun&)> prepare{};  // in place of gate
};

// Work the other kinds don't cover, from three functions:
//
//     .declare = [texture](PassBuilder& pass) { return pass.UnorderedAccess(texture).View(); },
//     .prepare = [](RecordRun<Data>& run) { if (HasWork()) run.Record(Data{ ... }); },
//     .record = [](const DeclaredViewToken& view, const Data& data, PassRecordContext& recording) { ... },
//
// declare names every access and returns what record needs of it. prepare decides about the run. record makes the commands from
// its arguments and from captures that never change, since it runs on a worker; with RecordRun<> it takes no data. The pass is
// recorded at execution, in each run whose prepare asks for it.
//
// A record that opens a render pass on textures that can be resized takes their size too, after the data, as a
// const PassResource::Size&. sized names them.
template<class Declare, class Prepare, class Record>
struct Custom {
    std::string name;
    PassKind kind = PassKind::Compute;
    Declare declare;
    Prepare prepare;
    Record record;
    // Later runs submit the same commands again, so record may not depend on the run at all. Not for a pass with data.
    bool kept = false;
    // Of one size, else it is fatal. record gets the size of the versions it is recorded with.
    std::vector<PassResource> sized{};
};

namespace detail {

// A Custom without its types.
struct CustomPass {
    std::string name;
    PassKind kind = PassKind::Compute;
    std::function<std::shared_ptr<const void>(RenderPassBuilder&)> declare;
    PrepareFunction prepare;
    std::function<void(const void* bindings, const void* data, const PassResource::Size&, RecordingContext&)> record;
    bool hasData = false;
    bool kept = false;
    std::vector<PassResource> sized;
};

template<class T>
inline constexpr bool kIsOptional = false;
template<class T>
inline constexpr bool kIsOptional<std::optional<T>> = true;

struct Prepared;

}  // namespace detail

// Draws a depth texture into another of its format. program is asked for when a graph is built. Empty: a transfer copy instead.
struct DepthCopyProgram {
    std::function<std::shared_ptr<const RasterProgram>()> program;
    bool stencil = false;  // the pixel stage writes stencil too, from a second push word
};

// What a list needs of its host. It lives as long as the passes.
struct PassListHost {
    // fatal: a list that is wrong, and a run that breaks a rule.
    host::HostHooks hooks;
    // While a run's values are written: done runs once that run is submitted, and never when it is dropped.
    std::function<void(std::function<void()> done)> afterSubmit;
    // Whether every graph registers id, for Bind::Published.
    std::function<bool(std::string_view id)> isPublished;
    // Bind::Shared: sharedWords constant buffer views, declared with the pass and pushed in their order.
    uint32_t sharedWords = 0;
    std::function<std::vector<DeclaredViewToken>(RenderPassBuilder&)> declareShared;
    // For a Copy of one mip and slice. Optional. A draw keeps the depth layouts. A transfer copy leaves them, and AMD's driver then
    // decompresses and recompresses the image.
    std::function<DepthCopyProgram(const PassResource& source, const PassResource& target)> depthCopy;
};

// A pass for the host's graph. Passes that touch the same resource keep the order of their numbers.
struct ListedPass {
    std::string name;  // "<prefix>.<step>"
    int32_t order = 0;
    PassKind kind = PassKind::Compute;
    std::function<std::shared_ptr<RenderPass>()> make;  // for each graph build
    bool atExecution = false;                           // ExternalPassDesc::RecordAtExecution
};

// Collects passes, with rising order numbers. A step that cannot be made fails the list and is left out.
class PassList {
public:
    // latch and gate are for passes whose values the host writes itself.
    PassList(std::shared_ptr<const PassListHost> host, std::string prefix, int32_t orderBase = 0, std::shared_ptr<const LatchBlock> latch = {},
        std::shared_ptr<const RunGate> gate = {});
    ~PassList();
    PassList(const PassList&) = delete;
    PassList& operator=(const PassList&) = delete;

    void Add(Draw draw);
    void Add(Dispatch dispatch);
    void Add(Copy copy);
    void Add(Clear clear);
    template<class Declare, class Prepare, class Record>
    void Add(Custom<Declare, Prepare, Record> pass);
    // A pass of the host's own. atExecution records it after the run's values are written.
    void Add(std::string_view name, PassKind kind, std::function<std::shared_ptr<RenderPass>()> make, bool atExecution = false);

    // A value that several prepares of the list share. make runs once per run, before the first prepare. If it returns an empty
    // optional, no pass of this list has work in that run.
    template<class Make>
    auto EachRun(Make make);

    struct Finished {
        std::vector<ListedPass> passes;
        // What the passes name, to register with each graph under PassResource::Name. The same one may be there more than once. What
        // only a Custom declares is not.
        std::vector<PassResource> resources;
        // Runs the prepares, in the order of the passes, and writes the run's values. While the run may be written (LatchBlock), once
        // per run: a run it is not called for does no work. Empty when no pass needs it.
        std::function<void(const RunRef&)> prepare;
    };
    // Call it last. A failed list is fatal.
    Finished Finish();

    // The passes of a list without a prepare, whose values the host writes itself; with one it is fatal. A Dispatch or Draw with no
    // gate then works in every run.
    std::vector<ListedPass> Take();

    // Keeps the first reason.
    void Fail(std::string_view reason);
    bool Failed() const { return !m_failure.empty(); }
    const std::string& Failure() const { return m_failure; }

    const std::string& Prefix() const { return m_prefix; }
    // Whether Finish gives a prepare.
    bool NeedsPrepare() const;
    // Whether a pass has a Bind::Shared.
    bool ReadsShared() const { return m_readsShared; }

private:
    bool Check(std::string_view name, const std::vector<Bind>& bindings, uint32_t programWords, std::optional<uint32_t> gate,
        const std::vector<Bind>& table, uint32_t steps, const std::type_info* constants);
    bool HasEntry(std::string_view name, std::optional<uint32_t> entry);
    void AddCustom(detail::CustomPass pass);
    void AddEachRun(std::function<bool()> make);
    void Name(const PassResource& resource);
    void Name(const std::vector<Bind>& bindings);
    void Push(std::string_view step, PassKind kind, std::function<std::shared_ptr<RenderPass>()> make, bool atExecution = false);

    std::shared_ptr<const PassListHost> m_host;
    std::string m_prefix;
    int32_t m_orderBase = 0;
    std::shared_ptr<const LatchBlock> m_latch;
    std::shared_ptr<const RunGate> m_gate;
    std::vector<ListedPass> m_passes;
    std::string m_failure;
    bool m_readsShared = false;
    std::unique_ptr<detail::Prepared> m_prepared;  // what Finish makes the latch, the gate and the prepare from
};

template<class Declare, class Prepare, class Record>
void PassList::Add(Custom<Declare, Prepare, Record> custom) {
    static_assert(std::is_invocable_v<Declare&, RenderPassBuilder&>, "declare takes a PassBuilder&");
    static_assert(detail::TakesRun<Prepare, RecordRun>, "prepare takes a RecordRun<Data>&, or a RecordRun<>&");
    using Bindings = std::invoke_result_t<Declare&, RenderPassBuilder&>;
    using Data = detail::RunType<RecordRun, Prepare>;
    using Size = PassResource::Size;
    constexpr bool hasData = !std::is_same_v<Data, NoConstants>;
    constexpr bool takesSize = hasData ? std::is_invocable_v<const Record&, const Bindings&, const Data&, const Size&, RecordingContext&> :
                                         std::is_invocable_v<const Record&, const Bindings&, const Size&, RecordingContext&>;
    if constexpr (hasData)
        static_assert(takesSize || std::is_invocable_v<const Record&, const Bindings&, const Data&, RecordingContext&>,
            "record takes what declare returned, the data, the size if it asks for one and a PassRecordContext&, and changes none of its captures");
    else
        static_assert(takesSize || std::is_invocable_v<const Record&, const Bindings&, RecordingContext&>,
            "record takes what declare returned, the size if it asks for one and a PassRecordContext&, and changes none of its captures");
    detail::CustomPass pass{ .name = std::move(custom.name), .kind = custom.kind, .hasData = hasData, .kept = custom.kept, .sized = std::move(custom.sized) };
    if (takesSize == pass.sized.empty())
        return Fail(pass.name + ": record takes a size, and sized names the textures it is of: give both or neither");
    if (pass.kept && hasData) return Fail(pass.name + ": a kept pass takes no data, since later runs submit its first commands");
    pass.declare = [declare = std::move(custom.declare)](RenderPassBuilder& builder) mutable -> std::shared_ptr<const void> {
        return std::make_shared<const Bindings>(declare(builder));
    };
    pass.record = [record = std::move(custom.record)](const void* declared, [[maybe_unused]] const void* data, [[maybe_unused]] const Size& size, RecordingContext& recording) {
        const auto& bindings = *static_cast<const Bindings*>(declared);
        if constexpr (hasData && takesSize)
            record(bindings, *static_cast<const Data*>(data), size, recording);
        else if constexpr (hasData)
            record(bindings, *static_cast<const Data*>(data), recording);
        else if constexpr (takesSize)
            record(bindings, size, recording);
        else
            record(bindings, recording);
    };
    pass.prepare = [prepare = std::move(custom.prepare)](const detail::PassState& state, const RunRef& current) mutable {
        RecordRun<Data> run(state, current);
        prepare(run);
    };
    AddCustom(std::move(pass));
}

template<class Make>
auto PassList::EachRun(Make make) {
    using Result = std::invoke_result_t<Make&>;
    if constexpr (detail::kIsOptional<Result>) {
        auto value = std::make_shared<Result>();
        AddEachRun([value, make = std::move(make)]() mutable {
            *value = make();
            return value->has_value();
        });
        return PerRun<typename Result::value_type>(std::move(value));
    } else {
        auto value = std::make_shared<std::optional<Result>>();
        AddEachRun([value, make = std::move(make)]() mutable {
            value->emplace(make());
            return true;
        });
        return PerRun<Result>(std::move(value));
    }
}

// The words the bindings take, for a program's constantWords. sharedWords is the host's (PassListHost).
uint32_t WordCount(const std::vector<Bind>& bindings, uint32_t sharedWords = 0);

}  // namespace org::services::passes
