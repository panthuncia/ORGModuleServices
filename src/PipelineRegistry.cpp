#include <ORGModuleServices/PipelineRegistry.h>
#include "CompletionFlight.h"

#include <algorithm>
#include <cctype>
#include <exception>
#include <memory>
#include <stdexcept>
#include <utility>

namespace org::services {

namespace {
// A shader file's name as the registry compares it: lower case, forward slashes, relative to the shader directory where the path
// names it ("data/shaders/").
std::string NormalizeShaderPath(std::string_view path) {
    std::string out(path);
    for (auto& c : out) c = c == '\\' ? '/' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    constexpr std::string_view kShaders = "data/shaders/";
    if (const auto at = out.rfind(kShaders); at != std::string::npos) out.erase(0, at + kShaders.size());
    while (out.starts_with("./")) out.erase(0, 2);
    return out;
}
// A changed file (normalized) is a source's when it is that file, or a path ending in it (an absolute path, a mod manager's).
bool SameShaderFile(std::string_view changed, std::string_view source) {
    if (source.empty()) return false;
    if (changed == source) return true;
    return changed.size() > source.size() && changed.ends_with(source) && changed[changed.size() - source.size() - 1] == '/';
}
constexpr size_t kMaxErrors = 8;
}

LivePipelineSlot::LivePipelineSlot(PipelineVersionPtr first) : versions_(std::make_shared<const Versions>(Versions{ std::move(first) })) {}

PipelineVersionPtr LivePipelineSlot::Current() const noexcept { return versions_.load(std::memory_order_acquire)->back(); }

PipelineVersionPtr LivePipelineSlot::At(uint64_t generation) const noexcept {
    const auto versions = versions_.load(std::memory_order_acquire);
    // Newest first: the first one published at or before the generation.
    for (auto it = versions->rbegin(); it != versions->rend(); ++it)
        if ((*it)->generation <= generation) return *it;
    return versions->front();
}

void LivePipelineSlot::Append(PipelineVersionPtr version) {
    auto next = std::make_shared<Versions>(*versions_.load(std::memory_order_acquire));
    next->push_back(std::move(version));
    versions_.store(std::shared_ptr<const Versions>(std::move(next)), std::memory_order_release);
}

void LivePipelineSlot::DropBefore(uint64_t oldest, std::vector<PipelinePayload>& released) {
    const auto versions = versions_.load(std::memory_order_acquire);
    // The version the oldest pin binds, and every newer one, stay.
    size_t keep = 0;
    for (size_t i = 0; i < versions->size(); ++i)
        if ((*versions)[i]->generation <= oldest) keep = i;
    if (keep == 0) return;
    for (size_t i = 0; i < keep; ++i) released.push_back((*versions)[i]->payload);
    versions_.store(std::make_shared<const Versions>(versions->begin() + static_cast<std::ptrdiff_t>(keep), versions->end()), std::memory_order_release);
}

struct PipelineRegistry::Entry {
    std::weak_ptr<LivePipelineSlot> slot;
    LivePipelineDesc desc;     // sources normalized; immutable once registered
    uint64_t fingerprint{};    // the slot's newest version's (mutex_)
    bool stale{};              // built for an earlier SourcesGeneration: in the next reload (mutex_)
    bool inBatch{};            // the running reload's (mutex_)
    bool forced{};             // a superseded reload was to build it even when unchanged, so the next one does (mutex_)
};

// A reload, or a part of one: its entries and their rebuilds' results, each written once by its done, counted down to zero.
struct PipelineRegistry::Batch {
    struct Result {
        std::atomic<bool> done{ false };
        LiveBuild build;
    };
    std::vector<std::shared_ptr<Entry>> entries;
    std::vector<LiveRebuildRequest> requests;
    std::unique_ptr<Result[]> results;
    std::atomic<uint32_t> remaining{ 0 };
    std::chrono::steady_clock::time_point started;
    uint64_t inputs{};  // the host's inputs revision before any rebuild started
    std::shared_ptr<std::atomic<bool>> superseded = std::make_shared<std::atomic<bool>>(false);

    void Complete(size_t index, LiveBuild build) {
        auto& result = results[index];
        if (result.done.exchange(true, std::memory_order_acq_rel)) return;  // a second call is ignored
        result.build = std::move(build);
        remaining.fetch_sub(1, std::memory_order_acq_rel);
    }
};

PipelineRegistry::~PipelineRegistry() = default;

void PipelineRegistry::Configure(ServiceSubmit submit) { std::scoped_lock lock(mutex_); submit_ = std::move(submit); }

void PipelineRegistry::SetInputs(std::function<uint64_t()> revision) { std::scoped_lock lock(mutex_); inputs_ = std::move(revision); }

void PipelineRegistry::AddListener(std::function<void()> listener) {
    if (!listener) return;
    std::scoped_lock lock(mutex_);
    listeners_.push_back(std::move(listener));
}

void PipelineRegistry::PruneLocked() {
    std::erase_if(entries_, [](const std::shared_ptr<Entry>& entry) { return entry->slot.expired() && !entry->inBatch; });
    pruneAt_ = (std::max<size_t>)(64, entries_.size() * 2);
}

std::shared_ptr<LivePipelineSlot> PipelineRegistry::Register(LivePipelineDesc desc, PipelinePayload payload, uint64_t fingerprint, uint64_t builtFor) {
    auto slot = std::make_shared<LivePipelineSlot>(
        std::make_shared<const PipelineVersion>(PipelineVersion{ std::move(payload), generation_.load(std::memory_order_acquire) }));
    auto entry = std::make_shared<Entry>();
    entry->slot = slot;
    for (auto& source : desc.sources) source = NormalizeShaderPath(source);
    entry->desc = std::move(desc);
    entry->fingerprint = fingerprint;
    std::scoped_lock lock(mutex_);
    if (entries_.size() >= pruneAt_) PruneLocked();
    // Its files were read before the last reload began: the next Service rebuilds it from them as they are now.
    if (builtFor < sourcesGeneration_.load(std::memory_order_acquire)) {
        entry->stale = true;
        asked_.store(true, std::memory_order_release);
    }
    entries_.push_back(std::move(entry));
    return slot;
}

void PipelineRegistry::RequestReload(std::string_view changedFile, bool force) {
    std::scoped_lock lock(mutex_);
    request_.asked = true;
    request_.force = request_.force || force;
    if (changedFile.empty()) request_.all = true;
    else if (!request_.all) {
        auto file = NormalizeShaderPath(changedFile);
        if (std::ranges::find(request_.files, file) == request_.files.end()) request_.files.push_back(std::move(file));
    }
    asked_.store(true, std::memory_order_release);
}

std::shared_ptr<const PipelinePin> PipelineRegistry::Pin() {
    std::scoped_lock lock(mutex_);
    auto pin = std::make_shared<const PipelinePin>(PipelinePin{ generation_.load(std::memory_order_acquire) });
    if (pins_.size() >= prunePinsAt_) {
        std::erase_if(pins_, [](const std::weak_ptr<const PipelinePin>& held) { return held.expired(); });
        prunePinsAt_ = (std::max<size_t>)(64, pins_.size() * 2);
    }
    pins_.push_back(pin);
    return pin;
}

PipelineRegistry::ServiceResult PipelineRegistry::Service() {
    ServiceResult result;
    if (running_ && Outdated()) {
        SupersedeBatch();
        result.superseded = true;
    }
    if (!running_ && asked_.load(std::memory_order_acquire)) StartBatch(false);
    // Every rebuild may have completed at once (nothing changed, or no entry to rebuild).
    while (running_ && running_->remaining.load(std::memory_order_acquire) == 0) {
        // Looked at again now that every result is in: the last ones may be from inputs that moved since. The next Service supersedes it.
        if (Outdated()) break;
        if (asked_.load(std::memory_order_acquire)) {
            // Pipelines registered meanwhile were built from the files of before. The new generation waits for them, so none of its
            // pipelines is from an older set than the rest.
            parts_.push_back(std::move(running_));
            running_.reset();
            StartBatch(true);
            continue;
        }
        result.published += FinishBatch();
        result.finished = true;
    }
    return result;
}

bool PipelineRegistry::Outdated() const {
    std::scoped_lock lock(mutex_);
    return request_.asked || (inputs_ && inputs_() != running_->inputs);
}

void PipelineRegistry::SupersedeBatch() {
    parts_.push_back(std::move(running_));
    running_.reset();
    std::scoped_lock lock(mutex_);
    for (const auto& part : parts_) {
        // Its rebuilds not started yet never start, and the ones under way stop at their next step.
        part->superseded->store(true, std::memory_order_release);
        // None of them has what it was asked to have, so all are in the next reload.
        for (size_t i = 0; i < part->entries.size(); ++i) {
            auto& entry = *part->entries[i];
            entry.inBatch = false;
            entry.stale = true;
            entry.forced = entry.forced || part->requests[i].force;
        }
    }
    parts_.clear();
    asked_.store(true, std::memory_order_release);
}

void PipelineRegistry::StartBatch(bool part) {
    auto batch = std::make_shared<Batch>();
    batch->started = part ? parts_.front()->started : std::chrono::steady_clock::now();
    // Before asked_ is cleared, so Idle never sees neither.
    batchRunning_.store(true, std::memory_order_release);
    bool moved = false;
    ServiceSubmit submit;
    {
        std::scoped_lock lock(mutex_);
        // Read before any rebuild starts. A part keeps the reload's, since its results are published with the others.
        batch->inputs = part ? parts_.front()->inputs : inputs_ ? inputs_() : 0;
        // A part takes the stale entries only. A request made since supersedes the reload.
        const Request request = part ? Request{} : std::exchange(request_, {});
        asked_.store(request_.asked, std::memory_order_release);
        PruneLocked();
        // A changed file no entry is built from is an include (or unknown): it may be any entry's, so every entry is rebuilt; the
        // unchanged ones come back so (their fingerprints) at a compile cache hit's cost.
        bool all = request.all;
        for (const auto& file : request.files) {
            const bool declared = std::ranges::any_of(entries_, [&](const std::shared_ptr<Entry>& entry) {
                return std::ranges::any_of(entry->desc.sources, [&](const std::string& source) { return SameShaderFile(file, source); });
            });
            all = all || !declared;
        }
        for (const auto& entry : entries_) {
            if (entry->inBatch || entry->slot.expired()) continue;
            const bool picked = request.asked && (all || std::ranges::any_of(request.files, [&](const std::string& file) {
                return std::ranges::any_of(entry->desc.sources, [&](const std::string& source) { return SameShaderFile(file, source); });
            }));
            if (!picked && !entry->stale) continue;
            batch->entries.push_back(entry);
            batch->requests.push_back({ entry->fingerprint, (picked && request.force) || entry->forced, batch->superseded });
            entry->stale = false;
            entry->forced = false;
            entry->inBatch = true;
        }
        // The files are read again from here on (a rebuild below reads them after this).
        if (request.asked) {
            sourcesGeneration_.fetch_add(1, std::memory_order_acq_rel);
            moved = true;
        }
        submit = submit_;
    }
    batch->results = std::make_unique<Batch::Result[]>(batch->entries.size());
    batch->remaining.store(static_cast<uint32_t>(batch->entries.size()), std::memory_order_release);
    running_ = batch;
    if (moved) Notify();
    if (batch->entries.empty()) return;
    // One task starts every rebuild in turn; a rebuild only starts its work (compiles), which completes on other threads.
    ServiceTask task = [batch] {
        for (size_t i = 0; i < batch->entries.size(); ++i) {
            if (batch->superseded->load(std::memory_order_acquire)) return;
            const auto& rebuild = batch->entries[i]->desc.rebuild;
            if (!rebuild) {
                batch->Complete(i, LiveBuild{ {}, 0, "no rebuild function" });
                continue;
            }
            try {
                rebuild(batch->requests[i], [batch, i](LiveBuild build) { batch->Complete(i, std::move(build)); });
            } catch (const std::exception& e) {
                batch->Complete(i, LiveBuild{ {}, 0, e.what() });
            } catch (...) {
                batch->Complete(i, LiveBuild{ {}, 0, "the rebuild threw" });
            }
        }
    };
    if (!detail::LaunchServiceTask(submit, std::move(task)))
        for (size_t i = 0; i < batch->entries.size(); ++i) batch->Complete(i, LiveBuild{ {}, 0, "the registry's submitter refused the reload" });
}

std::optional<PipelineRegistry::RunningReload> PipelineRegistry::Running(size_t maxWaiting) const {
    if (!running_) return std::nullopt;
    RunningReload out;
    out.entries = static_cast<uint32_t>(running_->entries.size());
    for (const auto& part : parts_) out.entries += static_cast<uint32_t>(part->entries.size());
    out.remaining = running_->remaining.load(std::memory_order_acquire);
    out.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - running_->started).count();
    for (size_t i = 0; i < running_->entries.size() && out.waiting.size() < maxWaiting; ++i)
        if (!running_->results[i].done.load(std::memory_order_acquire)) out.waiting.push_back(running_->entries[i]->desc.id);
    return out;
}

void BuildPipeline(const ServiceSubmit& submit, std::function<PipelinePayload()> build, LiveRebuildDone done) {
    // Shared, so a refused task still has its done to call.
    auto finish = std::make_shared<LiveRebuildDone>(std::move(done));
    ServiceTask task = [finish, build = std::move(build)]() mutable {
        LiveBuild result;
        try {
            if (!build)
                result.error = "the pipeline has no build function";
            else if (result.payload = build(); !result.payload)
                result.error = "the pipeline build returned no payload";
        } catch (const std::exception& e) {
            result.error = e.what();
        } catch (...) {
            result.error = "the pipeline build threw";
        }
        // The build's captures go before done runs.
        build = {};
        (*finish)(std::move(result));
    };
    if (!detail::LaunchServiceTask(submit, std::move(task))) (*finish)(LiveBuild{ {}, 0, "the pipeline submitter refused the build" });
}

uint32_t PipelineRegistry::FinishBatch() {
    parts_.push_back(std::move(running_));
    running_.reset();
    const auto parts = std::exchange(parts_, {});
    ReloadOutcome outcome;
    outcome.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - parts.front()->started).count();
    uint32_t published = 0;
    {
        std::scoped_lock lock(mutex_);
        outcome.serial = outcome_.serial + 1;
        // Every new payload of this reload is a version of the same next generation. A pin taken before binds none of them.
        const uint64_t generation = generation_.load(std::memory_order_acquire) + 1;
        for (const auto& batch : parts) {
            outcome.entries += static_cast<uint32_t>(batch->entries.size());
            for (size_t i = 0; i < batch->entries.size(); ++i) {
                auto& entry = *batch->entries[i];
                auto& build = batch->results[i].build;
                entry.inBatch = false;
                if (build.payload) {
                    // A slot released meanwhile: nothing binds it.
                    if (const auto slot = entry.slot.lock()) {
                        slot->Append(std::make_shared<const PipelineVersion>(PipelineVersion{ std::move(build.payload), generation }));
                        entry.fingerprint = build.fingerprint;
                        ++published;
                    }
                    ++outcome.rebuilt;
                } else if (!build.error.empty()) {
                    ++outcome.failed;
                    if (outcome.errors.size() < kMaxErrors) outcome.errors.push_back(entry.desc.id + ": " + build.error);
                } else {
                    ++outcome.unchanged;
                }
            }
        }
        if (published) generation_.store(generation, std::memory_order_release);
        outcome.generation = generation_.load(std::memory_order_acquire);
        outcome_ = std::move(outcome);
    }
    // After the generation moved: who sees no reload sees what the last one published.
    batchRunning_.store(false, std::memory_order_release);
    if (published) Notify();
    return published;
}

uint64_t PipelineRegistry::OldestPinnedLocked() {
    // Unpinned, the newest versions are what the next pin binds.
    uint64_t oldest = generation_.load(std::memory_order_acquire);
    std::erase_if(pins_, [&](const std::weak_ptr<const PipelinePin>& held) {
        const auto pin = held.lock();
        if (!pin) return true;
        oldest = (std::min)(oldest, pin->generation);
        return false;
    });
    prunePinsAt_ = (std::max<size_t>)(64, pins_.size() * 2);
    return oldest;
}

void PipelineRegistry::Release(uint64_t retirementPoint) {
    std::vector<PipelinePayload> released;
    {
        std::scoped_lock lock(mutex_);
        const uint64_t oldest = OldestPinnedLocked();
        if (oldest <= releasedTo_) return;
        releasedTo_ = oldest;
        for (const auto& entry : entries_)
            if (const auto slot = entry->slot.lock()) slot->DropBefore(oldest, released);
    }
    if (released.empty()) return;
    std::scoped_lock lock(retiredMutex_);
    for (auto& payload : released) retired_.push_back({ retirementPoint, std::move(payload) });
}

void PipelineRegistry::Retire(uint64_t completedPoint) noexcept {
    std::vector<PipelinePayload> released;  // destroyed outside the lock
    {
        std::scoped_lock lock(retiredMutex_);
        while (!retired_.empty() && retired_.front().point <= completedPoint) {
            released.push_back(std::move(retired_.front().payload));
            retired_.pop_front();
        }
    }
}

void PipelineRegistry::DrainRetired() noexcept {
    std::deque<Retired> retired;
    std::scoped_lock lock(retiredMutex_);
    retired.swap(retired_);
}

void PipelineRegistry::Notify() {
    std::vector<std::function<void()>> listeners;
    {
        std::scoped_lock lock(mutex_);
        listeners = listeners_;
    }
    for (const auto& listener : listeners) listener();
}

PipelineRegistry::ReloadOutcome PipelineRegistry::LastReload() const { std::scoped_lock lock(mutex_); return outcome_; }

size_t PipelineRegistry::EntryCount() const { std::scoped_lock lock(mutex_); return entries_.size(); }

}
