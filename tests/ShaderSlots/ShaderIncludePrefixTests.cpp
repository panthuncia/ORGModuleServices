// Virtual include prefixes without a compiler: registration, program source paths, and include redirection.
#include <ORGModuleServices/Programs/ProgramBuild.h>
#include <ORGModuleServices/Programs/ShaderIncludePrefixes.h>

#include <cassert>
#include <cstddef>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace {

using org::services::ShaderIncludePrefix;
namespace fs = std::filesystem;

void TestRegistry() {
    assert(org::services::ShaderIncludePrefixes().empty());
    org::services::RegisterShaderIncludePrefix("Hair", "C:/Plugins/Hair/shaders");
    org::services::RegisterShaderIncludePrefix("host\\", "C:/Host/hlsl");
    auto table = org::services::ShaderIncludePrefixes();
    assert(table.size() == 2 && table[0].prefix == "Hair/" && table[1].prefix == "host/");
    // Registering again moves the prefix; it does not add another.
    org::services::RegisterShaderIncludePrefix("Hair/", "D:/Hair");
    table = org::services::ShaderIncludePrefixes();
    assert(table.size() == 2 && table[0].directory == fs::path("D:/Hair"));
    org::services::UnregisterShaderIncludePrefix("Hair");
    table = org::services::ShaderIncludePrefixes();
    assert(table.size() == 1 && table[0].prefix == "host/");
    org::services::UnregisterShaderIncludePrefix("host/");
    assert(org::services::ShaderIncludePrefixes().empty());
}

void TestResolve() {
    const std::vector<ShaderIncludePrefix> prefixes = { { "Hair/", fs::path("C:/Plugins/Hair/shaders") }, { "host/", fs::path("C:/Host/hlsl") } };
    const auto hair = org::services::ResolveShaderIncludePrefix("Hair/Simulate.hlsl", prefixes);
    assert(hair && *hair == fs::path("C:/Plugins/Hair/shaders/Simulate.hlsl").lexically_normal());
    const auto nested = org::services::ResolveShaderIncludePrefix("./host/lighting/Evaluate.hlsli", prefixes);
    assert(nested && *nested == fs::path("C:/Host/hlsl/lighting/Evaluate.hlsli").lexically_normal());
    assert(!org::services::ResolveShaderIncludePrefix("shaders/Other.hlsl", prefixes));
    assert(!org::services::ResolveShaderIncludePrefix("Hair/", prefixes));
    assert(!org::services::ResolveShaderIncludePrefix("HairOther/x.hlsl", prefixes));
    assert(!org::services::ResolveShaderIncludePrefix("Hair/x.hlsl", {}));

    // An include the compiler asks for under an include folder is redirected; one under the including file's folder is not,
    // so the compiler moves on to the include folders.
    const std::vector<fs::path> bases = { fs::path("C:/Root/shaders"), fs::path("C:/Root/shaders/include") };
    const auto redirected = org::services::RedirectShaderInclude(fs::path("C:/Root/shaders/./host/Light.hlsli"), bases, prefixes);
    assert(redirected && *redirected == fs::path("C:/Host/hlsl/Light.hlsli").lexically_normal());
    assert(!org::services::RedirectShaderInclude(fs::path("C:/Root/shaders/PostProcessing/host/Light.hlsli"), bases, prefixes));
    assert(!org::services::RedirectShaderInclude(fs::path("C:/Elsewhere/host/Light.hlsli"), bases, prefixes));
    assert(!org::services::RedirectShaderInclude(fs::path("C:/Root/shaders/host/Light.hlsli"), bases, {}));
}

void TestProgramSourcePath() {
    org::services::ProgramEnvironment environment;
    environment.shaderRoot = "Shaders";
    org::services::SetProgramEnvironment(std::move(environment));
    namespace build = org::services::program_build;
    assert(build::SourcePath("Hair/Simulate.hlsl") == fs::path("Shaders") / "Hair/Simulate.hlsl");
    org::services::RegisterShaderIncludePrefix("Hair/", "Plugins/Hair/shaders");
    assert(build::SourcePath("Hair/Simulate.hlsl") == fs::path("Plugins/Hair/shaders/Simulate.hlsl").lexically_normal());
    assert(build::SourcePath("A/B.hlsl") == fs::path("Shaders") / "A/B.hlsl");
    const std::byte bytes[] = { std::byte{ 1 } };
    const auto request = build::MakeRequest("Shaders/A.hlsl", bytes, L"main", L"cs_6_6", {});
    assert(request.includePrefixes.size() == 1 && request.includePrefixes[0].prefix == "Hair/");
    org::services::UnregisterShaderIncludePrefix("Hair/");
    assert(build::MakeRequest("Shaders/A.hlsl", bytes, L"main", L"cs_6_6", {}).includePrefixes.empty());
}

} // namespace

int main() {
    TestRegistry();
    TestResolve();
    TestProgramSourcePath();
    return 0;
}
