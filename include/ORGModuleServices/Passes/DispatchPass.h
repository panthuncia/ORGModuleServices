#pragma once

#include <ORGModuleServices/Passes/ComputeKernel.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include "Render/LatchBlock.h"
#include "Render/LatchedCopies.h"
#include "Render/PassBuilders.h"
#include "RenderPasses/Base/TypedRenderGraphPass.h"

namespace org::services {

// A compute pass that is one dispatch, described instead of written as a class: which declared view goes in which root
// constant, and what a run dispatches. Constants is the shader's constant block at b0, a plain struct of 32-bit words.
//
// Use it when the kernel, the constants or the group counts come from the graph's preparation. Use PassList.h when a host has
// them only when it writes a run's values, or wants several passes described together.

// The constants that take a declared view's bindless index.
template<class Constants>
class DispatchViews {
public:
    static_assert(std::is_standard_layout_v<Constants> && std::is_trivially_copyable_v<Constants>);
    static constexpr uint32_t kWords = sizeof(Constants) / sizeof(uint32_t);
    static_assert(sizeof(Constants) % sizeof(uint32_t) == 0 && kWords <= 64);

    using Field = uint32_t Constants::*;
    struct Bound {
        uint32_t word = 0;
        DeclaredViewToken view;
    };

    void Bind(Field field, DeclaredViewToken view) { bound.push_back({ Word(field), std::move(view) }); }
    // An element of an array of indices.
    template<size_t N>
    void Bind(uint32_t (Constants::*field)[N], size_t index, DeclaredViewToken view) {
        bound.push_back({ WordOf([&](const Constants& at) { return &(at.*field)[index]; }), std::move(view) });
    }

    // The field's place in the block, in words.
    static uint32_t Word(Field field) {
        return WordOf([&](const Constants& at) { return &(at.*field); });
    }

    std::vector<Bound> bound;

private:
    template<class AddressOf>
    static uint32_t WordOf(const AddressOf& addressOf) {
        const Constants at{};
        return static_cast<uint32_t>((reinterpret_cast<const std::byte*>(addressOf(at)) - reinterpret_cast<const std::byte*>(&at)) / sizeof(uint32_t));
    }
};

// What one run dispatches. Without a kernel, or with no groups, it records nothing.
template<class Constants>
struct Dispatch {
    std::shared_ptr<const ComputeKernel> kernel;
    Constants constants{};
    uint32_t x = 0, y = 1;
    // When set, the run's region at latchOffset goes into the constants latchIndex and latchOffset, if the block has them.
    std::shared_ptr<const LatchBlock> latch;
    uint32_t latchOffset = 0;
    // The group counts are then three uints at this offset of the latch region, instead of x and y.
    std::optional<uint32_t> latchedGroups;

    template<class Grid>
    void Groups(const Grid& grid) {
        x = grid.x;
        y = grid.y;
    }
    // The run does not read the view bound to field, which keeps the value it has in constants.
    void LeaveOut(typename DispatchViews<Constants>::Field field) { leftOut |= uint64_t{ 1 } << DispatchViews<Constants>::Word(field); }
    bool LeavesOut(uint32_t word) const { return leftOut >> word & 1; }

private:
    uint64_t leftOut = 0;
};

template<class Constants>
struct DispatchPassDesc {
    QueueKind queue = QueueKind::Graphics;
    // At graph build. Declares everything the shader touches, and binds the views it finds through its constants.
    std::function<void(PassBuilder&, DispatchViews<Constants>&)> declare;
    // Per preparation. It may run on a worker, so it must read state published for preparation.
    std::function<Dispatch<Constants>(const PassPrepareContext&)> prepare;
    // Optional. Added to the pass's revision: what the dispatch depends on beyond the preparation's host data.
    std::function<void(std::vector<uint64_t>&)> revision;
};

template<class Constants>
class DispatchPass final : public TypedRenderGraphPass<DispatchPass<Constants>, Dispatch<Constants>, std::shared_ptr<const DispatchViews<Constants>>> {
public:
    using Bindings = std::shared_ptr<const DispatchViews<Constants>>;

    explicit DispatchPass(DispatchPassDesc<Constants> desc) : m_desc(std::move(desc)) {}

    Bindings Declare(PassBuilder& builder) {
        builder.PreferQueue(m_desc.queue);
        auto views = std::make_shared<DispatchViews<Constants>>();
        m_desc.declare(builder, *views);
        return views;
    }

    void Revision(std::vector<uint64_t>& out) const {
        if (m_desc.revision) m_desc.revision(out);
    }

    Dispatch<Constants> Prepare(const Bindings&, const PassPrepareContext& preparation) const { return m_desc.prepare(preparation); }

    static void Record(const Bindings& bindings, const Dispatch<Constants>& frame, PassRecordContext& recording) {
        if (!frame.kernel) return;
        auto constants = frame.constants;
        const std::span<uint32_t> words(reinterpret_cast<uint32_t*>(&constants), DispatchViews<Constants>::kWords);
        for (const auto& [word, view] : bindings->bound)
            if (!frame.LeavesOut(word)) words[word] = recording.Index(view);
        if constexpr (requires { constants.latchIndex; constants.latchOffset; })
            if (frame.latch) SetLatchWords(constants, *frame.latch, recording.Run(), frame.latchOffset);
        if (frame.latchedGroups)
            frame.kernel->DispatchIndirect(recording, words, *frame.latch, *frame.latchedGroups);
        else
            frame.kernel->Dispatch(recording, words, frame.x, frame.y, 1);
    }

private:
    DispatchPassDesc<Constants> m_desc;
};

template<class Constants>
std::shared_ptr<RenderPass> MakeDispatchPass(DispatchPassDesc<Constants> desc) {
    return std::make_shared<DispatchPass<Constants>>(std::move(desc));
}

}
