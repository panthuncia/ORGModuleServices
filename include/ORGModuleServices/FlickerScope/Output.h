#pragma once

// FlickerScope's worker: one thread per instance that decodes readbacks, runs the gates and writes the instance's folder
// (events.jsonl, fingerprint.bin, features.bin, injected.jsonl, crops/ and summary.json). The thread that reads the GPU back
// only queues.

#include <ORGModuleServices/FlickerScope/Core.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace org::services::flicker_scope {
/** @brief One crop request's tiles: a window's roles side by side, tileWidth x tileHeight packed RGBA8 each. */
struct Crop {
    bool thumb = false;       // the whole frame, for frame-level events
    std::uint64_t start = 0;  // the window's first held frame
    std::uint32_t hold = 0;
    std::uint32_t cellX = 0, cellY = 0;  // the flagged cell a local crop is centered on
    std::vector<std::string> roles;
    std::uint32_t tileWidth = 0, tileHeight = 0;
    std::vector<std::uint32_t> pixels;  // roles.size() tiles
};

/** @brief What a finished instance reports. */
struct OutputStats {
    std::uint64_t readbacks = 0;
    std::uint64_t bytes = 0;  // header and item bytes read
    std::uint64_t maxBytes = 0;
    std::map<std::string, std::uint64_t> events;  // by kind
    std::uint64_t crops = 0;                      // crops that came back
    std::uint64_t cropped = 0;                    // events written with a crop strip
    Counters gates;
};

class Output {
public:
    struct Options {
        std::filesystem::path directory;
        std::string name;
        Layout layout;
        Tuning tuning;
        std::uint32_t capacity = 0;
        bool fingerprint = true;
        bool dumpFeatures = false;
        /**
			 * @brief Writes a crop strip: a_pixels holds a_width x a_height packed RGBA8 texels, row by row. Returns false when the
			 * file was not written. Without it, events are written without crop strips. Called on the worker thread.
			 */
        std::function<bool(const std::filesystem::path& a_path, std::uint32_t a_width, std::uint32_t a_height, const std::uint32_t* a_pixels)> writeImage;
        /** @brief Called on the worker thread as it starts; what it returns is kept until the worker ends (a COM apartment, say). */
        std::function<std::shared_ptr<void>()> workerScope;
        /** @brief Called on the worker thread for each event, once it is written to events.jsonl. */
        std::function<void(const Event& a_event)> onEvent;
    };

    explicit Output(Options a_options);
    ~Output();
    Output(const Output&) = delete;
    Output& operator=(const Output&) = delete;

    /** @brief Any thread. One readback: the frame's identity and its header and items. */
    void Push(const FrameIds& a_ids, std::vector<std::uint32_t> a_words);

    /** @brief Any thread. One injected.jsonl line. */
    void PushInjected(std::string a_line);

    /** @brief Any thread. Crops that came back, for the events of their windows. */
    void PushCrops(std::vector<Crop> a_crops);

    /** @brief Finishes the queue, writes summary.json and joins. */
    void Finish(const std::string& a_descJson);

    OutputStats Stats() const;
    const std::filesystem::path& Directory() const { return options.directory; }

private:
    struct Item {
        FrameIds ids;
        std::vector<std::uint32_t> words;
        std::string injected;     // set for an injected line instead
        std::vector<Crop> crops;  // set for crops instead
    };
    /** @brief An event waiting for its crop, until the readback of frame deadline. */
    struct Waiting {
        Event event;
        std::uint64_t deadline = 0;
    };

    void Run();
    void Handle(Item& a_item);
    /** @brief Writes and logs the gates' events, and takes their counts. */
    void Emit(const std::vector<Event>& a_found);
    /** @brief Gives events waiting for a crop the one that came back, and writes those whose crop came or whose time is up. */
    void Settle(std::uint64_t a_newest, bool a_all);
    /** @brief The crop of a_event's window, or null. */
    const Crop* CropFor(const Event& a_event) const;
    /** @brief Writes a crop's strip as crops/<name>.png. Returns its path in the folder, empty when it failed. */
    std::string WriteStrip(const Crop& a_crop, const std::string& a_name);

    Options options;
    Gates gates;
    std::ofstream events, fingerprint, features, injected;
    std::deque<Crop> crops;        // the newest crops, for events still to come
    std::vector<Waiting> waiting;  // events in serial order
    std::uint64_t newest = 0;      // the newest readback's frame
    mutable std::mutex lock;
    std::condition_variable wake;
    std::deque<Item> queue;
    bool stopping = false;
    OutputStats stats;
    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    std::thread thread;
};
}
