// PipelineCacheSaveTimer::Failed: a pipeline cache save that wrote nothing is made again although no new pipeline comes, and not
// every tick. On a hand-moved clock, CPU only. Returns 0: passed, 1: the bug, 2: the control failed.

#include <ORGModuleServices/PipelineCacheSaveTimer.h>

#include <chrono>
#include <cstdio>

int main() {
	using org::services::PipelineCacheSaveTimer;
	using Due = PipelineCacheSaveTimer::Due;
	using namespace std::chrono_literals;
	const auto start = PipelineCacheSaveTimer::Clock::time_point{} + 1000s;
	PipelineCacheSaveTimer timer;
	// Control: five pipelines, one save once they stop, and nothing more after a save that worked.
	(void)timer.Check(start, 5, false);
	const bool saves = timer.Check(start + 6s, 5, false) == Due::Yes;
	timer.Saved(5);
	const bool done = timer.Check(start + 60s, 5, false) == Due::NothingNew;
	// Two more, whose save fails.
	(void)timer.Check(start + 61s, 7, false);
	const bool savesAgain = timer.Check(start + 67s, 7, false) == Due::Yes;
	timer.Saved(7);
	if (!saves || !done || !savesAgain) {
		std::printf("CONTROL FAILED: saves %d, done %d, saves again %d\n", saves, done, savesAgain);
		return 2;
	}
	std::puts("CONTROL ok");
	timer.Failed(start + 68s);
	int result = 0;
	if (timer.Check(start + 69s, 7, false) != Due::No || timer.Check(start + 97s, 7, false) != Due::No) {
		std::puts("BUG: expected a failed save to wait before it is made again, got another answer");
		result = 1;
	}
	if (timer.Check(start + 98s, 7, false) != Due::Yes) {
		std::puts("BUG: expected the failed save to be due again after 30 s, got no save");
		result = 1;
	}
	timer.Saved(7);
	if (timer.Check(start + 200s, 7, false) != Due::NothingNew) {
		std::puts("BUG: expected nothing new after the retry worked, got another save");
		result = 1;
	}
	if (!result) std::puts("PASS");
	return result;
}
