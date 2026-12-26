#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rhi.h>

#include "Render/PipelineState.h"
#include "Render/QueueKind.h"

#include <ORGModuleServices/Modules/ModuleRootAbi.h>
#include <ORGModuleServices/Modules/ModuleRootLayout.h>
#include <ORGModuleServices/PathText.h>

// A module's pipelines and command signatures, declared by description and built by the host on the module shader ABI v1
// layouts (ModuleRootAbi.h). The descriptions cover what BasicRenderer's br::ComputePipelineDesc, br::GraphicsPipelineDesc
// and br::CommandSignatureDesc take on the standard layouts, in BasicRHI types, so BasicRenderer implements this over its
// PipelineLibrary with a field-for-field copy.
//
// Shaders: a module registers its shader root, a virtual path prefix naming its shader directory, and names its shaders
// under that prefix ("HairShaders/hairSimulate.hlsl"). A path under no registered prefix is the host's own (a host's
// fullscreen vertex shader). The host's program compiler resolves the prefix, both for the shader and for its
// #includes, and scans the module's named slots (ResourceDescriptorIndex(<name>)) accepting the root's slot prefixes.
namespace org::modules {

struct PipelineShaderDefine {
    std::wstring name;
    std::wstring value;
};

// An empty target takes the stage's default (cs_6_6, vs_6_6, ...).
struct PipelineShaderSource {
    std::wstring path;
    std::wstring entry;
    std::wstring target;
};

// On the ABI v1 compute layout.
struct ComputePipelineDesc {
    PipelineShaderSource shader;
    std::string name;
    std::vector<PipelineShaderDefine> defines;
};

// On the ABI v1 graphics layout. An absent state is not given to the device, which leaves it to the backend's defaults;
// topology is always given (TriangleList unless set).
struct GraphicsPipelineDesc {
    std::optional<PipelineShaderSource> vertex;
    std::optional<PipelineShaderSource> amplification;
    std::optional<PipelineShaderSource> mesh;
    std::optional<PipelineShaderSource> pixel;
    std::string name;
    std::vector<PipelineShaderDefine> defines;
    std::optional<rhi::RasterState> raster;
    std::optional<rhi::BlendState> blend;
    std::optional<rhi::DepthStencilState> depth;
    std::optional<rhi::RenderTargets> renderTargets;
    std::optional<rhi::Format> depthFormat;
    std::optional<rhi::SampleDesc> sample;
    std::optional<rhi::PrimitiveTopology> topology;
};

// A work graph program on the ABI v1 compute layout, its nodes in one shader library (target lib_6_8 unless set; the entry is
// unused). Exports and entry points name the library's node functions and nodes.
struct WorkGraphPipelineDesc {
    struct EntryPoint {
        std::string node;
        uint32_t arrayIndex = 0;
    };
    PipelineShaderSource library;
    std::vector<PipelineShaderDefine> defines;
    std::vector<std::string> exports;
    std::vector<EntryPoint> entryPoints;
    std::string programName;
    rhi::WorkGraphFlags flags = rhi::WorkGraphFlags::WorkGraphFlagsIncludeAllAvailableNodes;
    std::string name;
};

// A built work graph program and its descriptor slots: a payload with no pipeline whose resources and layout resolve from a
// pass's declarations as a pipeline's do (bind the layout, then the slots' indices, then dispatch the graph).
struct ModuleWorkGraph {
    std::shared_ptr<rhi::WorkGraphPtr> graph;
    std::shared_ptr<const org::PipelineStatePayload> slots;
    explicit operator bool() const noexcept { return graph && slots; }
};

// A work graph program building in the background (IModulePipelineService::RequestWorkGraph). Copies share the build. Poll
// Ready() and take the result once it is; the build keeps running if every copy is dropped first (its destructor waits).
class ModuleWorkGraphRequest {
public:
    ModuleWorkGraphRequest() = default;
    explicit ModuleWorkGraphRequest(std::shared_future<ModuleWorkGraph> build) : m_build(std::move(build)) {}

    // Whether a build was requested.
    explicit operator bool() const noexcept { return m_build.valid(); }
    // Whether the build finished (it may have failed: the result is then empty).
    bool Ready() const {
        return m_build.valid() && m_build.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    }
    // The built program; waits for a build still running. Empty when none was requested or the build failed.
    ModuleWorkGraph Result() const { return m_build.valid() ? m_build.get() : ModuleWorkGraph{}; }

private:
    std::shared_future<ModuleWorkGraph> m_build;
};

// A command signature on an ABI v1 layout. A Constant argument writes the indirect root parameter
// (abi::IndirectCommandSignatureRootSignatureIndex).
struct CommandSignatureDesc {
    std::vector<rhi::IndirectArg> args;
    uint32_t byteStride = 0;
    abi::ModuleLayoutKind layout = abi::ModuleLayoutKind::Compute;
    bool unorderedSequences = false;
    bool explicitPreprocess = false;
    std::string name;
};

// A host with OMS programs maps the prefix onto a virtual include prefix (Programs/ShaderIncludePrefixes.h) and the slot
// prefixes onto the slot scan's accepted prefixes.
struct ShaderRootDesc {
    std::string virtualPrefix;               // "HairShaders/": forward slashes; a missing trailing '/' is added
    std::filesystem::path directory;         // what the prefix stands for
    std::vector<std::string> slotPrefixes;   // the module's named-slot prefixes ("Hair::"), accepted by the slot scan
};

// The host's side of a pipeline handle: its build, which an asynchronous build landing or a shader reload replaces.
// BasicRenderer wraps a br::PipelineState.
class IPipelineSource {
public:
    virtual ~IPipelineSource() = default;
    // The built payload, waiting for a build in flight. Throws when there is none.
    virtual std::shared_ptr<const org::PipelineStatePayload> Bound() const = 0;
    // The current payload, built or not, without waiting. Only compared: it identifies the build.
    virtual const org::PipelineStatePayload* Peek() const noexcept = 0;
    // One device's current payload, or null when that device has none (yet). A host with one device may leave the default,
    // which answers for every device with the primary's built payload (Bound: it waits, and throws when there is none).
    virtual std::shared_ptr<const org::PipelineStatePayload> PayloadFor(org::BackendInstanceId) const { return Bound(); }
    // Whether the primary device's build is ready to bind without waiting. A pipeline a graph build declared (DeclarePipeline)
    // is ready by the graph's first frame, so the default answers true; a requested one (RequestPipeline) answers its build.
    virtual bool Ready() const noexcept { return true; }
    // Whether the primary device's build failed: it is not ready and nothing is building it, so waiting for it would not end. A
    // shader reload may still build it. The default suits a host that throws on a failed build.
    virtual bool Failed() const noexcept { return false; }
};

// The host's side of a command signature handle. BasicRenderer wraps a br::CommandSignatureState.
class ICommandSignatureSource {
public:
    virtual ~ICommandSignatureSource() = default;
    // The primary device's signature. Throws when there is none.
    virtual std::shared_ptr<const rhi::CommandSignaturePtr> Primary() const = 0;
};

// A declared pipeline. Copies share the source. Declare it in a pass's Declare and bind it in Record: it converts to what
// org::RecordingContext::BindComputePipeline and BindGraphicsPipeline take.
class ModulePipeline {
public:
    ModulePipeline() = default;
    explicit ModulePipeline(std::shared_ptr<const IPipelineSource> source) : m_source(std::move(source)) {}

    // Whether the host declared it; a declared pipeline may still be building.
    explicit operator bool() const noexcept { return static_cast<bool>(m_source); }
    // Whether it can be bound now without waiting (IPipelineSource::Ready). False when none was declared.
    bool Ready() const noexcept { return m_source && m_source->Ready(); }
    // Whether its build failed (IPipelineSource::Failed). False when none was declared.
    bool Failed() const noexcept { return m_source && m_source->Failed(); }

    std::shared_ptr<const org::PipelineStatePayload> Bound() const {
        if (!m_source) throw std::runtime_error("ModulePipeline: no pipeline was declared");
        return m_source->Bound();
    }
    operator std::shared_ptr<const org::PipelineStatePayload>() const { return Bound(); }

    const org::PipelineStatePayload* PeekPayload() const noexcept { return m_source ? m_source->Peek() : nullptr; }
    // One device's current payload (IPipelineSource::PayloadFor); null when none was declared.
    std::shared_ptr<const org::PipelineStatePayload> PayloadFor(org::BackendInstanceId device) const {
        return m_source ? m_source->PayloadFor(device) : nullptr;
    }
    uint64_t GetGeneration() const noexcept {
        const auto* payload = PeekPayload();
        return payload ? payload->generation : 0;
    }
    // Stable for the pipeline's life and shared by copies.
    const void* Identity() const noexcept { return m_source.get(); }

private:
    std::shared_ptr<const IPipelineSource> m_source;
};

// A declared command signature: it converts to what org::RecordingContext::ExecuteIndirect takes.
class ModuleCommandSignature {
public:
    ModuleCommandSignature() = default;
    explicit ModuleCommandSignature(std::shared_ptr<const ICommandSignatureSource> source) : m_source(std::move(source)) {}

    explicit operator bool() const noexcept { return static_cast<bool>(m_source); }

    std::shared_ptr<const rhi::CommandSignaturePtr> Primary() const {
        if (!m_source) throw std::runtime_error("ModuleCommandSignature: no command signature was declared");
        return m_source->Primary();
    }
    operator std::shared_ptr<const rhi::CommandSignaturePtr>() const { return Primary(); }

private:
    std::shared_ptr<const ICommandSignatureSource> m_source;
};

// For a typed pass's Revision, as BasicRenderer's br::render::AppendPipelineRevision: the pipeline's build, so a kept
// recording is not replayed with a payload a build or reload replaced.
inline void AppendPipelineRevision(std::vector<uint64_t>& out, const ModulePipeline& pipeline) {
    out.push_back(reinterpret_cast<uintptr_t>(pipeline.PeekPayload()));
    out.push_back(pipeline.GetGeneration());
}

class IModulePipelineService {
public:
    static constexpr std::string_view kId = "org.modules.pipelines";

    virtual ~IModulePipelineService() = default;

    // Registers a module's shader root. Registering a prefix again with the same directory is accepted; another directory
    // for a registered prefix is refused. Returns false when refused.
    virtual bool RegisterShaderRoot(const ShaderRootDesc& root) = 0;

    // Declaring the same description again returns the same pipeline, so call these from a pass's Declare. The host waits
    // for every pipeline a graph build declared before the graph's first frame. An empty handle when the host cannot.
    virtual ModulePipeline DeclarePipeline(const ComputePipelineDesc& desc) = 0;
    virtual ModulePipeline DeclarePipeline(const GraphicsPipelineDesc& desc) = 0;
    virtual ModuleCommandSignature DeclareCommandSignature(const CommandSignatureDesc& desc) = 0;

    // A pipeline built on demand: the build starts now and nothing waits for it, not the graph build either. Bind it only once
    // ModulePipeline::Ready() (a pass skips the work that needs it until then), so call these where the variants a frame
    // needs become known (a pass's Prepare, say). Requesting the same description again returns the same pipeline, and a
    // description a pass also declares is the same pipeline. An empty handle when the host cannot build on demand.
    virtual ModulePipeline RequestPipeline(const ComputePipelineDesc& desc) { (void)desc; return {}; }
    virtual ModulePipeline RequestPipeline(const GraphicsPipelineDesc& desc) { (void)desc; return {}; }

    // Builds a work graph program now, waiting for its compile; each call builds anew (a reload calls it again). An empty
    // result when the host has no work graphs or the build failed (the host reports why).
    virtual ModuleWorkGraph BuildWorkGraph(const WorkGraphPipelineDesc& desc) { (void)desc; return {}; }
    // Builds a work graph program in the background: nothing waits for it. Poll the request's Ready() (a pass's Update, say)
    // and keep the program it replaces until then. A host without background builds builds it now.
    virtual ModuleWorkGraphRequest RequestWorkGraph(const WorkGraphPipelineDesc& desc) {
        std::promise<ModuleWorkGraph> built;
        built.set_value(BuildWorkGraph(desc));
        return ModuleWorkGraphRequest(built.get_future().share());
    }
};

inline ComputePipelineDesc ComputePipeline(std::wstring path, std::wstring entry, std::string name,
    std::vector<PipelineShaderDefine> defines = {}) {
    ComputePipelineDesc desc;
    desc.shader = { std::move(path), std::move(entry), {} };
    desc.name = std::move(name);
    desc.defines = std::move(defines);
    return desc;
}

// A plain dispatch: three uints (D3D12_DISPATCH_ARGUMENTS) per command.
inline CommandSignatureDesc RawDispatchCommandSignature() {
    CommandSignatureDesc desc;
    rhi::IndirectArg dispatch{};
    dispatch.kind = rhi::IndirectArgKind::Dispatch;
    desc.args = { dispatch };
    desc.byteStride = 3u * sizeof(uint32_t);
    desc.name = "RawDispatch";
    return desc;
}

// A dispatch whose command starts with constantCount constants for the indirect root parameter.
inline CommandSignatureDesc ConstantsDispatchCommandSignature(uint32_t constantCount, uint32_t byteStride, std::string name) {
    CommandSignatureDesc desc;
    rhi::IndirectArg constants{};
    constants.kind = rhi::IndirectArgKind::Constant;
    constants.u.rootConstants = { abi::IndirectCommandSignatureRootSignatureIndex, 0, constantCount };
    rhi::IndirectArg dispatch{};
    dispatch.kind = rhi::IndirectArgKind::Dispatch;
    desc.args = { constants, dispatch };
    desc.byteStride = byteStride;
    desc.name = std::move(name);
    return desc;
}

// A module's registration of its own shader root with the host, from the folder the host staged the module's shaders in.
// An empty directory registers nothing: the host registered the root itself. Throws std::invalid_argument when the host
// refuses the root (the prefix is registered for another folder).
inline void RegisterModuleShaderRoot(IModulePipelineService& pipelines, std::string_view virtualPrefix, std::filesystem::path directory,
    std::vector<std::string> slotPrefixes = {}) {
    if (directory.empty()) return;
    ShaderRootDesc root;
    root.virtualPrefix = std::string(virtualPrefix);
    root.directory = std::move(directory);
    root.slotPrefixes = std::move(slotPrefixes);
    if (!pipelines.RegisterShaderRoot(root)) {
        throw std::invalid_argument("the host refused the shader root '" + root.virtualPrefix + "' at '" + PathText(root.directory) + "'");
    }
}

} // namespace org::modules
