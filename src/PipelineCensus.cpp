// PipelineCensus: the session's pipelines and stages, and the fragment stage's depth checks.

#include <ORGModuleServices/PipelineCensus.h>
#include <ORGModuleServices/ShaderReflection.h>

#include <cstring>
#include <format>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace org::services {
namespace {

constexpr uint32_t kSpirvMagic = 0x07230203;

struct Stage {
    PipelineCensus::StageNote note;
    uint64_t bytes = 0;
    bool spirv = false;
};

struct Pipeline {
    std::string name;
    uint64_t handle = 0;
    uint64_t vertex = 0, pixel = 0;
    uint64_t vertexBytes = 0, pixelBytes = 0;
    bool depthEnable = false, depthWrite = false, stencilWrite = false, alphaToCoverage = false;
    uint32_t depthFunc = 0, targets = 0;
    SpirvFragmentFacts facts;
    std::string findings;
};

// a_text as one CSV field: quoted, with its quotes doubled.
std::string Field(std::string_view a_text)
{
    std::string out = "\"";
    for (const char c : a_text) {
        if (c == '"')
            out += '"';
        out += c;
    }
    out += '"';
    return out;
}

// One check's result: a defect is logged, an advisory only listed.
struct Finding {
    std::string_view text;
    bool defect = true;
};

// The checks of a fragment stage against its pipeline's depth state. Only a SPIR-V stage is checked, and only in a pipeline
// that tests depth or writes stencil.
std::vector<Finding> Check(const Pipeline& a_pipeline)
{
    std::vector<Finding> found;
    const auto& f = a_pipeline.facts;
    if (!f.known || (!a_pipeline.depthEnable && !a_pipeline.stencilWrite))
        return found;
    const bool writes = a_pipeline.depthWrite || a_pipeline.stencilWrite;
    // The early test changes no result when the pipeline writes no depth or stencil, or when the stage drops no fragment
    // (no discard, no alpha to coverage) and exports no depth: what it writes, the late test would have written.
    const bool earlySafe = a_pipeline.depthEnable && !f.earlyTests && !f.exportsDepth && (!writes || (!f.discards && !a_pipeline.alphaToCoverage));
    // Drivers test depth after a stage that may write memory, unless it asks for early tests, so the late test only
    // shades the fragments it then rejects.
    if (earlySafe && f.writesMemory)
        found.push_back({ "late-depth: the stage writes memory without [earlydepthstencil] where early tests are safe, so every occluded fragment is shaded" });
    // A driver may also treat a stage that stores nothing as writing memory. AMD's does for bindless stages (their descriptor
    // heap reads), and tests them after shading. Early tests are safe here, so their absence is listed.
    else if (earlySafe)
        found.push_back({ "no-early-tests: early tests are safe and the stage lacks [earlydepthstencil], so a driver that treats it as writing memory tests depth after shading",
            false });
    // Early tests write depth and stencil before the stage runs, so a fragment the stage then drops keeps what they wrote.
    if (f.earlyTests && writes && (f.discards || a_pipeline.alphaToCoverage))
        found.push_back({ "early-depth-write: the stage has [earlydepthstencil] and may drop fragments, and the pipeline writes depth or stencil for them" });
    if (f.earlyTests && f.exportsDepth)
        found.push_back({ "early-depth-export: the stage has [earlydepthstencil] and writes SV_Depth, which the early test ignores" });
    return found;
}

}

struct PipelineCensus::State {
    mutable std::mutex mutex;
    std::unordered_map<uint64_t, Stage> stages;  // by module hash
    std::vector<Pipeline> pipelines;             // in creation order
    std::unordered_map<uint64_t, std::size_t> byHandle;
    std::unordered_set<uint64_t> logged;  // pixel module hash ^ finding, each logged once
    uint32_t findings = 0, advisories = 0;
};

PipelineCensus::PipelineCensus(FindingLog a_log) : state_(std::make_unique<State>()), log_(std::move(a_log)) {}
PipelineCensus::~PipelineCensus() = default;

uint64_t PipelineCensus::ModuleHash(std::span<const std::byte> a_module)
{
    // FNV-1a over the module's bytes.
    uint64_t hash = 14695981039346656037ull;
    for (const std::byte b : a_module) {
        hash ^= static_cast<uint8_t>(b);
        hash *= 1099511628211ull;
    }
    return hash;
}

void PipelineCensus::NoteStage(std::span<const std::byte> a_module, StageNote a_note)
{
    if (a_module.empty())
        return;
    const uint64_t hash = ModuleHash(a_module);
    uint32_t magic = 0;
    if (a_module.size() >= 4)
        std::memcpy(&magic, a_module.data(), 4);
    std::lock_guard lock(state_->mutex);
    state_->stages.insert_or_assign(hash, Stage{ std::move(a_note), a_module.size(), magic == kSpirvMagic });
}

void PipelineCensus::NotePipeline(const PipelineNote& a_note)
{
    Pipeline pipeline;
    pipeline.name = a_note.name;
    pipeline.handle = a_note.handle;
    pipeline.vertex = a_note.vertex.empty() ? 0 : ModuleHash(a_note.vertex);
    pipeline.vertexBytes = a_note.vertex.size();
    pipeline.pixel = a_note.pixel.empty() ? 0 : ModuleHash(a_note.pixel);
    pipeline.pixelBytes = a_note.pixel.size();
    pipeline.depthEnable = a_note.depthEnable;
    pipeline.depthWrite = a_note.depthWrite;
    pipeline.stencilWrite = a_note.stencilWrite;
    pipeline.depthFunc = a_note.depthFunc;
    pipeline.alphaToCoverage = a_note.alphaToCoverage;
    pipeline.targets = a_note.targets;
    if (!a_note.pixel.empty())
        pipeline.facts = SpirvFragment(a_note.pixel);
    const auto found = Check(pipeline);
    bool defect = false, advisory = false;
    for (const auto& finding : found) {
        pipeline.findings += (pipeline.findings.empty() ? "" : "; ") + std::string(finding.text.substr(0, finding.text.find(':')));
        (finding.defect ? defect : advisory) = true;
    }
    const uint64_t pixel = pipeline.pixel;
    std::vector<std::string_view> fresh;
    {
        std::lock_guard lock(state_->mutex);
        for (const auto& finding : found)
            if (finding.defect && state_->logged.insert(pixel ^ std::hash<std::string_view>{}(finding.text)).second)
                fresh.push_back(finding.text);
        state_->findings += defect ? 1u : 0u;
        state_->advisories += advisory ? 1u : 0u;
        if (pipeline.handle)
            state_->byHandle.insert_or_assign(pipeline.handle, state_->pipelines.size());
        state_->pipelines.push_back(std::move(pipeline));
    }
    if (log_)
        for (const auto finding : fresh)
            log_(a_note.name, pixel, finding);
}

std::string PipelineCensus::NameOf(uint64_t a_handle) const
{
    std::lock_guard lock(state_->mutex);
    const auto found = state_->byHandle.find(a_handle);
    return found != state_->byHandle.end() ? state_->pipelines[found->second].name : std::string{};
}

std::string PipelineCensus::PipelinesCsv() const
{
    std::lock_guard lock(state_->mutex);
    std::string out =
        "name,handle,created,vs_module,vs_bytes,ps_module,ps_bytes,depth_test,depth_write,stencil_write,depth_func,alpha_to_coverage,targets,ps_read,ps_early_tests,"
        "ps_writes_memory,ps_discards,ps_exports_depth,findings\n";
    for (const auto& p : state_->pipelines) {
        const auto& f = p.facts;
        out += std::format("{},{:016X},{:d},{:016X},{},{:016X},{},{:d},{:d},{:d},{},{:d},{},{:d},{:d},{:d},{:d},{:d},{}\n", Field(p.name), p.handle, p.handle != 0, p.vertex,
            p.vertexBytes, p.pixel, p.pixelBytes, p.depthEnable, p.depthWrite, p.stencilWrite, p.depthFunc, p.alphaToCoverage, p.targets, f.known, f.earlyTests, f.writesMemory,
            f.discards, f.exportsDepth, Field(p.findings));
    }
    return out;
}

std::string PipelineCensus::StagesCsv() const
{
    std::lock_guard lock(state_->mutex);
    std::string out = "module,bytes,format,source,target,defines\n";
    for (const auto& [hash, stage] : state_->stages)
        out += std::format("{:016X},{},{},{},{},{}\n", hash, stage.bytes, stage.spirv ? "spirv" : "dxil", Field(stage.note.source), Field(stage.note.target),
            Field(stage.note.defines));
    return out;
}

uint32_t PipelineCensus::Findings() const
{
    std::lock_guard lock(state_->mutex);
    return state_->findings;
}

uint32_t PipelineCensus::Advisories() const
{
    std::lock_guard lock(state_->mutex);
    return state_->advisories;
}

}
