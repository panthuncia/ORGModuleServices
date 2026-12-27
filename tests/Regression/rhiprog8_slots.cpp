// Review 2026-12-26, round 8, area rhiprog: the named-slot scanner's pruning and one-line decorated declarations. CPU only.
// Returns 0 pass, 1 the bug is present, 2 a broken control or setup.
//
// rhiprog-F1: when a function is pruned, the lines before it that start with '[' are pruned with it, as its attributes. A whole
// one-line definition such as "[numthreads(1, 1, 1)] void MainCS() { ... }" starts with '[' too, so it is removed as well, even when
// it is the entry point. Expected: pruning removes only what the entry point does not reach.

#include <ORGModuleServices/ShaderSlots/ShaderSlots.h>

#include <cstdio>
#include <exception>
#include <string>

namespace slots = org::services::slots;

namespace {

// The entry point, then a function nothing calls.
std::string Source(const char* entry) {
    return std::string("RWBuffer<float> Output;\n") + entry + "\nfloat Unused(float value)\n{\n    return value - 1.0f;\n}\n";
}

bool Contains(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

} // namespace

int main() {
    try {
        // Control: with the attribute on its own line only Unused goes.
        const auto lines = slots::PrepareShaderSourceForEntryPoint(Source("[numthreads(1, 1, 1)]\nvoid MainCS() { Output[0] = 1.0f; }"), "MainCS");
        if (!lines.diagnostics.pruningApplied || Contains(lines.sourceBeforeRewrite, "Unused") || !Contains(lines.sourceBeforeRewrite, "MainCS")) {
            std::printf("CONTROL broken: pruned %d, %u parse errors\n", lines.diagnostics.pruningApplied, lines.diagnostics.errorNodeCount);
            return 2;
        }
        std::printf("CONTROL ok\n");
        const auto line = slots::PrepareShaderSourceForEntryPoint(Source("[numthreads(1, 1, 1)] void MainCS() { Output[0] = 1.0f; }"), "MainCS");
        if (!line.diagnostics.pruningApplied) {
            std::printf("SETUP broken: the one-line source was not pruned (%u parse errors)\n", line.diagnostics.errorNodeCount);
            return 2;
        }
        if (!Contains(line.sourceBeforeRewrite, "MainCS")) {
            std::printf("BUG rhiprog-F1: expected the entry point MainCS to stay, got this source:\n%s\n", line.sourceBeforeRewrite.c_str());
            return 1;
        }
        std::printf("PASS rhiprog-F1\n");
        return 0;
    } catch (const std::exception& e) {
        std::printf("SETUP broken: %s\n", e.what());
        return 2;
    }
}
