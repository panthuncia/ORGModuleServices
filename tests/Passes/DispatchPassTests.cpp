// Which constant a described dispatch's views go in (ORGModuleServices/Passes/DispatchPass.h). No device.
#include <ORGModuleServices/Passes/DispatchPass.h>

#include <cstdint>
#include <cstdio>

#define CHECK(expression) do { if (!(expression)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expression); return __LINE__; } } while (false)

namespace {

using namespace org::services;

struct Constants {
    uint32_t first = 0, latchIndex = 0, latchOffset = 0;
    float scale = 1.0f;
    uint32_t pair[2]{};
    uint32_t last = 0;
};
using Views = DispatchViews<Constants>;

int TestWords() {
    static_assert(Views::kWords == 7);
    CHECK(Views::Word(&Constants::first) == 0);
    CHECK(Views::Word(&Constants::latchOffset) == 2);
    CHECK(Views::Word(&Constants::last) == 6);
    Views views;
    views.Bind(&Constants::last, {});
    views.Bind(&Constants::pair, 0, {});
    views.Bind(&Constants::pair, 1, {});
    CHECK(views.bound.size() == 3);
    CHECK(views.bound[0].word == 6 && views.bound[1].word == 4 && views.bound[2].word == 5);
    return 0;
}

int TestLeftOut() {
    Dispatch<Constants> dispatch;
    CHECK(!dispatch.kernel && !dispatch.x && !dispatch.latchedGroups);
    dispatch.LeaveOut(&Constants::last);
    CHECK(dispatch.LeavesOut(6) && !dispatch.LeavesOut(0) && !dispatch.LeavesOut(5));
    return 0;
}

} // namespace

int main() {
    if (const int line = TestWords()) return line;
    if (const int line = TestLeftOut()) return line;
    std::puts("DispatchPassTests passed");
    return 0;
}
