#include <ORGModuleServices/Programs/RasterProgram.h>

#include <ORGModuleServices/PathText.h>
#include <ORGModuleServices/PipelineRegistry.h>
#include <ORGModuleServices/Programs/ProgramBuild.h>
#include <ORGModuleServices/Programs/ShaderTarget.h>
#include <ORGModuleServices/ShaderCompiler.h>

#include "Render/LatchBlock.h"
#include "Render/PreparedPass.h"
#include "Render/ResourceUseDeclaration.h"
#include "Resources/Buffers/Buffer.h"

#include <rhi_notes.h>

#include <algorithm>
#include <filesystem>
#include <format>
#include <map>
#include <mutex>
#include <string_view>

namespace org::services {

namespace {

namespace build = program_build;

// Logs each reason a draw was skipped once.
class SkipLog {
public:
    void Report(std::string_view reason, std::string_view detail) {
        {
            const std::scoped_lock lock(mutex);
            if (const auto found = counts.find(reason); found != counts.end()) {
                ++found->second;
                return;
            }
            counts.emplace(std::string(reason), 1);
        }
        build::Log(ProgramLogLevel::Warning, detail.empty() ? std::format("raster program: a draw was not recorded: {}", reason)
                                                            : std::format("raster program: a draw was not recorded: {}, {}", reason, detail));
    }

private:
    std::mutex mutex;
    std::map<std::string, std::uint64_t, std::less<>> counts;
};

#if defined(ORG_MODULE_SERVICES_HAS_DXC)
// Kept for the registry's rebuilds.
struct PipelineState {
    rhi::RasterState raster{};
    rhi::DepthStencilState depth{};
    rhi::BlendState blend{};
    rhi::RenderTargets targets{};
    rhi::Format depthFormat = rhi::Format::Unknown;
    rhi::PrimitiveTopology topology = rhi::PrimitiveTopology::TriangleList;
};

PipelineState StateOf(const RasterProgram::Desc& desc) {
    PipelineState state{};
    state.raster = desc.raster;
    state.depth = desc.depth;
    state.depthFormat = desc.depthFormat;
    state.topology = desc.topology;
    state.blend.alphaToCoverage = desc.alphaToCoverage;
    state.blend.numAttachments = static_cast<std::uint32_t>(desc.targets.size());
    state.targets.count = static_cast<std::uint32_t>(desc.targets.size());
    for (std::size_t i = 0; i < desc.targets.size(); ++i) {
        state.targets.formats[i] = desc.targets[i].format;
        state.blend.attachments[i] = desc.targets[i].blend;
        // Independent blending only when the targets differ, since one state for all works on every backend.
        const auto& a = state.blend.attachments[i];
        const auto& b = state.blend.attachments[0];
        if (a.enable != b.enable || a.srcColor != b.srcColor || a.dstColor != b.dstColor || a.colorOp != b.colorOp || a.srcAlpha != b.srcAlpha ||
            a.dstAlpha != b.dstAlpha || a.alphaOp != b.alphaOp || a.writeMask != b.writeMask)
            state.blend.independentBlend = true;
    }
    return state;
}

// label names the pipeline's debugging dumps.
rhi::PipelinePtr CreateRasterPipeline(rhi::Device device, rhi::PipelineLayoutHandle layoutHandle, const PipelineState& state,
    const std::vector<std::byte>& vertexBinary, const std::string& vertexEntry, const std::vector<std::byte>& pixelBinary, const std::string& pixelEntry,
    const std::string& label) {
    const rhi::SubobjLayout layout{ layoutHandle };
    // DXC keeps the HLSL entry points' names in the SPIR-V.
    const rhi::SubobjShader vertex{ rhi::ShaderStage::Vertex, { vertexBinary.data(), static_cast<std::uint32_t>(vertexBinary.size()) }, vertexEntry };
    const rhi::SubobjShader pixel{ rhi::ShaderStage::Pixel, { pixelBinary.data(), static_cast<std::uint32_t>(pixelBinary.size()) }, pixelEntry };
    const rhi::SubobjRaster raster{ state.raster };
    const rhi::SubobjDepth depth{ state.depth };
    const rhi::SubobjBlend blend{ state.blend };
    const rhi::SubobjRTVs targets{ state.targets };
    const rhi::SubobjDSV depthFormat{ state.depthFormat };
    const rhi::SubobjPrimitiveTopology topology{ state.topology };
    const rhi::SubobjInputLayout input{};  // no vertex buffers, positions come from SV_VertexID
    const rhi::PipelineStreamItem items[] = {
        rhi::Make(layout),
        rhi::Make(vertex),
        rhi::Make(pixel),
        rhi::Make(raster),
        rhi::Make(depth),
        rhi::Make(blend),
        rhi::Make(targets),
        rhi::Make(depthFormat),
        rhi::Make(topology),
        rhi::Make(input),
    };
    const auto& labelPipelines = CurrentProgramEnvironment().labelPipelines;
    if (labelPipelines)
        labelPipelines(label.c_str());
    rhi::PipelinePtr pipeline;
    const auto result = device.CreatePipeline(items, static_cast<std::uint32_t>(std::size(items)), pipeline);
    if (labelPipelines)
        labelPipelines(nullptr);
    if (result != rhi::Result::Ok)
        return {};
    return pipeline;
}

struct Stages {
    std::string vertexSource, pixelSource;
    std::wstring vertexEntry, pixelEntry;
    ProgramDefines vertexDefines, pixelDefines;
    std::string label;
    std::string vertexText, pixelText;
    std::wstring languageVersion = L"2021";
};

// A stage's generated text when it has one, else its file.
std::vector<std::byte> StageBytes(const std::filesystem::path& path, const std::string& text) {
    if (text.empty())
        return build::ReadSource(path);
    const auto* data = reinterpret_cast<const std::byte*>(text.data());
    return { data, data + text.size() };
}

ShaderCompileRequest StageRequest(const std::filesystem::path& path, std::span<const std::byte> source, const std::wstring& entry, const wchar_t* target,
    const Stages& stages) {
    const bool vertex = std::wstring_view(target).starts_with(L"vs_");
    auto request = build::MakeRequest(path, source, entry, target, vertex ? stages.vertexDefines : stages.pixelDefines);
    request.languageVersion = stages.languageVersion;
    return request;
}

// Recompiles both stages off the owner thread and makes a new pipeline, under the program's own layout unless the new build binds
// other push tables. The program is held weakly, so one released meanwhile is skipped.
LiveRebuild RebuildRaster(std::weak_ptr<const RasterProgram> weakProgram, rhi::Device device, PipelineState state, Stages stages) {
    return [weakProgram = std::move(weakProgram), device, state, stages = std::move(stages)](const LiveRebuildRequest& request, LiveRebuildDone done) {
        auto* compiler = build::Compiler();
        const auto vertexPath = build::SourcePath(stages.vertexSource);
        const auto pixelPath = build::SourcePath(stages.pixelSource);
        auto vertexSource = std::make_shared<std::vector<std::byte>>(StageBytes(vertexPath, stages.vertexText));
        auto pixelSource = std::make_shared<std::vector<std::byte>>(StageBytes(pixelPath, stages.pixelText));
        if (!compiler || vertexSource->empty() || pixelSource->empty())
            return done({ .error = compiler ? std::format("missing shader source for {}", stages.label) : std::string("no runtime shader compiler") });
        auto vertexCompile = StageRequest(vertexPath, *vertexSource, stages.vertexEntry, L"vs_6_6", stages);
        vertexCompile.abandoned = request.superseded;
        vertexCompile.background = true;
        // A memory-cache hit completes inline on this thread.
        (void)compiler->CompileAsync(std::move(vertexCompile),
            [compiler, weakProgram, device, state, stages, request, done, pixelPath, pixelSource](const ShaderArtifact& vertex) {
                if (request.Superseded())
                    return done({ .error = "superseded by a newer reload" });
                if (!vertex)
                    return done({ .error = std::format("{} build of {}'s vertex stage failed:\n{}", ShaderFormatName(build::Format()), stages.label,
                                      vertex.diagnostics.substr(0, 2000)) });
                auto pixelCompile = StageRequest(pixelPath, *pixelSource, stages.pixelEntry, L"ps_6_6", stages);
                pixelCompile.abandoned = request.superseded;
                pixelCompile.background = true;
                (void)compiler->CompileAsync(std::move(pixelCompile),
                    [weakProgram, device, state, stages, request, done, vertexBinary = vertex.binary](const ShaderArtifact& pixel) {
                        if (request.Superseded())
                            return done({ .error = "superseded by a newer reload" });
                        if (!pixel)
                            return done({ .error = std::format("{} build of {}'s pixel stage failed:\n{}", ShaderFormatName(build::Format()), stages.label,
                                              pixel.diagnostics.substr(0, 2000)) });
                        const std::uint64_t fingerprint = build::HashBinaries(vertexBinary, pixel.binary);
                        if (fingerprint == request.fingerprint && !request.force)
                            return done({ .fingerprint = fingerprint });
                        const auto program = weakProgram.lock();
                        if (!program)
                            return done({ .fingerprint = request.fingerprint });  // released, nothing binds it
                        auto version = std::make_shared<build::ProgramVersion>();
                        const auto tables = build::BoundPushTableRanges({ vertexBinary, pixel.binary }, program->constantWords, rhi::ShaderStage::AllGraphics);
                        if (!build::SameTables(tables, program->tables) &&
                            build::CreateProgramLayout(device, program->constantWords, tables, rhi::ShaderStage::AllGraphics, version->layout) != rhi::Result::Ok)
                            return done({ .error = std::format("the pipeline layout ({}) could not be created", stages.label) });
                        version->pipeline = CreateRasterPipeline(device, (version->layout ? version->layout : program->layout)->GetHandle(), state, vertexBinary,
                            build::Narrow(stages.vertexEntry), pixel.binary, build::Narrow(stages.pixelEntry), stages.label);
                        if (!version->pipeline)
                            return done({ .error = std::format("the raster pipeline ({}) could not be created", stages.label) });
                        done({ .payload = std::move(version), .fingerprint = fingerprint });
                    });
            });
    };
}

// Compiles one stage now, blocking. Empty and logged on failure.
std::vector<std::byte> CompileStage(ShaderCompiler& compiler, const std::string& source, const std::string& text, const std::wstring& entry,
    const wchar_t* target, const Stages& stages, ProgramLogLevel failureLevel = ProgramLogLevel::Error) {
    const auto path = build::SourcePath(source);
    const auto bytes = StageBytes(path, text);
    if (bytes.empty()) {
        build::Log(ProgramLogLevel::Error, std::format("Missing shader source {}", PathText(path)));
        return {};
    }
    // The compile runs on this thread. A host may route the compiler's submitter to a queue of its own bulk work,
    // and a build waiting there would wait behind all of it.
    const auto artifact = compiler.CompileHere(StageRequest(path, bytes, entry, target, stages));
    if (!artifact) {
        build::Log(failureLevel,
            std::format("{} build of {} ({}) failed:\n{}", ShaderFormatName(build::Format()), source, build::Narrow(entry), artifact.diagnostics.substr(0, 2000)));
        return {};
    }
    return artifact.binary;
}

// Resolves the desc's defines now, unless they were resolved where it was queued.
Stages StagesOf(const RasterProgram::Desc& desc) {
    return { desc.vertexSource, desc.pixelSource, desc.vertexEntry, desc.pixelEntry,
        !desc.vertexStageDefines.empty() ? desc.vertexStageDefines :
        desc.commonDefines               ? build::WithCommonDefines(desc.defines, L"vs_6_6") :
                                           desc.defines,
        !desc.pixelStageDefines.empty() ? desc.pixelStageDefines :
        desc.commonDefines              ? build::WithCommonDefines(desc.defines, L"ps_6_6") :
                                          desc.defines,
        std::format("{} ({})", PathText(std::filesystem::path(desc.pixelSource).stem()), build::Narrow(desc.pixelEntry)), desc.vertexText, desc.pixelText,
        desc.languageVersion };
}
#endif

const build::ProgramVersion& RasterVersionOf(const PipelineVersion& version) {
    return *static_cast<const build::ProgramVersion*>(version.payload.get());
}

} // namespace

bool RasterProgram::CompileStages(const Desc& desc) {
#if defined(ORG_MODULE_SERVICES_HAS_DXC)
    auto* compiler = build::Compiler();
    if (!compiler)
        return false;
    const Stages stages = StagesOf(desc);
    // A precompile failure is only a warning. A Load that needs it logs its own error.
    return !CompileStage(*compiler, stages.vertexSource, stages.vertexText, stages.vertexEntry, L"vs_6_6", stages, ProgramLogLevel::Warning).empty() &&
           !CompileStage(*compiler, stages.pixelSource, stages.pixelText, stages.pixelEntry, L"ps_6_6", stages, ProgramLogLevel::Warning).empty();
#else
    (void)desc;
    return false;
#endif
}

rhi::PipelineHandle RasterProgram::Pipeline(const org::RecordingContext& recording) const {
    // Non-owning. The recording's pin keeps the version.
    const auto& versionFor = CurrentProgramEnvironment().versionFor;
    return RasterVersionOf(*(versionFor ? versionFor(*slot, recording) : slot->Current())).pipeline->GetHandle();
}

rhi::PipelineLayoutHandle RasterProgram::Layout(const org::RecordingContext& recording) const {
    const auto& versionFor = CurrentProgramEnvironment().versionFor;
    const auto& own = RasterVersionOf(*(versionFor ? versionFor(*slot, recording) : slot->Current())).layout;
    return (own ? own : layout)->GetHandle();
}

std::shared_ptr<const RasterProgram> RasterProgram::Load(rhi::Device device, const Desc& desc) {
#if defined(ORG_MODULE_SERVICES_HAS_DXC)
    // A depth-only program is allowed, for depth clears drawn as a program.
    if ((desc.targets.empty() && desc.depthFormat == rhi::Format::Unknown) || desc.targets.size() > 8) {
        build::Log(ProgramLogLevel::Error, std::format("{}: a raster program needs 1 to 8 colour targets, or none with a depth format, not {}",
                                               desc.pixelSource, desc.targets.size()));
        return {};
    }
    auto* compiler = build::Compiler();
    if (!compiler) {
        build::Log(ProgramLogLevel::Warning, std::format("{}: no runtime shader compiler", desc.pixelSource));
        return {};
    }
    const auto& registryOf = CurrentProgramEnvironment().registry;
    auto* registry = registryOf ? registryOf() : nullptr;
    if (!registry) {
        build::Log(ProgramLogLevel::Error, std::format("{}: no pipeline registry", desc.pixelSource));
        return {};
    }
    // Read before the sources, so a reload that starts after rebuilds it.
    const std::uint64_t builtFor = registry->SourcesGeneration();
    // Resolved once here, so a hot reload compiles the same permutation.
    const Stages stages = StagesOf(desc);
    const auto vertex = CompileStage(*compiler, stages.vertexSource, stages.vertexText, stages.vertexEntry, L"vs_6_6", stages);
    const auto pixel = vertex.empty() ? std::vector<std::byte>{} : CompileStage(*compiler, stages.pixelSource, stages.pixelText, stages.pixelEntry, L"ps_6_6", stages);
    if (vertex.empty() || pixel.empty())
        return {};

    auto program = std::make_shared<RasterProgram>();
    program->constantWords = desc.constantWords;
    program->targetCount = static_cast<std::uint32_t>(desc.targets.size());
    program->hasDepth = desc.depthFormat != rhi::Format::Unknown;
    program->topology = desc.topology;
    // The bound push tables either stage declares (ProgramBuild.h).
    program->tables = build::BoundPushTableRanges({ vertex, pixel }, desc.constantWords, rhi::ShaderStage::AllGraphics);
    if (build::CreateProgramLayout(device, desc.constantWords, program->tables, rhi::ShaderStage::AllGraphics, program->layout) != rhi::Result::Ok) {
        build::Log(ProgramLogLevel::Error, std::format("{}: the pipeline layout could not be created", stages.label));
        return {};
    }
    const auto state = StateOf(desc);
    auto pipeline = CreateRasterPipeline(device, program->layout->GetHandle(), state, vertex, build::Narrow(stages.vertexEntry), pixel,
        build::Narrow(stages.pixelEntry), stages.label);
    if (!pipeline) {
        build::Log(ProgramLogLevel::Error, std::format("{}: the raster pipeline could not be created", stages.label));
        return {};
    }
    rhi::IndirectArg draw[] = { { .kind = rhi::IndirectArgKind::Draw } };
    if (device.CreateCommandSignature(rhi::CommandSignatureDesc{ rhi::Span<rhi::IndirectArg>(draw, 1), sizeof(std::uint32_t) * 4 },
            program->layout->GetHandle(), program->drawSignature) != rhi::Result::Ok) {
        build::Log(ProgramLogLevel::Error, std::format("{}: the draw signature could not be created", stages.label));
        return {};
    }
    LivePipelineDesc live;
    live.id = std::format("{} + {}", desc.vertexSource, stages.label);
    // Generated stages have no file a reload could name.
    if (desc.vertexText.empty())
        live.sources.push_back(desc.vertexSource);
    if (desc.pixelText.empty())
        live.sources.push_back(desc.pixelSource);
    live.rebuild = RebuildRaster(program, device, state, stages);
    auto first = std::make_shared<build::ProgramVersion>();
    first->pipeline = std::move(pipeline);
    program->slot = registry->Register(std::move(live), std::move(first), build::HashBinaries(vertex, pixel), builtFor);
    return program;
#else
    (void)device;
    build::Log(ProgramLogLevel::Warning, std::format("{}: built without the module's shader compiler", desc.pixelSource));
    return {};
#endif
}

namespace {
// A skipped draw's reason, logged once.
SkipLog& Skipped() {
    static SkipLog skipped;
    return skipped;
}
bool SameSlot(const rhi::DescriptorSlot& a, const rhi::DescriptorSlot& b) noexcept {
    return a.index == b.index && a.heap.index == b.heap.index && a.heap.generation == b.heap.generation;
}
bool SameResource(rhi::ResourceHandle a, rhi::ResourceHandle b) noexcept { return a.index == b.index && a.generation == b.generation; }
} // namespace

bool RasterProgram::Attachments(org::RecordingContext& recording, const DrawDesc& draw, std::array<rhi::ColorAttachment, 8>& colours,
    rhi::DepthAttachment& depth) const {
    const auto skip = [&](std::string_view reason) {
        Skipped().Report(reason, draw.debugName ? draw.debugName : "");
        return false;
    };
    if (draw.colours.size() != targetCount)
        return skip(std::format("{} colour targets given, the program has {}", draw.colours.size(), targetCount));
    if ((draw.depth != nullptr) != hasDepth)
        return skip(hasDepth ? "no depth target given, the program has one" : "a depth target given, the program has none");
    if (draw.constants.size() > constantWords)
        return skip(std::format("{} constant words given, the program takes {}", draw.constants.size(), constantWords));
    if (!draw.viewport.width || !draw.viewport.height)
        return skip("an empty viewport");
    if (!slot)
        return skip("no pipeline slot");
    if (draw.indirectBuffer.valid() && !drawSignature)
        return skip("an indirect buffer without the program's draw signature");
    for (std::uint32_t i = 0; i < targetCount; ++i) {
        const auto& colour = draw.colours[i];
        if (!colour.view)
            return skip("a colour target without a view");
        auto& attachment = colours[i];
        attachment.rtv = recording.View(*colour.view);
        attachment.resource = recording.Resolve(*colour.view).GetHandle();
        attachment.loadOp = colour.load;
        attachment.storeOp = rhi::StoreOp::Store;
        attachment.clear.type = rhi::ClearValueType::Color;
        std::copy(colour.clear.begin(), colour.clear.end(), attachment.clear.rgba);
    }
    if (draw.depth) {
        if (!draw.depth->view)
            return skip("a depth target without a view");
        depth.dsv = recording.View(*draw.depth->view);
        depth.resource = recording.Resolve(*draw.depth->view).GetHandle();
        depth.readOnly = draw.depth->readOnly;
        depth.depthLoad = draw.depth->load;
        depth.depthStore = draw.depth->readOnly ? rhi::StoreOp::DontCare : rhi::StoreOp::Store;
        // The stencil is loaded and stored so a program that writes it keeps what it wrote. clearStencil clears it to 0.
        depth.stencilLoad = draw.depth->load == rhi::LoadOp::Clear && draw.depth->clearStencil ? rhi::LoadOp::Clear : rhi::LoadOp::Load;
        depth.stencilStore = rhi::StoreOp::Store;
        depth.clear.type = rhi::ClearValueType::DepthStencil;
        depth.clear.depthStencil.depth = draw.depth->clear;
        depth.clear.depthStencil.stencil = 0;
    }
    return true;
}

void RasterProgram::RecordDraw(org::RecordingContext& recording, const DrawDesc& draw) const {
    auto& commands = recording.Commands();
    // Set every draw, since the reference holds across the list's passes.
    commands.SetStencilRef(draw.stencilReference);
    if (draw.dynamicViewport)
        commands.SetViewports({ &*draw.dynamicViewport, 1 });
    if (draw.scissor) {
        // Clipped to the render area, which would clip it anyway.
        const auto& area = draw.viewport;
        const auto& rect = *draw.scissor;
        const std::int64_t left = (std::max)(static_cast<std::int64_t>(rect.x), static_cast<std::int64_t>(area.x));
        const std::int64_t top = (std::max)(static_cast<std::int64_t>(rect.y), static_cast<std::int64_t>(area.y));
        const std::int64_t right = (std::min)(static_cast<std::int64_t>(rect.x) + rect.width, static_cast<std::int64_t>(area.x) + area.width);
        const std::int64_t bottom = (std::min)(static_cast<std::int64_t>(rect.y) + rect.height, static_cast<std::int64_t>(area.y) + area.height);
        const rhi::ScissorRect clipped{ .x = static_cast<std::int32_t>(left),
            .y = static_cast<std::int32_t>(top),
            .width = static_cast<std::uint32_t>((std::max)(right - left, std::int64_t(0))),
            .height = static_cast<std::uint32_t>((std::max)(bottom - top, std::int64_t(0))) };
        commands.SetScissors({ &clipped, 1 });
    }
    if (!draw.constants.empty())
        commands.PushConstants(rhi::ShaderStage::AllGraphics, 0, 0, 0, static_cast<std::uint32_t>(draw.constants.size()), draw.constants.data());
    // Vulkan ends a query begun inside a pass in that same pass, so the count is this draw's alone.
    const bool counted = draw.occlusionPool.valid();
    if (counted)
        commands.BeginQuery(draw.occlusionPool, draw.occlusionIndex);
    if (draw.indirect && drawSignature) {
        const auto region = draw.indirect->At(recording.Run());
        if (auto* notes = rhi::notes::Current())
            notes->Source(draw.indirect->Name(), draw.indirectOffset, true);
        commands.ExecuteIndirect(drawSignature->GetHandle(), region.buffer->GetAPIResource().GetHandle(), region.offset + draw.indirectOffset, {}, 0, 1);
    } else if (draw.indirectBuffer.valid() && drawSignature)
        commands.ExecuteIndirect(drawSignature->GetHandle(), draw.indirectBuffer, draw.indirectBufferOffset, {}, 0, 1);
    else
        commands.Draw(draw.vertexCount, draw.instanceCount, 0, 0);
    if (counted)
        commands.EndQuery(draw.occlusionPool, draw.occlusionIndex);
}

namespace {
rhi::PassBeginInfo BeginInfo(std::span<rhi::ColorAttachment> colours, const rhi::DepthAttachment* depth, const RasterProgram::Viewport& area,
    const char* debugName) {
    rhi::PassBeginInfo begin{};
    begin.colors = { colours.data(), static_cast<std::uint32_t>(colours.size()) };
    begin.depth = depth;
    begin.x = area.x;
    begin.y = area.y;
    begin.width = area.width;
    begin.height = area.height;
    begin.minDepth = area.minDepth;
    begin.maxDepth = area.maxDepth;
    begin.debugName = debugName;
    return begin;
}
} // namespace

bool RasterProgram::Draw(org::RecordingContext& recording, const DrawDesc& draw) const {
    std::array<rhi::ColorAttachment, 8> colours{};
    rhi::DepthAttachment depth{};
    if (!Attachments(recording, draw, colours, depth))
        return false;
    auto& commands = recording.Commands();
    // BeginPass sets viewport 0 and the scissor to the render area. A draw's own replace them inside this pass.
    commands.BeginPass(BeginInfo({ colours.data(), targetCount }, draw.depth ? &depth : nullptr, draw.viewport, draw.debugName));
    commands.SetPrimitiveTopology(topology);
    commands.BindLayout(Layout(recording));
    commands.BindPipeline(Pipeline(recording));
    RecordDraw(recording, draw);
    commands.EndPass();
    return true;
}

bool RasterProgram::Draw(PassRun& run, const DrawDesc& draw) const {
    auto& recording = *run.m_recording;
    std::array<rhi::ColorAttachment, 8> colours{};
    rhi::DepthAttachment depth{};
    if (!Attachments(recording, draw, colours, depth))
        return false;
    auto& commands = recording.Commands();
    const auto sameArea = [&] {
        const auto& a = run.m_area;
        const auto& b = draw.viewport;
        return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height && a.minDepth == b.minDepth && a.maxDepth == b.maxDepth;
    };
    bool continues = run.m_open && run.m_colourCount == targetCount && run.m_hasDepth == (draw.depth != nullptr) && sameArea();
    for (std::uint32_t i = 0; continues && i < targetCount; ++i)
        continues = colours[i].loadOp == rhi::LoadOp::Load && SameSlot(colours[i].rtv, run.m_colours[i].rtv)
            && SameResource(colours[i].resource, run.m_colours[i].resource);
    if (continues && draw.depth)
        continues = depth.depthLoad == rhi::LoadOp::Load && depth.stencilLoad == rhi::LoadOp::Load && depth.readOnly == run.m_depth.readOnly
            && SameSlot(depth.dsv, run.m_depth.dsv) && SameResource(depth.resource, run.m_depth.resource);
    if (continues) {
        // The render area's viewport and scissor again, where the last draw replaced them and this one does not.
        if (run.m_viewportChanged && !draw.dynamicViewport) {
            const rhi::Viewport area{ static_cast<float>(run.m_area.x), static_cast<float>(run.m_area.y), static_cast<float>(run.m_area.width),
                static_cast<float>(run.m_area.height), run.m_area.minDepth, run.m_area.maxDepth };
            commands.SetViewports({ &area, 1 });
        }
        if (run.m_scissorChanged && !draw.scissor) {
            const rhi::ScissorRect area{ .x = static_cast<std::int32_t>(run.m_area.x), .y = static_cast<std::int32_t>(run.m_area.y),
                .width = run.m_area.width, .height = run.m_area.height };
            commands.SetScissors({ &area, 1 });
        }
    } else {
        run.End();
        commands.BeginPass(BeginInfo({ colours.data(), targetCount }, draw.depth ? &depth : nullptr, draw.viewport, draw.debugName));
        commands.SetPrimitiveTopology(topology);
        run.m_topology = topology;
        run.m_open = true;
        run.m_colours = colours;
        run.m_colourCount = targetCount;
        run.m_depth = depth;
        run.m_hasDepth = draw.depth != nullptr;
        run.m_area = draw.viewport;
        run.m_layout = {};
        run.m_pipeline = {};
    }
    if (run.m_topology != topology) {
        commands.SetPrimitiveTopology(topology);
        run.m_topology = topology;
    }
    const auto layoutHandle = Layout(*run.m_recording);
    if (layoutHandle.index != run.m_layout.index || layoutHandle.generation != run.m_layout.generation) {
        commands.BindLayout(layoutHandle);
        run.m_layout = layoutHandle;
        run.m_pipeline = {};
    }
    const auto pipeline = Pipeline(recording);
    if (pipeline.index != run.m_pipeline.index || pipeline.generation != run.m_pipeline.generation) {
        commands.BindPipeline(pipeline);
        run.m_pipeline = pipeline;
    }
    RecordDraw(recording, draw);
    run.m_viewportChanged = draw.dynamicViewport.has_value();
    run.m_scissorChanged = draw.scissor.has_value();
    return true;
}

void RasterProgram::PassRun::End() {
    if (!m_open)
        return;
    m_recording->Commands().EndPass();
    m_open = false;
}

} // namespace org::services
