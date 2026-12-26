// Review 2026-12-26, area oms: the program service. CPU only, no device.
// Returns 0 pass, 1 the bug is present, 2 a broken control or setup.
//
// oms-F4: a build that throws something other than a std::exception. Expected value: ProgramSlot's comment, "The pool writes
// program or error, then done", and JoinSetup's, which waits for every slot.

#include <ORGModuleServices/Async/TbbScheduler.h>
#include <ORGModuleServices/Programs/ProgramService.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <thread>

using org::services::ProgramService;

namespace {

// Queues one build and polls for its end, as JoinSetup would wait for it without a limit.
bool Finishes(ProgramService& service, std::function<std::shared_ptr<const void>()> build) {
    const auto slot = service.Queue("build", std::move(build), true);
    for (const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3); std::chrono::steady_clock::now() < deadline;) {
        if (slot->done.load()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

} // namespace

int main() {
    org::async::TbbScheduler::Desc workers;
    workers.workers = 4;
    org::async::TbbScheduler scheduler(workers);
    ProgramService::Desc desc;
    desc.scheduler = &scheduler;
    desc.laneName = "oms programs";
    desc.onError = [](std::string_view message) { std::printf("  reported: %.*s\n", static_cast<int>(message.size()), message.data()); };
    ProgramService service(std::move(desc));

    if (!Finishes(service, []() -> std::shared_ptr<const void> { throw std::runtime_error("control"); }) || !service.Collect()) {
        std::printf("CONTROL broken: a build that throws a std::exception did not finish\n");
        std::fflush(stdout);
        std::_Exit(2);
    }
    std::printf("CONTROL ok\n");
    if (!Finishes(service, []() -> std::shared_ptr<const void> { throw 7; })) {
        std::printf("BUG oms-F4: expected the slot to finish with an error, got no end after 3 s: JoinSetup would never return\n");
        std::fflush(stdout);
        std::_Exit(1);
    }
    std::printf("PASS oms-F4\n");
    return 0;
}
