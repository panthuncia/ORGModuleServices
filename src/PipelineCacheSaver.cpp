#include <ORGModuleServices/PipelineCacheSaver.h>

#include <spdlog/spdlog.h>

#include <format>
#include <string>
#include <thread>

namespace org::services {

namespace {

const char* LoadName(rhi::PipelineCacheLoadResult a_load) {
    switch (a_load) {
    case rhi::PipelineCacheLoadResult::Off:
        return "off";
    case rhi::PipelineCacheLoadResult::Empty:
        return "no file yet";
    case rhi::PipelineCacheLoadResult::Loaded:
        return "loaded";
    case rhi::PipelineCacheLoadResult::Stale:
        return "for another device or driver, replaced";
    case rhi::PipelineCacheLoadResult::Corrupt:
        return "damaged, replaced";
    case rhi::PipelineCacheLoadResult::Unsupported:
        return "not supported";
    }
    return "?";
}

// The driver's creation time so far, for the log.
std::string DriverTime(const rhi::PipelineCacheStats& a_stats) {
    const auto ms = [](std::uint64_t a_ns) { return static_cast<double>(a_ns) / 1e6; };
    const auto each = [&](std::uint64_t a_ns, std::uint64_t a_count) { return a_count ? ms(a_ns) / static_cast<double>(a_count) : 0.0; };
    return std::format("driver time {:.0f} ms served ({:.2f} ms each), {:.0f} ms built ({:.2f} ms each), slowest {:.1f} ms", ms(a_stats.hitNanoseconds),
        each(a_stats.hitNanoseconds, a_stats.hits), ms(a_stats.missNanoseconds), each(a_stats.missNanoseconds, a_stats.misses),
        ms(a_stats.slowestNanoseconds));
}

std::uint64_t Changes(const rhi::PipelineCacheStats& a_stats) {
    return a_stats.misses + a_stats.binaryChanges;
}

}  // namespace

void PipelineCacheSaver::Tick(const std::shared_ptr<rhi::DevicePtr>& a_device) {
    if (!a_device || !*a_device) {
        return;
    }
    rhi::PipelineCacheStats stats{};
    if ((*a_device)->GetPipelineCacheStats(stats) != rhi::Result::Ok || stats.load == rhi::PipelineCacheLoadResult::Off ||
        stats.load == rhi::PipelineCacheLoadResult::Unsupported) {
        return;
    }
    m_ticking.store(true, std::memory_order_relaxed);
    if (!m_reported) {
        m_reported = true;
        spdlog::info("[ORG] pipeline cache: {} ({} KB read); pipeline binaries: {} ({} entries, {} KB read)", LoadName(stats.load), stats.loadedBytes >> 10,
            LoadName(stats.binaryLoad), stats.binaryEntries, stats.binaryLoadedBytes >> 10);
        // A file over its cap keeps pipelines no build uses any more. This start builds without it, through the driver's own cache,
        // and its first save replaces the file with what this session made.
        if (stats.skippedBytes) {
            spdlog::info(
                "[ORG] pipeline cache: the file ({} MB) is over its size cap and was not read; pipelines are built without it this start, "
                "and the next save replaces it with this session's pipelines",
                stats.skippedBytes >> 20);
        }
    }
    if (m_saveFailed.exchange(false)) {
        m_timer.Failed(PipelineCacheSaveTimer::Clock::now());
    }
    const bool asked = m_saveAsked.load();
    const std::uint64_t changes = Changes(stats);
    const auto due = m_timer.Check(PipelineCacheSaveTimer::Clock::now(), changes, asked);
    if (due == PipelineCacheSaveTimer::Due::NothingNew) {
        // A save asked for after a precompile still reports what the cache served.
        if (m_saveAsked.exchange(false)) {
            spdlog::info("[ORG] pipeline cache: nothing new to save; {} pipelines served from it and {} built so far; {}", stats.hits, stats.misses,
                DriverTime(stats));
        }
        return;
    }
    if (due == PipelineCacheSaveTimer::Due::No || m_saving.exchange(true)) {
        return;
    }
    m_saveAsked.store(false);
    m_timer.Saved(changes);
    const bool posted = m_post([this, device = a_device, hits = stats.hits, misses = stats.misses, unchanged = stats.unchangedSaves] {
        const auto result = (*device)->SavePipelineCache();
        rhi::PipelineCacheStats after{};
        (void)(*device)->GetPipelineCacheStats(after);
        // The driver may keep none of the pipelines built since: its data is then what the file holds, and the file is left alone.
        const char* outcome = result != rhi::Result::Ok ? "failed" : after.unchangedSaves != unchanged ? "unchanged, not written" :
                                                                                                         "ok";
        spdlog::info("[ORG] pipeline cache saved ({}): {} KB, {} pipelines served from it and {} built so far; {}", outcome,
            (after.savedBytes ? after.savedBytes : after.loadedBytes) >> 10, hits, misses, DriverTime(after));
        if (after.binaryLoad != rhi::PipelineCacheLoadResult::Off && after.binaryLoad != rhi::PipelineCacheLoadResult::Unsupported) {
            spdlog::info("[ORG] pipeline binaries: {} KB, {} entries ({} added this session, {} left out as unused), {} pipelines made from them and {} built",
                after.binarySavedBytes >> 10, after.binaryEntries, after.binaryStored, after.binaryPruned, after.binaryHits, after.binaryMisses);
        }
        if (result != rhi::Result::Ok) {
            m_saveFailed.store(true);
        }
        m_saving.store(false);
        m_saving.notify_all();
    });
    if (!posted) {
        spdlog::warn("[ORG] the scheduler refused the pipeline cache save");
        m_saveFailed.store(true);
        m_saving.store(false);
        m_saving.notify_all();
    }
}

void PipelineCacheSaver::RequestSave() {
    m_saveAsked.store(true);
}

bool PipelineCacheSaver::SavePending() const {
    return m_saving.load() || (m_saveAsked.load() && m_ticking.load(std::memory_order_relaxed));
}

void PipelineCacheSaver::WaitForSave(std::chrono::milliseconds a_limit) const {
    const auto until = std::chrono::steady_clock::now() + a_limit;
    while (m_saving.load() && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

}  // namespace org::services
