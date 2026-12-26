// A program whose shaders lie in a folder with non-ASCII characters must build as it does in an ASCII folder, including a file
// beside the shader that it includes by name (ORGModuleServices' own GenerateMips.hlsl includes "ColorSpace.hlsli" so).
//   accented        characters the ANSI code page holds ("Jose" with an accent on a Western Windows)
//   unrepresentable characters it does not hold (a Cyrillic or Japanese folder there)
// The request is the one ComputeProgram and RasterProgram make (program_build::MakeRequest), compiled with DXC on this thread.
// Expected value: the same files compile in the ASCII folder, which the control checks.
// CPU only. Returns 0 pass, 1 bug, 2 broken control or setup, 77 skipped.
#include <Windows.h>

#include <ORGModuleServices/Programs/ProgramBuild.h>
#include <ORGModuleServices/Programs/ShaderIncludePrefixes.h>
#include <ORGModuleServices/ShaderCompiler.h>

#include <cstddef>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace {

namespace services = org::services;

constexpr std::string_view kShared = "#define THREADS 8\n";
constexpr std::string_view kRoot =
    "#include \"hostShared.hlsli\"\n"
    "RWByteAddressBuffer output : register(u0);\n"
    "[numthreads(THREADS, 1, 1)]\n"
    "void main(uint3 id : SV_DispatchThreadID) { output.Store(id.x * 4, id.x); }\n";

bool CodePageHolds(std::wstring_view name) {
    if (GetACP() == CP_UTF8) return true;
    char narrow[64]{};
    BOOL lost = FALSE;
    const int length = WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, name.data(), static_cast<int>(name.size()), narrow,
        static_cast<int>(std::size(narrow)), nullptr, &lost);
    return length != 0 && !lost;
}

std::wstring FirstName(std::initializer_list<std::wstring_view> names, bool held) {
    for (const auto name : names)
        if (CodePageHolds(name) == held) return std::wstring(name);
    return {};
}

struct Folder {
    std::filesystem::path path = std::filesystem::temp_directory_path() / (L"host_shaders_" + std::to_wstring(GetCurrentProcessId()));
    ~Folder() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

void Write(const std::filesystem::path& path, std::string_view text) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(text.data(), static_cast<std::streamsize>(text.size()));
}

// Empty when the program's stage builds, else why not.
std::string Build(services::ShaderCompiler& compiler, const std::filesystem::path& folder) {
    std::error_code error;
    std::filesystem::create_directories(folder, error);
    Write(folder / "hostShared.hlsli", kShared);
    Write(folder / "hostRoot.hlsl", kRoot);
    if (!std::filesystem::exists(folder / "hostRoot.hlsl", error)) return "setup";
    services::RegisterShaderIncludePrefix("HostTest/", folder);
    try {
        const auto path = services::program_build::SourcePath("HostTest/hostRoot.hlsl");
        const auto source = services::program_build::ReadSource(path);
        const auto artifact = compiler.CompileHere(services::program_build::MakeRequest(path, source, L"main", L"cs_6_0", {}));
        if (artifact) return {};
        return "diagnostics: " + artifact.diagnostics.substr(0, 300);
    } catch (const std::exception& failure) {
        return std::string("exception: ") + failure.what();
    }
}

} // namespace

int main(int argc, char** argv) {
    const std::string_view mode = argc > 1 ? argv[1] : "";
    if (mode != "accented" && mode != "unrepresentable") {
        std::printf("CONTROL broken: accented or unrepresentable?\n");
        return 2;
    }
    services::ShaderCompiler compiler;
    if (!compiler.Available()) {
        std::printf("SKIP: dxcompiler.dll is not there\n");
        return 77;
    }
    services::ProgramEnvironment environment;
    environment.shaderRoot = "."; // the shaders come by the prefix, as a module's do
    environment.backend = [] { return rhi::Backend::D3D12; };
    environment.compiler = [&compiler] { return &compiler; };
    environment.debugInfo = [] { return false; };
    services::SetProgramEnvironment(std::move(environment));

    int result = 0;
    {
        const Folder folder;
        if (const auto why = Build(compiler, folder.path / L"ascii"); !why.empty()) {
            std::printf("CONTROL broken: the shader does not build in an ASCII folder: %s\n", why.c_str());
            result = 2;
        } else {
            std::printf("CONTROL ok\n");
            // e acute, Cyrillic ya, hiragana a, a Chinese character and a Greek alpha: every ANSI code page in use holds one of them.
            const std::wstring name = mode == "accented"
                ? FirstName({ L"Jos\u00E9", L"\u042F\u043D\u0430", L"\u3042", L"\u4E2D", L"\u03B1" }, true)
                : FirstName({ L"\u0418\u0433\u0440\u044B", L"\u30B2\u30FC\u30E0", L"\u0627\u0644\u0639\u0627\u0628" }, false);
            if (name.empty()) {
                std::printf("SKIP: the ANSI code page has no such name\n");
                result = 77;
            } else if (const auto why = Build(compiler, folder.path / name); why == "setup") {
                std::printf("CONTROL broken: the folder could not be written\n");
                result = 2;
            } else if (!why.empty()) {
                std::printf("BUG shader folder: expected the shader to build as in the ASCII folder, got %s\n", why.c_str());
                result = 1;
            } else {
                std::printf("PASS shader folder\n");
            }
        }
    }
    services::SetProgramEnvironment({});
    services::UnregisterShaderIncludePrefix("HostTest/");
    return result;
}
