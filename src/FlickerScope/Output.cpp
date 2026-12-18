#include <ORGModuleServices/FlickerScope/Output.h>

#include <algorithm>
#include <format>

namespace org::services::flicker_scope {
Output::Output(Options a_options) :
    options(std::move(a_options)), gates(options.layout, options.tuning) {
    std::error_code error;
    std::filesystem::create_directories(options.directory, error);
    events.open(options.directory / "events.jsonl", std::ios::binary | std::ios::trunc);
    if (options.fingerprint) {
        fingerprint.open(options.directory / "fingerprint.bin", std::ios::binary | std::ios::trunc);
    }
    if (options.dumpFeatures) {
        features.open(options.directory / "features.bin", std::ios::binary | std::ios::trunc);
        // The replay's first record: the layout and the list's capacity.
        const auto& l = options.layout;
        const std::uint32_t layout[] = { l.analysisWidth, l.analysisHeight, l.cellPx, l.cellsX, l.cellsY, l.displayWidth, l.displayHeight, l.maxHold, options.capacity };
        FrameIds none;
        none.serial = ~0ull;
        WriteRecord(features, none, layout);
    }
    thread = std::thread([this] { Run(); });
}

Output::~Output() {
    {
        std::scoped_lock guard(lock);
        stopping = true;
    }
    wake.notify_all();
    if (thread.joinable()) {
        thread.join();
    }
}

void Output::Push(const FrameIds& a_ids, std::vector<std::uint32_t> a_words) {
    {
        std::scoped_lock guard(lock);
        queue.push_back({ a_ids, std::move(a_words), {}, {} });
    }
    wake.notify_one();
}

void Output::PushCrops(std::vector<Crop> a_crops) {
    {
        std::scoped_lock guard(lock);
        queue.push_back({ {}, {}, {}, std::move(a_crops) });
    }
    wake.notify_one();
}

void Output::PushInjected(std::string a_line) {
    {
        std::scoped_lock guard(lock);
        queue.push_back({ {}, {}, std::move(a_line), {} });
    }
    wake.notify_one();
}

void Output::Run() {
    const auto scope = options.workerScope ? options.workerScope() : nullptr;
    for (;;) {
        Item item;
        {
            std::unique_lock guard(lock);
            wake.wait(guard, [this] { return stopping || !queue.empty(); });
            if (queue.empty()) {
                return;
            }
            item = std::move(queue.front());
            queue.pop_front();
        }
        Handle(item);
    }
}

void Output::Handle(Item& a_item) {
    if (!a_item.crops.empty()) {
        {
            std::scoped_lock guard(lock);
            stats.crops += a_item.crops.size();
        }
        for (auto& crop : a_item.crops) {
            crops.push_back(std::move(crop));
        }
        while (crops.size() > 64) {
            crops.pop_front();
        }
        Settle(newest, false);
        return;
    }
    if (!a_item.injected.empty()) {
        if (!injected.is_open()) {
            injected.open(options.directory / "injected.jsonl", std::ios::binary | std::ios::trunc);
        }
        injected << a_item.injected << '\n';
        injected.flush();
        return;
    }
    if (features.is_open()) {
        WriteRecord(features, a_item.ids, a_item.words);
    }
    FrameStats frameStats;
    std::vector<Cell> cells;
    if (!Decode(a_item.words, options.capacity, options.layout, frameStats, cells)) {
        return;
    }
    if (fingerprint.is_open()) {
        // 32 bytes a frame: the dHash, the serial, the snapshot, then the eye.
        const std::uint64_t record[3] = { DHash(frameStats.grid), a_item.ids.serial, a_item.ids.snapshot };
        fingerprint.write(reinterpret_cast<const char*>(record), sizeof(record));
        const float eye[2] = { a_item.ids.eye[0], a_item.ids.eye[1] };
        fingerprint.write(reinterpret_cast<const char*>(eye), sizeof(eye));
    }
    newest = a_item.ids.serial;
    const auto found = gates.Feed(a_item.ids, frameStats, cells);
    const std::uint64_t bytes = a_item.words.size() * 4ull;
    {
        std::scoped_lock guard(lock);
        ++stats.readbacks;
        stats.bytes += bytes;
        stats.maxBytes = (std::max)(stats.maxBytes, bytes);
    }
    Emit(found);
    Settle(newest, false);
}

void Output::Emit(const std::vector<Event>& a_found) {
    {
        std::scoped_lock guard(lock);
        for (const auto& event : a_found) {
            ++stats.events[event.kind];
        }
        stats.gates = gates.Count();
    }
    // A crop asked for when the readback flagged the window comes back a few frames later.
    for (const auto& event : a_found) {
        waiting.push_back({ event, newest + 12 });
    }
}

const Crop* Output::CropFor(const Event& a_event) const {
    const bool local = a_event.kind == "local";
    for (auto it = crops.rbegin(); it != crops.rend(); ++it) {
        const auto& crop = *it;
        if (local) {
            if (!crop.thumb && crop.start == a_event.testSerial && crop.cellX + 1 >= a_event.cells.x0 && crop.cellX <= a_event.cells.x1 &&
                crop.cellY + 1 >= a_event.cells.y0 && crop.cellY <= a_event.cells.y1) {
                return &crop;
            }
        } else if (crop.thumb && crop.start + 1 >= a_event.testSerial && crop.start <= a_event.testSerial + 1) {
            return &crop;
        }
    }
    return nullptr;
}

std::string Output::WriteStrip(const Crop& a_crop, const std::string& a_name) {
    constexpr std::uint32_t kScale = 2, kGap = 4;
    const std::uint32_t tiles = static_cast<std::uint32_t>(a_crop.roles.size());
    const std::uint32_t tw = a_crop.tileWidth, th = a_crop.tileHeight;
    if (!options.writeImage || !tiles || !tw || !th || a_crop.pixels.size() < std::size_t(tiles) * tw * th) {
        return {};
    }
    const std::uint32_t width = tiles * tw * kScale + (tiles - 1) * kGap, height = th * kScale;
    std::vector<std::uint32_t> image(std::size_t(width) * height, 0xFF000000u);
    for (std::uint32_t t = 0; t < tiles; ++t) {
        for (std::uint32_t y = 0; y < height; ++y) {
            for (std::uint32_t x = 0; x < tw * kScale; ++x) {
                image[std::size_t(y) * width + t * (tw * kScale + kGap) + x] = a_crop.pixels[std::size_t(t) * tw * th + std::size_t(y / kScale) * tw + x / kScale];
            }
        }
    }
    std::error_code error;
    std::filesystem::create_directories(options.directory / "crops", error);
    const auto relative = std::filesystem::path("crops") / (a_name + ".png");
    if (!options.writeImage(options.directory / relative, width, height, image.data())) {
        return {};
    }
    return relative.generic_string();
}

void Output::Settle(std::uint64_t a_newest, bool a_all) {
    std::size_t written = 0;
    for (; written < waiting.size(); ++written) {
        auto& entry = waiting[written];
        const Crop* crop = CropFor(entry.event);
        // In order: an event without its crop holds the ones after it until its time is up.
        if (!crop && !a_all && a_newest < entry.deadline) {
            break;
        }
        auto& event = entry.event;
        if (crop) {
            event.crop = WriteStrip(*crop, std::format("{:016x}_{}", event.id, event.testSerial));
            if (!event.crop.empty()) {
                std::scoped_lock guard(lock);
                ++stats.cropped;
            }
        }
        events << ToJson(event, options.name) << '\n';
        if (options.onEvent) {
            options.onEvent(event);
        }
    }
    if (written) {
        waiting.erase(waiting.begin(), waiting.begin() + static_cast<std::ptrdiff_t>(written));
        events.flush();
    }
}

void Output::Finish(const std::string& a_descJson) {
    {
        std::scoped_lock guard(lock);
        stopping = true;
    }
    wake.notify_all();
    if (thread.joinable()) {
        thread.join();
    }
    // The worker is gone: the gates are this thread's now.
    Emit(gates.Flush());
    Settle(newest, true);
    const auto s = Stats();
    std::string kinds;
    for (const auto& [kind, count] : s.events) {
        kinds += std::format("{}\"{}\":{}", kinds.empty() ? "" : ",", kind, count);
    }
    const auto& g = s.gates;
    std::ofstream summary(options.directory / "summary.json", std::ios::binary | std::ios::trunc);
    summary << std::format(
        "{{\"name\":\"{}\",\"seconds\":{:.1f},\"desc\":{},\"layout\":{{\"analysis\":[{},{}],\"cells\":[{},{}],\"display\":[{},{}],\"max_hold\":{}}},"
        "\"readbacks\":{},\"bytes\":{},\"max_bytes\":{},\"events\":{{{}}},\"crops\":{},\"cropped\":{},"
        "\"gates\":{{\"frames\":{},\"tested\":{},\"valid_cells\":{},\"raw_flagged\":{},\"cells\":{},\"components\":{},\"dropped_area\":{},\"dropped_periodic\":{},\"dropped_baseline\":{},\"events\":{},\"gaps\":{}}}}}\n",
        options.name, std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count(), a_descJson, options.layout.analysisWidth, options.layout.analysisHeight, options.layout.cellsX, options.layout.cellsY, options.layout.displayWidth,
        options.layout.displayHeight, options.layout.maxHold, s.readbacks, s.bytes, s.maxBytes, kinds, s.crops, s.cropped, g.frames, g.tested, g.validCells, g.rawFlagged, g.cells, g.components, g.droppedArea,
        g.droppedPeriodic, g.droppedBaseline, g.events, g.gaps);
    events.flush();
}

OutputStats Output::Stats() const {
    std::scoped_lock guard(lock);
    return stats;
}
}
