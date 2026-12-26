// Review round 4, area pgraph: CPU structures of ORGModuleServices against simple models. No device, no OpenRenderGraph.
// Usage: pgraph_containers <ranges|slots|log|journal> [seed] [cases]
// Exit: 0 pass, 1 bug, 2 the control or the setup is broken.
#include <ORGModuleServices/Async/KeptState.h>
#include <ORGModuleServices/Async/SlotTable.h>
#include <ORGModuleServices/BufferJournal.h>
#include <ORGModuleServices/Buffers/RangeAllocator.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

struct Random {
    std::mt19937_64 engine;
    explicit Random(std::uint64_t seed) : engine(seed) {}
    std::uint32_t operator()(std::uint64_t count) { return static_cast<std::uint32_t>(engine() % count); }
};
std::string S(std::uint64_t value) { return std::to_string(value); }

// Each case returns what went wrong, or nothing. `trace` gets its steps, `seen` counts that the interesting paths ran.
using Case = std::string (*)(std::uint64_t seed, std::uint32_t steps, std::string& trace, std::size_t& seen);

// ---- First-fit ranges: the free runs are exactly the gaps between placed ranges below the top. ----
std::string Ranges(std::uint64_t seed, std::uint32_t steps, std::string& trace, std::size_t& seen) {
    using namespace org::buffers;
    Random random(seed);
    const bool keep = random(2) != 0;
    const std::uint32_t limit = random(3) ? 40 + random(60) : ~0u;
    FreeRuns free;
    std::uint32_t top = 0, modelTop = 0;
    std::vector<std::uint8_t> used(4096);
    std::vector<std::pair<std::uint32_t, std::uint32_t>> held;
    trace = keep ? "keep; " : "lower; ";
    const auto gaps = [&] {
        FreeRuns runs;
        for (std::uint32_t at = 0; at < modelTop;) {
            if (used[at]) { ++at; continue; }
            const auto first = at;
            while (at < modelTop && !used[at]) ++at;
            runs.emplace(first, at - first);
        }
        return runs;
    };
    for (std::uint32_t step = 0; step < steps; ++step) {
        const auto runs = gaps();
        if (held.empty() || random(5) < 3) {
            const std::uint32_t count = random(12) ? 1 + random(random(4) ? 6 : 24) : 0;
            std::uint32_t expected = modelTop;
            const auto fit = std::find_if(runs.begin(), runs.end(), [&](const auto& run) { return run.second >= count; });
            if (fit != runs.end()) { expected = fit->first; ++seen; }
            else if (std::uint64_t{modelTop} + count > limit) expected = kNoRange;
            if (expected != kNoRange && expected + count > used.size()) continue;
            const auto got = AllocateRange(free, top, count, limit);
            trace += "take " + S(count) + " at " + S(got) + "; ";
            if (got != expected) return "a range of " + S(count) + " at " + S(got) + ", not at the first run that holds it, " + S(expected);
            if (got == kNoRange || !count) continue;
            std::fill_n(used.begin() + got, count, std::uint8_t{1});
            modelTop = std::max(modelTop, got + count);
            held.push_back({got, count});
        } else {
            const auto at = random(held.size());
            auto [first, count] = held[at];
            // Now and then part of a placed range, as an owner that shrinks gives back.
            if (count > 1 && random(4) == 0) {
                const auto keepCount = 1 + random(count - 1);
                held[at].second = keepCount;
                first += keepCount;
                count -= keepCount;
            } else {
                held[at] = held.back();
                held.pop_back();
            }
            trace += "return [" + S(first) + ", " + S(first + count) + "); ";
            if (!ReturnRange(free, top, first, count, keep ? TopShrink::Keep : TopShrink::Lower)) return "a placed range was refused";
            std::fill_n(used.begin() + first, count, std::uint8_t{0});
            if (!keep) while (modelTop && !used[modelTop - 1]) --modelTop;
            if (free.contains(first)) {
                const auto before = free;
                if (ReturnRange(free, top, first, count, keep ? TopShrink::Keep : TopShrink::Lower) || free != before) return "a range returned twice was taken";
            }
        }
        if (top != modelTop) return "the top is " + S(top) + ", not " + S(modelTop);
        if (free != gaps()) return "the free runs are not the gaps between the placed ranges";
    }
    return {};
}

// ---- Slots: who is alive, what each reference counts for, and which slot comes next. ----
std::string Slots(std::uint64_t seed, std::uint32_t steps, std::string& trace, std::size_t& seen) {
    Random random(seed);
    org::async::SlotTable table;
    struct Slot { bool alive = false, free = false; std::uint32_t refs = 0; };
    std::vector<Slot> model;
    std::vector<std::uint32_t> generations;  // past the table's end too
    std::vector<std::pair<std::uint32_t, std::uint32_t>> references;  // (slot, generation) held, some of them lapsed
    std::vector<std::pair<std::uint32_t, std::uint32_t>> freed;       // since the last TakeRetiring
    std::vector<std::pair<std::uint32_t, std::uint32_t>> tokens;      // to recycle
    const auto letGo = [&](std::uint32_t slot) { model[slot].alive = false; model[slot].refs = 0; freed.push_back({slot, ++generations[slot]}); };
    for (std::uint32_t step = 0; step < steps; ++step) {
        const auto some = [&]() -> std::uint32_t { return model.empty() ? 0 : random(model.size()); };
        switch (random(10)) {
            case 0: case 1: {
                std::uint32_t expected = static_cast<std::uint32_t>(model.size());
                for (std::uint32_t i = 0; i < model.size(); ++i) if (model[i].free) { expected = i; break; }
                const auto got = table.Allocate();
                trace += "allocate " + S(got.slot) + "; ";
                if (got.slot != expected || got.grown != (expected == model.size())) return "slot " + S(got.slot) + " was given out, not the lowest free one, " + S(expected);
                if (got.grown) { model.push_back({}); if (generations.size() < model.size()) generations.push_back(0); }
                else ++seen;
                model[got.slot] = {true, false, 0};
                if (random(3)) { table.AddRef(got.slot, table.Generation(got.slot)); references.push_back({got.slot, generations[got.slot]}); ++model[got.slot].refs; }
                break;
            }
            case 2: {
                if (model.empty()) break;
                const auto slot = some();
                const auto generation = generations[slot] - (generations[slot] && random(5) == 0);
                table.AddRef(slot, generation);
                trace += "ref " + S(slot) + "g" + S(generation) + "; ";
                if (model[slot].alive && generation == generations[slot]) { ++model[slot].refs; references.push_back({slot, generation}); }
                break;
            }
            case 3: case 4: {
                if (references.empty()) break;
                const auto at = random(references.size());
                const auto [slot, generation] = references[at];
                references[at] = references.back();
                references.pop_back();
                table.Release(slot, generation);
                trace += "release " + S(slot) + "g" + S(generation) + "; ";
                if (slot < model.size() && model[slot].alive && generations[slot] == generation) --model[slot].refs;
                break;
            }
            case 5: {
                std::set<std::uint32_t> expected, got;
                for (std::uint32_t i = 0; i < model.size(); ++i) if (model[i].alive && !model[i].refs) expected.insert(i);
                const auto count = table.DrainUnreferenced([&](std::uint32_t slot) { got.insert(slot); });
                trace += "drain " + S(count) + "; ";
                if (got != expected || count != expected.size()) return "a drain freed " + S(count) + " slots, not the " + S(expected.size()) + " alive ones without a reference";
                // The table lists them in the order it freed them; the model takes the generations only.
                for (const auto slot : expected) letGo(slot);
                break;
            }
            case 6:
                if (model.empty()) break;
                { const auto slot = some(); table.Free(slot); trace += "free " + S(slot) + "; "; if (model[slot].alive) letGo(slot); }
                break;
            case 7: {
                std::vector<std::pair<std::uint32_t, std::uint32_t>> got;
                table.TakeRetiring([&](std::uint32_t slot, std::uint32_t generation) { got.push_back({slot, generation}); });
                std::sort(got.begin(), got.end());
                std::sort(freed.begin(), freed.end());
                if (got != freed) return "the retiring slots are not those freed since the last call";
                tokens.insert(tokens.end(), freed.begin(), freed.end());
                freed.clear();
                break;
            }
            case 8: {
                // Publications go in any order; a token may come again.
                if (tokens.empty()) break;
                const auto at = random(tokens.size());
                const auto [slot, generation] = tokens[at];
                if (random(4)) { tokens[at] = tokens.back(); tokens.pop_back(); }
                table.Recycle(slot, generation);
                trace += "recycle " + S(slot) + "g" + S(generation) + "; ";
                if (slot < model.size() && !model[slot].alive && generations[slot] == generation) model[slot].free = true;
                break;
            }
            case 9:
                if (random(3)) {
                    const auto size = table.TrimTop();
                    while (!model.empty() && model.back().free) model.pop_back();
                    trace += "trim to " + S(size) + "; ";
                    if (size != model.size()) return "trimmed to " + S(size) + " slots, not " + S(model.size());
                } else if (random(2)) {
                    table.ResetReferences();
                    references.clear();
                    for (std::uint32_t i = 0; i < model.size(); ++i) {
                        model[i].refs = 0;
                        if (model[i].alive && random(2)) { table.AddRef(i, table.Generation(i)); ++model[i].refs; references.push_back({i, generations[i]}); }
                    }
                    trace += "recount; ";
                } else if (random(6) == 0) {
                    table.Clear();
                    model.clear();
                    freed.clear();
                    for (auto& generation : generations) ++generation;
                    trace += "clear; ";
                }
                break;
        }
        std::size_t alive = 0, referenced = 0;
        for (std::uint32_t i = 0; i < model.size(); ++i) {
            alive += model[i].alive;
            referenced += model[i].refs != 0;
            if (table.Alive(i) != model[i].alive || table.References(i) != model[i].refs || table.Generation(i) != generations[i])
                return "slot " + S(i) + ": alive " + S(table.Alive(i)) + ", " + S(table.References(i)) + " references, generation " + S(table.Generation(i)) + "; expected " + S(model[i].alive) + ", "
                    + S(model[i].refs) + ", " + S(generations[i]);
        }
        if (table.Size() != model.size() || table.AliveCount() != alive || table.ReferencedCount() != referenced || table.Retiring() != freed.size()) return "the table's counts are wrong";
    }
    return {};
}

// ---- Shared logs: copies share chunks, and no copy ever sees another's entries. ----
std::string Log(std::uint64_t seed, std::uint32_t steps, std::string& trace, std::size_t& seen) {
    Random random(seed);
    using Shared = org::async::SharedEventLog<std::uint64_t>;
    struct Copy { Shared log; std::vector<std::uint64_t> entries; std::uint64_t base = 0; };
    std::vector<Copy> copies(3);
    std::uint64_t next = 1;
    for (std::uint32_t step = 0; step < steps; ++step) {
        const auto at = random(copies.size()), other = random(copies.size());
        auto& copy = copies[at];
        switch (random(6)) {
            case 0: case 1: case 2: {
                // Around the chunk's size, so ends fall on both sides of its edges.
                const auto space = static_cast<std::uint32_t>(Shared::kChunk - (copy.log.head + copy.log.count) % Shared::kChunk);
                const std::uint32_t count = random(3) == 0 ? space + random(3) - 1 : random(2) ? 1 + random(5) : 1 + random(3000);
                for (std::uint32_t i = 0; i < count; ++i) { copy.log.Push(next); copy.entries.push_back(next++); }
                trace += S(at) + " push " + S(count) + "; ";
                break;
            }
            case 3:
                if (at != other) { copy = copies[other]; trace += S(at) + " = " + S(other) + "; "; ++seen; }
                break;
            case 4: {
                const std::size_t limit = random(2) ? random(9000) : random(20);
                copy.log.Trim(limit);
                if (copy.entries.size() > limit) {
                    const auto half = copy.entries.size() / 2;
                    copy.entries.erase(copy.entries.begin(), copy.entries.begin() + static_cast<std::ptrdiff_t>(half));
                    copy.base += half;
                }
                trace += S(at) + " trim " + S(limit) + "; ";
                break;
            }
            case 5:
                if (random(4)) break;
                copy.log.Invalidate();
                copy.base += copy.entries.size() + 1;
                copy.entries.clear();
                trace += S(at) + " invalidate; ";
                break;
        }
        for (std::size_t i = 0; i < copies.size(); ++i) {
            const auto& [log, entries, base] = copies[i];
            if (log.Size() != entries.size() || log.End() != base + entries.size() || (base && log.Readable(base - 1)) || !log.Readable(base) || log.Readable(log.End() + 1))
                return "copy " + S(i) + ": wrong extent";
            const auto from = base + random(entries.size() + 1);
            std::size_t n = static_cast<std::size_t>(from - base);
            for (const auto value : log.From(from)) if (n >= entries.size() || value != entries[n++]) return "copy " + S(i) + " reads another copy's entry at " + S(base + n - 1);
            if (n != entries.size()) return "copy " + S(i) + " reads too few entries";
        }
    }
    return {};
}

// ---- The buffer journal: a backing at any epoch the journal reaches back to is brought up to date by the writes after it. ----
std::string Journal(std::uint64_t seed, std::uint32_t steps, std::string& trace, std::size_t& seen) {
    using namespace org::services;
    Random random(seed);
    const std::uint32_t stride = random(2) ? 4 : 1 + random(24);
    BufferJournal journal(stride);
    std::vector<std::byte> model;
    std::uint64_t rows = 0, capacity = 0, sequence = 0;
    const auto bytes = [&](std::size_t count) {
        std::vector<std::byte> out(count);
        for (auto& value : out) value = static_cast<std::byte>(random(256));
        return out;
    };
    // Rows around a page's end, and small counts.
    const auto extent = [&]() -> std::uint64_t { return random(4) ? 1 + random(60) : (BufferImage::PageBytes * (1 + random(2))) / stride + random(4); };
    struct Backing { std::uint64_t epoch = 0; std::vector<std::byte> bytes; };
    std::vector<Backing> backings(3);
    std::vector<std::pair<BufferJournal::Capture, std::vector<std::byte>>> captures;
    rows = extent();
    capacity = rows + random(50);
    model = bytes(rows * stride);
    journal.Initialize(model, rows, capacity);
    sequence = 1;
    trace = "stride " + S(stride) + ", " + S(rows) + " rows; ";
    const auto need = [&](std::uint64_t count) {
        if (count <= capacity) return;
        capacity = count + random(40);
        journal.RequestCapacity(capacity);
        ++sequence;
    };
    for (std::uint32_t step = 0; step < steps; ++step) {
        switch (random(9)) {
            case 0: case 1: case 2: {
                const std::uint64_t count = 1 + random(random(4) ? 5 : 300), first = random(rows + (random(4) ? 1 : 30));
                const std::uint64_t end = std::max(first + count, random(3) ? first + count : first + count + random(20));
                need(end);
                const auto data = bytes(count * stride);
                const auto got = journal.AppendWrite(first, data, end);
                rows = std::max(rows, end);
                model.resize(rows * stride);
                std::copy(data.begin(), data.end(), model.begin() + static_cast<std::ptrdiff_t>(first * stride));
                trace += "append " + S(first) + "+" + S(count) + " of " + S(end) + "; ";
                if (got != ++sequence) return "a write got sequence " + S(got) + ", not " + S(sequence);
                break;
            }
            case 3: case 4: {
                rows = random(3) ? rows : random(6) ? extent() : 0;
                capacity = std::max<std::uint64_t>({capacity, rows, 1});
                auto next = model;
                next.resize(rows * stride);
                std::vector<std::vector<std::byte>> data;
                std::vector<BufferJournal::ByteWrite> writes;
                for (auto n = random(4); n-- > 0 && !next.empty();) {
                    const std::size_t offset = random(next.size()), size = std::min<std::size_t>(next.size() - offset, 1 + random(random(3) ? 40 : 2000));
                    // Half of them write what is there already.
                    data.push_back(random(2) ? bytes(size) : std::vector<std::byte>(next.begin() + static_cast<std::ptrdiff_t>(offset), next.begin() + static_cast<std::ptrdiff_t>(offset + size)));
                    std::copy(data.back().begin(), data.back().end(), next.begin() + static_cast<std::ptrdiff_t>(offset));
                    writes.push_back({offset, {}});
                }
                for (std::size_t i = 0; i < writes.size(); ++i) writes[i].bytes = data[i];
                const bool skip = random(2) != 0;
                const auto got = journal.Commit(writes, rows, 0, skip);
                trace += "commit " + S(writes.size()) + " writes, " + S(rows) + " rows; ";
                if (got == sequence) { if (!skip || next != model) return "a commit that changed the image has no sequence of its own"; }
                else if (got != sequence + 1) return "a commit got sequence " + S(got) + " after " + S(sequence);
                sequence = got;
                model = std::move(next);
                break;
            }
            case 5:
                rows = extent();
                capacity = std::max(capacity, rows);
                model = bytes(rows * stride);
                journal.ReplaceImage(model, rows, rows);
                ++sequence;
                trace += "replace with " + S(rows) + " rows; ";
                break;
            case 6: {
                const auto limit = random(3) ? 1 + random(12) : 0;
                journal.SetHistoryLimit(limit);
                trace += "limit " + S(limit) + "; ";
                break;
            }
            case 7:
                if (!captures.empty()) {
                    auto version = std::make_shared<PublishedBufferVersion>();
                    version->writeSequence = captures[random(captures.size())].first.writeSequence;
                    journal.Acknowledge(version);
                    trace += "acknowledge " + S(version->writeSequence) + "; ";
                }
                break;
            case 8: break;
        }
        if (random(3)) continue;
        // A build: one backing catches up from the capture alone.
        auto capture = journal.CaptureDesired();
        const auto image = capture.image->Materialize();
        if (capture.writeSequence != sequence || capture.elementCount != rows || capture.capacity < rows || *image != model) return "a capture is not the image at sequence " + S(sequence);
        auto& backing = backings[random(backings.size())];
        if (backing.bytes.size() < model.size()) {
            backing.bytes.resize(model.size() + 64, std::byte{0xCD});
            backing.epoch = 0;  // new memory
        }
        if (backing.epoch && backing.epoch >= capture.journalBaseSequence) {
            seen += backing.epoch != sequence;
            for (const auto& write : capture.writes) {
                if (write.sequence <= backing.epoch || write.byteOffset >= image->size()) continue;
                const auto size = std::min<std::uint64_t>(write.byteSize, image->size() - write.byteOffset);
                if (size) std::memcpy(backing.bytes.data() + write.byteOffset, image->data() + write.byteOffset, static_cast<std::size_t>(size));
            }
        } else if (!model.empty()) std::memcpy(backing.bytes.data(), model.data(), model.size());
        trace += "build " + S(sequence) + " from " + S(backing.epoch) + " (journal from " + S(capture.journalBaseSequence) + "); ";
        for (std::size_t i = 0; i < model.size(); ++i)
            if (backing.bytes[i] != model[i]) return "a backing at " + S(backing.epoch) + " caught up to " + S(sequence) + " with a wrong byte " + S(i) + " of " + S(model.size());
        backing.epoch = sequence;
        captures.push_back({std::move(capture), model});
        if (captures.size() > 4) captures.erase(captures.begin());
        for (const auto& [old, contents] : captures) if (*old.image->Materialize() != contents) return "a capture changed after it was taken";
    }
    return {};
}

int Run(const char* name, Case body, std::uint32_t steps, std::uint64_t seed, std::uint64_t cases) {
    std::size_t failed = 0, seen = 0;
    std::string trace;
    for (std::uint64_t i = 0; i < cases; ++i) {
        trace.clear();
        const auto wrong = body(seed + i, steps, trace, seen);
        if (!wrong.empty() && ++failed <= 10) std::printf("BUG pgraph-%s: expected the model's state, got (seed %llu) %.300s\n", name, static_cast<unsigned long long>(seed + i), wrong.c_str());
    }
    std::printf("%s: %zu of %llu cases failed, %zu steps on the paths of interest\n", name, failed, static_cast<unsigned long long>(cases), seen);
    if (!seen) { std::puts("CONTROL broken: the cases do not reach what they are for"); return 2; }
    std::puts("CONTROL ok");
    if (!failed) return 0;
    // The fewest steps that still fail.
    for (std::uint32_t few = 1; few <= steps; few += few < 12 ? 1 : few)
        for (std::uint64_t i = 0; i < 400; ++i) {
            trace.clear();
            if (const auto wrong = body(seed + i, few, trace, seen); !wrong.empty()) {
                std::printf("  small case (seed %llu, %u steps): %.300s\n    %.1500s\n", static_cast<unsigned long long>(seed + i), few, wrong.c_str(), trace.c_str());
                return 1;
            }
        }
    return 1;
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string mode = argc > 1 ? argv[1] : "";
    const std::uint64_t seed = argc > 2 ? std::strtoull(argv[2], nullptr, 0) : 0x77;
    const auto cases = [&](std::uint64_t standard) { return argc > 3 ? std::strtoull(argv[3], nullptr, 0) : standard; };
    try {
        if (mode == "ranges") return Run("ranges", &Ranges, 120, seed, cases(2000));
        if (mode == "slots") return Run("slots", &Slots, 200, seed, cases(2000));
        if (mode == "log") return Run("log", &Log, 40, seed, cases(150));
        if (mode == "journal") return Run("journal", &Journal, 60, seed, cases(150));
    } catch (const std::exception& error) {
        std::printf("SETUP failed: %s\n", error.what());
        return 2;
    }
    std::puts("usage: pgraph_containers <ranges|slots|log|journal> [seed] [cases]");
    return 2;
}
