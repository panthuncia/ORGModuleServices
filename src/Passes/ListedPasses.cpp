#include "ListedPasses.h"

#include <ORGModuleServices/Passes/UavClearPass.h>
#include <ORGModuleServices/Programs/ComputeProgram.h>

#include "Render/PassBuilders.h"
#include "Render/ShaderBindings.h"
#include "RenderPasses/Base/TypedRenderGraphPass.h"
#include "Resources/ResourceIdentifier.h"
#include "Resources/Buffers/VersionedBuffer.h"
#include "Resources/VersionedTexture.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace org::services::passes {

namespace {

struct PushWords {
    std::array<uint32_t, shader_bindings::kMaxPushWords> data{};
    uint32_t count = 0;

    void Add(uint32_t word) { data[count++] = word; }
    std::span<const uint32_t> Span() const { return { data.data(), count }; }
};

ResourcePtrAndRange MipOf(const std::shared_ptr<Resource>& texture, uint32_t mip) { return Subresources(texture, Mip(mip, 1)); }

ResourceResolverAndRange MipOf(const VersionedTexture& slot, uint32_t mip) {
    ResourceResolverAndRange declared(slot);
    declared.range.mipLower = { BoundType::Exact, mip };
    declared.range.mipUpper = { BoundType::Exact, mip };
    return declared;
}

struct DeclaredBindings {
    // One view per entry and one per step of a PerStep entry. Empty for the kinds that declare none.
    std::vector<DeclaredViewToken> views;
    std::vector<DeclaredViewToken> table;
    std::vector<DeclaredViewToken> shared;
};

DeclaredViewToken DeclareOne(PassBuilder& builder, const Bind& bind) {
    if (bind.kind == Bind::Kind::ConstantBuffer) return builder.ConstantBuffer(bind.resource).View();
    const bool whole = bind.mip == kAllMips;
    const uint32_t mip = whole ? 0u : bind.mip;
    const auto view = [&](const auto& resource) {
        return bind.kind == Bind::Kind::Uav ? builder.UnorderedAccess(resource, UavView{ .variant = bind.variant, .mip = mip }).View() :
                                              builder.ShaderResource(resource, SrvView{ .variant = bind.variant, .mip = mip }).View();
    };
    if (bind.kind == Bind::Kind::Published) return view(ResourceIdentifier(bind.id));
    if (bind.kind != Bind::Kind::Srv && bind.kind != Bind::Kind::Uav) return {};
    if (whole || bind.resource.Buffer()) return view(bind.resource);
    if (const auto& slot = bind.resource.Slot()) return view(MipOf(*slot, bind.mip));
    return view(MipOf(bind.resource.Plain(), bind.mip));
}

DeclaredBindings DeclareBindings(PassBuilder& builder, const PassListHost& host, const std::vector<Bind>& bindings, const std::vector<Bind>& table) {
    DeclaredBindings declared;
    declared.views.reserve(bindings.size());
    bool shared = false;
    for (const auto& bind : bindings) {
        if (bind.kind == Bind::Kind::PerStep)
            for (const auto& step : bind.perStep) declared.views.push_back(DeclareOne(builder, step));
        else
            declared.views.push_back(DeclareOne(builder, bind));
        shared = shared || bind.kind == Bind::Kind::Shared;
    }
    declared.table.reserve(table.size());
    for (const auto& bind : table) declared.table.push_back(DeclareOne(builder, bind));
    if (shared) declared.shared = host.declareShared(builder);
    return declared;
}

// A new block for new indices, never a write into the old one, which replayed recordings still read.
const LatchBlock& TableOf(const std::vector<Bind>& table, const DeclaredBindings& declared, TableCache& cache, std::string_view name,
    PassRecordContext& recording) {
    std::vector<uint32_t> words(table.size());
    for (std::size_t i = 0; i < table.size(); ++i)
        words[i] = table[i].kind == Bind::Kind::Handle ? table[i].value : recording.Index(declared.table[i]);
    std::scoped_lock lock(cache.mutex);
    if (!cache.block || cache.words != words) {
        auto block = LatchBlock::CreateDedicated(std::string(name) + ".table", static_cast<uint32_t>(words.size() * sizeof(uint32_t)));
        std::memcpy(block->Bytes().data(), words.data(), words.size() * sizeof(uint32_t));
        cache.block = std::move(block);
        cache.words = std::move(words);
    }
    recording.Retain(std::shared_ptr<const void>(cache.block));
    return *cache.block;
}

// The push block of one dispatch or draw. PassList::Check has refused what has no latch, no table or too many words.
template<class Step>
PushWords FillWords(const Spec<Step>& spec, const DeclaredBindings& declared, PassRecordContext& recording, const LatchBlock* table, uint32_t step = 0) {
    PushWords words;
    std::size_t firstView = 0;
    for (const auto& entry : spec.step.bindings) {
        const bool perStep = entry.kind == Bind::Kind::PerStep;
        const auto& bind = perStep ? entry.perStep[step] : entry;
        const auto view = firstView + (perStep ? step : 0);
        firstView += perStep ? entry.perStep.size() : 1;
        const auto* latch = bind.constants ? spec.own.get() : spec.latch.get();
        switch (bind.kind) {
        case Bind::Kind::Srv:
        case Bind::Kind::Uav:
        case Bind::Kind::Published:
        case Bind::Kind::ConstantBuffer:
            words.Add(recording.Index(declared.views[view]));
            break;
        case Bind::Kind::Handle:
            words.Add(bind.value);
            break;
        case Bind::Kind::Latch: {
            const auto region = shader_bindings::LatchOf(*latch, recording.Run(), bind.value + step * bind.stride);
            words.Add(region.handle);
            words.Add(region.offset);
            break;
        }
        case Bind::Kind::Constants:
            words.Add(shader_bindings::ConstantsOf(*latch, recording.Run(), bind.value + step * bind.stride));
            break;
        case Bind::Kind::Shared:
            for (const auto& shared : declared.shared) words.Add(recording.Index(shared));
            break;
        case Bind::Kind::Table:
            words.Add(table->SrvIndex());
            words.Add(0);
            break;
        case Bind::Kind::ConstantTable:
            words.Add(shader_bindings::ConstantsOf(*table, recording.Run()));
            break;
        case Bind::Kind::Step:
            words.Add(step);
            break;
        case Bind::Kind::PerStep:  // refused inside another
            break;
        }
    }
    return words;
}

template<class Step>
const LatchBlock* TableOf(const Spec<Step>& spec, const DeclaredBindings& declared, PassRecordContext& recording) {
    return spec.step.table.empty() ? nullptr : &TableOf(spec.step.table, declared, *spec.table, spec.step.name, recording);
}

// what names the texture's part in the pass.
PassResource::Size PreparedSize(const PassListHost& host, const std::string& pass, std::string_view what, const PassResource& texture,
    const PassPrepareContext& preparation) {
    if (const auto size = texture.SizeIn(preparation)) return *size;
    host.hooks.Fail(pass, std::string(what) + " has no version or no size in the frame being prepared");
}

struct DrawBindings {
    std::vector<DeclaredViewToken> targets;  // the draw's target, then its extra ones; none for the depth alone
    DeclaredBindings declared;
    std::optional<DeclaredViewToken> depth;
    std::optional<ResourceBindingToken> arguments;
};

struct DrawFrame {
    std::shared_ptr<const Spec<Draw>> spec;
    RasterProgram::Viewport viewport;
    std::optional<rhi::Viewport> clippedViewport;
};

// The render area as given, or the whole target, mip or depth that the preparation binds. It ends where the smallest target
// ends, since targets of several sizes can stand beside each other. The viewport then stays unclipped, so the geometry lands
// where it would.
DrawFrame DrawFrameOf(const std::shared_ptr<const Spec<Draw>>& spec, const PassPrepareContext& preparation) {
    const auto& draw = spec->step;
    auto area = draw.viewport;
    if (!area.width && !area.height) {
        const auto size = PreparedSize(*spec->host, draw.name, draw.target ? "the target" : "the depth target", draw.target ? draw.target : draw.depth, preparation);
        const uint32_t mip = draw.mip == kAllMips ? 0u : draw.mip;
        area.width = (std::max)(size.width >> mip, 1u);
        area.height = (std::max)(size.height >> mip, 1u);
    }
    DrawFrame frame{ .spec = spec, .viewport = area };
    for (const auto& extra : draw.extraTargets) {
        const auto size = PreparedSize(*spec->host, draw.name, "an extra target", extra, preparation);
        frame.viewport.width = (std::min)(frame.viewport.width, size.width > area.x ? size.width - area.x : 0u);
        frame.viewport.height = (std::min)(frame.viewport.height, size.height > area.y ? size.height - area.y : 0u);
    }
    if (frame.viewport.width != area.width || frame.viewport.height != area.height)
        frame.clippedViewport = rhi::Viewport{ .x = static_cast<float>(area.x),
            .y = static_cast<float>(area.y),
            .width = static_cast<float>(area.width),
            .height = static_cast<float>(area.height),
            .minDepth = area.minDepth,
            .maxDepth = area.maxDepth };
    return frame;
}

// Whether the pass clears something, which it does in every run, even when the gate leaves the draw closed.
bool Clears(const Draw& draw) { return draw.load == rhi::LoadOp::Clear || draw.depthLoad == rhi::LoadOp::Clear; }

// Every pass here is another revision when its spec is another object: a spec does not change once a graph can make the pass.
//
// kRecordKeyedBySkip: the run counts only through SkipsAtExecution and the latch regions, which a kept recording's stable run
// pins (LatchBlock). So a kept late batch keeps its list. kRecordOnWorker: Record reads only its run, bindings and frame data.
template<class SpecType>
void RevisionOf(std::vector<uint64_t>& out, const std::shared_ptr<const SpecType>& spec) {
    out.push_back(reinterpret_cast<std::uintptr_t>(spec.get()));
}

class FullscreenPass final : public TypedRenderGraphPass<FullscreenPass, DrawFrame, DrawBindings> {
public:
    static constexpr bool kRecordKeyedBySkip = true;
    static constexpr bool kRecordOnWorker = true;

    explicit FullscreenPass(std::shared_ptr<const Spec<Draw>> spec) : m_spec(std::move(spec)) {}

    DrawBindings Declare(PassBuilder& builder) {
        const auto& draw = m_spec->step;
        if (draw.mayNotWrite && !Clears(draw)) builder.MayNotWrite();
        DrawBindings bindings;
        if (draw.target) bindings.targets.push_back(DeclareTarget(builder, draw));
        for (const auto& target : draw.extraTargets) bindings.targets.push_back(builder.RenderTarget(target).View());
        if (draw.depth) bindings.depth = draw.depthReadOnly ? builder.DepthRead(draw.depth).View() : builder.DepthReadWrite(draw.depth).View();
        if (draw.arguments) bindings.arguments = builder.IndirectArguments(draw.arguments);
        bindings.declared = DeclareBindings(builder, *m_spec->host, draw.bindings, draw.table);
        return bindings;
    }

    void Revision(std::vector<uint64_t>& out) const { RevisionOf(out, m_spec); }

    // The size of the target's bound version is one of the things a kept recording checks itself.
    DrawFrame Prepare(const DrawBindings&, const PassPrepareContext& preparation) const { return DrawFrameOf(m_spec, preparation); }

    static bool SkipsAtExecution(const DrawBindings&, const DrawFrame& frame, const PassRecordContext& recording) {
        const auto& spec = *frame.spec;
        return spec.step.gate && spec.gate && !Clears(spec.step) && !spec.gate->IsOpen(recording.Run(), *spec.step.gate);
    }

    static void Record(const DrawBindings& bindings, const DrawFrame& frame, PassRecordContext& recording) {
        const auto& spec = *frame.spec;
        const auto& draw = spec.step;
        const auto words = FillWords(spec, bindings.declared, recording, TableOf(spec, bindings.declared, recording));
        std::array<RasterProgram::Colour, 8> colours{};
        std::size_t colourCount = 0;
        for (const auto& target : bindings.targets) colours[colourCount++] = { .view = &target, .load = draw.load, .clear = draw.clear };
        RasterProgram::Depth depth{};
        if (bindings.depth)
            depth = { .view = &*bindings.depth, .readOnly = draw.depthReadOnly, .load = draw.depthLoad, .clearStencil = draw.clearStencil };
        RasterProgram::DrawDesc desc{ .colours = { colours.data(), colourCount },
            .depth = bindings.depth ? &depth : nullptr,
            .viewport = frame.viewport,
            .dynamicViewport = frame.clippedViewport,
            .constants = words.Span(),
            .vertexCount = draw.vertexCount,
            .debugName = draw.name.c_str(),
            .stencilReference = draw.stencilReference };
        if (bindings.arguments) {
            desc.indirectBuffer = recording.Resolve(*bindings.arguments).GetHandle();
            desc.indirectBufferOffset = draw.argumentsOffset;
        } else if (draw.gate) {
            desc.indirect = &spec.gate->Latch();
            desc.indirectOffset = spec.gate->Offset(*draw.gate);
        }
        if (draw.blendFactor) recording.Commands().SetBlendFactor(draw.blendFactor->data());
        draw.program->Draw(recording, desc);
    }

private:
    static DeclaredViewToken DeclareTarget(PassBuilder& builder, const Draw& draw) {
        const auto& target = draw.target;
        if (draw.slice)
            return builder.RenderTarget(Subresources(target.Plain(), Mip(0, 1), Slice(*draw.slice, 1)), RtvView{ .slice = *draw.slice }).View();
        if (draw.mip == kAllMips) return builder.RenderTarget(target).View();
        if (target.Slot()) return builder.RenderTarget(MipOf(*target.Slot(), draw.mip), RtvView{ .mip = draw.mip }).View();
        return builder.RenderTarget(MipOf(target.Plain(), draw.mip), RtvView{ .mip = draw.mip }).View();
    }

    std::shared_ptr<const Spec<Draw>> m_spec;
};

struct ComputeBindings {
    DeclaredBindings declared;
    std::optional<ResourceBindingToken> arguments;
};

struct ComputeFrame {
    std::shared_ptr<const Spec<Dispatch>> spec;
};

class ComputePass final : public TypedRenderGraphPass<ComputePass, ComputeFrame, ComputeBindings> {
public:
    static constexpr bool kRecordKeyedBySkip = true;
    static constexpr bool kRecordOnWorker = true;

    explicit ComputePass(std::shared_ptr<const Spec<Dispatch>> spec) : m_spec(std::move(spec)) {}

    ComputeBindings Declare(PassBuilder& builder) {
        const auto& dispatch = m_spec->step;
        builder.PreferQueue(QueueKind::Graphics);
        if (dispatch.mayNotWrite) builder.MayNotWrite();
        ComputeBindings bindings;
        if (dispatch.arguments) bindings.arguments = builder.IndirectArguments(dispatch.arguments);
        bindings.declared = DeclareBindings(builder, *m_spec->host, dispatch.bindings, dispatch.table);
        return bindings;
    }

    void Revision(std::vector<uint64_t>& out) const { RevisionOf(out, m_spec); }

    ComputeFrame Prepare(const ComputeBindings&, const PassPrepareContext&) const { return { m_spec }; }

    static bool SkipsAtExecution(const ComputeBindings&, const ComputeFrame& frame, const PassRecordContext& recording) {
        const auto& spec = *frame.spec;
        if (!spec.step.gate || !spec.gate) return false;
        for (uint32_t i = 0; i < spec.step.steps; ++i)
            if (spec.gate->IsOpen(recording.Run(), *spec.step.gate + i)) return false;
        return true;
    }

    static void Record(const ComputeBindings& bindings, const ComputeFrame& frame, PassRecordContext& recording) {
        const auto& spec = *frame.spec;
        const auto& dispatch = spec.step;
        const auto* table = TableOf(spec, bindings.declared, recording);
        for (uint32_t i = 0; i < dispatch.steps; ++i) {
            const auto words = FillWords(spec, bindings.declared, recording, table, i);
            if (bindings.arguments)
                dispatch.program->DispatchIndirect(recording, words.Span(), recording.Resolve(*bindings.arguments).GetHandle(), dispatch.argumentsOffset);
            else if (dispatch.gate)
                dispatch.program->DispatchIndirect(recording, words.Span(), spec.gate->Latch(), spec.gate->Offset(*dispatch.gate + i));
            else
                dispatch.program->Dispatch(recording, words.Span(), dispatch.groups[0], dispatch.groups[1], dispatch.groups[2]);
        }
    }

private:
    std::shared_ptr<const Spec<Dispatch>> m_spec;
};

struct CustomFrame {
    std::shared_ptr<const CustomSpec> spec;
    PassResource::Size size;  // of the pass's sized textures
};

struct CustomBindings {
    std::shared_ptr<const void> declared;
};

// A Custom. With Kept, a late batch submits the pass's list again while its gate's answer holds.
template<bool Kept>
class LambdaPass final : public TypedRenderGraphPass<LambdaPass<Kept>, CustomFrame, CustomBindings> {
public:
    static constexpr bool kRecordKeyedBySkip = Kept;
    static constexpr bool kRecordOnWorker = true;

    explicit LambdaPass(std::shared_ptr<const CustomSpec> spec) : m_spec(std::move(spec)) {}

    CustomBindings Declare(PassBuilder& builder) { return { m_spec->pass.declare(builder) }; }

    void Revision(std::vector<uint64_t>& out) const { RevisionOf(out, m_spec); }

    // The versions that the preparation binds, since a new size may be prepared while the old one is adopted.
    CustomFrame Prepare(const CustomBindings&, const PassPrepareContext& preparation) const {
        const auto& pass = m_spec->pass;
        CustomFrame frame{ m_spec, {} };
        for (std::size_t i = 0; i < pass.sized.size(); ++i) {
            const auto size = PreparedSize(*m_spec->host, pass.name, "a sized texture", pass.sized[i], preparation);
            if (i && (size.width != frame.size.width || size.height != frame.size.height))
                m_spec->host->hooks.Fail(pass.name, "the pass's textures differ in size");
            frame.size = size;
        }
        return frame;
    }

    static bool SkipsAtExecution(const CustomBindings&, const CustomFrame& frame, const PassRecordContext& recording) {
        return !frame.spec->gate->IsOpen(recording.Run(), frame.spec->entry);
    }

    static void Record(const CustomBindings& bindings, const CustomFrame& frame, PassRecordContext& recording) {
        const auto& spec = *frame.spec;
        const auto data = spec.data ? spec.data->Find(recording.Run()) : nullptr;
        if (spec.data && !data) spec.host->hooks.Fail(spec.pass.name, "the pass was recorded for a run whose prepare gave it no data");
        spec.pass.record(bindings.declared.get(), data.get(), frame.size, recording);
    }

private:
    std::shared_ptr<const CustomSpec> m_spec;
};

struct CopyBindings {
    ResourceBindingToken source, target;
};

struct CopyFrame {
    std::shared_ptr<const Spec<Copy>> spec;
    PassResource::Size size;
};

// As given, or the smaller of the two versions the preparation binds, since a new one may be prepared while old ones are adopted.
PassResource::Size CopyExtent(const Spec<Copy>& spec, const PassPrepareContext& preparation) {
    const auto& copy = spec.step;
    // A copy region of zero extents is the whole mip.
    if (copy.width || copy.height || !copy.depth) return { copy.width, copy.height };
    const auto source = PreparedSize(*spec.host, copy.name, "the source", copy.source, preparation);
    const auto target = PreparedSize(*spec.host, copy.name, "the target", copy.target, preparation);
    return { (std::min)(source.width, target.width), (std::min)(source.height, target.height) };
}

bool SkipsCopy(const Spec<Copy>& spec, const RunRef& run) {
    const auto& copy = spec.step;
    return spec.gate && ((copy.gate && !spec.gate->IsOpen(run, *copy.gate)) || (copy.skipGate && spec.gate->IsOpen(run, *copy.skipGate)));
}

class CopyPass final : public TypedRenderGraphPass<CopyPass, CopyFrame, CopyBindings> {
public:
    static constexpr bool kRecordKeyedBySkip = true;
    static constexpr bool kRecordOnWorker = true;

    explicit CopyPass(std::shared_ptr<const Spec<Copy>> spec) : m_spec(std::move(spec)) {}

    CopyBindings Declare(PassBuilder& builder) {
        const auto& copy = m_spec->step;
        builder.PreferQueue(QueueKind::Graphics);
        if (copy.mayNotWrite) builder.MayNotWrite();
        return { builder.CopySource(copy.source), builder.CopyDestination(copy.target) };
    }

    void Revision(std::vector<uint64_t>& out) const { RevisionOf(out, m_spec); }

    CopyFrame Prepare(const CopyBindings&, const PassPrepareContext& preparation) const { return { m_spec, CopyExtent(*m_spec, preparation) }; }

    static bool SkipsAtExecution(const CopyBindings&, const CopyFrame& frame, const PassRecordContext& recording) {
        return SkipsCopy(*frame.spec, recording.Run());
    }

    static void Record(const CopyBindings& bindings, const CopyFrame& frame, PassRecordContext& recording) {
        const auto& copy = frame.spec->step;
        const auto targetHandle = recording.Resolve(bindings.target).GetHandle();
        const auto sourceHandle = recording.Resolve(bindings.source).GetHandle();
        for (uint32_t mip = 0; mip < copy.mips; ++mip) {
            // A size of 0 is the whole mip.
            const auto sizeAt = [mip](uint32_t size) { return size ? (std::max)(size >> mip, 1u) : 0u; };
            const auto width = sizeAt(frame.size.width), height = sizeAt(frame.size.height);
            for (uint32_t slice = 0; slice < copy.slices; ++slice) {
                const rhi::TextureCopyRegion target{ .texture = targetHandle, .mip = mip, .arraySlice = slice, .width = width, .height = height, .depth = copy.depth };
                const rhi::TextureCopyRegion source{ .texture = sourceHandle, .mip = mip, .arraySlice = slice, .width = width, .height = height, .depth = copy.depth };
                recording.Commands().CopyTextureRegion(target, source);
            }
        }
    }

private:
    std::shared_ptr<const Spec<Copy>> m_spec;
};

struct DepthCopyBindings {
    DeclaredViewToken depth, stencil, target;
};

struct DepthCopyFrame {
    std::shared_ptr<const Spec<Copy>> spec;
    std::shared_ptr<const RasterProgram> program;
    bool stencil = false;
    PassResource::Size size;
};

class DepthCopyPass final : public TypedRenderGraphPass<DepthCopyPass, DepthCopyFrame, DepthCopyBindings> {
public:
    static constexpr bool kRecordKeyedBySkip = true;
    static constexpr bool kRecordOnWorker = true;

    explicit DepthCopyPass(DepthCopyFrame frame) : m_frame(std::move(frame)) {}

    DepthCopyBindings Declare(PassBuilder& builder) {
        const auto& copy = m_frame.spec->step;
        if (copy.mayNotWrite) builder.MayNotWrite();
        DepthCopyBindings bindings{};
        if (m_frame.stencil) {
            const std::array<SrvView, 2> views{ SrvView{}, SrvView{ .variant = static_cast<uint32_t>(SRVViewType::Texture2DStencil) } };
            const auto use = builder.ShaderResource(copy.source, std::span<const SrvView>(views));
            bindings.depth = use.View(0);
            bindings.stencil = use.View(1);
        } else {
            bindings.depth = builder.ShaderResource(copy.source).View();
        }
        bindings.target = builder.DepthReadWrite(copy.target).View();
        return bindings;
    }

    void Revision(std::vector<uint64_t>& out) const { RevisionOf(out, m_frame.spec); }

    DepthCopyFrame Prepare(const DepthCopyBindings&, const PassPrepareContext& preparation) const {
        auto prepared = m_frame;
        prepared.size = CopyExtent(*m_frame.spec, preparation);
        return prepared;
    }

    static bool SkipsAtExecution(const DepthCopyBindings&, const DepthCopyFrame& frame, const PassRecordContext& recording) {
        return SkipsCopy(*frame.spec, recording.Run());
    }

    static void Record(const DepthCopyBindings& bindings, const DepthCopyFrame& frame, PassRecordContext& recording) {
        const std::array<uint32_t, 2> words{ recording.Index(bindings.depth), frame.stencil ? recording.Index(bindings.stencil) : 0u };
        const RasterProgram::Depth depth{ .view = &bindings.target, .readOnly = false, .load = rhi::LoadOp::DontCare };
        const RasterProgram::DrawDesc desc{ .depth = &depth,
            .viewport = { .width = frame.size.width, .height = frame.size.height },
            .constants = std::span<const uint32_t>(words.data(), frame.stencil ? 2u : 1u),
            .debugName = frame.spec->step.name.c_str() };
        frame.program->Draw(recording, desc);
    }

private:
    DepthCopyFrame m_frame;
};

}  // namespace

std::shared_ptr<RenderPass> MakePass(std::shared_ptr<const Spec<Draw>> spec) { return std::make_shared<FullscreenPass>(std::move(spec)); }

std::shared_ptr<RenderPass> MakePass(std::shared_ptr<const Spec<Dispatch>> spec) { return std::make_shared<ComputePass>(std::move(spec)); }

std::shared_ptr<RenderPass> MakePass(std::shared_ptr<const Spec<Copy>> spec) { return std::make_shared<CopyPass>(std::move(spec)); }

std::shared_ptr<RenderPass> MakePass(std::shared_ptr<const Spec<Clear>> spec) {
    const auto& clear = spec->step;
    const UavClearGate gate = clear.gate ? UavClearGate{ spec->gate, *clear.gate } : UavClearGate{};
    UavClearTarget target{ clear.target.Slot(), clear.target.Plain() };
    return clear.uintValue ? MakeUavClearPassUint(std::move(target), *clear.uintValue, gate) : MakeUavClearPass(std::move(target), clear.value, gate);
}

std::shared_ptr<RenderPass> MakePass(std::shared_ptr<const CustomSpec> spec) {
    if (spec->pass.kept) return std::make_shared<LambdaPass<true>>(std::move(spec));
    return std::make_shared<LambdaPass<false>>(std::move(spec));
}

std::shared_ptr<RenderPass> MakeDepthCopyPass(std::shared_ptr<const Spec<Copy>> spec, const DepthCopyProgram& program) {
    return std::make_shared<DepthCopyPass>(DepthCopyFrame{ std::move(spec), program.program(), program.stencil, {} });
}

}  // namespace org::services::passes
