// PipelineCacheSaveTimer: the quiet wait, the burst save, asked saves and the nothing-new answer, on a hand-moved clock. CPU only.

#include <ORGModuleServices/PipelineCacheSaveTimer.h>

#include <cstdio>

using org::services::PipelineCacheSaveTimer;
using Due = PipelineCacheSaveTimer::Due;
using namespace std::chrono_literals;

namespace {

int failures = 0;

void Check(bool a_ok, const char* a_what, int a_line) {
    if (!a_ok) {
        std::printf("FAIL line %d: %s\n", a_line, a_what);
        ++failures;
    }
}

#define CHECK(x) Check((x), #x, __LINE__)

const PipelineCacheSaveTimer::Clock::time_point kStart = PipelineCacheSaveTimer::Clock::time_point{} + 1000s;

void Quiet() {
    PipelineCacheSaveTimer timer;
    // Nothing built yet: nothing to save.
    CHECK(timer.Check(kStart, 0, false) == Due::NothingNew);
    // Pipelines come: no save while they do.
    CHECK(timer.Check(kStart + 1s, 3, false) == Due::No);
    CHECK(timer.Check(kStart + 2s, 5, false) == Due::No);
    // Quiet, but not for long enough.
    CHECK(timer.Check(kStart + 6s, 5, false) == Due::No);
    // Quiet for kQuiet since the last change.
    CHECK(timer.Check(kStart + 7s, 5, false) == Due::Yes);
    timer.Saved(5);
    CHECK(timer.Check(kStart + 8s, 5, false) == Due::NothingNew);
}

void Burst() {
    PipelineCacheSaveTimer timer;
    std::uint64_t changes = 0;
    // A pipeline every second never goes quiet; the burst saves after kBurstSave from the first unsaved change.
    for (int s = 1; s < 31; ++s) {
        CHECK(timer.Check(kStart + std::chrono::seconds(s), ++changes, false) == Due::No);
    }
    CHECK(timer.Check(kStart + 31s, ++changes, false) == Due::Yes);
    timer.Saved(changes);
    // The next burst save counts from the first change after the save.
    CHECK(timer.Check(kStart + 32s, ++changes, false) == Due::No);
    CHECK(timer.Check(kStart + 61s, ++changes, false) == Due::No);
    CHECK(timer.Check(kStart + 62s, ++changes, false) == Due::Yes);
}

void Asked() {
    PipelineCacheSaveTimer timer;
    // Asked with changes: at once, even while pipelines come.
    CHECK(timer.Check(kStart, 2, true) == Due::Yes);
    timer.Saved(2);
    // Asked with nothing new.
    CHECK(timer.Check(kStart + 1s, 2, true) == Due::NothingNew);
}

}  // namespace

int main() {
    Quiet();
    Burst();
    Asked();
    if (failures) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("PipelineCacheSaveTimer tests passed\n");
    return 0;
}
