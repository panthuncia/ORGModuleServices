// The named-slot scanner without a device or a compiler: slot collection across helper functions, pruning, the rewrite, the
// leftover-prefix check with a host's and a module's prefixes, libraries, and the text fallback.
#include <ORGModuleServices/ShaderSlots/ShaderSlots.h>

#include <exception>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace slots = org::services::slots;

namespace {

int g_failures = 0;

void Check(bool condition, std::string_view message) {
    if (!condition) {
        std::cerr << "FAILED: " << message << '\n';
        ++g_failures;
    }
}

bool Contains(std::string_view haystack, std::string_view needle) { return haystack.find(needle) != std::string_view::npos; }

bool Throws(const std::function<void()>& body, std::string_view expectedText) {
    try {
        body();
    } catch (const std::exception& error) {
        return expectedText.empty() || Contains(error.what(), expectedText);
    }
    return false;
}

void Run(std::string_view name, const std::function<void()>& body) {
    try {
        body();
    } catch (const std::exception& error) {
        std::cerr << "FAILED: " << name << " threw: " << error.what() << '\n';
        ++g_failures;
    }
}

// Mandatory and optional slots reached through helpers, a helper nothing reaches, and a slot used twice.
const char* kHelperSource = R"(
uint StrandsIndex()
{
    return ResourceDescriptorIndex(Hair::Strands);
}

uint CameraIndex()
{
    return ResourceDescriptorIndex(Scene::Camera);
}

uint GridIndex()
{
    return OptionalResourceDescriptorIndex(Hair::Grid) + StrandsIndex();
}

uint UnusedIndex()
{
    return ResourceDescriptorIndex(Unused::Thing);
}

[numthreads(64, 1, 1)]
void MainCS(uint3 id : SV_DispatchThreadID)
{
    uint camera = CameraIndex();
    uint grid = GridIndex();
    uint again = ResourceDescriptorIndex(Scene::Camera);
}
)";

void TestHelpersAndPruning() {
    slots::PreparedShaderSource prepared = slots::PrepareShaderSourceForEntryPoint(kHelperSource, "MainCS");
    Check(prepared.diagnostics.parseSucceeded, "the helper source parses");
    Check(prepared.diagnostics.safeToPrune, "the helper source is safe to prune");
    Check(prepared.diagnostics.pruningApplied, "the unused helper is pruned");
    Check(!prepared.diagnostics.usedFallbackRewrite, "a clean parse needs no fallback");
    Check(!Contains(prepared.sourceBeforeRewrite, "UnusedIndex"), "the unreached helper is gone");
    Check(Contains(prepared.sourceBeforeRewrite, "StrandsIndex"), "a helper reached through another helper stays");
    Check((prepared.mandatoryIDs == std::vector<std::string>{ "Hair::Strands", "Scene::Camera" }), "mandatory slots, sorted, unique, pruned");
    Check((prepared.optionalIDs == std::vector<std::string>{ "Hair::Grid" }), "optional slots");

    const auto replacements = slots::BuildReplacementMap(prepared.mandatoryIDs, prepared.optionalIDs);
    Check(replacements.at("Hair::Strands") == "ResourceDescriptorIndex0", "mandatory slots come first");
    Check(replacements.at("Scene::Camera") == "ResourceDescriptorIndex1", "in sorted order");
    Check(replacements.at("Hair::Grid") == "ResourceDescriptorIndex2", "then optional slots");

    const std::string finalized = slots::FinalizePreparedShaderSource(prepared, replacements, {});
    Check(prepared.diagnostics.finalSourceValid, "the final source is valid");
    Check(Contains(finalized, "return ResourceDescriptorIndex0;"), "the helper's call is rewritten");
    Check(Contains(finalized, "return ResourceDescriptorIndex2 + StrandsIndex();"), "the optional call is rewritten");
    Check(Contains(finalized, "uint again = ResourceDescriptorIndex1;"), "a repeated slot takes the same token");
    Check(slots::CollectResourceDescriptorCallsFromText(finalized).empty(), "no slot call is left");
}

void TestExactRewrite() {
    // Nothing to prune, so the rewrite changes only the calls.
    const std::string source = "uint Helper()\n{\n    return OptionalResourceDescriptorIndex(Hair::Grid);\n}\n\n"
                               "[numthreads(1, 1, 1)]\nvoid MainCS()\n{\n    uint a = ResourceDescriptorIndex( Scene::Camera ) + Helper();\n}\n";
    const std::string expected = "uint Helper()\n{\n    return ResourceDescriptorIndex1;\n}\n\n"
                                 "[numthreads(1, 1, 1)]\nvoid MainCS()\n{\n    uint a = ResourceDescriptorIndex0 + Helper();\n}\n";
    slots::PreparedShaderSource prepared = slots::PrepareShaderSourceForEntryPoint(source, "MainCS");
    Check(!prepared.diagnostics.pruningApplied, "nothing to prune");
    Check(prepared.sourceBeforeRewrite == source, "the source before the rewrite is the input");
    const auto replacements = slots::BuildReplacementMap(prepared.mandatoryIDs, prepared.optionalIDs);
    Check(slots::FinalizePreparedShaderSource(prepared, replacements, {}) == expected, "the exact rewritten text");

    // A module's own token spelling.
    slots::ScanOptions options;
    options.replacementPrefix = "ModuleSlot";
    slots::PreparedShaderSource again = slots::PrepareShaderSourceForEntryPoint(source, "MainCS");
    const std::string custom = slots::FinalizePreparedShaderSource(again, slots::BuildReplacementMap(again.mandatoryIDs, again.optionalIDs, options), options);
    Check(Contains(custom, "uint a = ModuleSlot0 + Helper();") && Contains(custom, "return ModuleSlot1;"), "a custom replacement prefix");
}

void TestLeftoverPrefixes() {
    // Builtin:: in a comment or a string is fine; outside them it is a name that never became a slot.
    const std::string hostSource = "[numthreads(1, 1, 1)]\nvoid MainCS()\n{\n    // Builtin::Commented\n"
                                   "    uint a = ResourceDescriptorIndex(Builtin::Camera);\n    uint b = Builtin::Count;\n}\n";
    const std::unordered_map<std::string, std::string> hostMap = { { "Builtin::Camera", "ResourceDescriptorIndex0" } };
    slots::ScanOptions host;
    host.leftoverPrefixes = { "Builtin::" };
    {
        slots::PreparedShaderSource prepared = slots::PrepareShaderSourceForEntryPoint(hostSource, "MainCS");
        Check(Throws([&] { slots::FinalizePreparedShaderSource(prepared, hostMap, host); }, "symbolic Builtin:: references"),
            "a leftover Builtin:: name is an error with the host's prefix");
    }
    {
        slots::PreparedShaderSource prepared = slots::PrepareShaderSourceForEntryPoint(hostSource, "MainCS");
        Check(!Throws([&] { slots::FinalizePreparedShaderSource(prepared, hostMap, {}); }, {}), "without prefixes nothing is checked");
    }

    // A module's prefix.
    slots::ScanOptions module;
    module.leftoverPrefixes = { "Builtin::", "HairIn::" };
    const std::string clean = "[numthreads(1, 1, 1)]\nvoid MainCS()\n{\n    /* HairIn::InAComment */\n"
                              "    uint a = ResourceDescriptorIndex(HairIn::Camera);\n    uint b = OptionalResourceDescriptorIndex(\"HairIn::Wind\");\n}\n";
    {
        slots::PreparedShaderSource prepared = slots::PrepareShaderSourceForEntryPoint(clean, "MainCS");
        Check((prepared.mandatoryIDs == std::vector<std::string>{ "HairIn::Camera" }), "a module's mandatory slot");
        Check((prepared.optionalIDs == std::vector<std::string>{ "HairIn::Wind" }), "a quoted slot name loses its quotes");
        const auto replacements = slots::BuildReplacementMap(prepared.mandatoryIDs, prepared.optionalIDs, module);
        std::string finalized;
        Check(!Throws([&] { finalized = slots::FinalizePreparedShaderSource(prepared, replacements, module); }, {}),
            "every HairIn:: name became a slot");
        Check(Contains(finalized, "uint b = ResourceDescriptorIndex1;"), "the quoted optional slot is rewritten");
    }
    {
        const std::string leftover = "[numthreads(1, 1, 1)]\nvoid MainCS()\n{\n    uint a = ResourceDescriptorIndex(HairIn::Camera);\n"
                                     "    uint b = HairIn::Count;\n}\n";
        slots::PreparedShaderSource prepared = slots::PrepareShaderSourceForEntryPoint(leftover, "MainCS");
        const auto replacements = slots::BuildReplacementMap(prepared.mandatoryIDs, prepared.optionalIDs, module);
        Check(Throws([&] { slots::FinalizePreparedShaderSource(prepared, replacements, module); }, "symbolic HairIn:: references"),
            "a leftover HairIn:: name is an error with the module's prefix");
    }
}

void TestMissingReplacement() {
    slots::PreparedShaderSource prepared = slots::PrepareShaderSourceForEntryPoint(kHelperSource, "MainCS");
    const std::unordered_map<std::string, std::string> partial = { { "Scene::Camera", "ResourceDescriptorIndex0" } };
    Check(Throws([&] { slots::FinalizePreparedShaderSource(prepared, partial, {}); }, "Missing descriptor replacement for mandatory identifier: Hair::Strands"),
        "a slot without a token is an error");
    Check(Throws([] { slots::PrepareShaderSourceForEntryPoint("", "MainCS"); }, "empty preprocessed buffer"), "an empty source is an error");
    Check(Throws([] { slots::PrepareShaderSourceForEntryPoint("void MainCS() { uint a = ResourceDescriptorIndex(A, B); }", "MainCS"); },
              "exactly one argument"),
        "a slot call takes one argument");
}

void TestFallback() {
    // A broken definition makes the parse unsafe to prune; the text scan still finds the slots and rewrites them.
    const std::string source = "float Broken(\n\n[numthreads(8, 8, 1)]\nvoid MainCS(uint3 id : SV_DispatchThreadID)\n{\n"
                               "    uint camera = ResourceDescriptorIndex(Scene::Camera);\n    uint grid = OptionalResourceDescriptorIndex(Hair::Grid);\n}\n";
    slots::PreparedShaderSource prepared = slots::PrepareShaderSourceForEntryPoint(source, "MainCS");
    Check(prepared.diagnostics.usedFallbackRewrite, "a broken parse takes the fallback");
    Check(!prepared.diagnostics.pruningApplied, "the fallback does not prune");
    Check((prepared.mandatoryIDs == std::vector<std::string>{ "Scene::Camera" }), "the fallback's mandatory slots");
    Check((prepared.optionalIDs == std::vector<std::string>{ "Hair::Grid" }), "the fallback's optional slots");
    const auto replacements = slots::BuildReplacementMap(prepared.mandatoryIDs, prepared.optionalIDs);
    const std::string finalized = slots::FinalizePreparedShaderSource(prepared, replacements, {});
    Check(Contains(finalized, "uint camera = ResourceDescriptorIndex0;") && Contains(finalized, "uint grid = ResourceDescriptorIndex1;"),
        "the fallback rewrites");
    Check(!slots::FormatShaderPreprocessDiagnostics(prepared.diagnostics).empty(), "diagnostics format");
}

void TestLibrary() {
    const std::string source = "[Shader(\"compute\")]\n[numthreads(1, 1, 1)]\nvoid First()\n{\n    uint a = ResourceDescriptorIndex(Lib::A);\n}\n\n"
                               "[Shader(\"compute\")]\n[numthreads(1, 1, 1)]\nvoid Second()\n{\n    uint b = OptionalResourceDescriptorIndex(Lib::B);\n}\n";
    slots::ScanOptions options;
    options.leftoverPrefixes = { "Lib::" };
    const slots::PreprocessedLibraryResult result = slots::PreprocessShaderLibrary(source, options);
    Check(result.entryPoints.size() == 2 && result.entryPoints[0].functionName == "First" && result.entryPoints[1].functionName == "Second",
        "both library entry points, in source order");
    Check(result.entryPoints.size() == 2 && result.entryPoints[0].shaderAttribute == "compute", "the entry point's Shader attribute");
    Check((result.mandatoryIDs == std::vector<std::string>{ "Lib::A" }), "the library's mandatory slots");
    Check((result.optionalIDs == std::vector<std::string>{ "Lib::B" }), "the library's optional slots");
    Check(result.replacementMap.at("Lib::A") == "ResourceDescriptorIndex0" && result.replacementMap.at("Lib::B") == "ResourceDescriptorIndex1",
        "the library's tokens");
    Check(result.resourceIDsHash == slots::HashSlotList({ "Lib::A", "Lib::B" }), "the library's slot hash");
    Check(slots::HashSlotList({ "Lib::A", "Lib::B" }) != slots::HashSlotList({ "Lib::B", "Lib::A" }), "the slot hash follows order");
    Check(Contains(result.finalSource, "uint a = ResourceDescriptorIndex0;") && Contains(result.finalSource, "uint b = ResourceDescriptorIndex1;"),
        "the library's rewrite");
    Check(Throws([] { slots::PreprocessShaderLibrary("void NotAnEntry() {}"); }, "no functions decorated"), "a library needs an entry point");
}

void TestTextHelpers() {
    Check(slots::IsValidUtf8("plain ascii") && !slots::IsValidUtf8(std::string_view("\xC3\x28", 2)), "UTF-8 validation");
    Check(Throws([] { slots::ValidateUtf8OrThrow(std::string_view("\xFF", 1), "Label"); }, "Label is not valid UTF-8"), "the UTF-8 error names its label");
    const std::string withNul("abc\0\x1A", 5);
    Check(slots::GetNormalizedShaderSourceSize(withNul.data(), withNul.size()) == 3, "trailing NUL and SUB are dropped");
    const std::string a = "#line 1 \"a.hlsl\"\r\nuint x;\r\n";
    const std::string b = "#line 7 \"b.hlsl\"\nuint x;\n";
    Check(slots::CanonicalizePreprocessedShaderSourceForHash(a.data(), a.size()) == slots::CanonicalizePreprocessedShaderSourceForHash(b.data(), b.size()),
        "the hash text ignores line markers and line endings");
    const auto calls = slots::CollectResourceDescriptorCallsFromText("// ResourceDescriptorIndex(Commented)\nuint a = OptionalResourceDescriptorIndex( X::Y );");
    Check(calls.size() == 1 && calls[0].isOptional && calls[0].identifier == "X::Y", "the text scan skips comments and trims names");
}

} // namespace

// Interfaces and member functions: an interface is a type, not a function, and a member function stays with its type even
// though its calls (k.Evaluate) name it through an object; what a member calls is reachable.
constexpr const char* kTypeSource = R"(
interface IKind
{
    float Evaluate(float x);
};

float Helper(float x)
{
    return x * 2.0f;
}

float Unused(float x)
{
    return x;
}

struct KindA : IKind
{
    float Evaluate(float x) { return Helper(x); }
};

float Evaluate(float x)
{
    return x;
}

[numthreads(64, 1, 1)]
void MainCS(uint3 id : SV_DispatchThreadID)
{
    KindA k;
    float y = k.Evaluate(1.0f);
}
)";

void TestTypesAndMembers() {
    const slots::PreparedShaderSource prepared = slots::PrepareShaderSourceForEntryPoint(kTypeSource, "MainCS");
    Check(prepared.diagnostics.parseSucceeded && prepared.diagnostics.errorNodeCount == 0, "interfaces parse without errors");
    Check(prepared.diagnostics.pruningApplied, "the unused function is pruned");
    Check(Contains(prepared.sourceBeforeRewrite, "interface IKind"), "the interface stays");
    Check(Contains(prepared.sourceBeforeRewrite, "float Evaluate(float x);"), "its method declarations stay");
    Check(Contains(prepared.sourceBeforeRewrite, "float Evaluate(float x) { return Helper(x); }"), "a member function stays with its type");
    Check(Contains(prepared.sourceBeforeRewrite, "float Helper(float x)"), "what a member calls is reachable");
    Check(!Contains(prepared.sourceBeforeRewrite, "float Unused(float x)"), "an unreached free function is pruned");
    Check(!Contains(prepared.sourceBeforeRewrite, "    return x;\n}"), "a free function sharing a member's name is pruned on its own");
}

int main() {
    Run("helpers and pruning", TestHelpersAndPruning);
    Run("types and members", TestTypesAndMembers);
    Run("exact rewrite", TestExactRewrite);
    Run("leftover prefixes", TestLeftoverPrefixes);
    Run("missing replacement", TestMissingReplacement);
    Run("fallback", TestFallback);
    Run("library", TestLibrary);
    Run("text helpers", TestTextHelpers);
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "ORGShaderSlotsTests passed\n";
    return 0;
}
