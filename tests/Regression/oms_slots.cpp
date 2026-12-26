// Review 2026-12-26, area oms: the named-slot scanner's pruning and function templates. CPU only.
// Returns 0 pass, 1 the bug is present, 2 a broken control or setup.
//
// oms-F5: a template function that is only called with explicit template arguments is pruned as unreached. Its `template <...>`
// line stays and lands on the next function. Expected value: pruning removes only what the entry point does not reach.

#include <ORGModuleServices/ShaderSlots/ShaderSlots.h>

#include <cstdio>
#include <exception>
#include <string>

namespace slots = org::services::slots;

namespace {

// Unused gives the pruner something to remove. Offset is an ordinary reached function after the template.
std::string Source(const char* call) {
    return std::string("RWBuffer<float> Output;\n"
                       "float Unused(float value)\n{\n    return value - 1.0f;\n}\n"
                       "template <typename T>\nT Twice(T value)\n{\n    return value * 2;\n}\n"
                       "float Offset(float value)\n{\n    return value + 1.0f;\n}\n"
                       "[numthreads(1, 1, 1)]\nvoid MainCS()\n{\n    Output[0] = ") +
           call + "(Offset(3.0f));\n}\n";
}

bool Contains(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

} // namespace

int main() {
    try {
        // Control: the same shader with the argument deduced keeps the template.
        const auto deduced = slots::PrepareShaderSourceForEntryPoint(Source("Twice"), "MainCS");
        if (!deduced.diagnostics.pruningApplied || Contains(deduced.sourceBeforeRewrite, "Unused") ||
            !Contains(deduced.sourceBeforeRewrite, "T Twice(T value)")) {
            std::printf("CONTROL broken: pruned %d, %u parse errors\n", deduced.diagnostics.pruningApplied, deduced.diagnostics.errorNodeCount);
            return 2;
        }
        std::printf("CONTROL ok\n");
        const auto given = slots::PrepareShaderSourceForEntryPoint(Source("Twice<float>"), "MainCS");
        if (!Contains(given.sourceBeforeRewrite, "T Twice(T value)")) {
            std::printf("BUG oms-F5: expected Twice to stay, since MainCS calls Twice<float>, got this source:\n%s\n", given.sourceBeforeRewrite.c_str());
            return 1;
        }
        std::printf("PASS oms-F5\n");
        return 0;
    } catch (const std::exception& e) {
        std::printf("SETUP broken: %s\n", e.what());
        return 2;
    }
}
