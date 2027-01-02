# ORGModuleServices

Optional module-facing services shared by OpenRenderGraph hosts. OpenRenderGraph does not depend on this package.

Provided services:

- Exact-fence-retired D3D12 upload allocations and shader-visible descriptor heaps.
- A versioned-buffer pool: GPU backings leased per version, filled by copying what they lack of the predecessor plus the delta, and reused once their frames retired on a host retirement clock.
- Content-addressed DXC compilation with memory/disk artifacts and deduplicated in-flight requests. A request may carry a source transform (`ShaderSourceTransform`): the host rewrites the preprocessed text before it compiles, and the store keeps the rewritten text.
- DXIL targets by default and optional SPIR-V targets through `ORG_MODULE_SERVICES_ENABLE_VULKAN`.
- One-shot asynchronous pipeline builds (`BuildPipeline`) and live pipeline slots for hot reload, with pinned versions and retirement (`PipelineRegistry`). Graph builds that pin a generation, carried in a recording tag (`PipelinePins`, `VersionFor`).
- Stage reflection (`ShaderReflection.h`): inputs, used bindings, constant buffer members and outputs of DXC's SPIR-V (read word by word) and DXIL (through the loaded dxcompiler.dll, on Windows), with DXIL registers shifted onto the host's SPIR-V binding numbers; constant buffers with member sizes and array lengths, and SPIR-V stage variables with their shape, interpolation and built-in flag. Fragment facts for early depth tests from either format (`DxilFragment`, `SpirvFragment`). Tests: `tests/Reflection`.
- Local array check (`ShaderReflection.h`): `ComputeLocalArrayWarning` measures the local arrays of a compute shader's optimized DXIL and names those over `kComputeLocalArrayWarningBytes` (4 KB for each thread), which can remove the device on some drivers. `ShaderCompiler` runs it on each real compile (`ShaderArtifact::warning`), never on a cache hit. `ORGShaderLocalArrays <store folder>` (`tools/`, option `ORG_MODULE_SERVICES_BUILD_TOOLS`) reports what a shader store already holds. SPIR-V is not measured.
- A pipeline census (`PipelineCensus.h`): the pipelines and stages a host made, as CSV for a capture, with a check of each SPIR-V fragment stage against its pipeline's depth state.
- Runtime-compiled programs (`Programs/`): `ComputeProgram` (a `ComputeKernel`) and `RasterProgram`, built from HLSL by
  the shader compiler into live pipeline slots, and `ProgramService`, which builds them several at once on a scheduler
  and gates on them without waiting. The host gives the shader root, the backend, its defines and the pipeline version
  a recording binds through `ProgramEnvironment` (`Programs/ProgramBuild.h`).
- Staged graph builds off the owner thread (`StagedBuilds`): rebuild requests are built on a scheduler lane and staged at frame boundaries, and staged sets attach as one. Extensions defer work to a build's staging, attach or failure (`BuildContext.h`). Immutable build inputs with a serial, and which one is built and which attached (`BuildInputs.h`).
- Header-only async primitives: serialized task pumps, leased immutable array slots, and a bounded single-producer/single-consumer publication exchange.
- Header-only containers in `Async/`: a latest-wins mailbox for any number of producers (`LatestSlot`), a gate that opens once and runs what waits for it (`OnceGate`), the hand-over of three slots reused in place between one writer and one reader (`TripleSlots`), a lossless single-producer log with several consumer cursors (`PublicationLog`), generational slot tables freed after their last reference (`SlotTable`), counted sets of the keys in use that tell which came and went (`CountedSet`), the newest value of a shared_ptr that any thread publishes and reads with no lock (`PublishedValue`, over `PinnedVersions.h`), pooled snapshots that readers hold and the owner brings up to date by replay, with spare catch-ups on a worker (`ReplayPool`), and kept arrays: copy-on-write chunked arrays with change journals, so each mirroring buffer is sent only what it lacks (`KeptState.h`).
- A host frame clock with the host's slot count (`Async/FrameClock.h`), a starvation rule for work asked for with no new input (`Async/StarvationWatch.h`), and a violation policy that makes rule violations fatal or counted (`ViolationPolicy.h`).
- Ownership-based deferred reclamation (`RetirementChain.h`): batches return once every publication that may name them is gone, and `Retired<T>` hands the last drop of a publication to another thread. It queues through OpenRenderGraph's `EventQueue`.
- GPU passes in `Passes/` with their shaders in `shaders/`: prefix sum, sort scatter, a min or max HZB (FidelityFX SPD), UAV clears, mip generation and multisample resolve. `shaders/FullscreenVS.hlsl` is the fullscreen-triangle vertex shader (`RasterProgram::kFullscreenVertexShader`).
- Compute passes that are one dispatch, described instead of written as a class (`Passes/DispatchPass.h`): which declared view goes in which root constant, and per run the kernel, the constants, and the group counts or their place in the latch region. Tests: `tests/Passes/DispatchPassTests.cpp`.
- Passes made from descriptions (`Passes/PassList.h`, in `ORGModuleServices::Host`): fullscreen draws, dispatches, texture copies, clears, and custom passes from three lambdas. A pass lists its push block entry by entry (`Bind`), which is also what it declares. Its `prepare` (`Passes/PassRuns.h`) decides in each run whether it works, and with which constants and group counts. The list owns the latch and the run gate that carry them, so recordings are kept. `Finish` gives the host the passes, the resources to register and one function to call per run; `PassListHost` is what it needs from the host. Use `Passes/DispatchPass.h` for a dispatch whose kernel or constants come from the graph's preparation. Tests: `tests/Passes/PassListTests.cpp`.
- A copy of latched values into buffers (`Passes/LatchCopyPass.h`), and compile-time checks that a constants struct has the same layout in C++ and HLSL (`Passes/ConstantLayout.h`; `Packed` needs a compiler with structured binding packs).
- Bucketed GPU-culled draws (`Passes/BucketPlan.h`, `Passes/BucketedDraws.h`): slots grouped into buckets by pipeline, sticky power-of-two ranges, and one counted indirect draw per bucket. A view's cull shape as plain data (`Cpu/CullShape.h`) and its sphere tests in `shaders/ViewCull.hlsli` (planes, projected frustum, sphere, paraboloid, least projected size). Tests: `tests/Passes/BucketsTests.cpp`.
- The FX compiler (`Fx/`, target `ORGModuleServices::Fx`, [docs/fx.md](docs/fx.md)): parses FX11-style `.fx` effects, keeps their uniform values as FXC lays them out (`Values`), and lowers each pass to HLSL for BasicRHI's bindless ABI. Needs the host's tree-sitter runtime and a tree-sitter-hlsl checkout; `ORG_MODULE_SERVICES_FX=OFF` leaves it out. Tests: `tests/Fx`.
- FlickerScope's CPU half (`FlickerScope/`, target `ORGModuleServices::FlickerScope`, [docs/flicker-scope.md](docs/flicker-scope.md)): the gates that turn a detect pass's flagged cells into flicker events, and a worker that writes each instance's events, crops and summary. std only; `ORG_MODULE_SERVICES_FLICKER_SCOPE=OFF` leaves it out. Tests: `tests/FlickerScope`.
- A video memory budget (`Memory/`, [docs/memory-budget.md](docs/memory-budget.md)): one target every consumer of the budget reads, with hysteresis (`BudgetTarget`), a trim that gives OpenRenderGraph's allocator's empty blocks back while use is over it (`BlockTrim`), the rules for a cache whose memory comes and goes in slabs (`SlabDrain`, `SlabPool`, `SlabRanges`), and the device's heaps and live allocations by owner (`DeviceHeaps`). Tests: `tests/Memory`.
- A present tail (`Presenter.h`): copies a graph resource into the swap chain's current image through an external client and presents it, with present slots on a timeline, D3D12's frame latency wait, mode-change and device-lost handling, HDR10 selection and an optional GPU timer around the copy. The host's own steps go in as hooks.
- The keys earlier sessions used, kept in a text file, so a host can build what it will need at its start (`KeyList.h`). Tests: `tests/Services`.
- Pipeline cache saves while the process runs (`PipelineCacheSaver.h`, [docs/pipeline-cache-saver.md](docs/pipeline-cache-saver.md)): BasicRHI's on-disk cache, saved when pipelines stop coming, during long bursts and on request. Tests: `tests/Services`.
- Graph host services (`Host/`, target `ORGModuleServices::Host`), reached through the host application's `HostHooks` (its graph host, render owner, fatal and log): resources published to every epoch's graph (`PublishedGraphResources`), one live graph resource per image (`ImageRegistry`), build requests kept to the frame's adoption point (`BuildRequests`), GPU work outside the graphs, submitted now or in order behind the queued epochs (`ExternalWork`), samplers and shader resource views made outside a graph (`HostDescriptors`) and GPU timings per Present (`PresentTimings`). Tests: `tests/Host`.
- Texel encoding for textures born with a value (`TexelEncoding.h`), and buffer chains that build a host's per-publication buffers as `VersionedBufferBuild` versions (`BufferChains.h`).
- Shared graph contracts: classified scheduler dispatch/cancellation, immutable artifact payloads and leases, readiness milestones, backend-opaque GPU submission prerequisites, and host-defined artifact policy.
- Host-kind-parameterized artifact identities, exact dependency recipes, snapshots and typed handles; validated host-provided scheduler queue layouts.
- Shared build/request/suspension and move-only continuation-registration contracts, host-defined scheduling defaults, and kind-count-parameterized graph statistics.
- Host-parameterized trace sessions/configuration and common graph diagnostics; renderer event vocabularies and report contents remain host-owned.
- Compiled suspension identity allocation through `ORGModuleServices::AsyncRuntime`, shared by graph instances and artifact kinds in one linked runtime.

The async primitives use the separate `ORGModuleServices::AsyncPrimitives` target.
Source-tree CPU-only hosts can include `cmake/AsyncPrimitives.cmake` without
configuring the RHI/shader services.

CPU-only consumers needing the compiled identity service include
`cmake/AsyncRuntime.cmake` and link `ORGModuleServices::AsyncRuntime` instead.
This static runtime must have one owner when exchanging identities across DLLs;
independently linked copies do not provide cross-module uniqueness.

The scheduler is `ORGModuleServices::AsyncScheduler` (`cmake/AsyncScheduler.cmake`, CPU only, needs oneTBB):

- `Async/TbbScheduler.h`: `org::async::TbbScheduler`, a `GraphScheduler` on oneTBB. One fixed set of workers (the
  process's CPUs less the host's hot threads) serves three arenas by priority: frame (frame-critical jobs, the
  Coordinator and Scene strands, ParallelFor from threads outside every arena), normal (Preparation) and background
  (Background, a quarter of the workers unless widened). Streaming jobs run on a small blocking lane outside the worker
  count; delayed jobs wait on one timer thread. Cancellable scopes; `ParallelFor` with exact chunks, run in the caller's
  arena with the caller taking part.
- `Async/BuildPump.h`: `BuildPump`, a width-limited pump for shader compiles and pipeline builds on two runner pools of any
  scheduler, stages before pipeline builds before background builds ([docs/build-pump.md](docs/build-pump.md)).
- `Async/Lanes.h`: `Lane` (one serial pass at a time, wakes coalesce), `JobLane<Job>` (posted jobs in order) and
  `MakeLane` (a lane for the process's life), on a scheduler. `PlanWaitingPool` sizes a pool whose jobs wait for other
  work in the same domain, so that work always has a thread.
- `Async/SchedulerTaskService.h` (in `ORGModuleServices`, which links OpenRenderGraph): OpenRenderGraph's `ITaskService`
  over a scheduler. A task that throws is reported through the host's `onTaskError` callback.
The CPU sphere cull (`Cpu/SphereCull.h`) is the separate `ORGModuleServices::SphereCull`
target, from `cmake/SphereCull.cmake`. It tests sphere columns against a plane set with
SSE2, AVX2 or AVX-512 kernels, picked at run time from CPUID, and every kernel gives the
same verdicts. Its tests are in `tests/Cpu`.

The Dear ImGui renderer backend (`ImGui/ImGuiBackend.h`) is the optional `ORGModuleServices::ImGui`
target, from `cmake/ImGuiBackend.cmake` or `ORG_MODULE_SERVICES_ENABLE_IMGUI`. ImGui comes from the host: its target
(`ORG_MODULE_SERVICES_IMGUI_TARGET`, `imgui::imgui` by default) or the folder holding `imgui.h`
(`ORG_MODULE_SERVICES_IMGUI_INCLUDE_DIR`). The host builds the draw program from `ProgramDesc` and passes it in, and
ships `shaders/ImGui.hlsl` with the other pass shaders. Its device-free tests are in `tests/ImGui`.

Standalone tests:

```sh
cmake -S tests/Async -B build/async-tests
cmake --build build/async-tests --config Release
ctest --test-dir build/async-tests -C Release --output-on-failure
```

The extracted dependency engine is available through
`ORGModuleServices::AsyncStateGraph`. Source-tree consumers include
`cmake/AsyncStateGraph.cmake`; installed consumers use
`find_package(ORGAsyncStateGraph CONFIG REQUIRED)`. This CPU-only package depends
on TBB, spdlog and BasicTelemetry, not BasicRenderer/RHI/ORG. The full GPU module
can opt into building it with `ORG_MODULE_SERVICES_ENABLE_ASYNC_STATE_GRAPH=ON`.

`org::async::AsyncStateGraph` is the compiled numeric-kind (0..63) binding.
`StateGraph<Binding>` supports host-specific enums, scheduling defaults and trace
reports. Custom bindings include `Detail/StateGraphImplementation.h` and explicitly
instantiate the class in one translation unit, with those CPU dependencies
available there. BasicRenderer now uses that same algorithm through its wrapper.
The engine retains synchronous APIs for legacy hosts; render-thread consumers
must use posted requests and completion mailboxes instead of calling those APIs.
Existing SARP telemetry names are preserved during extraction.

Renderer-free graph tests live in `tests/StateGraph`. They accept
`ORG_ASYNC_TEST_TELEMETRY_SOURCE` for a source checkout of BasicTelemetry, or
`ORG_ASYNC_TEST_USE_INSTALLED=ON` to test only the installed graph package.

A publication exchange does not validate GPU readiness or reserve execution slots; its consumer
must do that in its nonblocking acceptance predicate before claiming native work.

## Shader store

`ORGModuleServices::ShaderStore` is a persistent shader cache that needs no renderer, RHI or compiler. A saved shader
is used only when every file it read last time still has the same contents, so file times do not matter and a
rebuild has a stated reason. `ShaderCompiler` uses it for DXC, and a host can give it other compilers through
`ShaderVariantBuild`. At startup the store evicts down to a size limit, least recently used first. A host that builds a known
set of variants ahead of time protects them with `BeginProtectedSet`, the requests, then `CommitProtectedSet`: they are
never evicted and do not count towards the limit, until a later commit replaces the set. A collection that is not committed
changes nothing. Tests: `tests/ShaderStore` (engine, with a fake compiler) and `tests/Services` (real DXC).

## Shader slots and module shader roots

`ORGModuleServices::ShaderSlots` (`ShaderSlots/ShaderSlots.h`, namespace `org::services::slots`) is the named-slot
scanner. HLSL names the resources it reads by logical name, `ResourceDescriptorIndex(Hair::Camera)` or
`OptionalResourceDescriptorIndex(Hair::Grid)`, never by heap index. On DXC's preprocessed text of a stage, the scanner:

1. parses the text with tree-sitter;
2. walks the call graph from the entry point, or from every `[Shader("...")]` function of a library;
3. prunes the functions nothing reaches;
4. collects the mandatory and optional names that remain;
5. rewrites each call to a token, `ResourceDescriptorIndex0`, `1`, and so on.

Mandatory names come first, then optional ones, each list sorted. The host binds slot names in that order.
When the parse is not clean, a text scan of the unpruned source gives the same names and the same rewrite. `ScanOptions`
holds two settings:

- the name prefixes that must not survive the rewrite (BasicRenderer passes `Builtin::`, a module adds its own);
- the token spelling.

`kSlotScanVersion` belongs in any key derived from the rewritten text.

The target is optional (`ORG_MODULE_SERVICES_SHADER_SLOTS`, default on), so the base library has no tree-sitter
dependency. It needs the host's tree-sitter runtime (`find_package(unofficial-tree-sitter CONFIG)`, vcpkg port
`tree-sitter`). It compiles the HLSL grammar from `ORG_MODULE_SERVICES_TREE_SITTER_HLSL_DIR`, a tree-sitter-hlsl
checkout (default: the `tree-sitter-hlsl` folder beside this one). Configuring fails with a message when either is
missing. Tests: `tests/ShaderSlots`.

Virtual include prefixes (`Programs/ShaderIncludePrefixes.h`) give modules their own shader roots. A module registers
a prefix such as `"Hair/"` for its shader folder (`RegisterShaderIncludePrefix`). A host registers one such as
`"host/"` for the HLSL it supplies to a module's interfaces. A program source, or an `#include` relative to an
include directory, that starts with a registered prefix is read from that folder instead:

- `program_build::SourcePath` and `MakeRequest` read the table;
- `ShaderCompileRequest::includePrefixes` carries it to the compiler's include handler;
- the file actually read is what the shader store records, so editing it invalidates the artifact;
- the table is part of the artifact key only when it is not empty.

With nothing registered, every path resolves exactly as before.

## Module host services

`Modules/` (namespace `org::modules`) is what a host offers render graph modules: extensions shipped outside the host,
such as hair. A module asks `IModuleHost` for each service by id (`GetService<T>()`, from each service's `kId`) and keeps
working without one: a missing service is `nullptr`. These C++ services never cross a DLL boundary: modules and hosts compile
together from source, so a service has no version and changes in place with its implementations, and a change of meaning
changes a signature so a stale caller fails to compile. The binary boundary is ORG's C contributor ABI, which keeps its
versions.

- **`ISettingsService`**: typed settings (bool, int, float, enum as an index, string) with a default, range, category and
  description; get, set (converted and range-checked), and subscriptions that end with their `Registration`. Reading the
  host's own settings by id goes through the same `GetSetting`.
- **`ICommandService`**: named commands with JSON text in and out. They follow BasicRenderer's `ControlCommandRegistry`:
  the request object, a reply of fields or an error, synchronous replies, and later results polled by another command.
  JSON stays text, so this package needs no JSON library.
- **`IReadbackService`**: the end-of-frame contents of a graph resource (by `org::Resource` or by name), delivered to a
  callback as bytes and layouts.
- **`IDebugPanelService`**: a named ImGui draw callback. **`IDeviceInfoService`**: backend, adapter, lane counts and
  shader caps (`QueryDeviceInfo` fills them from a BasicRHI device). **`IUpscalerHintsService`**: the reactive mask.
- **`IModulePipelineService`**: registers a module's shader root (a virtual prefix and its slot prefixes), then declares
  compute pipelines, graphics pipelines and command signatures by description, in BasicRHI types. A `ModulePipeline`
  converts to the payload `RecordingContext::Bind*Pipeline` takes; `AppendPipelineRevision` adds its build to a pass's
  revision.

The module shader ABI v1 is BasicRenderer's standard root layout: b4 holds 48 pass constants, b5 the 96 descriptor
indices ORG fills from named slots (a shader that names more than 64 defines `ORG_DESCRIPTOR_SLOTS_96` before its includes), and b6 the 5 indirect constants, with point-clamp and linear-clamp samplers at s0
and s1. `Modules/ModuleRootAbi.h` gives the root parameter indices and counts. `shaders/Modules/orgModuleAbi.hlsli`
declares the HLSL side under BasicRenderer's names, and stands down when BasicRenderer's `cbuffers.hlsli` came first.
`CreateModulePipelineLayout` (`Modules/ModuleRootLayout.h`) creates the layout on a host that has none.

Three small shader helpers sit beside it, for modules that would otherwise copy them: `orgLoadingUtils.hlsli` (typed
loads from byte-address buffers), `orgWaveIntrinsics.hlsli` (128-bit wave masks and group leaders) and `orgRtasArgs.hlsli`
(the GPU argument layouts of acceleration structure builds, which D3D12 and Vulkan lay out differently). Each keeps the
include guard of the BasicRenderer header it came from, so a shader that reaches both compiles one copy.

The scene contracts (`Modules/SceneContracts.h`, `shaders/Modules/orgSceneContracts.hlsli`, version 1) fix the shapes a
host and its modules share:

- the camera, the per-instance transform prefix (model, prevModel), and the skinning instance and bone palette rows,
  each laid out as BasicRenderer lays out its own, so it binds its buffers directly;
- row-vector matrices;
- NDC motion vectors (current minus previous, unjittered);
- the visibility key's depth field.

`DefaultModuleHost` is an in-memory host with settings, commands (with a `Dispatch(name, json)` entry point), panels and
device info. A host hands it the rest with `Provide`. Tests: `tests/Modules`.

## Growable buffer sets

`GrowableBufferSet.h` holds growable GPU buffers that one sealed set names (a host's snapshot): requirement -> one growth batch as
state-graph work -> the next sealed set. A recording made against a sealed set binds only versions that set names.

- **Register** (any thread, lock-free: a Treiber push). `GrowableRegistration` is a `VersionedBuffer` (held weakly: an expired buffer
  leaves the set), its `BufferExtent` (fixed bytes plus bytes per unit, and a structured stride), a `GrowthPolicy` and a contents
  mode. `LatchRegistration` is an `org::LatchBlock` with its frame slots and a policy. The handle is valid at once.
- **Build and Seal** (the producer's alone, one thread). `Begin()` takes in registrations and a settled batch; the `Build` collects
  requirements: `Require(handle, units)` (max-merged), `RequireNewer(handle, serial)` (a relayout at the same size) and
  `Require(latch, bytes, layoutKey)`, with `Units`, `Asked` and `Serial` to read what the set holds, and `BytesAfter` for a buffer
  sized from others (what they hold once this build's growth is ready). `Seal(build)` names the newest
  ready versions when they meet every requirement; while nothing changed it returns the very same `NamedVersions` (shared pointer,
  `Serial()` and `RevisionFragment`), so recordings stay reused. Otherwise it posts one batch for every unmet buffer through the
  hooks' `post` and is pending until the batch settles (the hooks' `wake`). A requirement it cannot meet is never sealed: no caps,
  no fallback.
- **Latch blocks** are made inline at a seal, never pending: another layout key is a new block (so a frame in flight never reads one
  laid out anew), a block outgrown at the same key grows by its policy. A replaced block moves the sealed set's `Serial`.
- **`NamedVersions`** (immutable, an `IResourceVersions`): `Find` for the `VersionedBuffer` resolvers, `Of(handle | buffer)` ->
  `NamedEntry{version, serial, units, bytes, deviceAddress, srvIndex, contentsStamp}` (capacity read from the version itself),
  `Latch(handle)`, `AdoptAll()` (the frame's owner thread makes every named version current) and `Misses()` (diagnostics: resolves of
  buffers the set does not name). Nothing flows from the frame back to the producer.
- **Contents** (`GrowableContents`, what a new version holds when it turns ready): `Fresh` (nothing), `Zero` (zero-filled through the
  uploader; a Zero registration's first version is never named), `Capture` (the producer's `GrowableCapture` lays it out from
  immutable state, with that state's contents stamp).
- **The contents rule** (`FilledVersion`, `FilledContents<Stamp>`): a writer keeps the version it filled; before it writes, a named
  version it did not fill is written whole (or from the Capture stamp), then recorded. No adoption callback resets anything.
- **With the graph.** `Async/VersionGrowthArtifact.h`: `RegisterVersionGrowthProducer` registers the host's version-growth artifact
  kind; `PostVersionGrowth` posts a batch (lock-free) as an exact request whose producer makes the versions and queues their fills on
  the dedicated uploader (`GrowVersions`), ready once those copies completed. A revision's recordings belong to exactly the sealed set they were
  made against.
- **Pooled versions.** Growth allocates from a `BackingPool` (below): `GrowableRegistration::pool`, else the set's
  `GrowableBufferSetHooks::pool` (Register throws when both are null: no fresh buffers). `VersionedBufferGrowth` leases a backing of
  the policy's class (`BufferExtent::CapacityClassFor`, made like the registration's buffer through `BackingRequest::like`), wraps it
  as the version (`VersionedBuffer::Make`), and the version owns the lease: releasing its last reference returns the backing. A pool
  serves one set (its batches run in turn: the single acquirer). The set's next build after a superseded version retired releases
  its backing (`Begin`; `ShrinkPending` asks for that build), so a grown buffer's old sizes do not stay allocated. Fills are `VersionFill`s (`VersionFill.h`: segments gathered at an
  offset; `ZeroFill(bytes)` zeros the whole backing from one static page, so a reused backing keeps none of its older bytes).
- **Binding.** The frame's owner adopts the selected set (`AdoptAll`) and, after the frame's last submission, binds it
  (`NamedVersions::Bind(safeAt)`) with the clock point that retires once that submission completes on the GPU, while
  it still holds the set. Binding at the frame's start would let a backing return while
  that frame's GPU work still reads it. The growth's own fills need no bind: a version is named only once its copies completed.
- **Policies.** `GrowthPolicy.h`: `Doubling(min)` and `Headroom(pct, min)`; `Next` never clamps and throws past 64 bits or the
  capacity's type.
- **Shrinking.** `ElasticCapacity.h`: `ShrinkPolicy` (`Never` by default; `WhenBelow(pct, settle, observations)`) and its
  `ShrinkWindow`. A capacity asked at most `pct` of for at least `settle` and `observations` asks shrinks to the growth policy's fresh
  size for the window's peak. `GrowableRegistration::shrink` (a smaller version in a batch that does not hold the seal) and
  `VersionedBufferBuildInput::shrink` (a Replace into a smaller class; a predecessor copy reaches only the version's used bytes, and a
  backing smaller than them fails the build) apply it; `FitCapacity`/`ElasticCapacity` apply it to a host's own capacities.

The CPU tests (the policies, extents, requirements, the contents rule and growth's use of the pool) are in `tests/Growth`. They build
`BackingPool` from source and need only OpenRenderGraph's header-only `StreamingUploadTypes.h` (`ORG_GROWTH_TESTS_ORG_INCLUDE`):

```sh
cmake -S tests/Growth -B build/growth-tests
cmake --build build/growth-tests --config Release
ctest --test-dir build/growth-tests -C Release --output-on-failure
```

## Commit uploads

`CommitUploads.h` (namespace `org::services`) writes a commit's bytes on the upload service's owner thread:

- **`CommitUploads`** stages each write into a pooled `StagedUploadBatch` (`AcquireStagedBatch`) and submits the batch to the
  active upload service when it goes. A versioned buffer is written in the version the adopted `NamedVersions` set names.
- **`LatchedUploads`** writes per-run values into a `LatchedList`'s copies in the run's latch region; a value with no copy is staged
  by its `CommitUploads`. `Finish` zeroes the copies not written.
- **`OwnedRow<Row, Binding>`** (`OwnedRows.h`) is a GPU row plus the owners of the descriptors its `DescriptorIndex` fields name.
  `Binding` is the host's descriptor binding (an index, an owner, a validity test; `OwnedBinding` by default).
- **`ContentOwners`** (`ContentOwners.h`) tracks those owners by target key and byte range. A write over part of a range leaves the
  rest of it with all its owners. `Snapshot(seal)` gives one owner for an execution to hold; the host's `seal` decides how they are
  released, and may take the owners the bytes name now apart from those only kept for work that reads the bytes as they were.
- The host passes `CommitUploadHooks`: `onError` for an error a write can't return (a row naming descriptors uploaded with no
  content owners), and an optional `IUploadBytesSink` for byte statistics.

The CPU tests (owned rows, content owners) are in `tests/Uploads`.

## Versioned-buffer pool

Pooled GPU backings reused once retired (BasicRenderer's `VersionedGpuBufferBackingPool`, generalised; namespace `org::services`):
a version is made into a backing leased from a pool and filled from what that backing already holds (a predecessor copy and the
delta); the backing is reused only after the frames that used it retired and its last lease went. Nothing waits on the GPU. Hosts use it for
per-frame payloads, and growable-set growth uses it too; BasicRenderer uses it through its adapter
(`BasicRenderer/Streaming/VersionedGpuBuffer.h`).

- **`RetirementClock`** (`BackingPool.h`; shared_ptr, lock-free, any thread): a host's monotonic completed point (a host frame, a
  renderer frame count). `Advance(completed)` publishes it atomically and runs the waiters it reached (a Treiber stack);
  `Completed()`, `Reached(point)`; `Subscribe(point, wake)` is a one-shot wake. One clock per host. With a graph host, a point is its
  `SubmissionsMade()` and the retired callback advances the clock. Its frame numbers don't serve: an async epoch's ticket is
  numbered when prepared, not when submitted. BasicRenderer has one clock per renderer. It replaces BasicRenderer's process-global
  `NotifyVersionedGpuBufferFrameRetirement`.
- **`Backing`**: fixed `buffer`, `generation`, `capacityClass`, `byteCapacity`, `address`, `srvIndex`, `stride`, flags and
  compatibility; atomics `contentEpoch` (the write position its contents hold; 0: nothing), `safeAt`, `leases`, `retired`,
  `readbackPins`, `bindingConsumers`.
- **`BackingRequest`**: `capacityClass` (elements of `stride`, or bytes when `stride` is 0; the caller's size class), `stride`,
  `BackingFlags` (`unorderedAccess`, `indirectArguments`, `deviceAddress`), a host `compatibility` key, `name`, and an optional
  `like` (a buffer whose kind the allocation copies). Backings are reused only for an equal class, stride, flags and compatibility.
- **`BackingPoolHooks`**: `allocate` (required; BasicRenderer: `CreateIndexedStructuredBuffer`, `GraphHostBackingHooks`: an `org::Buffer` and its SRV;
  throws when it cannot: no fallback), `tag` (memory attribution), `telemetry(BackingPoolEvent, name, value)` (any thread),
  `exclusive(body)` (runs the acquirer-side bodies inside the host's
  serialization: BasicRenderer's pool mutex; empty for a single acquirer) and `retire` (takes a released backing's buffer so the
  host picks the destroying thread, such as one that is not the render thread).
- **`BackingPool::Create(hooks, clock, Config)`**: `Config{name, maxPerClass (0: no cap), framesInFlight (the host's, for
  callers' safety windows), spareFree (free backings of the asked class kept warm)}`.
  - **Single acquirer.** `Acquire`, `Trim`, `OldestContentEpoch` and `Visit` run on one thread at a time (a documented contract,
    asserted in debug builds); there is no mutex inside. A host with several acquirers serializes them through `exclusive`.
  - **`Acquire(request, preferEpoch, info)`**: a backing is reusable when it has no lease, no binding consumer and no readback pin,
    and `clock.Completed() >= safeAt`. Among those it prefers the highest `contentEpoch <= preferEpoch` (the least catch-up), else
    it allocates; it releases free backings of other classes and spares past `spareFree`. The lease is empty only when
    `maxPerClass` is reached: the caller suspends through `SubscribeAvailability(identity, wake)`, which runs once a backing may be
    reusable (a lease returned, a pin released, the clock passing a free backing's `safeAt`; `ArtifactSuspension::Capacity`).
  - **`OldestContentEpoch()`**: the oldest write position a backing in circulation holds, ignoring backings that hold nothing:
    a host change journal's trim floor. Also `PinBindingConsumer` (a binding consumer's pin, refused for a backing already retired),
    `Count()` (census), `Trim()` and `Visit()`.
- **`BackingLease`**: copyable (each copy counts); the last one released, on any thread, returns the backing lock-free through a
  Treiber return stack the acquirer drains. `Bind(safeAt)` (any thread, max-merged): not reused before the clock reaches `safeAt`,
  so a frame binds the point that retires with it and the backing stays immutable for the GPU after the last lease goes.
- **`PublishedWords.h`**: a structured buffer of words published whole when they change, each version in a pooled backing of its own.
  `Publish(uploads, words)` returns the version to hold and its SRV index. Several may share a pool.
- **`GraphHostBackings.h`**: default pool hooks for a graph host (`GraphHostBackingHooks`: allocate without an ECS entity, retire on
  the host's cleanup lane) and the pool defaults `PerFrameSpares(framesInFlight)`, `PerFrameCopies(asked, framesInFlight)` and
  `BackingShrinkPolicy(BackingShrink)`.
- **`RecordingPools.h`** (std and ORG's `EventQueue` only): `BumpArena` (a frame slot's CPU memory in chunks that never move, reset
  at the slot's retirement), `ResetPools<Pool>` (pools reset off the owning thread through a host `Defer` callback; any thread
  hands in, one takes) and `RecordingSlot<Pool>` (an arena per worker plus one pool; `Retire` resets the arenas and recycles the
  pool). **`SecondaryListPool.h`**: the pool of secondary command lists from one allocator that `RecordingSlot` holds.
- **`VersionedBufferBuild.h`**: `VersionedBufferBuildInput` (the predecessor, the host's `changedSince` and `emitDelta`;
  `backingPool` required; the host's identity as an opaque `tag`) and `PublishedBufferVersion` (owns its backing's lease;
  `hostState` for host-seeded state that holds no consumer pin). `BuildVersionedBuffer(input, context)` acquires (the
  predecessor's class for a Patch, a grown class for a Replace, preferring the backing nearest the predecessor's sequence),
  GPU-copies what that backing lacks of the predecessor, uploads the delta as `PooledBackingLease` writes, sets `contentEpoch`,
  and returns Ready with a readiness token, or Suspended on an exhausted pool; it never throws. `TokenForTickets` is the one
  readiness token over upload tickets. The host keeps the change journal.
- **`Async/VersionedBufferProducer.h`**: `RegisterVersionedBufferProducer<Binding>(graph, kinds, lane, domain, taskName, hooks)`
  runs `BuildVersionedBuffer` as graph work (modelled on `RegisterVersionGrowthProducer`): ready with its uploads, suspended
  (`Capacity`) until the pool's availability wakes the graph. Hooks: `decorate` (seeds `hostState` before the version is frozen)
  and `wrap` (the artifact payload; BasicRenderer: a `RendererStateFragmentArtifact`).
- **`Async/ArtifactPosts.h`**: one poster's requests that are each made once, at an address of their own. `PostVersionGrowth` and
  `PostVersionedBuffer` post through it.
- **`Async/VersionedBufferPosts.h`**: `PostVersionedBuffer` posts one version of that producer (lock-free, without a `wrap` hook) at
  an address of its own, and runs the poster's `done` on its lane at GPU readiness with the version or why there is none.
- **`Async/WindowGates.h`**: a resource's window made as graph work, a newer revision replacing an unstarted one, and gates that run a
  request once a window reaches a revision and is GPU ready (`ReadyGateAtLeast`), each released after it ran.
- **`Passes/IndirectRuns.h`**: CPU-recorded indirect draws coalesced into runs of one pipeline (`IndirectRunCounts`,
  `IndirectRunWriter` on the host's bucket binder, `RecordIndirectRuns`), and `OrderBySlabs` for depth-only draw order. The host
  keeps its draw record's layout. `ORGIndirectRunsTests` needs no device.
- **`shaders/OrgResources.hlsli`**: one resource list per shader, expanded to register-bound declarations (FXC) or push-block
  handles read from the descriptor heap (`ORG_BINDLESS`). Its C++ side is OpenRenderGraph's `Render/ShaderBindings.h`.

The buffer tests are in `tests/Buffers`. `ORGBufferPoolTests` needs only these headers (the clock and pool, and the public
headers' self-containment). `ORGRetirementTests` (the recording pools and the pool defaults) also needs
OpenRenderGraph's header-only `EventQueue.h` (`ORG_RETIREMENT_TEST_ORG_INCLUDE`). `ORGBufferBuildTests` (`BuildVersionedBuffer` through a recording upload service) also needs
OpenRenderGraph's third-party headers (e.g. a host's vcpkg tree) and the Vulkan SDK; it is skipped without them.

```sh
cmake -S tests/Buffers -B build/buffers-tests
cmake --build build/buffers-tests --config Release
ctest --test-dir build/buffers-tests -C Release --output-on-failure
```

The only mandatory library dependency is `BasicRHI::BasicRHI`. DXC is discovered from `dxcapi.h`, loaded dynamically, and can be disabled with `ORG_MODULE_SERVICES_ENABLE_DXC=OFF`. Vulkan headers and libraries are not required unless a host separately enables a Vulkan implementation.

Consumers use the exported `ORGModuleServices::ORGModuleServices` CMake target. Hosts install these services into their graph execution context; graph scheduling remains entirely owned by ORG.

## Dynamic buffers

`Buffers/DynamicBuffer.h` (`org::DynamicBuffer`, moved from BasicRenderer): a GPU buffer of rows that grows, with views
(`Buffers/BufferView.h`) handed out per allocation, paged allocation, a CPU shadow, bulk writes and asynchronous reserves. A host
can attach a backing pool and journal so its versions publish through the versioned-buffer pool above
(`SetVersionedGraphBackingPool`, `CaptureVersionedGraphState`). `Buffers/StructuredBackingFlags.h` gives the flags a structured
buffer of a stride needs on D3D12 (a resource of its own when the stride does not divide 512). BasicRenderer keeps forwarding
headers at `BasicRenderer/Extensions/Buffers/`.
