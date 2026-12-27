// The third DXC rewrite: locals and out parameters without a value start at zero. CPU only. That DXC takes the result is
// ORGFxParseCheck's part, over testdata/dxc-rewrites.fx.

#include <ORGModuleServices/Fx/FxRewrite.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <string_view>

namespace fx = org::services::fx;

namespace {

int failures = 0;

void Fail(int a_line, const std::string& a_what) {
    std::printf("FAIL line %d: %s\n", a_line, a_what.c_str());
    ++failures;
}

const std::string kTypes = "Texture2D T; struct Pair { float a; float3 b[2]; }; struct Deep : Pair { Pair p; bool c; }; struct Tap { Texture2D t; float sum; };\n"
                           "struct Taps : Tap { float n; }; struct Holds { Tap tap; float w; }; typedef float3 Colour; typedef Pair Two; typedef float Row[4];\n";

/** @brief a_text becomes a_expected, with a_count values given a zero and, when a_note is set, a note about what stays. */
void Becomes(std::string_view a_text, std::string_view a_expected, std::uint32_t a_count, bool a_note, int a_line) {
    const auto out = fx::RewriteForDxc(kTypes + std::string(a_text));
    if (out.text != kTypes + std::string(a_expected)) {
        Fail(a_line, "got: " + out.text.substr(std::min(kTypes.size(), out.text.size())));
    }
    if (out.valuesZeroed != a_count) {
        Fail(a_line, "valuesZeroed is " + std::to_string(out.valuesZeroed));
    }
    const bool noted = std::ranges::any_of(out.diagnostics, [](const fx::Diagnostic& d) { return d.message.ends_with("left as it is"); });
    if (noted != a_note) {
        Fail(a_line, noted ? "has a note" : "has no note");
    }
}

#define BECOMES(text, expected, count) Becomes(text, expected, count, false, __LINE__)
#define STAYS(text) Becomes(text, text, 0, false, __LINE__)
#define STAYS_WITH_NOTE(text) Becomes(text, text, 0, true, __LINE__)

void TestLocals() {
    BECOMES("float3 F() { float3 s; for (int i = 0; i < 4; i++) s += i; return s; }",
        "float3 F() { float3 s = (float3)0; for (int i = 0; i < 4; i++) s += i; return s; }", 1);
    BECOMES("void F() { float a, b = 1, c; }", "void F() { float a = (float)0, b = 1, c = (float)0; }", 2);
    BECOMES("void F() { float w[4], g[2][3]; }", "void F() { float w[4] = (float[4])0, g[2][3] = (float[2][3])0; }", 2);
    BECOMES("void F() { float3x3 m; row_major float4x3 r; matrix<float, 3, 3> t; vector<int, 2> v; }",
        "void F() { float3x3 m = (float3x3)0; row_major float4x3 r = (float4x3)0; matrix<float, 3, 3> t = (matrix<float, 3, 3>)0; vector<int, 2> v = (vector<int, 2>)0; }", 4);
    BECOMES("void F() { precise float a; min16float2 h; uint4 u; bool f; }",
        "void F() { precise float a = (float)0; min16float2 h = (min16float2)0; uint4 u = (uint4)0; bool f = (bool)0; }", 4);
    BECOMES("void F() { for (int i, j = 0; j < 4; j++) { float s; } }", "void F() { for (int i = (int)0, j = 0; j < 4; j++) { float s = (float)0; } }", 2);
    BECOMES("float4 F(float2 uv : TEXCOORD0) : SV_Target\n{\n  float4 c;\n  return c;\n}", "float4 F(float2 uv : TEXCOORD0) : SV_Target\n{\n  float4 c = (float4)0;\n  return c;\n}", 1);
}

void TestStructs() {
    BECOMES("void F() { Pair p; Deep d[2]; struct Pair q; }", "void F() { Pair p = (Pair)0; Deep d[2] = (Deep[2])0; struct Pair q = (Pair)0; }", 3);
    BECOMES("void F() { Colour c; Two t; }", "void F() { Colour c = (Colour)0; Two t = (Two)0; }", 2);
    BECOMES("void F() { struct In { float a; }; In i; }", "void F() { struct In { float a; }; In i = (In)0; }", 1);
    // A texture has no zero, wherever it is held.
    STAYS("void F() { Tap t; Taps u; Holds h; Texture2D x; SamplerState s; t.sum = 0; }");
    STAYS_WITH_NOTE("void F() { Row r; Elsewhere e; }");
    // The type's name means the variable from its own declaration on.
    STAYS_WITH_NOTE("void F() { Pair Pair; Pair.a = 1; }");
    STAYS_WITH_NOTE("void F(float Colour) { Colour c; }");
    BECOMES("void G(float Colour) { }\nvoid H() { Colour c; }", "void G(float Colour) { }\nvoid H() { Colour c = (Colour)0; }", 1);
}

void TestOutParameters() {
    BECOMES("void F(float x, out float3 a, inout float b, in float c, out float d[2], out Pair p)\n{\n  if (x > 0) return;\n  a = x;\n}",
        "void F(float x, out float3 a, inout float b, in float c, out float d[2], out Pair p)\n{ a = (float3)0; d = (float[2])0; p = (Pair)0;\n  if (x > 0) return;\n  a = x;\n}", 3);
    BECOMES("struct M { static void F(out float a) { float s; } };", "struct M { static void F(out float a) { a = (float)0; float s = (float)0; } };", 2);
    STAYS("void F(out Tap t, out Texture2D x) { }");
    STAYS("void F(out float a);");
}

void TestLeftAlone() {
    STAYS("float4 Params; static float3 Sum; const float C; uniform float U; groupshared float G[4]; float W[2] < string UIName = \"w {\"; > = { 1, 2 };");
    STAYS("cbuffer Frame : register(b0) { float4 a; float b[2]; }");
    STAYS("void F() { static float s; static const float w[2] = { 1, 2 }; const float k = 1; float a = 0; int b = 1, c = 2; }");
    STAYS("float G(float x); float F() { return G(1); }");
    // FX blocks are no HLSL: the globals after them stay globals, and the functions are still read.
    BECOMES("SamplerState S { Filter = MIN_MAG_MIP_POINT; };\nfloat4 After;\ntechnique11 A < string UIName = \"A\"; > { pass p0 { SetPixelShader(CompileShader(ps_5_0, PS())); } }\n"
            "float Last;\nfloat F() { float s; return s; }",
        "SamplerState S { Filter = MIN_MAG_MIP_POINT; };\nfloat4 After;\ntechnique11 A < string UIName = \"A\"; > { pass p0 { SetPixelShader(CompileShader(ps_5_0, PS())); } }\n"
        "float Last;\nfloat F() { float s = (float)0; return s; }", 1);
}

}  // namespace

int main() {
    TestLocals();
    TestStructs();
    TestOutParameters();
    TestLeftAlone();
    if (failures) {
        return 1;
    }
    std::printf("FxRewriteTests: all passed\n");
    return 0;
}
