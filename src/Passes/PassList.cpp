#include <ORGModuleServices/Passes/PassList.h>

#include "ListedPasses.h"

#include <ORGModuleServices/Programs/ComputeProgram.h>

#include "Render/ConstantViews.h"
#include "Render/RunRef.h"
#include "Resources/GloballyIndexedResource.h"

#include <algorithm>
#include <exception>
#include <format>
#include <iterator>
#include <utility>

namespace org::services::passes {

namespace detail {

struct PassState {
    std::string name;  // "<prefix>.<step>"
    std::shared_ptr<const PassListHost> host;
    std::shared_ptr<const LatchBlock> latch;  // null when no pass of the list takes constants
    std::shared_ptr<const RunGate> gate;
    std::shared_ptr<const RunSlots<void>> data;    // a Custom's with data
    uint32_t offset = 0, stride = 0, bytes = 0;    // of the constants of each dispatch
    uint32_t entry = 0, entries = 1;               // in the gate
    uint32_t vertexCount = 3;
};

// A pass that Finish gives its place in the latch and the gate.
struct PreparedPass {
    PassState state;
    bool constantBuffer = false;  // the constants need a constant buffer's alignment
    bool finishOnly = true;       // has a prepare. A pass of fixed size also works without Finish
    PrepareFunction prepare;
    std::function<void(const PassState&)> place;  // tells the pass's spec, before any graph makes the pass
};

struct Prepared {
    std::vector<std::function<bool()>> eachRun;
    std::vector<PreparedPass> passes;
    std::vector<PassResource> resources;
};

void RunBase::AfterSubmit(std::function<void()> done) const {
    if (!m_state.host->afterSubmit) m_state.host->hooks.Fail(m_state.name, "prepare uses AfterSubmit, and the host has none");
    m_state.host->afterSubmit(std::move(done));
}

uint32_t RunBase::Next(const void* constants, uint32_t bytes) {
    if (m_used >= m_state.entries)
        m_state.host->hooks.Fail(m_state.name, std::format("prepare asked for more work than the pass has room for ({}, Dispatch::steps)", m_state.entries));
    const uint32_t index = m_used++;
    if (constants) m_state.latch->Write(m_run, m_state.offset + index * m_state.stride, { static_cast<const std::byte*>(constants), bytes });
    return m_state.entry + index;
}

void RunBase::OpenDispatch(const Groups& groups, const void* constants, uint32_t bytes) {
    m_state.gate->OpenDispatch(m_run, Next(constants, bytes), groups.x, groups.y, groups.z);
}

void RunBase::OpenDraw(const void* constants, uint32_t bytes) { m_state.gate->OpenDraw(m_run, Next(constants, bytes), m_state.vertexCount); }

void RunBase::OpenOnce(std::shared_ptr<const void> data) {
    const auto entry = Next(nullptr, 0);
    if (data) m_state.data->Store(m_run, std::move(data));
    m_state.gate->OpenDispatch(m_run, entry, 1);
}

}  // namespace detail

namespace {

// A dispatch or draw for Finish. fixed asks for its fixed size, when it has no prepare.
template<class Step>
detail::PreparedPass PreparedOf(const std::shared_ptr<Spec<Step>>& spec, uint32_t entries, detail::PrepareFunction fixed) {
    const auto& step = spec->step;
    detail::PreparedPass pass{ .finishOnly = static_cast<bool>(step.prepare), .prepare = step.prepare ? step.prepare.call : std::move(fixed) };
    pass.state.name = step.name;
    pass.state.entries = entries;
    pass.state.bytes = step.prepare.bytes;
    if constexpr (std::same_as<Step, Draw>) pass.state.vertexCount = step.vertexCount;
    pass.constantBuffer = std::ranges::any_of(step.bindings, [](const Bind& bind) { return bind.constants && bind.kind == Bind::Kind::Constants; });
    pass.place = [spec](const detail::PassState& state) {
        spec->step.gate = state.entry;
        spec->gate = state.gate;
        spec->own = state.latch;
        for (auto& bind : spec->step.bindings)
            if (bind.constants) {
                bind.value = state.offset;
                bind.stride = state.stride;
            }
    };
    return pass;
}

// A copy or clear with a prepare.
template<class RunOf, class Step>
detail::PreparedPass PreparedOnce(const std::shared_ptr<Spec<Step>>& spec) {
    detail::PreparedPass pass{ .prepare = [prepare = spec->step.prepare](const detail::PassState& state, const RunRef& current) {
                                  RunOf run(state, current);
                                  prepare(run);
                              },
        .place = [spec](const detail::PassState& state) {
            spec->step.gate = state.entry;
            spec->gate = state.gate;
        } };
    pass.state.name = spec->step.name;
    return pass;
}

// Whether a pass can declare the entry's view.
bool HasView(const Bind& bind) { return bind.kind == Bind::Kind::Srv || bind.kind == Bind::Kind::Uav || bind.kind == Bind::Kind::ConstantBuffer; }

}  // namespace

Bind Bind::SrvArray(PassResource texture, uint32_t mip) {
    Bind bind = Srv(std::move(texture), mip);
    bind.variant = static_cast<uint32_t>(SRVViewType::Texture2DArrayFull);
    return bind;
}

Bind Bind::SrvCube(PassResource texture) {
    Bind bind = Srv(std::move(texture));
    bind.variant = static_cast<uint32_t>(SRVViewType::TextureCube);
    return bind;
}

Bind Bind::UavArray(PassResource texture, uint32_t mip) {
    Bind bind = Uav(std::move(texture), mip);
    bind.variant = static_cast<uint32_t>(UAVViewType::Texture2DArrayFull);
    return bind;
}

uint32_t WordCount(const std::vector<Bind>& bindings, uint32_t sharedWords) {
    uint32_t words = 0;
    for (const auto& bind : bindings) {
        switch (bind.kind) {
        case Bind::Kind::Latch:
        case Bind::Kind::Table:
            words += 2;
            break;
        case Bind::Kind::Shared:
            words += sharedWords;
            break;
        default:
            ++words;
        }
    }
    return words;
}

PassList::PassList(std::shared_ptr<const PassListHost> host, std::string prefix, int32_t orderBase, std::shared_ptr<const LatchBlock> latch,
    std::shared_ptr<const RunGate> gate)
    : m_host(std::move(host)), m_prefix(std::move(prefix)), m_orderBase(orderBase), m_latch(std::move(latch)), m_gate(std::move(gate)),
      m_prepared(std::make_unique<detail::Prepared>()) {}

PassList::~PassList() = default;

bool PassList::HasEntry(std::string_view name, std::optional<uint32_t> entry) {
    if (!entry || (m_gate && *entry < m_gate->Entries())) return true;
    Fail(std::format("{}: gate entry {} is not one of the list's gate", name, *entry));
    return false;
}

bool PassList::Check(std::string_view name, const std::vector<Bind>& bindings, uint32_t programWords, std::optional<uint32_t> gate,
    const std::vector<Bind>& table, uint32_t steps, const std::type_info* constants) {
    const auto fail = [&](std::string_view why) {
        Fail(std::format("{}: {}", name, why));
        return false;
    };
    // An entry of the push block, the table or a step.
    const auto complete = [&](const Bind& bind, std::string_view what) {
        if (HasView(bind) && !bind.resource) return fail(std::format("{} is missing", what));
        if (bind.kind == Bind::Kind::Published && !(m_host->isPublished && m_host->isPublished(bind.id))) return fail(std::format("{} is not published", bind.id));
        return true;
    };
    const auto tables = std::ranges::count_if(bindings, [](const Bind& bind) { return bind.kind == Bind::Kind::Table || bind.kind == Bind::Kind::ConstantTable; });
    if (tables != (table.empty() ? 0 : 1)) return fail(std::format("{} table entries in the push block and {} table words", tables, table.size()));
    for (const auto& bind : table) {
        if (bind.kind != Bind::Kind::Srv && bind.kind != Bind::Kind::Uav && bind.kind != Bind::Kind::Published && bind.kind != Bind::Kind::Handle)
            return fail("a table entry is an Srv, Uav, Published or Handle");
        if (!complete(bind, "a table input")) return false;
    }
    bool shared = false;
    for (const auto& bind : bindings) {
        if (bind.kind == Bind::Kind::PerStep) {
            if (bind.perStep.size() != steps) return fail(std::format("an entry for {} steps, the pass has {}", bind.perStep.size(), steps));
            for (const auto& step : bind.perStep) {
                if (step.kind != Bind::Kind::Srv && step.kind != Bind::Kind::Uav && step.kind != Bind::Kind::Handle)
                    return fail("a step's entry is an Srv, Uav or Handle");
                if (!complete(step, "a step's input")) return false;
            }
        }
        if (!complete(bind, "an input")) return false;
        shared = shared || bind.kind == Bind::Kind::Shared;
        if (bind.constants) {
            if (!constants) return fail("a constants entry, and no prepare that gives constants");
            if (*bind.constants != *constants)
                return fail(std::format("the constants entry is a {}, prepare gives a {}", bind.constants->name(), constants->name()));
            continue;
        }
        if (bind.kind != Bind::Kind::Latch && bind.kind != Bind::Kind::Constants) continue;
        if (!m_latch) return fail("a latch entry, and the list has no latch");
        if (bind.kind == Bind::Kind::Latch && bind.value >= m_latch->Stride()) return fail(std::format("byte {} is past the latch's end", bind.value));
        if (bind.kind == Bind::Kind::Constants && (bind.value % ConstantViews::kAlignment || bind.value >= m_latch->Stride()))
            return fail(std::format("a constant buffer cannot start at byte {} of the latch", bind.value));
    }
    if (constants && std::ranges::none_of(bindings, [](const Bind& bind) { return bind.constants != nullptr; }))
        return fail(std::format("prepare gives a {}, and no Bind::Constants or Bind::Latch of it is among the bindings", constants->name()));
    if (shared && !m_host->declareShared) return fail("a shared entry, and the host has no shared constants");
    if (const auto words = WordCount(bindings, m_host->sharedWords); words != programWords)
        return fail(std::format("{} push words, the program takes {}", words, programWords));
    if (!HasEntry(name, gate)) return false;
    m_readsShared = m_readsShared || shared;
    return true;
}

void PassList::Push(std::string_view step, PassKind kind, std::function<std::shared_ptr<RenderPass>()> make, bool atExecution) {
    m_passes.push_back({ .name = std::format("{}.{}", m_prefix, step),
        .order = m_orderBase + static_cast<int32_t>(m_passes.size()),
        .kind = kind,
        .make = std::move(make),
        .atExecution = atExecution });
}

void PassList::Add(Draw draw) {
    if (!draw.program || (!draw.target && (!draw.depth || !draw.extraTargets.empty())) || std::ranges::any_of(draw.extraTargets, [](const auto& target) { return !target; }))
        return Fail(std::format("{}: a program or target is missing", draw.name));
    if (static_cast<bool>(draw.depth) != draw.program->hasDepth)
        return Fail(std::format("{}: {}", draw.name, draw.program->hasDepth ? "the program has a depth format and no depth target is given" : "a depth target is given and the program has no depth format"));
    if (const auto targets = (draw.target ? 1u : 0u) + draw.extraTargets.size(); targets != draw.program->targetCount)
        return Fail(std::format("{}: {} targets, the program has {}", draw.name, targets, draw.program->targetCount));
    if (draw.prepare && (draw.gate || draw.arguments)) return Fail(std::format("{}: a pass with a prepare takes no gate and no arguments", draw.name));
    if (!Check(draw.name, draw.bindings, draw.program->constantWords, draw.gate, draw.table, 1, draw.prepare.type)) return;
    Name(draw.bindings);
    Name(draw.table);
    Name(draw.target);
    Name(draw.depth);
    for (const auto& target : draw.extraTargets) Name(target);
    const std::string step = draw.name;
    draw.name = std::format("{}.{}", m_prefix, step);
    auto spec = std::make_shared<Spec<Draw>>(Spec<Draw>{ m_host, std::move(draw), m_latch, m_gate });
    if (!spec->step.gate && !spec->step.arguments)
        m_prepared->passes.push_back(PreparedOf(spec, 1, [](const detail::PassState& state, const RunRef& run) { DrawRun<>(state, run).Draw(); }));
    Push(step, PassKind::Render, [spec] { return MakePass(spec); });
}

void PassList::Add(Dispatch dispatch) {
    if (!dispatch.program) return Fail(std::format("{}: a program is missing", dispatch.name));
    if (dispatch.prepare && (dispatch.gate || dispatch.arguments))
        return Fail(std::format("{}: a pass with a prepare takes no gate and no arguments", dispatch.name));
    if (!Check(dispatch.name, dispatch.bindings, dispatch.program->constantWords, dispatch.gate, dispatch.table, dispatch.steps, dispatch.prepare.type)) return;
    if (!dispatch.steps || (dispatch.steps > 1 && !dispatch.prepare && (!dispatch.gate || *dispatch.gate + dispatch.steps > m_gate->Entries())))
        return Fail(std::format("{}: {} dispatches need as many gate entries", dispatch.name, dispatch.steps));
    Name(dispatch.bindings);
    Name(dispatch.table);
    const std::string step = dispatch.name;
    dispatch.name = std::format("{}.{}", m_prefix, step);
    auto spec = std::make_shared<Spec<Dispatch>>(Spec<Dispatch>{ m_host, std::move(dispatch), m_latch, m_gate });
    if (!spec->step.gate && !spec->step.arguments)
        m_prepared->passes.push_back(PreparedOf(spec, spec->step.steps, [groups = spec->step.groups](const detail::PassState& state, const RunRef& run) {
            Run<>(state, run).Dispatch({ groups[0], groups[1], groups[2] });
        }));
    Push(step, PassKind::Compute, [spec] { return MakePass(spec); });
}

void PassList::Add(Copy copy) {
    if (!copy.source || !copy.target || !copy.width != !copy.height || (!copy.depth && copy.width) || !copy.slices || !copy.mips)
        return Fail(std::format("{}: the copy's textures or size are missing", copy.name));
    if (!HasEntry(copy.name, copy.gate) || !HasEntry(copy.name, copy.skipGate)) return;
    if (copy.prepare && (copy.gate || copy.skipGate)) return Fail(std::format("{}: a pass with a prepare takes no gate", copy.name));
    Name(copy.source);
    Name(copy.target);
    // A copy cannot take its work from the gate, so a gated one is recorded at execution.
    const bool atExecution = copy.gate || copy.skipGate || copy.prepare;
    const bool plain = copy.depth == 1 && copy.slices == 1 && copy.mips == 1;
    auto depthCopy = plain && m_host->depthCopy ? m_host->depthCopy(copy.source, copy.target) : DepthCopyProgram{};
    const std::string step = copy.name;
    copy.name = std::format("{}.{}", m_prefix, step);
    auto spec = std::make_shared<Spec<Copy>>(Spec<Copy>{ m_host, std::move(copy), m_latch, m_gate });
    if (spec->step.prepare) m_prepared->passes.push_back(PreparedOnce<CopyRun>(spec));
    if (depthCopy.program)
        Push(step, PassKind::Render, [spec, depthCopy = std::move(depthCopy)] { return MakeDepthCopyPass(spec, depthCopy); }, atExecution);
    else
        Push(step, PassKind::Copy, [spec] { return MakePass(spec); }, atExecution);
}

void PassList::Add(Clear clear) {
    if (!clear.target) return Fail(std::format("{}: the texture to clear is missing", clear.name));
    if (!HasEntry(clear.name, clear.gate)) return;
    if (clear.prepare && clear.gate) return Fail(std::format("{}: a pass with a prepare takes no gate", clear.name));
    Name(clear.target);
    const bool atExecution = clear.gate || clear.prepare;
    const std::string step = clear.name;
    clear.name = std::format("{}.{}", m_prefix, step);
    auto spec = std::make_shared<Spec<Clear>>(Spec<Clear>{ m_host, std::move(clear), nullptr, m_gate });
    if (spec->step.prepare) m_prepared->passes.push_back(PreparedOnce<ClearRun>(spec));
    Push(step, PassKind::Compute, [spec] { return MakePass(spec); }, atExecution);
}

void PassList::AddCustom(detail::CustomPass pass) {
    const std::string step = pass.name;
    pass.name = std::format("{}.{}", m_prefix, step);
    auto spec = std::make_shared<CustomSpec>(CustomSpec{ .host = m_host, .pass = std::move(pass) });
    if (spec->pass.hasData) spec->data = std::make_shared<RunSlots<void>>();
    detail::PreparedPass prepared{ .prepare = spec->pass.prepare, .place = [spec](const detail::PassState& state) {
                                      spec->entry = state.entry;
                                      spec->gate = state.gate;
                                  } };
    prepared.state.name = spec->pass.name;
    prepared.state.data = spec->data;
    m_prepared->passes.push_back(std::move(prepared));
    Push(step, spec->pass.kind, [spec] { return MakePass(spec); }, true);
}

void PassList::Add(std::string_view name, PassKind kind, std::function<std::shared_ptr<RenderPass>()> make, bool atExecution) {
    if (!make) return Fail(std::format("{}: no pass", name));
    Push(name, kind, std::move(make), atExecution);
}

void PassList::AddEachRun(std::function<bool()> make) { m_prepared->eachRun.push_back(std::move(make)); }

void PassList::Name(const PassResource& resource) {
    if (!resource.Name().empty()) m_prepared->resources.push_back(resource);
}

void PassList::Name(const std::vector<Bind>& bindings) {
    for (const auto& bind : bindings) {
        Name(bind.resource);
        Name(bind.perStep);
    }
}

bool PassList::NeedsPrepare() const { return !m_prepared->passes.empty(); }

PassList::Finished PassList::Finish() {
    if (Failed()) m_host->hooks.Fail(m_prefix, m_failure);

    uint32_t bytes = 0, entries = 0;
    for (auto& pass : m_prepared->passes) {
        auto& state = pass.state;
        state.entry = std::exchange(entries, entries + state.entries);
        if (!state.bytes) continue;
        const uint32_t alignment = pass.constantBuffer ? ConstantViews::kAlignment : 16u;
        const auto aligned = [alignment](uint32_t size) { return (size + alignment - 1) / alignment * alignment; };
        state.stride = aligned(state.bytes);
        state.offset = aligned(bytes);
        bytes = state.offset + state.stride * state.entries;
    }
    std::shared_ptr<const LatchBlock> latch;
    std::shared_ptr<const RunGate> gate;
    std::string error;
    try {
        if (bytes) latch = LatchBlock::Create(m_prefix + ".prepared", bytes);
        if (entries) gate = RunGate::Create(m_prefix + ".prepared.gate", entries, &error);
    } catch (const std::exception& exception) {
        error = exception.what();
    }
    if ((bytes && !latch) || (entries && !gate)) m_host->hooks.Fail(m_prefix, std::format("the latch and run gate of its passes could not be made ({})", error));
    for (auto& pass : m_prepared->passes) {
        pass.state.host = m_host;
        pass.state.latch = latch;
        pass.state.gate = gate;
        pass.place(pass.state);
    }

    // A list is used once.
    const std::shared_ptr<detail::Prepared> prepared = std::exchange(m_prepared, std::make_unique<detail::Prepared>());
    Finished finished{ .passes = std::exchange(m_passes, {}), .resources = std::move(prepared->resources) };
    if (!prepared->passes.empty())
        finished.prepare = [prepared](const RunRef& run) {
            if (!std::ranges::all_of(prepared->eachRun, [](const auto& make) { return make(); })) return;
            for (const auto& pass : prepared->passes) pass.prepare(pass.state, run);
        };
    return finished;
}

std::vector<ListedPass> PassList::Take() {
    if (std::ranges::any_of(m_prepared->passes, &detail::PreparedPass::finishOnly) || !m_prepared->eachRun.empty())
        m_host->hooks.Fail(m_prefix, "a pass has a prepare, so the list needs Finish");
    return std::exchange(m_passes, {});
}

void PassList::Fail(std::string_view reason) {
    if (m_failure.empty()) m_failure = std::format("{}: {}", m_prefix, reason);
}

}  // namespace org::services::passes
