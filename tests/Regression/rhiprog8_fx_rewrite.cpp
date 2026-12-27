// Review 2026-12-26, round 8, area rhiprog: RewriteForDxc's captured values. CPU only.
// Returns 0 pass, 1 the bug is present, 2 a broken control or setup.
//
// rhiprog-F2: a local class's method that reads a function's value gets it as a parameter. When the function declares that name in
// two scopes, the method gets the parameter twice, which no compiler accepts. Expected: one parameter and one argument.

#include <ORGModuleServices/Fx/FxRewrite.h>

#include <cstdio>
#include <exception>
#include <string>
#include <string_view>

namespace fx = org::services::fx;

namespace {

std::string Source(const char* inner) {
    return std::string("float4 Main(float2 uv)\n{\n    float4 sum = 0;\n    {\n        float ") + inner + " = 2;\n        sum += " + inner +
           ";\n    }\n    float scale = 3;\n    class Tap\n    {\n        static float Run(float x) { return x * scale; }\n    };\n"
           "    return sum + Tap::Run(uv.x);\n}\n";
}

std::size_t Count(const std::string& text, std::string_view part) {
    std::size_t count = 0;
    for (auto at = text.find(part); at != std::string::npos; at = text.find(part, at + part.size())) ++count;
    return count;
}

} // namespace

int main() {
    try {
        // Control: the other scope's value has another name.
        const auto control = fx::RewriteForDxc(Source("other"));
        if (control.capturesRewritten != 1 || Count(control.text, "Run(float x, float scale)") != 1 || Count(control.text, "Run(uv.x, scale)") != 1) {
            std::printf("CONTROL broken: %u captures, text:\n%s\n", control.capturesRewritten, control.text.c_str());
            return 2;
        }
        std::printf("CONTROL ok\n");
        const auto twice = fx::RewriteForDxc(Source("scale"));
        if (Count(twice.text, "float scale, float scale") != 0 || Count(twice.text, "scale, scale") != 0) {
            std::printf("BUG rhiprog-F2: expected Run to take scale once, got this text:\n%s\n", twice.text.c_str());
            return 1;
        }
        std::printf("PASS rhiprog-F2\n");
        return 0;
    } catch (const std::exception& e) {
        std::printf("SETUP broken: %s\n", e.what());
        return 2;
    }
}
