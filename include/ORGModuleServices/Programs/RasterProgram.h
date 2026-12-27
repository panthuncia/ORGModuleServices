#pragma once

#include <rhi.h>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace org {
class LatchBlock;
class RecordingContext;
struct DeclaredViewToken;
}

namespace org::services {

class LivePipelineSlot;

// A raster program: a vertex and a pixel shader with the pipeline state for one set of targets.
//
// The raster twin of ComputeProgram. Both stages are HLSL under the environment's shader root (ProgramBuild.h), compiled at
// runtime with BasicRHI's descriptor-heap ABI. Shaders fetch resources by heap index, and their constants are the push block
// at b0. The default vertex stage is a fullscreen triangle with TEXCOORD0 from (0,0) top left to (1,1) bottom right. The
// viewport is the pass's render area. Hot reload adds a new version to the same slot, which graphs built after it bind.
struct RasterProgram {
    // The fullscreen-triangle vertex shader (shaders/FullscreenVS.hlsl), relative to the shader root. It ships with the
    // module's other shaders, under ORGModuleServices/.
    static constexpr const char* kFullscreenVertexShader = "ORGModuleServices/FullscreenVS.hlsl";

    // The layout the program was loaded with, which its command signatures are made for. A recording binds Layout(recording).
    rhi::PipelineLayoutPtr layout;
    std::vector<rhi::LayoutBindingRange> tables;  // the bound push tables of that layout (ProgramBuild.h)
    // Bind Pipeline(recording) at record time. Never keep a handle across recordings.
    std::shared_ptr<LivePipelineSlot> slot;
    std::uint32_t constantWords = 0;
    std::uint32_t targetCount = 0;
    bool hasDepth = false;
    rhi::PrimitiveTopology topology = rhi::PrimitiveTopology::TriangleList;
    // The draw command signature under the program's layout, for DrawDesc::indirect.
    rhi::CommandSignaturePtr drawSignature;

    // The pipeline a recording binds: the slot's version the environment's versionFor gives. A shader reload never changes it.
    rhi::PipelineHandle Pipeline(const org::RecordingContext& recording) const;
    // The layout that pipeline was made under. A reload with other defines can bring a new one.
    rhi::PipelineLayoutHandle Layout(const org::RecordingContext& recording) const;

    // A colour target's format and blending.
    struct Target {
        rhi::Format format = rhi::Format::Unknown;
        rhi::BlendAttachment blend{};  // off by default: the pixel stage's output replaces the target
    };

    struct Desc {
        std::string pixelSource;  // relative to the shader root
        std::wstring pixelEntry = L"main";
        std::string vertexSource = kFullscreenVertexShader;
        std::wstring vertexEntry = L"main";
        // Generated stages compile this text instead of a file. The source above is then just a name, and there is nothing to hot reload.
        std::string pixelText;
        std::string vertexText;
        std::wstring languageVersion = L"2021";                      // DXC -HV: "2018" for FXC-era sources (vector ?:, && and || on vectors)
        std::uint32_t constantWords = 0;                             // the push block, in 32-bit words, read by both stages
        std::vector<std::pair<std::wstring, std::wstring>> defines;  // both stages
        std::vector<Target> targets;                                 // 1 to 8 colour targets, in SV_Target order; none for a depth-only program
        rhi::Format depthFormat = rhi::Format::Unknown;              // Unknown: no depth attachment (then targets must not be empty)
        // The stencil reference is the draw's (DrawDesc::stencilReference, 0 by default).
        rhi::DepthStencilState depth{ .depthEnable = false, .depthWrite = false, .depthFunc = rhi::CompareOp::Always };
        rhi::RasterState raster{ .cull = rhi::CullMode::None };
        // The pipeline's primitive type. Draw sets it on the command list.
        rhi::PrimitiveTopology topology = rhi::PrimitiveTopology::TriangleList;
        bool alphaToCoverage = false;
        // Also give each stage the environment's common defines (ProgramEnvironment::commonDefines). Off for generated stages.
        bool commonDefines = true;
        // Each stage's full define list, used as is when not empty. Set where the program is queued
        // (ResolveProgramDefines), since the common defines may read state a build thread must not.
        std::vector<std::pair<std::wstring, std::wstring>> vertexStageDefines;
        std::vector<std::pair<std::wstring, std::wstring>> pixelStageDefines;
    };

    // Compiles both stages or finds them cached, and makes the pipeline. Null, logged, on failure. An uncached compile runs
    // on the calling thread (ShaderCompiler::CompileHere), not through the compiler's submitter, so call it at setup or on a
    // build thread, not per frame.
    static std::shared_ptr<const RasterProgram> Load(rhi::Device device, const Desc& desc);

    // Compiles both stages into the shader store without making a pipeline, so a later Load finds them. Blocks. False when
    // there is no compiler yet or a stage failed.
    static bool CompileStages(const Desc& desc);

    // A colour attachment: a declared RenderTarget view and what the pass does with its contents first.
    struct Colour {
        const org::DeclaredViewToken* view = nullptr;
        rhi::LoadOp load = rhi::LoadOp::Load;
        std::array<float, 4> clear{ 0.0f, 0.0f, 0.0f, 0.0f };  // with LoadOp::Clear
    };

    // The depth attachment: a declared DepthRead (readOnly) or DepthReadWrite view.
    struct Depth {
        const org::DeclaredViewToken* view = nullptr;
        bool readOnly = true;
        rhi::LoadOp load = rhi::LoadOp::Load;
        float clear = 1.0f;         // with LoadOp::Clear
        bool clearStencil = false;  // with LoadOp::Clear: the stencil is cleared to 0 too
    };

    // The render area. Also the viewport and scissor, unless the draw replaces them.
    struct Viewport {
        std::uint32_t x = 0, y = 0, width = 0, height = 0;
        float minDepth = 0.0f, maxDepth = 1.0f;
    };

    struct DrawDesc {
        std::span<const Colour> colours;  // as many as the program's targets
        const Depth* depth = nullptr;     // when the program has a depth format
        Viewport viewport;
        // The draw's own viewport instead of the render area. It may reach past the targets, and then TEXCOORD0 spans this viewport.
        std::optional<rhi::Viewport> dynamicViewport;
        // The draw's scissor, clipped to the render area. Unset means the render area.
        std::optional<rhi::ScissorRect> scissor;
        std::span<const std::uint32_t> constants;  // at most constantWords
        std::uint32_t vertexCount = 3;             // the fullscreen triangle
        std::uint32_t instanceCount = 1;
        const char* debugName = nullptr;
        // The stencil test's and REPLACE's reference, for a program whose depth state enables stencil.
        std::uint32_t stencilReference = 0;
        // Reads the draw's four indirect uints from this latch block in the recording's run. A vertex count of zero draws nothing,
        // so a kept recording can skip work by its data alone.
        const org::LatchBlock* indirect = nullptr;
        std::uint32_t indirectOffset = 0;
        // Or reads them from this buffer at this offset, which a GPU pass wrote and the pass declares as indirect arguments.
        // Non-indexed: vertex count, instances, first vertex, first instance.
        rhi::ResourceHandle indirectBuffer{};
        std::uint64_t indirectBufferOffset = 0;
        // An occlusion query around this draw alone. The caller resets it before and resolves it after.
        rhi::QueryPoolHandle occlusionPool{};
        std::uint32_t occlusionIndex = 0;
    };

    // Record time. Begins a render pass, binds the program, pushes constants, draws and ends the pass. Returns false and
    // records nothing when the draw does not match the program or its viewport is empty. A skipped draw's reason is logged once.
    bool Draw(org::RecordingContext& recording, const DrawDesc& draw) const;

    // Consecutive draws in one rendering pass. Draw(run, ...) continues the run's open pass when the draw has the same
    // attachments (views and resources), render area and depth range, and loads every attachment (LoadOp::Load). Otherwise it
    // ends the open pass and begins its own. Programs may differ between the draws. Nothing else may be recorded into the list
    // while a pass is open: call End first (the destructor ends it too).
    class PassRun {
    public:
        explicit PassRun(org::RecordingContext& recording) noexcept : m_recording(&recording) {}
        ~PassRun() { End(); }
        PassRun(const PassRun&) = delete;
        PassRun& operator=(const PassRun&) = delete;
        // Ends the open pass, if any.
        void End();

    private:
        friend struct RasterProgram;
        org::RecordingContext* m_recording;
        bool m_open = false;
        std::array<rhi::ColorAttachment, 8> m_colours{};
        std::uint32_t m_colourCount = 0;
        rhi::DepthAttachment m_depth{};
        bool m_hasDepth = false;
        Viewport m_area{};
        // The open pass's state a draw set: the next draw sets its own or restores the render area's.
        bool m_viewportChanged = false;
        bool m_scissorChanged = false;
        rhi::PipelineLayoutHandle m_layout{};
        rhi::PipelineHandle m_pipeline{};
        rhi::PrimitiveTopology m_topology = rhi::PrimitiveTopology::TriangleList;
    };
    bool Draw(PassRun& run, const DrawDesc& draw) const;

private:
    // Draw's checks and attachments. False (logged once) when the draw is skipped.
    bool Attachments(org::RecordingContext& recording, const DrawDesc& draw, std::array<rhi::ColorAttachment, 8>& colours,
        rhi::DepthAttachment& depth) const;
    // The draw's commands inside an open pass: state the pass does not set, constants, the query and the draw.
    void RecordDraw(org::RecordingContext& recording, const DrawDesc& draw) const;
};

} // namespace org::services
