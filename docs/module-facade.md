# The module facade

`include/ORGModuleServices/Facade/` is a header-only C++ API for writing a render graph module (`org::modules::facade`,
umbrella header `Facade/OrgModule.h`). Module code written against it looks like a native typed pass, and compiles onto
one of two backends:

- **Backend A, native.** The facade compiles straight onto `IRenderGraphExtension` and `TypedRenderGraphPass`. A facade
  pass becomes an ordinary typed pass: its tokens are the pass's bindings, its packet is the pass's frame data. This is
  the only backend that exists.
- **Backend B, C ABI.** The same module source would compile onto ORG's contributor ABI
  (`OpenRenderGraph/include/OpenRenderGraph/ContributorAPI.h`), so a module DLL could load into any host that exports
  `ORG_GetRenderGraphAPI` and runs `org::contributor::ContributorHost`. It is not implemented. This document lists what it
  needs.

`ORG_MODULE_FACADE_BACKEND` selects the backend (`Facade/Backend.h`). Any value other than the native one is an `#error`.

The sample is `tests/Facade/FacadeSample.cpp`: ORG's `samples/ContributorSample.cpp` rewritten on the facade. Its CMake
target, `ORGModuleFacadeSample`, is always defined and built by default only with `ORG_MODULE_SERVICES_BUILD_TESTS`
(BasicRenderer forces that option off, so build the target by name). It runs without a device, and with the tests on it is registered as a test.

## The API

### Passes (`Pass.h`)

A facade pass is a plain class. Its shape is the native typed pass's:

```cpp
Tokens Declare(Builder&);                                   // or void
Packet Prepare(const Tokens&, PrepareContext&);             // optional; or Prepare(PrepareContext&)
static void Record(const Tokens&, const Packet&, Recorder&);
// or Record(const Packet&, Recorder&), Record(const Tokens&, Recorder&), Record(Recorder&)
void Update(UpdateContext&);                                // optional
void Revision(std::vector<uint64_t>&) const;                // optional: opts into kept recordings
bool DeclarationChanged() const;                            // optional: asked each frame; true redeclares the pass
```

- `Tokens` must be copyable. `Packet` must be movable and must own what `Record` reads. These are the native rules
  (`TypedRenderGraphPass` copies its bindings into each frame and requires `OwnedPassFrameData`).
- `Record` is static. It runs later, maybe on a worker, maybe again for a kept recording. It reads only its arguments.
- `TokensOf<P>` and `PacketOf<P>` deduce the types from the member functions. The concepts `FacadePass`, `HasRevision`,
  `HasUpdate` and `HasDeclarationChanged` describe the optional parts.
- `NativePass<P>` is the Backend A adapter. It derives from `TypedRenderGraphPass<NativePass<P>, PacketOf<P>,
  NativeBindings<TokensOf<P>>>`. It forwards each member, and implements `IDynamicDeclaredResources` only when `P` has
  `DeclarationChanged` (the graph treats passes with that interface differently, so the others must not have it).
  The only per-frame work it adds to a hand-written typed pass is the clears `Builder::ClearOnEntry` asked for.
- `PrepareContext` gives the execution index, frame slot and delta time. `Keep(shared_ptr)` retains an owner until the
  packet's GPU work retires. `Track(state, PacketEvents{submitted, completed, abandoned})` attaches lifecycle callbacks
  to the packet (`PreparedOwnedLifecycle` underneath). `NativeHostData()` is the host's `IHostExecutionData`.
- `UpdateContext` gives the frame slot and delta time, and `Upload(OwnedResource, offset, data, bytes)`, which goes to
  `RenderGraphPass::UploadBufferData`.
- `LambdaPass<Tokens, Packet>` and `MakeLambdaPass(declare, prepare, record)` make a pass out of three functions. The
  record function must capture nothing: it is a static `Record`, and a capture would be state it reads behind the graph's
  back. The facade enforces this with a conversion to a function pointer. The pointer travels with the tokens.

### Declarations (`Builder.h`, `Resources.h`)

A pass names resources with `ResourceRef`:

- a name, either a module import (`"HairIn::SceneColor"`) or a name the module owns. The graph translates it through the
  module's bindings, like every graph lookup;
- an `OwnedResource`, which is a buffer or 2D texture the module made with `OwnedResource::CreateBuffer`/`CreateTexture`.
  These create the same resource and views as `ContributorHost` makes for `DeclareResource`, so a module moved between
  backends sees the same resource. When the module gives it a name, every declaration names the use with it
  (`PassBuilder::NameUse`), so `ResourceDescriptorIndex(<name>)` finds it as it would find a declared name;
- on Backend A, a `std::shared_ptr` to any ORG resource the module already holds (`OwnedResource::Adopt` keeps a name with it).

Modifiers: `Optional()` (the declaration is skipped and the token is empty when the graph lacks the resource), `Mips`,
`Slices`, `ViewAt`, `ViewType`. The free functions `Import(name)` and `OptionalImport(name)` are short forms.

`Builder` methods each declare one access and return its token. They default everything the C ABI makes a contributor
spell out: no `structSize`, no binding numbers, whole-resource ranges, the default view.

| Builder | Native call | Token |
|---|---|---|
| `Read(ref)` | `ShaderResource` | `View` |
| `Write(ref)` | `UnorderedAccess` | `View` |
| `ConstantBuffer(ref)` | `ConstantBuffer` | `View` |
| `Clearable(ref)` | `UnorderedAccessClear` | `ClearView`; the pass clears it with `Recorder::Clear` |
| `ClearOnEntry(ref, value)` | `UnorderedAccessClear` | `View`; the adapter clears it before `Record` (the C ABI's `*_CLEAR` access) |
| `CopySource(ref)`, `CopyDestination(ref)`, `IndirectArguments(ref)` | same | `ResourceToken` |
| `RenderTarget(ref)`, `DepthWrite(ref)`, `DepthRead(ref)` | `RenderTarget`, `DepthReadWrite`, `DepthRead` | `View` |
| `UseInterface(interface, InterfaceUse)` | one per resource the shader interface lists | none |
| `Has(ref)` | `RenderGraph::RequestResourcePtr(name, true)` | bool |

`UseInterface` is what hair's `HairPassDeclarer::Declare` does today. It declares each listed resource with its access,
mips and view type, skips optional ones the graph lacks, and declares a name two interfaces share only once.

### Recording (`Recorder.h`)

`Recorder` wraps the pass's `RecordingContext` and records what OMS's `Modules/RecordHelpers.h` records, on module ABI v1:
a bind fills the pipeline's named slots (b5) from the pass's declarations, and `Constants` (48 uints) go to b4.

- `Index(view)`: the view's bindless index, or `UINT32_MAX` for an empty view.
- `BindCompute`, `BindGraphics`, `PushConstants(Constants)`, `PushConstants(span, firstConstant)`.
- `Dispatch(pipeline, constants, x, y, z)`, `DispatchIndirect(pipeline, constants, signature, arguments, ...)`,
  `ExecuteIndirect(signature, arguments, ...)`.
- `BeginRendering(RenderingDesc)` / `EndRendering()` (or `RenderingScope`), over declared render-target and depth views,
  then `DispatchMesh(pipeline, constants, x, y, z)` inside. `DrawFullscreen(pipeline, constants, target, width, height)`
  begins and ends its own pass.
- `Clear(ClearView, uint32_t | float)`, `UavBarrier()`, `CopyBuffer(destination, offset, source, offset, bytes)`.
- `Native()`: the `RecordingContext`, for anything else. Code that calls it is tied to Backend A.

### Services (`Services.h`)

`Services` wraps `org::modules::IModuleHost`. It has a getter for each OMS service (`Settings`, `Commands`, `Readback`,
`Panels`, `Device`, `Pipelines`, `ShaderInterfaces`, `UpscalerHints`), each null when the host lacks it, plus helpers
that degrade to an empty result:

- settings: `RegisterSetting`, `GetBool/GetInt/GetFloat`, `OnSettingChanged`;
- `Command(name, help, handler)` and `Panel(name, draw)`. Both return a `Registration`, which undoes the registration
  when destroyed;
- `ReadbackAfterGraph(name, callback)`;
- `DeviceInfo()`;
- pipelines: `ShaderRoot(prefix, directory, slotPrefixes)`, `ComputePipeline(path, entry, name, interfaces, defines)`,
  `GraphicsPipeline(desc, interfaces)`, `Signature(desc)`;
- `Interfaces(required, optional)` returns an `InterfaceSet`: the interfaces found, whether every required one was
  (`Complete`, `Missing`), and the defines their HLSL needs (`Defines`, in the order the ids are listed, duplicates
  dropped). This is hair's `HairPassDeclarer::Begin`.

### Modules (`Module.h`)

- `Module(IModuleHost*)` is the base class. It has these virtual functions:
  - `Describe(ManifestBuilder&)`: the manifest, read once per extension instance;
  - `Setup(ModuleSetup&)`: once per graph;
  - `AddPasses(PassList&)`: at every build;
  - `AfterGraph()` and `Teardown()`.

  It also provides `GetServices()`, `Keep(Registration)` (holds a registration for the module's life) and
  `RequestRebuild()`, which forwards to a hook the host sets with `SetRebuildRequest`.
- `ManifestBuilder` builds `org::ModuleManifest`: `Name`, `Import(logical, required, kind, format)`, `OptionalImport`,
  `UsesAnchor`, `ExportsAnchor`, `UsesEpoch`. An empty builder gives no manifest (`GetManifest` returns null).
- `ModuleSetup::CreateQueue(kind, name, manualOnly)` makes a named queue. The facade keeps the name alive, because
  `RenderGraph::CreateQueue` takes a `const char*`.
- `PassList::Compute<P>(name, args...)`, `Graphics<P>`, `Copy<P>` and `Lambda(queue, name, declare, prepare, record)` add
  passes. Each returns a `PassPlacement`: `At(Place)`, `After`, `Before`, `Epoch(symbolic)`, `ForceQueue`,
  `OnQueue(name)`, `Native()`. `Place` is a copyable insert point (`Place::After(a).AlsoBefore(b)`), so a placement can be
  extended for several passes, as hair does with `ExternalInsertPoint` today. `IsBound(logical)` is
  `RenderGraph::IsModuleImportBound`.
- `MakeExtension(shared_ptr<Module>)` returns the `IRenderGraphExtension`, and `ExtensionFactory(module)` returns a
  factory for `GraphHost::AddExtension`. Every instance the factory makes shares the one module. A host that builds one
  graph per epoch calls `Setup`, `AddPasses` and `Teardown` once per graph.

### What the facade does not cover on Backend A

These need `Native()`:

- `SkipsAtExecution`, `kRecordKeyedBySkip`, `RecordKeyAtExecution` and `TakeFrameValues`;
- `RecordAtExecution` and `MayNotWrite` placement flags (`PassPlacement::Native()`);
- resolvers and resource groups;
- acceleration structure accesses;
- ray tracing binds;
- passes contributed to another subsystem's pass list. Hair's shadow passes go through BR's
  `GatherShadowRasterPasses` hook, not through the extension's gather. On Backend A a module can construct
  `NativePass<P>` itself and hand it over. Backend B has no equivalent.

## The sample

`tests/Facade/FacadeSample.cpp` keeps the C sample's behaviour:

- two owned buffers;
- a clear pass that clears the source to 7 (`ClearOnEntry`, the C sample's `UNORDERED_ACCESS_CLEAR`);
- a copy pass ordered after the clear;
- every packet counted through prepared, recorded, submitted, completed, abandoned and destroyed (`PrepareContext::Track`,
  plus a destructor on a shared packet object);
- after a number of frames, the module stops adding passes and asks for a rebuild.

Differences from the C sample:

- Registration is `GraphHost::AddExtension(id, facade::ExtensionFactory(module), epochs, bindings)` instead of
  `RegisterContributor`.
- Generations are not reported, because the native graph has none to report. The sample counts builds instead.
- Names are `Sample::Source` style. The C ABI uses dotted ids.
- The frame count is a setting (`sample.unregisterAfter`), and the counts are a command (`sample.status`). This exercises
  `Services` and `Registration`.

Length: the C sample is 175 lines, and the facade module with its passes is about 170, so the length is about the same.
The difference is in what the code has to get right. The facade version has no binding numbers, no `structSize`/`apiVersion`
fields, no `void*` packets and no linear search for a binding at record time. It also adds a setting and a command.

## Hair's Select pass, today and on the facade

Today (`Plugins/Hair/src/HairExtension.cpp`). The pass relies on `HairPass<Derived, Bindings>` (60 lines) and
`HairPassDeclarer` (110 lines) for its declaration helpers, revision, preparation and dynamic redeclaration.

```cpp
struct HairSelectBindings {
    org::modules::ModulePipeline pipeline;
    org::DeclaredViewToken instances, clusters, aggregates, rootBindings, frameState, counters, visibleClusters, clusterSeen, strands;
    bool hasBuffers = false;
};

class HairSelectPass final : public HairPass<HairSelectPass, HairSelectBindings> {
public:
    using HairPass::HairPass;

    HairSelectBindings Declare(org::PassBuilder& builder)
    {
        HairSelectBindings bindings{};
        const bool interfaces = m_declarer.Begin({ kHairSceneInterface, kHairViewInterface });
        bindings.pipeline = m_pipeline = m_declarer.Compute(
            L"HairShaders/hairSelectEvaluate.hlsl", L"HairSelectCS", "Hair.Select");
        if (!interfaces) return Unavailable(std::move(bindings));
        m_declarer.Declare(builder, kHairSceneInterface);
        m_declarer.Declare(builder, kHairViewInterface);
        if (const auto* buffers = DeclareBuffers()) {
            bindings.instances = builder.ShaderResource(buffers->instances).View();
            bindings.clusters = builder.ShaderResource(buffers->clusters).View();
            bindings.aggregates = builder.ShaderResource(buffers->aggregates).View();
            bindings.rootBindings = builder.ShaderResource(buffers->rootBindings).View();
            bindings.frameState = builder.ShaderResource(buffers->frameState).View();
            bindings.counters = builder.UnorderedAccess(buffers->counters).View();
            bindings.visibleClusters = builder.UnorderedAccess(buffers->visibleClusters).View();
            bindings.clusterSeen = builder.UnorderedAccess(buffers->clusterSeen).View();
            bindings.strands = builder.ShaderResource(buffers->strands).View();
            bindings.hasBuffers = true;
        }
        return bindings;
    }

    static void Record(const HairSelectBindings& bindings, const HairPassFrame& frame, org::PassRecordContext& recording)
    {
        if (!bindings.hasBuffers || !frame.plan.select) return;
        org::modules::record::MiscConstants constants{};
        constants[0] = recording.Index(bindings.instances);
        constants[1] = recording.Index(bindings.clusters);
        constants[2] = recording.Index(bindings.aggregates);
        constants[3] = recording.Index(bindings.rootBindings);
        constants[5] = recording.Index(bindings.frameState);
        constants[6] = recording.Index(bindings.counters);
        constants[7] = recording.Index(bindings.visibleClusters);
        constants[16] = recording.Index(bindings.clusterSeen);
        constants[9] = recording.Index(bindings.strands);
        for (std::uint32_t counting : { 1u, 0u }) {
            constants[4] = counting;
            for (const auto& instance : frame.plan.instances) {
                constants[8] = instance.instanceIndex;
                org::modules::record::DispatchCompute(recording, bindings.pipeline, constants, Groups(instance.clusterCount));
            }
            if (counting) recording.UavBarrier();
        }
    }
};

// HairExtension::GatherStructuralPasses
out.push_back(org::ExternalPassDesc::Compute("Hair::Select", std::make_shared<HairSelectPass>(context)).At(beforeCulling));
```

On the facade. The shared base shrinks to about 35 lines, because `Services::Interfaces` and `Builder::UseInterface`
replace `HairPassDeclarer`, and the adapter supplies `IDynamicDeclaredResources` from `DeclarationChanged`:

```cpp
namespace facade = org::modules::facade;

// What every hair pass shares (today's HairPass plus HairPassDeclarer). HairPassContext would carry the module's
// facade::Services and its frame source in place of today's PassHost.
template<class Tokens>
class HairFacadePass {
public:
    explicit HairFacadePass(HairPassContext context)
        : m_runtime(std::move(context.runtime)), m_services(context.services), m_frames(std::move(context.frames)) {}

    bool DeclarationChanged() const { return m_declared != m_runtime->GpuBuffers(); }
    void Revision(std::vector<uint64_t>& out) const
    {
        org::modules::AppendPipelineRevision(out, m_pipeline);
        AppendPlanRevision(out, m_runtime->FramePlan());
    }
    HairPassFrame Prepare(const Tokens& tokens, facade::PrepareContext& preparation) const
    {
        HairPassFrame frame;
        if (!tokens.hasBuffers) return frame;
        frame.plan = m_runtime->FramePlan();
        HairHostFrame host;
        if (m_frames && m_frames->ReadFrame(preparation.NativeHostData(), host)) {
            frame.outputWidth = host.outputWidth;
            frame.outputHeight = host.outputHeight;
        }
        return frame;
    }

protected:
    const facade::Services& Services() const { return m_services; }
    Tokens Unavailable(Tokens tokens) { m_declared = m_runtime->GpuBuffers(); return tokens; }
    const HairGpuBuffers* DeclareBuffers()
    {
        m_declared = m_runtime->GpuBuffers();
        return m_declared && m_declared->visibility ? m_declared.get() : nullptr;
    }

    std::shared_ptr<HairRuntime> m_runtime;
    facade::Services m_services;
    std::shared_ptr<const IHairFrameSource> m_frames;
    std::shared_ptr<const HairGpuBuffers> m_declared;
    facade::Pipeline m_pipeline;
};

struct SelectTokens {
    facade::Pipeline pipeline;
    facade::View instances, clusters, aggregates, rootBindings, frameState, counters, visibleClusters, clusterSeen, strands;
    bool hasBuffers = false;
};

class SelectPass final : public HairFacadePass<SelectTokens> {
public:
    using HairFacadePass::HairFacadePass;

    SelectTokens Declare(facade::Builder& builder)
    {
        SelectTokens tokens{};
        // hair.view.v1 first: today's declarer adds its defines before the pass's own interfaces.
        const auto interfaces = Services().Interfaces({ kHairViewInterface, kHairSceneInterface });
        tokens.pipeline = m_pipeline = Services().ComputePipeline(
            L"HairShaders/hairSelectEvaluate.hlsl", L"HairSelectCS", "Hair.Select", &interfaces);
        if (!interfaces.Complete()) return Unavailable(std::move(tokens));
        builder.UseInterface(interfaces.Find(kHairSceneInterface));
        builder.UseInterface(interfaces.Find(kHairViewInterface));
        if (const auto* buffers = DeclareBuffers()) {
            tokens.instances = builder.Read(buffers->instances);
            tokens.clusters = builder.Read(buffers->clusters);
            tokens.aggregates = builder.Read(buffers->aggregates);
            tokens.rootBindings = builder.Read(buffers->rootBindings);
            tokens.frameState = builder.Read(buffers->frameState);
            tokens.counters = builder.Write(buffers->counters);
            tokens.visibleClusters = builder.Write(buffers->visibleClusters);
            tokens.clusterSeen = builder.Write(buffers->clusterSeen);
            tokens.strands = builder.Read(buffers->strands);
            tokens.hasBuffers = true;
        }
        return tokens;
    }

    static void Record(const SelectTokens& tokens, const HairPassFrame& frame, facade::Recorder& recorder)
    {
        if (!tokens.hasBuffers || !frame.plan.select) return;
        facade::Constants constants{};
        constants[0] = recorder.Index(tokens.instances);
        constants[1] = recorder.Index(tokens.clusters);
        constants[2] = recorder.Index(tokens.aggregates);
        constants[3] = recorder.Index(tokens.rootBindings);
        constants[5] = recorder.Index(tokens.frameState);
        constants[6] = recorder.Index(tokens.counters);
        constants[7] = recorder.Index(tokens.visibleClusters);
        constants[16] = recorder.Index(tokens.clusterSeen);
        constants[9] = recorder.Index(tokens.strands);
        for (std::uint32_t counting : { 1u, 0u }) {
            constants[4] = counting;
            for (const auto& instance : frame.plan.instances) {
                constants[8] = instance.instanceIndex;
                recorder.Dispatch(tokens.pipeline, constants, Groups(instance.clusterCount));
            }
            if (counting) recorder.UavBarrier();
        }
    }
};

// HairModule::AddPasses
passes.Compute<SelectPass>("Hair::Select", context).At(beforeCulling);
```

What this shows:

- The pass itself barely changes. Native typed passes are already the shape the facade copies. Most of the saving is in
  the shared base: about 170 lines become about 35.
- `builder.Read(buffers->instances)` passes a `std::shared_ptr<org::Buffer>`. That is the Backend A `ResourceRef`
  constructor. On Backend B, hair's growable buffers would have to become `OwnedResource`s declared through the ABI, or
  hair would need dynamic resource declarations (see the gap list).
- `preparation.NativeHostData()` is also Backend A only. Hair already reads the host frame through `IHairFrameSource`.
  On Backend B that source would read an `ORGHostSnapshot` of an agreed type id instead of an `IHostExecutionData`.
- Exactness: the pipeline's define order follows the interface order. List `hair.view.v1` first to keep today's order
  and so today's pipeline descriptions.

## Gap list for Backend B

The C ABI today (`ContributorAPI.h`, version 2) mirrors the native lifecycle:

- build: `DeclareResource` and `DeclarePass`, with accesses on integer `ORGBinding`s;
- prepare: an owned packet with an optional `invocationRevision`;
- record: BasicRHI's borrowed C recorder;
- host tables: anchors, epochs and exports;
- one service, `org.pipelines`.

The borrowed recorder (`basicrhi_c_borrowed_recorder_v1`, `BasicRHI/rhi_c.h`) has these entries: `bind_layout`,
`bind_pipeline`, `set_descriptor_heaps`, `push_constants`, `draw`, `draw_indexed`, `dispatch`, `dispatch_mesh`,
`execute_indirect`, `copy_buffer` and `copy_texture`. It has nothing else.

| Gap | What is missing | Who needs it |
|---|---|---|
| Named slots | The C recorder binds a pipeline but does not fill b5 from the pass's declarations. A contributor gets one `descriptorIndex` per binding and must push b5 itself. Module HLSL uses `ResourceDescriptorIndex(name)` throughout, so without this, every module shader would need a second binding scheme. | Hair and CLod: every pass |
| Recorder: barriers | No UAV barrier and no buffer barrier. | Hair Select (between the counting and selecting dispatches), Simulate, Grid. CLod culling. |
| Recorder: clears | `*_CLEAR` accesses clear once, before the record callback. Nothing clears mid-pass or conditionally. | Hair Composite (reactive mask cleared only when there is no hair) |
| Recorder: render passes | The host begins one render pass over all render-target and depth accesses for the whole callback. A pass cannot set its own load ops, change targets between draws, or record compute before raster. There is also no topology, viewport or scissor entry. | Hair DebugOverlay (`DrawFullscreen` sets TriangleStrip); CLod raster passes with several target sets |
| Recorder: ray tracing | No `DispatchRays`, `TraceRaysIndirect`, acceleration structure builds, ray tracing pipeline binds, or acceleration structure accesses. | CLod RT, path tracer |
| Recorder: timestamps and markers | No debug events or timestamps. The host times whole passes. | Diagnostics in every module |
| Dynamic declarations | A contributor's declarations are fixed until it calls `RequestRebuild`, which recompiles every contributor. There is no per-pass `DeclaredResourcesChanged`, no resolvers, and no resource groups. | Hair: every pass redeclares when the groom buffers grow. CLod: page pool slab groups. |
| Module-made resources | A contributor cannot hand in a resource it made. Everything goes through `DeclareResource`, which supports only buffers and 2D textures, with whole-buffer views. | Hair's growable buffers (`HairGpuBuffers`), CLod's caches |
| Per-frame update | Nothing runs on the owner thread once per frame before preparation. `QueueBufferUpload` works only during prepare. | Hair RootCheck's `Update` (runtime frame update, groom uploads) |
| Services | `QueryService` serves only `org.pipelines`. Missing: settings, commands, readback, debug panel, device info, shader interfaces, upscaler hints, and the module pipeline service (shader roots, named-slot scan, interface defines). | Hair uses every one |
| Queues | No named queues. `ORGQueueAssignment` picks a kind only. | Hair `Hair.Async` |
| Readback | No readback after the graph. | Hair captures and diagnostics |
| Module bindings | `after`/`before` are host anchor ids or pass ids, `epoch` is a host epoch id, and resources are export ids. Nothing translates a module's logical names, and there is no manifest or required/optional import check. | Every module |
| Typed packets | The packet is `void*` plus a `destroy` callback. | The facade: see below |
| Host frame data | `ORGHostSnapshot` is an untyped blob named by `typeId`. Native passes read `IHostExecutionData`. | Hair's frame source |

### Packet lifetime and type safety on Backend B

The facade would instantiate one set of trampolines per pass class `P`:

- `prepare` runs `P::Prepare` and moves the packet into `new PacketOf<P>`;
- `record` casts `data` back to `const PacketOf<P>*` and calls `P::Record`;
- `destroy` deletes the packet.

The type comes from the template instantiation, so the cast cannot mismatch. Because `Record` is static and reads only
its arguments, a kept recording that records the same packet again (a pass with `invocationRevision`) behaves as it does
natively. The costs are one heap allocation per pass per frame (the native path uses the graph's invocation arena), and
a function-pointer call where the native path inlines. A v2 `allocate`/`free` pair on the prepare context, backed by the
same arena, would remove the allocation. Lifecycle callbacks (`PrepareContext::Track`) map onto `submitted`,
`completed` and `abandoned`, and the ABI forbids them on a pass with `invocationRevision`. The native path does not
enforce that rule. The facade should check it on both backends.

Tokens would be dense binding numbers: the n-th access a pass declares is binding n+1. `Recorder::Index(view)` would
then be an array lookup into the record context's bindings, not the linear search the C sample does.

### The 64-slot binding cap

Module ABI v1 gives b5 64 root constants (`ModuleRootAbi.h`, `ShaderAPI.h`). `RecordingContext` throws when a bound
pipeline's named slots exceed it (`OpenRenderGraph/src/Render/RecordingContext.cpp:90`). So every pipeline that binds
today has 64 or fewer named slots after the slot scanner prunes the unused ones per entry point.

The table below shows the union of `ResourceDescriptorIndex`/`OptionalResourceDescriptorIndex` names over each shader
file and everything it includes. It counts every entry point and every `#if` branch, so it is an upper bound on any one
pipeline:

| Shader | Names in the file's union |
|---|---|
| `PathTracing/pathTrace.lib.hlsl` | 81 |
| `ClusterLOD/DeepVisibilityResolve.hlsl` | 80 |
| `Reflections/rayTracedReflectionShade.hlsl` | 78 |
| `ClusterLOD/AVBOITShade.hlsl` | 78 |
| `ClusterLOD/workGraphCulling.hlsl` | 74 |
| `ClusterLOD/computeCulling.hlsl` | 74 |
| `VisUtilEvaluate.hlsl`, `VisUtilEvaluateTerrainRegion.hlsl` | 60 |
| `Stochastic/stochastic*.hlsl` | 57 to 58 |

Six CLod shaders have unions above 64. Their individual pipelines fit only because the scanner prunes per entry point.
They are the passes most likely to hit the cap when a feature adds a resource. Hair's own shaders name almost nothing
by slot (`hairComposite.hlsl` names 3). Hair passes its indices in b4 constants, and its interfaces' host HLSL adds the
rest.

Declared accesses are not capped. `WorkGraphCullingPass` declares about 105 uses with every feature on: 71 in
`DeclareSceneInputs` and about 34 in `Declare`, before `DeclareCullingWorkloadInputs` and the two view layouts. The C
ABI's `accessCount` is a `uint32_t`, so the access list is not a limit either.

The cap is therefore the same on both backends. If v2 fills b5 on the host, the cap matches native exactly. If modules
had to push b5 themselves, the cap would be the same 64, and each module would also need its own copy of the slot scan.
Raising the cap is a module ABI v2 decision (b5 size, root signature size). It is not a C ABI decision.

## Proposed C ABI v2 additions

The costs below are rough engineer-days for ORG and BasicRHI, including the C header compile test and a Vulkan host test
where one exists. They do not include the facade's Backend B itself, which is listed last.

| # | Addition | Cost |
|---|---|---|
| 1 | `basicrhi_c_borrowed_recorder_v2`. Appends: `uav_barrier`, `buffer_barrier(binding, before, after)`, `clear_uav_uint/float(binding, values)`, `set_primitive_topology`, `set_viewports`, `set_scissors`, `begin_pass(bindings, load ops, clear values)`, `end_pass`, `begin_event`, `end_event`. A pass flag opts out of the host's automatic render pass. | 4 |
| 2 | Named slots. `ORGResourceAccessDesc` gains `slotName`, and `ContributorPass` calls `NameUse` with it. A recorder entry `bind_module_pipeline(handle)` calls `RecordingContext::BindComputePipeline`/`BindGraphicsPipeline`, which fill b5 exactly as natively. The borrowed recorder's context must carry the `RecordingContext`. | 3 |
| 3 | `org.modules.pipelines` as a C table: register a shader root, declare compute and graphics pipelines and command signatures from descriptions, request pipelines built on demand (`RequestPipeline`, bound once `Ready`), build work graph programs (`BuildWorkGraph`), and return handles item 2 binds. ContributorHost implements it over the host's `IModulePipelineService`. | 5 |
| 4 | OMS services as C tables, each implemented in ContributorHost over the host's `IModuleHost`: settings (1), commands (1, already JSON text), readback (2, callback with bytes and footprints), device info (0.5), shader interfaces (1), upscaler hints (1, the mask named by binding or export). | 6.5 |
| 5 | Debug panels. The table is easy (1). The hard part is that ImGui in a DLL needs the host's context and allocator (`ImGui::SetCurrentContext`, `SetAllocatorFunctions`), and both sides must use the same ImGui version. | 3 |
| 6 | Per-pass dynamic declarations. `ORGPassDesc` gains `declarationChanged(userData)`, polled each frame and mapped to `IDynamicDeclaredResources::DeclaredResourcesChanged`. The pass's accesses and resources are then redeclared alone. Resizing a `DeclareResource` resource becomes a new description under the same id. | 5 |
| 7 | `ORGContributorDesc.frameUpdate(userData, frame)` on the owner thread before preparation, with `QueueBufferUpload` valid there. | 2 |
| 8 | Named queues: `RegisterQueue(registration, kind, name, manualOnly)` and `ORGPassDesc.queueName`. The host creates the queue at its next structural build. A queue registered after the graph's first `Execute` waits for a host that can create queues then (`RenderGraph::CreateQueue` must run before the first `Execute`). | 3 |
| 9 | Module manifests and bindings. `ORGContributorDesc.manifest` (imports with required flags, anchors, epochs), a `ModuleBindings` per contributor in `ContributorHost::Desc` applied through `ModuleBindingScope`, and an `IsImportBound(registration, logical)` query. This merges the binding table and the export table into one model: a host's export table becomes the target side of its bindings. | 3 |
| 10 | Packet arena: `allocate`/`free` on the prepare context, backed by the graph's invocation arena. | 1 |
| 11 | Ray tracing: dispatch rays, indirect trace, acceleration structure build and read accesses, state-object pipelines and shader tables through the pipeline service. DXR-shaped; Vulkan needs its own design. Defer until CLod RT becomes a module. | 10 to 15 |
| 12 | The facade's Backend B. A builder that collects `ORGResourceAccessDesc`s with dense bindings, `PassList` driving the build callback, packet trampolines, the recorder over item 1's table, and `Services` adapters that implement the OMS interfaces over items 3 to 5, so module code is unchanged. | 8 to 10 |

Items 1 to 10 plus 12 come to roughly 45 to 50 engineer-days, or 9 to 10 weeks for one engineer. That is what Backend B
would need to carry Hair. CLod would add item 11 and resource groups (about another 2 to 3 weeks). After that comes the
ongoing cost of keeping two ABIs in step with every native feature.

Items 1 and 2 are useful to any C contributor today and are cheap. They are worth doing on their own.

## Recommendation: should Hair ship Backend B?

No, not now.

- **It needs most of the gap list.** Hair uses named slots in every interface, UAV barriers, a conditional mid-pass
  clear, dynamic redeclaration, module-made growable buffers, an `Update` phase, a named async queue, every OMS service
  and an ImGui panel. Its shadow passes are also handed to BR's VSM through a hook outside the extension's gather. Carrying
  Hair means most of the v2 list, about 9 to 10 weeks, before Hair gains anything.
- **No host needs it yet.** BR builds Hair from source against the same ORG. The plain-ORG sample host (H6) does too. CS
  removed `ContributorHost` (c16928f01) and would have to bring it back and keep it current. A source module with
  `ModuleBindings` covers every host we have.
- **The risk is real.** Hair's validation is bit-exactness against a baseline. A second ABI path adds exactly the kind of
  difference that validation exists to catch: define order, clear timing, barrier placement, packet reuse.

What to do instead:

1. Keep Hair native. It can move onto the facade's Backend A when convenient. The saving is mainly the shared base
   (`HairPassDeclarer` and `HairPass`), and the facade costs nothing at run time. Do not port it only to port it.
2. Keep the facade Backend-B-shaped. New facade API should map onto the C ABI. Module code that wants to stay portable
   avoids `Native()`.
3. Do v2 items 1 and 2 when a C contributor needs them. Revisit Backend B for Hair when a host appears that must load
   modules as binaries against an ORG it does not build. At that point, start with items 9, 3 and 4, which make the
   module model and services identical across backends, then the recorder.
