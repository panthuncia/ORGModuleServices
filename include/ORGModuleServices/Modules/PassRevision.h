#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <vector>

#include <ORGModuleServices/Modules/ModulePipelineService.h>

// Helpers for a module pass's Revision (org::TypedRenderGraphPass), as BasicRenderer's private Pipeline/PassSupport/PassRevision.h: what its
// Prepare and Record depend on beyond its bindings. While a pass's revision stays the same, a kept recording of its epoch may
// be submitted again instead of recording anew (GraphHost::SetKeptEpochs). So a revision holds every value Record bakes
// into the list that can change without a rebuild: settings read in Prepare, sizes and counts known on the CPU, the
// pipeline's build (AppendPipelineRevision, ModulePipelineService.h). Values that change every frame do not belong in it.
namespace org::modules {

// A plain value of up to eight bytes: integers, enums, floats and pointers.
template<class T>
    requires (std::is_trivially_copyable_v<T> && sizeof(T) <= sizeof(uint64_t))
inline void AppendRevision(std::vector<uint64_t>& out, const T& value) {
    uint64_t word = 0;
    std::memcpy(&word, &value, sizeof(T));
    out.push_back(word);
}

// Rows of a plain type (a table a pass publishes, a list of dispatches) as a hash of their bytes and their count. The rows
// must have no padding whose bytes could differ (value-initialized rows of 4-byte fields are fine).
template<class T>
    requires std::is_trivially_copyable_v<T>
inline void AppendRevisionRows(std::vector<uint64_t>& out, const T* rows, size_t count) {
    uint64_t hash = 1469598103934665603ull;
    const auto* bytes = reinterpret_cast<const unsigned char*>(rows);
    for (size_t i = 0, n = count * sizeof(T); i < n; ++i) hash = (hash ^ bytes[i]) * 1099511628211ull;
    out.push_back(hash);
    out.push_back(count);
}

// The pipelines a pass declared, kept for its Revision (BasicRenderer's br::render::DeclaredPipelines): a pass's bindings
// hold its pipelines, but Revision sees only the pass. Declare clears it and adds each pipeline as it declares it.
class PipelineRevisionSet {
public:
    void Clear() { m_pipelines.clear(); }
    ModulePipeline Add(ModulePipeline pipeline) {
        m_pipelines.push_back(pipeline);
        return pipeline;
    }
    void Append(std::vector<uint64_t>& out) const {
        for (const auto& pipeline : m_pipelines) AppendPipelineRevision(out, pipeline);
    }

private:
    std::vector<ModulePipeline> m_pipelines;
};

} // namespace org::modules
