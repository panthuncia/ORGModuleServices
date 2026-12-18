#pragma once

// Every pipeline a host creates and every stage it compiles, kept so a diagnostic capture can name what a GPU profile shows
// (PipelinesCsv, StagesCsv), and a check of each pipeline's fragment stage against its depth state. Any thread. Needs no
// device. Only SPIR-V fragment stages are checked (SpirvFragment, ShaderReflection.h); DXIL stages are listed.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace org::services {

class PipelineCensus {
public:
    // How a stage was compiled: enough to compile it again outside the host.
    struct StageNote {
        std::string source;   // the shader file
        std::string target;   // the profile, such as ps_6_6
        std::string defines;  // every define, as DXC's -D arguments
    };

    // A created pipeline: its name, stages and the state that decides when depth is tested.
    struct PipelineNote {
        std::string name;
        uint64_t handle = 0;  // the host's handle, 0 when creation failed
        std::span<const std::byte> vertex, pixel;
        bool depthEnable = false;
        bool depthWrite = false;
        bool stencilWrite = false;
        uint32_t depthFunc = 0;  // rhi::CompareOp
        bool alphaToCoverage = false;
        uint32_t targets = 0;
    };

    // Called once per pixel module and finding, outside the census's lock, for a defect the check found.
    using FindingLog = std::function<void(std::string_view a_pipeline, uint64_t a_pixelModule, std::string_view a_finding)>;

    explicit PipelineCensus(FindingLog a_log = {});
    ~PipelineCensus();
    PipelineCensus(const PipelineCensus&) = delete;
    PipelineCensus& operator=(const PipelineCensus&) = delete;

    // A content hash of a stage's module, as the CSVs and the finding log name it.
    static uint64_t ModuleHash(std::span<const std::byte> a_module);

    // Keeps a compiled stage's note under its module's hash.
    void NoteStage(std::span<const std::byte> a_module, StageNote a_note);

    // Keeps a pipeline and checks its fragment stage against its depth state. Early tests are safe when the pipeline writes no
    // depth or stencil, or when the stage drops no fragment and exports no depth. A stage that stores to memory without them
    // where they are safe makes the GPU test depth after shading, so it shades every occluded fragment. A stage with early
    // tests in a pipeline that writes depth writes it for fragments it then drops. Each of these is a defect, logged once per
    // stage. A stage without early tests where they are safe is only listed (an advisory): whether the driver then tests late
    // depends on whether it treats the stage as writing memory.
    void NotePipeline(const PipelineNote& a_note);

    // A created pipeline's name, or empty for one the census does not hold.
    std::string NameOf(uint64_t a_handle) const;

    // The pipelines noted, one row each in creation order, with the checks' findings.
    std::string PipelinesCsv() const;
    // The stages noted, one row each, with what compiles them again.
    std::string StagesCsv() const;
    // Pipelines with a defect.
    uint32_t Findings() const;
    // Pipelines with an advisory.
    uint32_t Advisories() const;

private:
    struct State;
    std::unique_ptr<State> state_;
    FindingLog log_;
};

}
