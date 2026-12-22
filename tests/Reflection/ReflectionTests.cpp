// ShaderReflection: a hand-written SPIR-V module, then DXC's output in both formats when DXC can compile here.
#include <ORGModuleServices/ShaderReflection.h>
#include <ORGModuleServices/PipelineCensus.h>
#if defined(ORG_MODULE_SERVICES_HAS_DXC)
#include <ORGModuleServices/ShaderCompiler.h>
#endif

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

int failures = 0;
#define CHECK(expression) do { if (!(expression)) { std::printf("  FAILED %s:%d: %s\n", __FILE__, __LINE__, #expression); ++failures; } } while (false)

using org::services::ShaderReflection;
using Kind = ShaderReflection::BindingKind;

std::span<const std::byte> Bytes(const std::vector<uint32_t>& words) { return std::as_bytes(std::span(words)); }

bool HasBinding(const ShaderReflection& reflection, uint32_t set, uint32_t binding, Kind kind) {
    return std::ranges::any_of(reflection.bindings, [&](const ShaderReflection::Binding& b) { return b.set == set && b.binding == binding && b.kind == kind; });
}

bool HasBindingNumber(const ShaderReflection& reflection, uint32_t binding) {
    return std::ranges::any_of(reflection.bindings, [&](const ShaderReflection::Binding& b) { return b.binding == binding; });
}

const ShaderReflection::Input* FindInput(const ShaderReflection& reflection, std::string_view semantic, uint32_t index) {
    for (const auto& input : reflection.inputs)
        if (input.semantic == semantic && input.semanticIndex == index) return &input;
    return nullptr;
}

bool HasMember(const ShaderReflection& reflection, std::string_view name, uint32_t offset) {
    return std::ranges::any_of(reflection.blockMembers, [&](const ShaderReflection::BlockMember& m) { return m.name == name && m.offset == offset; });
}

// Builds a module word by word.
class Module {
public:
    explicit Module(uint32_t bound) : words_{ 0x07230203u, 0x00010000u, 0u, bound, 0u } {}
    void Op(uint16_t opcode, std::initializer_list<uint32_t> operands) {
        words_.push_back((uint32_t(operands.size() + 1) << 16) | opcode);
        words_.insert(words_.end(), operands);
    }
    // OpName: the id, then a null-terminated string padded to words.
    void Name(uint32_t id, std::string_view name) {
        std::vector<uint32_t> text((name.size() + 4) / 4, 0u);
        std::memcpy(text.data(), name.data(), name.size());
        words_.push_back((uint32_t(text.size() + 2) << 16) | 5u);
        words_.push_back(id);
        words_.insert(words_.end(), text.begin(), text.end());
    }
    const std::vector<uint32_t>& Words() const { return words_; }
private:
    std::vector<uint32_t> words_;
};

constexpr uint16_t kOpTypeFloat = 22, kOpTypeSampler = 26, kOpTypePointer = 32, kOpVariable = 59, kOpDecorate = 71;
constexpr uint16_t kOpFunction = 54, kOpFunctionEnd = 56, kOpLoad = 61;
constexpr uint32_t kInput = 1, kOutput = 3, kUniformConstant = 0;
constexpr uint32_t kBuiltIn = 11, kLocation = 30, kBinding = 33, kDescriptorSet = 34;

void HandWrittenSpirv() {
    // 1 float, 2 input pointer, 3 input, 4 output pointer, 5 output, 6 built-in output, 7 sampler type, 8 its pointer,
    // 9 used sampler, 10 a load's result, 11 unused sampler.
    Module module(12);
    module.Name(3, "in.var.TEXCOORD2");
    module.Op(kOpDecorate, { 3, kLocation, 1 });
    module.Op(kOpDecorate, { 5, kLocation, 2 });
    module.Op(kOpDecorate, { 6, kBuiltIn, 0 });
    module.Op(kOpDecorate, { 9, kDescriptorSet, 1 });
    module.Op(kOpDecorate, { 9, kBinding, 4 });
    module.Op(kOpDecorate, { 11, kBinding, 5 });
    module.Op(kOpTypeFloat, { 1, 32 });
    module.Op(kOpTypePointer, { 2, kInput, 1 });
    module.Op(kOpVariable, { 2, 3, kInput });
    module.Op(kOpTypePointer, { 4, kOutput, 1 });
    module.Op(kOpVariable, { 4, 5, kOutput });
    module.Op(kOpVariable, { 4, 6, kOutput });
    module.Op(kOpTypeSampler, { 7 });
    module.Op(kOpTypePointer, { 8, kUniformConstant, 7 });
    module.Op(kOpVariable, { 8, 9, kUniformConstant });
    module.Op(kOpVariable, { 8, 11, kUniformConstant });
    module.Op(kOpFunction, { 1, 0, 0, 0 });
    module.Op(kOpLoad, { 7, 10, 9 });
    module.Op(kOpFunctionEnd, {});

    ShaderReflection reflection;
    CHECK(!org::services::IsDxil(Bytes(module.Words())));
    CHECK(reflection.Parse(Bytes(module.Words())));
    CHECK(reflection.inputs.size() == 1);
    const auto* input = FindInput(reflection, "TEXCOORD", 2);
    CHECK(input && input->location == 1);
    CHECK(reflection.outputLocations == (1u << 2));
    CHECK(reflection.bindings.size() == 1);
    CHECK(HasBinding(reflection, 1, 4, Kind::Sampler));
    CHECK(!HasBindingNumber(reflection, 5));  // declared, never used
}

void RejectsOtherBytes() {
    ShaderReflection reflection;
    reflection.outputLocations = 7;
    const std::vector<uint32_t> notSpirv{ 1, 2, 3, 4, 5, 6 };
    CHECK(!reflection.Parse(Bytes(notSpirv)));
    CHECK(reflection.outputLocations == 0);
    // An instruction that runs past the end.
    std::vector<uint32_t> truncated{ 0x07230203u, 0x00010000u, 0u, 4u, 0u, (9u << 16) | 71u, 1u };
    CHECK(!reflection.Parse(Bytes(truncated)));
    std::vector<std::byte> dxil(32, std::byte{ 0 });
    std::memcpy(dxil.data(), "DXBC", 4);
    CHECK(org::services::IsDxil(dxil));
    CHECK(!org::services::IsDxil(std::span(dxil).first(31)));
}

// The sizes of LLVM types as DXC's disassembler writes them. No compiler needed.
void LocalArraysInText() {
    constexpr std::string_view kText = R"(target datalayout = "e-m:e-p:32:32-i1:32-i8:8-i16:16-i32:32-i64:64-f16:16-f32:32-f64:64-n8:16:32:64"
%struct.Lobe = type { float, [3 x float], i32 }
%"class.matrix.float.4.4" = type { [4 x <4 x float>] }
%struct.Mixed = type { half, double, %struct.Lobe }
@table = internal unnamed_addr constant [64 x float] zeroinitializer, align 4
@shared = external addrspace(3) global [256 x i32], align 4

define void @main() {
  %1 = alloca [8 x float], align 4
  %2 = alloca [2 x [3 x i32]], align 4
  %3 = alloca [5 x %struct.Lobe]
  %"name with = alloca" = alloca %"class.matrix.float.4.4", align 4
  %4 = alloca i1
  %5 = alloca [3 x half], align 2
  %6 = alloca %struct.Mixed
  %7 = getelementptr [8 x float], [8 x float]* %1, i32 0, i32 0
  ret void
}

; Function Attrs: noinline
define internal fastcc i32 @"\01?Helper@@YAHXZ"(i32 %a) #2 {
  %1 = alloca [500 x i32], align 4
  ret i32 0
}

!1 = !{!"  %x = alloca [9 x i32]"}
)";
    // 32 + 24 + 5 * 20 + 64 + 4 + 6 + (2 -> 8, 8, 20 -> 36 -> 40)
    const auto arrays = org::services::LocalArraysInDisassembly(kText);
    CHECK(arrays.largestBytes == 2000 && arrays.largestFunction == "\\01?Helper@@YAHXZ");
    CHECK(arrays.bytes == 2000 + 270);
    // Without native 16-bit types each half is stored in 32 bits.
    const auto wide = org::services::LocalArraysInDisassembly("target datalayout = \"e-i8:32-i16:32-f16:32\"\ndefine void @main() {\n  %1 = alloca [3 x half], align 2\n}\n");
    CHECK(wide.bytes == 12 && wide.largestFunction == "main");
    CHECK(org::services::LocalArraysInDisassembly("").bytes == 0);
    CHECK(org::services::LocalArraysInDisassembly("define void @f() {\n  %1 = alloca [4 x").bytes == 0);
}

#if defined(ORG_MODULE_SERVICES_HAS_DXC)
// Shifts as a host's SPIR-V builds might use them; DXIL is read with the same layout.
constexpr uint32_t kShiftT = 200, kShiftS = 400, kShiftU = 500;

constexpr char kPixelShader[] = R"(
cbuffer Block : register(b0) { float4 first; float4 second; };
cbuffer Pushed : register(b3) { float4 pushed; };
Texture2D colour : register(t0);
Texture2D unused : register(t1);
SamplerState linearSampler : register(s0);
float4 main(float4 position : SV_Position, float2 uv : TEXCOORD3) : SV_Target1 {
    return colour.Sample(linearSampler, uv) * second + pushed;
}
)";

constexpr char kDepthShader[] = R"(
float4 main(float4 position : SV_Position, out float depth : SV_Depth) : SV_Target {
    if (position.x > 4) discard;
    depth = 0.5;
    return position;
}
)";

constexpr char kArrayShader[] = R"(
cbuffer Arrays : register(b0) { float4 head; float4 list[3]; uint tail; };
float4 main(float4 position : SV_Position, nointerpolation uint slot : BLENDINDICES2, float3 normal : NORMAL) : SV_Target {
    return head + list[slot] + tail + normal.xyzz;
}
)";

std::filesystem::path CompilerDirectory() {
    if (const char* directory = std::getenv("ORG_SERVICES_TEST_DXC_DIR")) return directory;
    return {};
}

org::services::ShaderCompileRequest Request(const char* source, org::services::ShaderBinaryFormat format) {
    org::services::ShaderCompileRequest request{};
    request.sourceName = "reflection-test.hlsl";
    request.source = { reinterpret_cast<const std::byte*>(source), std::strlen(source) };
    request.entryPoint = L"main";
    request.target = L"ps_6_0";
    request.format = format;
    request.keepInMemory = false;
    if (format == org::services::ShaderBinaryFormat::Spirv) {
        const auto shift = [&](const wchar_t* flag, uint32_t value) { request.arguments.insert(request.arguments.end(), { flag, std::to_wstring(value), L"0" }); };
        shift(L"-fvk-b-shift", 0);
        shift(L"-fvk-t-shift", kShiftT);
        shift(L"-fvk-s-shift", kShiftS);
        shift(L"-fvk-u-shift", kShiftU);
    }
    return request;
}

// The compiler stays alive while DXIL is reflected: reflection uses the dxcompiler.dll it loaded.
org::services::ShaderCompiler& Compiler() {
    static org::services::ShaderCompiler compiler({}, CompilerDirectory());
    return compiler;
}

std::optional<std::vector<std::byte>> Compile(const char* source, org::services::ShaderBinaryFormat format, std::vector<std::wstring> extra = {}) {
    auto request = Request(source, format);
    request.arguments.insert(request.arguments.end(), extra.begin(), extra.end());
    auto artifact = Compiler().CompileHere(std::move(request));
    if (!artifact) {
        std::printf("  skipped: DXC could not compile here: %s\n", artifact.diagnostics.c_str());
        return std::nullopt;
    }
    return std::move(artifact.binary);
}

// What both formats must agree on for kPixelShader.
void CheckPixelShader(const ShaderReflection& reflection) {
    CHECK(FindInput(reflection, "TEXCOORD", 3) != nullptr);
    CHECK(reflection.outputLocations == (1u << 1));
    CHECK(HasBinding(reflection, 0, 0, Kind::ConstantBuffer));
    CHECK(HasBinding(reflection, 0, kShiftT, Kind::Texture));
    CHECK(HasBinding(reflection, 0, kShiftS, Kind::Sampler));
    CHECK(!HasBindingNumber(reflection, kShiftT + 1));
    CHECK(HasMember(reflection, "first", 0));
    CHECK(HasMember(reflection, "second", 16));
}

void CompiledSpirv() {
    const auto spirv = Compile(kPixelShader, org::services::ShaderBinaryFormat::Spirv);
    if (!spirv) return;
    ShaderReflection reflection;
    CHECK(!org::services::IsDxil(*spirv));
    CHECK(reflection.Parse(*spirv));
    CheckPixelShader(reflection);
    CHECK(HasBinding(reflection, 0, 3, Kind::ConstantBuffer));
    // SV_Position is a built-in, not an input by location.
    CHECK(FindInput(reflection, "SV_Position", 0) == nullptr);
}

const ShaderReflection::ConstantBuffer* FindBuffer(const ShaderReflection& reflection, std::string_view name) {
    for (const auto& buffer : reflection.constantBuffers)
        if (buffer.name == name) return &buffer;
    return nullptr;
}

bool HasConstant(const ShaderReflection::ConstantBuffer& buffer, std::string_view name, uint32_t offset, uint32_t size, uint32_t elements) {
    return std::ranges::any_of(buffer.members, [&](const ShaderReflection::ConstantMember& m) {
        return m.name == name && m.offset == offset && m.size == size && m.elements == elements;
    });
}

// What both formats must agree on for kArrayShader's constant buffer. DXIL's size is padded to 16 bytes, SPIR-V's ends with
// the last member.
void CheckArrays(const ShaderReflection& reflection, uint32_t size) {
    const auto* buffer = FindBuffer(reflection, "Arrays");
    CHECK(buffer != nullptr);
    if (!buffer) return;
    CHECK(buffer->size == size);
    CHECK(HasConstant(*buffer, "head", 0, 16, 0));
    CHECK(HasConstant(*buffer, "list", 16, 48, 3));
    CHECK(HasConstant(*buffer, "tail", 64, 4, 0));
}

void ConstantBuffersAndStageVariables() {
    const auto pixel = Compile(kPixelShader, org::services::ShaderBinaryFormat::Spirv);
    if (!pixel) return;
    ShaderReflection reflection;
    CHECK(reflection.Parse(*pixel));
    const auto* block = FindBuffer(reflection, "Block");
    CHECK(block && block->size == 32 && HasConstant(*block, "first", 0, 16, 0) && HasConstant(*block, "second", 16, 16, 0));

    // -fspv-reflect names the stage variables by semantic; the unoptimized build keeps every one.
    const auto arrays = Compile(kArrayShader, org::services::ShaderBinaryFormat::Spirv, { L"-fcgl", L"-fspv-reflect" });
    if (!arrays) return;
    CHECK(reflection.Parse(*arrays));
    CheckArrays(reflection, 68);
    CHECK(reflection.stageInputs.size() == 3);
    if (reflection.stageInputs.size() == 3) {
        const auto& position = reflection.stageInputs[0];
        CHECK(position.builtIn && position.location == ShaderReflection::kNoLocation && position.components == 4);
        const auto& slot = reflection.stageInputs[1];
        CHECK(slot.semantic == "BLENDINDICES" && slot.semanticIndex == 2 && !slot.builtIn && slot.components == 1 && slot.registers == 1);
        CHECK(slot.type == ShaderReflection::ComponentType::Uint && slot.interpolation == 14);  // Flat
        const auto& normal = reflection.stageInputs[2];
        CHECK(normal.semantic == "NORMAL" && normal.components == 3 && normal.type == ShaderReflection::ComponentType::Float && normal.interpolation == 0);
    }
    CHECK(reflection.stageOutputs.size() == 1 && reflection.stageOutputs[0].semantic == "SV_Target" && reflection.stageOutputs[0].components == 4);

    const auto depth = Compile(kDepthShader, org::services::ShaderBinaryFormat::Spirv);
    if (!depth) return;
    const auto facts = org::services::SpirvFragment(*depth);
    CHECK(facts.known && facts.discards && facts.exportsDepth && !facts.earlyTests && !facts.writesMemory);
    CHECK(!org::services::SpirvFragment(std::span(*depth).first(12)).known);
}

// A transform's rewrite sees the preprocessed text, prologue first, and its output is what compiles.
void SourceTransform() {
    constexpr char kSource[] = "float4 main() : SV_Target { return REWRITE_ME; }\n";
    auto request = Request(kSource, org::services::ShaderBinaryFormat::Spirv);
    auto transform = std::make_shared<org::services::ShaderSourceTransform>();
    transform->identity = "reflection-test-transform-1";
    transform->prologue = "static const float kPrologue = 1;\n";
    int calls = 0;
    bool sawPrologue = false;
    transform->rewrite = [&](std::string_view text) {
        ++calls;
        sawPrologue = text.find("kPrologue") != std::string_view::npos;
        org::services::ShaderTransformOutput output;
        output.text = std::string(text);
        const auto at = output.text.find("REWRITE_ME");
        if (at == std::string::npos) { output.diagnostics = "no marker"; return output; }
        output.text.replace(at, 10, "float4(kPrologue, 0, 0, 1)");
        output.succeeded = true;
        return output;
    };
    request.transform = transform;
    // Without the transform, REWRITE_ME is undefined.
    auto plain = request;
    plain.transform = nullptr;
    CHECK(!Compiler().CompileHere(plain));
    const auto artifact = Compiler().CompileHere(request);
    if (!artifact && calls == 0) {
        std::printf("  skipped: DXC could not preprocess here: %s\n", artifact.diagnostics.c_str());
        return;
    }
    CHECK(artifact);
    CHECK(calls == 1 && sawPrologue);

    auto failing = request;
    auto refusing = std::make_shared<org::services::ShaderSourceTransform>(*transform);
    refusing->identity = "reflection-test-transform-refuses";
    refusing->rewrite = [](std::string_view) {
        org::services::ShaderTransformOutput output;
        output.diagnostics = "refused";
        return output;
    };
    failing.transform = refusing;
    const auto failed = Compiler().CompileHere(failing);
    CHECK(!failed && failed.diagnostics.find("refused") != std::string::npos);
    CHECK(!org::services::ModuleBuildIdentity(reinterpret_cast<const void*>(&SourceTransform)).empty());
}

void Census() {
    const auto pixel = Compile(kPixelShader, org::services::ShaderBinaryFormat::Spirv);
    if (!pixel) return;
    int logged = 0;
    org::services::PipelineCensus census([&](std::string_view, uint64_t, std::string_view) { ++logged; });
    census.NoteStage(*pixel, { "reflection-test.hlsl", "ps_6_0", "-D A=1" });
    org::services::PipelineCensus::PipelineNote note;
    note.name = "test pipeline";
    note.handle = 7;
    note.pixel = *pixel;
    note.depthEnable = true;
    census.NotePipeline(note);
    // Early tests are safe and the stage lacks them: an advisory, not a defect.
    CHECK(census.Advisories() == 1 && census.Findings() == 0 && logged == 0);
    CHECK(census.NameOf(7) == "test pipeline" && census.NameOf(8).empty());
    CHECK(census.PipelinesCsv().find("\"test pipeline\"") != std::string::npos);
    CHECK(census.StagesCsv().find(",spirv,\"reflection-test.hlsl\"") != std::string::npos);
}

void CompiledDxil() {
    const auto dxil = Compile(kPixelShader, org::services::ShaderBinaryFormat::Dxil);
    if (!dxil) return;
    CHECK(org::services::IsDxil(*dxil));
    org::services::DxilBindingLayout layout;
    layout.textureShift = kShiftT;
    layout.samplerShift = kShiftS;
    layout.unorderedShift = kShiftU;
    ShaderReflection reflection;
    CHECK(reflection.Parse(*dxil, layout));
    CheckPixelShader(reflection);
    CHECK(HasBinding(reflection, 0, 3, Kind::ConstantBuffer));
    // The push register is left out.
    layout.pushConstantRegister = 3;
    CHECK(org::services::ReflectDxil(*dxil, reflection, layout));
    CheckPixelShader(reflection);
    CHECK(!HasBindingNumber(reflection, 3));

    const auto plain = org::services::DxilFragment(*dxil);
    CHECK(!plain.defersDepth && !plain.exportsDepth && !plain.exportsSampleMask);
    const auto depth = Compile(kDepthShader, org::services::ShaderBinaryFormat::Dxil);
    if (!depth) return;
    const auto facts = org::services::DxilFragment(*depth);
    CHECK(facts.defersDepth && facts.exportsDepth && !facts.exportsSampleMask);

    const auto arrays = Compile(kArrayShader, org::services::ShaderBinaryFormat::Dxil);
    if (!arrays) return;
    CHECK(reflection.Parse(*arrays, layout));
    CheckArrays(reflection, 80);
    CHECK(reflection.stageInputs.empty() && reflection.stageOutputs.empty());
}
#endif

#if defined(ORG_MODULE_SERVICES_HAS_DXC)
// A compute shader that keeps kWords words in arrays indexed at run time, in the form the final code keeps.
std::string ArraysShader(int words) {
    return "RWByteAddressBuffer result : register(u0);\n[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {\n"
           "    uint values[" + std::to_string(words) + "];\n    uint i;\n"
           "    for (i = 0; i < " + std::to_string(words) + "; ++i) values[i] = result.Load(4 * i) + id.x;\n"
           "    values[id.y % " + std::to_string(words) + "] += 1;\n"
           "    result.Store(4 * id.x, values[id.z % " + std::to_string(words) + "]);\n}\n";
}

// The compiler measures what it built and warns only about compute above the limit, once, never on a cache hit.
void WarnsAboutLargeLocalArrays() {
    const auto cache = std::filesystem::temp_directory_path() / "org_local_array_test";
    std::error_code ec;
    std::filesystem::remove_all(cache, ec);
    const auto build = [&](int words, bool debugInfo = false, org::services::ShaderBinaryFormat format = org::services::ShaderBinaryFormat::Dxil) {
        static std::string source;
        source = ArraysShader(words);
        auto request = Request(source.c_str(), format);
        request.sourceName = "arrays.hlsl";
        request.target = L"cs_6_0";
        request.debugInfo = debugInfo;
        org::services::ShaderCompiler compiler(cache, CompilerDirectory());  // Its own: a second one finds the first one's store.
        return compiler.CompileHere(request);
    };
    const auto atLimit = build(1024);
    if (!atLimit) {
        std::printf("  skipped: DXC could not compile here: %s\n", atLimit.diagnostics.c_str());
        return;
    }
    const auto measured = org::services::MeasureDxilLocalArrays(atLimit.binary);
    CHECK(measured && measured->bytes == 4096 && measured->largestBytes == 4096 && measured->largestFunction == "main");
    CHECK(!atLimit.fromCache && atLimit.warning.empty());
    for (const bool debugInfo : { false, true }) {
        const auto over = build(1025, debugInfo);
        CHECK(over && !over.fromCache);
        for (const std::string_view part : { "arrays.hlsl", "main", "4100", "4096" }) CHECK(over.warning.find(part) != std::string::npos);
        const auto again = build(1025, debugInfo);
        CHECK(again && again.fromCache && again.warning.empty() && again.binary == over.binary);
    }
    const auto spirv = build(1025, false, org::services::ShaderBinaryFormat::Spirv);
    CHECK(spirv.warning.empty());
    CHECK(org::services::ComputeLocalArrayWarning({}, "none", "main").empty());
    auto damaged = atLimit.binary;
    std::fill(damaged.begin() + 32, damaged.end(), std::byte{ 0xFF });
    CHECK(!org::services::MeasureDxilLocalArrays(damaged));
    std::filesystem::remove_all(cache, ec);
}
#endif

struct Test { const char* name; void (*run)(); };

}

int main() {
    const Test tests[] = {
        { "HandWrittenSpirv", HandWrittenSpirv },
        { "RejectsOtherBytes", RejectsOtherBytes },
        { "LocalArraysInText", LocalArraysInText },
#if defined(ORG_MODULE_SERVICES_HAS_DXC)
        { "CompiledSpirv", CompiledSpirv },
        { "CompiledDxil", CompiledDxil },
        { "ConstantBuffersAndStageVariables", ConstantBuffersAndStageVariables },
        { "SourceTransform", SourceTransform },
        { "Census", Census },
        { "WarnsAboutLargeLocalArrays", WarnsAboutLargeLocalArrays },
#endif
    };
#if !defined(ORG_MODULE_SERVICES_HAS_DXC)
    std::printf("Compiled-stage tests skipped: built without DXC\n");
#endif
    for (const auto& test : tests) {
        const int before = failures;
        std::printf("[ RUN  ] %s\n", test.name);
        std::fflush(stdout);
        test.run();
        std::printf("[ %s ] %s\n", failures == before ? " OK " : "FAIL", test.name);
    }
    std::printf("%s: %d failed check(s)\n", failures ? "FAILED" : "PASSED", failures);
    return failures ? 1 : 0;
}
