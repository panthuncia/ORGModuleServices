// Review 2026-12-26, area oms: the .fx parser and lowering. CPU only.
// Usage: oms_fx F9 | F10 | F11 | F12 | F13 | F14. Returns 0 pass, 1 the bug is present, 2 a broken control or setup.

#include <ORGModuleServices/Fx/FxLower.h>
#include <ORGModuleServices/Fx/FxParser.h>
#include <ORGModuleServices/Fx/FxValues.h>

#include <cstddef>
#include <cstdio>
#include <exception>
#include <memory>
#include <string>
#include <string_view>

#ifdef _WIN32
#    ifndef NOMINMAX
#        define NOMINMAX
#    endif
#    ifndef WIN32_LEAN_AND_MEAN
#        define WIN32_LEAN_AND_MEAN
#    endif
#    include <Windows.h>
#endif

namespace fx = org::services::fx;

namespace {

// An effect of one pass whose vertex output struct has a_extra between the position and the texture coordinates.
std::string Effect(std::string_view extra, std::string_view assign) {
    return "struct VS_OUTPUT\n{\n    float4 pos : SV_POSITION;\n" + std::string(extra) +
           "    float2 uv : TEXCOORD0;\n};\n"
           "VS_OUTPUT VS(float3 pos : POSITION, float2 uv : TEXCOORD0)\n{\n    VS_OUTPUT o;\n    o.pos = float4(pos, 1.0);\n" +
           std::string(assign) +
           "    o.uv = uv;\n    return o;\n}\n"
           "float4 PS(VS_OUTPUT i) : SV_Target\n{\n    return float4(i.uv, 0.0, 1.0);\n}\n"
           "technique11 T\n{\n    pass p0\n    {\n        SetVertexShader(CompileShader(vs_5_0, VS()));\n"
           "        SetPixelShader(CompileShader(ps_5_0, PS()));\n    }\n}\n";
}

fx::LoweredPass Lower(const std::string& text) {
    const auto desc = fx::Parse(text);
    return fx::LowerPass(fx::LowerEffect(text, desc), desc, 0, 0);
}

// The first generated output the wrapper writes and does not declare. Empty when every one is declared.
std::string UndeclaredOutput(const std::string& source) {
    for (int i = 0; i != 8; ++i) {
        const auto name = "OrgFxOut" + std::to_string(i);
        if (source.find(name + " = ") != std::string::npos && source.find(name + " : ") == std::string::npos) return name;
        const auto reg = "OrgFxReg" + std::to_string(i);
        if (source.find(reg + ".") != std::string::npos && source.find(reg + " : ") == std::string::npos) return reg;
    }
    return {};
}

// F9. Expected value: HLSL. A name must be declared before it is written, and a pass reported ok must compile.
int TwoPositions() {
    const auto control = Lower(Effect("", ""));
    if (!control.ok || control.source.find("OrgFxOut0 = ") == std::string::npos || !UndeclaredOutput(control.source).empty()) {
        std::printf("CONTROL broken: ok %d, undeclared '%s'\n", control.ok, UndeclaredOutput(control.source).c_str());
        return 2;
    }
    std::printf("CONTROL ok\n");
    const auto both = Lower(Effect("    float4 clip : POSITION;\n", "    o.clip = o.pos;\n"));
    const auto undeclared = UndeclaredOutput(both.source);
    if (both.ok && !undeclared.empty()) {
        std::printf("BUG oms-F9: expected every output the vertex wrapper writes to be declared, got '%s' undeclared in a pass reported ok\n",
            undeclared.c_str());
        return 1;
    }
    std::printf("PASS oms-F9\n");
    return 0;
}

// F10. Expected value: FxLower reports what it cannot lower as diagnostics (LoweredPass::ok, diagnostics); Parse took the text.
int HugeSemanticIndex() {
    const auto control = Lower(Effect("    float4 extra : TEXCOORD7;\n", "    o.extra = 0;\n"));
    if (!control.ok) {
        std::printf("CONTROL broken: TEXCOORD7 does not lower\n");
        return 2;
    }
    std::printf("CONTROL ok\n");
    try {
        (void)Lower(Effect("    float4 extra : TEXCOORD99999999999;\n", "    o.extra = 0;\n"));
    } catch (const std::exception& e) {
        std::printf("BUG oms-F10: expected a result with a diagnostic, got an exception: %s\n", e.what());
        return 1;
    }
    std::printf("PASS oms-F10\n");
    return 0;
}

// F11. Expected value: the HLSL language. Both operands are int literals, so the division is an integer one, and FXC's default
// for the variable is the truncated quotient.
int IntegerDivision() {
    auto desc = std::make_shared<fx::EffectDesc>(fx::Parse("float Real = 7.0 / 2.0;\nfloat Whole = 7 / 2;\nint Scaled = 7 / 2 * 2;\n"));
    fx::Values values(desc);
    float real = 0, whole = 0;
    int scaled = 0;
    if (!values.Find("Real").GetFloat(real) || real != 3.5f || !values.Find("Whole").GetFloat(whole) || !values.Find("Scaled").GetInt(scaled)) {
        std::printf("CONTROL broken: Real is %f\n", real);
        return 2;
    }
    std::printf("CONTROL ok\n");
    if (whole != 3.0f || scaled != 6) {
        std::printf("BUG oms-F11: expected 7 / 2 = 3 and 7 / 2 * 2 = 6, got %g and %d\n", whole, scaled);
        return 1;
    }
    std::printf("PASS oms-F11\n");
    return 0;
}

const fx::StateObject* State(const fx::EffectDesc& desc, std::string_view name) {
    for (const auto& state : desc.states)
        if (state.name == name) return &state;
    return nullptr;
}

// F12. Expected values: D3D11_BLEND in d3d11.h (BLEND_FACTOR 14, INV_BLEND_FACTOR 15, SRC1_ALPHA 18). The parser accepts the
// numbers of that enumeration (control: 5 is SRC_ALPHA, 6 INV_SRC_ALPHA).
int NumericBlendFactors() {
    const auto desc = fx::Parse("BlendState Low { BlendEnable[0] = TRUE; SrcBlend = 5; DestBlend = 6; };\n"
                                "BlendState High { BlendEnable[0] = TRUE; SrcBlend = 14; DestBlend = 15; };\n");
    const auto* low = State(desc, "Low");
    const auto* high = State(desc, "High");
    if (!low || !high || low->blend.targets[0].src != fx::BlendFactor::SrcAlpha || low->blend.targets[0].dest != fx::BlendFactor::InvSrcAlpha) {
        std::printf("CONTROL broken: the numbers 5 and 6 are not SRC_ALPHA and INV_SRC_ALPHA\n");
        return 2;
    }
    std::printf("CONTROL ok\n");
    const auto& target = high->blend.targets[0];
    if (target.src != fx::BlendFactor::Factor || target.dest != fx::BlendFactor::InvFactor) {
        std::printf("BUG oms-F12: expected factors %d and %d (blend factor, inverse), got %d and %d\n", static_cast<int>(fx::BlendFactor::Factor),
            static_cast<int>(fx::BlendFactor::InvFactor), static_cast<int>(target.src), static_cast<int>(target.dest));
        return 1;
    }
    std::printf("PASS oms-F12\n");
    return 0;
}

// F13. Expected value: a value that is not understood is only a warning, so the state keeps its default (as every other key
// does), and D3D11's default is DEPTH_WRITE_MASK_ALL. The value here also names ALL.
int DepthWriteMaskSpelling() {
    const auto desc = fx::Parse("DepthStencilState Plain { DepthEnable = TRUE; DepthWriteMask = ALL; };\n"
                                "DepthStencilState Unknown { DepthEnable = TRUE; DepthFunc = NOT_A_FUNCTION; };\n"
                                "DepthStencilState Long { DepthEnable = TRUE; DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL; };\n");
    const auto* plain = State(desc, "Plain");
    const auto* unknown = State(desc, "Unknown");
    const auto* spelled = State(desc, "Long");
    if (!plain || !unknown || !spelled || !plain->depthStencil.depthWrite || unknown->depthStencil.depthFunc != fx::CompareFunc::Less) {
        std::printf("CONTROL broken: ALL does not write depth, or an unknown DepthFunc changed the default\n");
        return 2;
    }
    std::printf("CONTROL ok\n");
    if (!spelled->depthStencil.depthWrite) {
        std::printf("BUG oms-F13: expected D3D11_DEPTH_WRITE_MASK_ALL to write depth, got depth writes off\n");
        return 1;
    }
    std::printf("PASS oms-F13\n");
    return 0;
}

// F14. Expected value: Parse "Never throws: problems are diagnostics". The bug ends the process with a stack overflow, so the
// line before the call says so and the exit code is the system's.
int DeepExpression() {
#ifdef _WIN32
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
#endif
    const auto source = [](std::size_t depth) { return "bool Deep = " + std::string(depth, '!') + "true;\nfloat After = 2.0;\n"; };
    const auto control = fx::Parse(source(100));
    if (control.variables.size() != 2 || !control.variables[0].initializerEvaluated) {
        std::printf("CONTROL broken: 100 nested operators do not parse\n");
        return 2;
    }
    std::printf("CONTROL ok\n");
    std::printf("BUG oms-F14 if this is the last line: expected Parse to return, got the end of the process\n");
    std::fflush(stdout);
    const auto deep = fx::Parse(source(2'000'000));
    std::printf("PASS oms-F14 (%zu variables)\n", deep.variables.size());
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    const std::string_view id = argc > 1 ? argv[1] : "";
    try {
        if (id == "F9") return TwoPositions();
        if (id == "F10") return HugeSemanticIndex();
        if (id == "F11") return IntegerDivision();
        if (id == "F12") return NumericBlendFactors();
        if (id == "F13") return DepthWriteMaskSpelling();
        if (id == "F14") return DeepExpression();
    } catch (const std::exception& e) {
        std::printf("SETUP broken: %s\n", e.what());
        return 2;
    }
    std::printf("usage: oms_fx F9..F14\n");
    return 2;
}
