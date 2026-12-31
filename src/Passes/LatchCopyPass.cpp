#include <ORGModuleServices/Passes/LatchCopyPass.h>

#include "Render/LatchBlock.h"
#include "Render/PassBuilders.h"
#include "Render/RunGate.h"
#include "RenderPasses/Base/TypedRenderGraphPass.h"
#include "Resources/Buffers/Buffer.h"

#include <cstddef>
#include <utility>

namespace org::services {

namespace {

struct LatchCopyBindings {
    std::vector<ResourceBindingToken> targets;
};

struct LatchCopyFrame {
    std::vector<LatchPart> parts;
    std::shared_ptr<const LatchBlock> latch;
    std::shared_ptr<const RunGate> gate;
    uint32_t entry = 0;
};

class LatchCopyPass final : public TypedRenderGraphPass<LatchCopyPass, LatchCopyFrame, LatchCopyBindings> {
public:
    // Its commands depend on the run only through SkipsAtExecution and the latch's region, so a kept late batch keeps its list.
    static constexpr bool kRecordKeyedBySkip = true;
    static constexpr bool kRecordOnWorker = true;

    explicit LatchCopyPass(LatchCopyFrame frame) : m_frame(std::move(frame)) {}

    LatchCopyBindings Declare(PassBuilder& builder) {
        builder.PreferQueue(QueueKind::Graphics);
        LatchCopyBindings bindings;
        for (const auto& part : m_frame.parts) bindings.targets.push_back(builder.CopyDestination(part.target));
        return bindings;
    }

    void Revision(std::vector<uint64_t>& out) const {
        out.push_back(reinterpret_cast<std::uintptr_t>(m_frame.latch.get()));
        out.push_back(reinterpret_cast<std::uintptr_t>(m_frame.gate.get()));
        out.push_back(m_frame.entry);
        for (const auto& part : m_frame.parts) out.push_back(uint64_t{ part.offset } << 32 | part.bytes);
    }

    LatchCopyFrame Prepare(const LatchCopyBindings&, const PassPrepareContext&) const { return m_frame; }

    // A kept recording copies in closed runs too, which is harmless: its readers do nothing then.
    static bool SkipsAtExecution(const LatchCopyBindings&, const LatchCopyFrame& frame, const PassRecordContext& recording) {
        return frame.gate && !frame.gate->IsOpen(recording.Run(), frame.entry);
    }

    static void Record(const LatchCopyBindings& bindings, const LatchCopyFrame& frame, PassRecordContext& recording) {
        const auto region = frame.latch->At(recording.Run());
        const auto source = region.buffer->GetAPIResource().GetHandle();
        for (std::size_t i = 0; i < frame.parts.size(); ++i)
            recording.Commands().CopyBufferRegion(recording.Resolve(bindings.targets[i]).GetHandle(), 0, source, region.offset + frame.parts[i].offset,
                frame.parts[i].bytes);
    }

private:
    LatchCopyFrame m_frame;
};

}  // namespace

std::shared_ptr<RenderPass> MakeLatchCopyPass(std::vector<LatchPart> parts, std::shared_ptr<const LatchBlock> latch, std::shared_ptr<const RunGate> gate,
    uint32_t entry) {
    return std::make_shared<LatchCopyPass>(LatchCopyFrame{ std::move(parts), std::move(latch), std::move(gate), entry });
}

}  // namespace org::services
