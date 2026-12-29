// The parse and lowering against FX11's rules: shader and state arrays in passes, state defaults, and nested structs. The
// expected signatures are those FXC gives the same structs (vs_5_0's output signature). CPU only.

#include <ORGModuleServices/Fx/FxLower.h>
#include <ORGModuleServices/Fx/FxParser.h>

#include <algorithm>
#include <array>
#include <cfloat>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace fx = org::services::fx;

namespace {

int failures = 0;

void Check(bool a_ok, const std::string& a_what, int a_line) {
    if (!a_ok) {
        std::printf("FAIL line %d: %s\n", a_line, a_what.c_str());
        ++failures;
    }
}

#define CHECK(x) Check((x), #x, __LINE__)

const std::string kCommon = R"(
Texture2D TA; Texture2D TB;
int Pick = 1; uint UPick = 1; float FPick = 1; static const int SC = 1; uint2 UV; uint UA[3];
float4 VS(float4 p : POSITION, uniform float2 a) : SV_Position { return p + a.xyxy; }
float4 PS(uniform Texture2D t) : SV_Target { return t.Load(int3(0,0,0)); }
VertexShader V = CompileShader(vs_5_0, VS(float2(1,1)));
PixelShader Z = CompileShader(ps_5_0, PS(TA));
PixelShader Y[2] = { CompileShader(ps_5_0, PS(TA)), CompileShader(ps_5_0, PS(TB)) };
BlendState B[2] { { BlendEnable[0] = TRUE; }, { BlendEnable[0] = FALSE; } };
)";

std::string PassOf(const std::string& a_pixel, const std::string& a_more = {}) {
    return "technique11 T { pass P { SetVertexShader(V); SetPixelShader(" + a_pixel + "); " + a_more + " } }";
}

fx::EffectDesc ParseWith(const std::string& a_text) { return fx::Parse(kCommon + a_text); }

const fx::ShaderBinding& Pixel(const fx::Pass& a_pass) { return a_pass.shaders[static_cast<std::size_t>(fx::Stage::Pixel)]; }

std::string FirstError(const std::vector<fx::Diagnostic>& a_diagnostics) {
    for (const auto& d : a_diagnostics) {
        if (d.severity == fx::Severity::Error) {
            return d.message;
        }
    }
    return {};
}

/** @brief The text parses, and its only pass's pixel shader is given a_texture. */
void Accepts(const std::string& a_text, std::string_view a_texture, int a_line) {
    const auto desc = ParseWith(a_text);
    const auto error = FirstError(desc.diagnostics);
    Check(error.empty(), "parses: " + a_text + ": " + error, a_line);
    if (!error.empty() || desc.techniques.empty()) {
        return;
    }
    const auto pass = fx::SelectPass(desc, desc.techniques[0].passes[0], {});
    const auto& b = Pixel(pass);
    if (a_texture == "NULL") {
        Check(b.set && b.null, "sets no shader: " + a_text, a_line);
        return;
    }
    Check(b.function >= 0 && b.arguments.size() == 1 && b.arguments[0].text == a_texture && b.arguments[0].kind == fx::ShaderArgument::Kind::Resource,
        "takes " + std::string(a_texture) + ": " + a_text, a_line);
}

/** @brief FX11 refuses the text, and so does the parser, with a message that holds a_message. */
void Refuses(const std::string& a_text, std::string_view a_message, int a_line) {
    const auto error = FirstError(ParseWith(a_text).diagnostics);
    Check(error.find(a_message) != std::string::npos, "refuses: " + a_text + ": '" + error + "'", a_line);
}

#define ACCEPTS(text, texture) Accepts((text), (texture), __LINE__)
#define REFUSES(text, message) Refuses((text), (message), __LINE__)

void TestIndices() {
    ACCEPTS(PassOf("Y[0]"), "TA");
    ACCEPTS(PassOf("Y[1]"), "TB");
    ACCEPTS(PassOf("Y[2-1]"), "TB");
    ACCEPTS(PassOf("Y[SC]"), "TB");
    ACCEPTS(PassOf("Y[UPick]"), "TB");
    ACCEPTS("technique11 T { pass P { VertexShader = V; PixelShader = Y[1]; } }", "TB");
    // FXC makes an expression of these, and Effects11 loads none ("FXLVM Expressions ... are not supported").
    REFUSES(PassOf("Y[Pick]"), "'Pick' is a uniform of type 'int'");
    REFUSES(PassOf("Y[FPick]"), "'FPick' is a uniform of type 'float'");
    REFUSES(PassOf("Y[UPick+1]"), "a single uint uniform");
    REFUSES(PassOf("Y[UV.y]"), "a single uint uniform");
    REFUSES(PassOf("Y[UA[2]]"), "a single uint uniform");
    // FXC's own errors.
    REFUSES(PassOf("Y[2]"), "the array has 2 element(s)");
    REFUSES(PassOf("Y[-1]"), "the array has 2 element(s)");
    REFUSES(PassOf("Y"), "must name an element");
    REFUSES(PassOf("Z[0]"), "is not a shader array");
    REFUSES(PassOf("Y[Missing]"), "the index is not a constant");
}

void TestInitializers() {
    ACCEPTS("PixelShader W[] = { CompileShader(ps_5_0, PS(TA)), CompileShader(ps_5_0, PS(TB)) };" + PassOf("W[1]"), "TB");
    ACCEPTS("PixelShader W[2] = { CompileShader(ps_5_0, PS(TA)), CompileShader(ps_5_0, PS(TB)), };" + PassOf("W[1]"), "TB");
    ACCEPTS("PixelShader W[2] = { compile ps_5_0 PS(TA), compile ps_5_0 PS(TB) };" + PassOf("W[1]"), "TB");
    ACCEPTS("PixelShader W[2] < string N = \"a\"; > = { CompileShader(ps_5_0, PS(TA)), CompileShader(ps_5_0, PS(TB)) };" + PassOf("W[1]"), "TB");
    ACCEPTS("PixelShader W[2] = { NULL, CompileShader(ps_5_0, PS(TB)) };" + PassOf("W[1]"), "TB");
    ACCEPTS("PixelShader W[2] = { NULL, CompileShader(ps_5_0, PS(TB)) };" + PassOf("W[0]"), "NULL");
    ACCEPTS("PixelShader W = { CompileShader(ps_5_0, PS(TB)) };" + PassOf("W"), "TB");
    ACCEPTS("PixelShader W;" + PassOf("W"), "NULL");
    REFUSES("PixelShader W[3] = { CompileShader(ps_5_0, PS(TA)), CompileShader(ps_5_0, PS(TB)) };" + PassOf("W[0]"), "has 3 element(s) and its initializer 2");
    REFUSES("PixelShader W[1] = { CompileShader(ps_5_0, PS(TA)), CompileShader(ps_5_0, PS(TB)) };" + PassOf("W[0]"), "has 1 element(s) and its initializer 2");
    REFUSES("PixelShader W[1][2] = { CompileShader(ps_5_0, PS(TA)), CompileShader(ps_5_0, PS(TB)) };" + PassOf("W[0][1]"), "dimensions");
}

void TestDefaultArguments() {
    const std::string two = "float4 PD(uniform float a, uniform float b = 2.0) : SV_Target { return a * b; }";
    const auto desc = ParseWith(two + PassOf("CompileShader(ps_5_0, PD(3.0))"));
    CHECK(FirstError(desc.diagnostics).empty());
    const auto text = kCommon + two + PassOf("CompileShader(ps_5_0, PD(3.0))");
    const auto pass = fx::LowerPass(fx::LowerEffect(text, desc), desc, 0, 0);
    CHECK(pass.ok && pass.source.find("return PD(3.0, 2.0);") != std::string::npos);
    REFUSES("float4 PD(uniform float a, uniform float b) : SV_Target { return a * b; }" + PassOf("CompileShader(ps_5_0, PD(3.0))"), "no overload");
}

void TestUniformIndex() {
    const auto text = kCommon + PassOf("Y[UPick]", "SetBlendState(B[UPick], float4(0,0,0,0), 1);");
    const auto desc = fx::Parse(text);
    CHECK(FirstError(desc.diagnostics).empty());
    CHECK(fx::IndexVariables(desc) == std::vector<std::string>{ "UPick" });
    const auto effect = fx::LowerEffect(text, desc);
    CHECK(effect.ok);
    const auto& pass = desc.techniques[0].passes[0];
    const auto select = [&](std::uint32_t a_value, std::string_view a_texture, std::string_view a_blend) {
        const fx::IndexValues indices{ { "UPick", a_value } };
        const auto selected = fx::SelectPass(desc, pass, indices);
        CHECK(Pixel(selected).arguments.at(0).text == a_texture);
        CHECK(selected.blendState == a_blend && desc.FindState(selected.blendState));
        const auto lowered = fx::LowerPass(effect, desc, 0, 0, indices);
        CHECK(lowered.ok && lowered.source.find("return PS(" + std::string(a_texture) + ");") != std::string::npos);
    };
    select(0, "TA", "B[0]");
    select(1, "TB", "B[1]");
    // CEffect::ValidateIndex: past the end reads element 0.
    select(2, "TA", "B[0]");
    select(0xFFFFFFFF, "TA", "B[0]");
    CHECK(fx::SelectPass(desc, pass, {}).blendState == "B[1]");  // the declared default
}

void TestStateArrays() {
    const auto desc = ParseWith(PassOf("Z", "SetBlendState(B[1], float4(0,0,0,0), 1);"));
    CHECK(FirstError(desc.diagnostics).empty());
    const auto* first = desc.FindState("B[0]");
    const auto* second = desc.FindState("B[1]");
    CHECK(first && first->blend.targets[0].enable && first->arraySize == 0);
    CHECK(second && !second->blend.targets[0].enable);
    CHECK(desc.techniques[0].passes[0].blendState == "B[1]");
    REFUSES(PassOf("Z", "SetBlendState(B, float4(0,0,0,0), 1);"), "must name an element");
    REFUSES(PassOf("Z", "SetBlendState(B[2], float4(0,0,0,0), 1);"), "the array has 2 element(s)");
    REFUSES("RasterizerState R[3] { { CullMode = NONE; }, { CullMode = BACK; } };" + PassOf("Z"), "3 element(s) and 2 block(s)");
}

const std::string kStructs = R"(
struct UI { float4 a : TEXCOORD4; nointerpolation float2 b : TEXCOORD5; };
struct UIp { float4 a; float2 b[2]; float4 c; };
struct UIm { float4 a : FOO; float2 b : BAR3; };
struct Deep { UI u; float3 z : ZED; };
struct Pos { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
)";

/** @brief A vertex entry returning a_members lowers, and the pixel entry reads a_path from the output that has a_semantic. */
void Flattens(const std::string& a_members, const std::vector<std::pair<std::string, std::string>>& a_expected, int a_line) {
    const auto text = kStructs + "struct O { " + a_members +
                      " };\nO VS(float4 p : POSITION) { O o = (O)p.x; return o; }\nfloat4 PS(O i) : SV_Target { return 1; }\n"
                      "technique11 T { pass P { SetVertexShader(CompileShader(vs_5_0, VS())); SetPixelShader(CompileShader(ps_5_0, PS())); } }";
    const auto desc = fx::Parse(text);
    const auto pass = fx::LowerPass(fx::LowerEffect(text, desc), desc, 0, 0);
    Check(pass.ok, "lowers: " + a_members + ": " + FirstError(pass.diagnostics), a_line);
    if (!pass.ok) {
        return;
    }
    Check(std::none_of(pass.diagnostics.begin(), pass.diagnostics.end(), [](const fx::Diagnostic& d) { return d.severity == fx::Severity::Warning; }),
        "every pixel input is linked: " + a_members, a_line);
    // The outputs without the position, in order: "out <declaration> : <semantic>" and the copy of the member.
    std::size_t at = 0;
    // An array covers one location per element.
    std::size_t location = 0;
    for (std::size_t i = 0; i < a_expected.size(); ++i) {
        const auto& [path, declaration] = a_expected[i];
        const auto found = pass.source.find("[[vk::location(" + std::to_string(location) + ")]] out ", at);
        const auto end = found == std::string::npos ? found : pass.source.find_first_of(",)", pass.source.find(" : ", found));
        const auto actual = found == std::string::npos ? std::string{} : pass.source.substr(found, end - found);
        const auto name = actual.find("OrgFxOut");
        const auto semantic = actual.find(" : ");
        const auto type = actual.find("out ");
        const auto flat = name == std::string::npos ? actual : actual.substr(type + 4, name - type - 4) + actual.substr(semantic + 3);
        Check(flat == declaration, "'" + path + "' is '" + declaration + "', not '" + flat + "'", a_line);
        Check(pass.source.find(" = OrgFxResult." + path + ";") != std::string::npos, "the vertex wrapper copies " + path, a_line);
        Check(pass.source.find("OrgFxArg0." + path) != std::string::npos, "the pixel wrapper fills " + path, a_line);
        at = end == std::string::npos ? at : end;
        const auto elements = name == std::string::npos ? name : actual.find('[', name);
        location += elements != std::string::npos && elements < semantic ? std::stoul(actual.substr(elements + 1)) : 1;
    }
    Check(pass.source.find("[[vk::location(" + std::to_string(location) + ")]] out ") == std::string::npos, "no more outputs: " + a_members, a_line);
}

#define FLATTENS(members, ...) Flattens((members), __VA_ARGS__, __LINE__)

void TestNestedStructs() {
    const std::string pos = "float4 pos : SV_POSITION; ";
    // The members' own semantics.
    FLATTENS(pos + "float2 uv : TEXCOORD0; UI ui;", { { "uv", "float2 TEXCOORD0" }, { "ui.a", "float4 TEXCOORD4" }, { "ui.b", "nointerpolation float2 TEXCOORD5" } });
    FLATTENS(pos + "Deep d;", { { "d.u.a", "float4 TEXCOORD4" }, { "d.u.b", "nointerpolation float2 TEXCOORD5" }, { "d.z", "float3 ZED0" } });
    FLATTENS("Pos base; float2 e : TEXCOORD1;", { { "base.uv", "float2 TEXCOORD0" }, { "e", "float2 TEXCOORD1" } });
    // A semantic on the struct numbers the members, whatever they carry themselves, at any depth.
    FLATTENS(pos + "UIm ui : WIB2;", { { "ui.a", "float4 WIB2" }, { "ui.b", "float2 WIB3" } });
    FLATTENS(pos + "Deep d : QUX;", { { "d.u.a", "float4 QUX0" }, { "d.u.b", "nointerpolation float2 QUX1" }, { "d.z", "float3 QUX2" } });
    FLATTENS(pos + "UIp ui : T1;", { { "ui.a", "float4 T1" }, { "ui.b", "float2 T2" }, { "ui.c", "float4 T4" } });
    // An array of structs goes on counting from element to element.
    FLATTENS(pos + "UIp ui[2] : T1;",
        { { "ui[0].a", "float4 T1" }, { "ui[0].b", "float2 T2" }, { "ui[0].c", "float4 T4" }, { "ui[1].a", "float4 T5" }, { "ui[1].b", "float2 T6" }, { "ui[1].c", "float4 T8" } });
    FLATTENS(pos + "UI ui[1];", { { "ui[0].a", "float4 TEXCOORD4" }, { "ui[0].b", "nointerpolation float2 TEXCOORD5" } });
    // A modifier on the struct holds for the members that have none.
    FLATTENS(pos + "linear UI ui;", { { "ui.a", "linear float4 TEXCOORD4" }, { "ui.b", "nointerpolation float2 TEXCOORD5" } });

    const auto fails = [](const std::string& a_members, std::string_view a_message) {
        const auto text = kStructs + "struct O { float4 pos : SV_POSITION; " + a_members +
                          " };\nO VS(float4 p : POSITION) { return (O)p.x; }\nfloat4 PS() : SV_Target { return 1; }\n"
                          "technique11 T { pass P { SetVertexShader(CompileShader(vs_5_0, VS())); SetPixelShader(CompileShader(ps_5_0, PS())); } }";
        const auto desc = fx::Parse(text);
        const auto error = FirstError(fx::LowerPass(fx::LowerEffect(text, desc), desc, 0, 0).diagnostics);
        Check(error.find(a_message) != std::string::npos, "fails: " + a_members + ": '" + error + "'", __LINE__);
    };
    fails("UIm ui[2];", "would repeat the members' semantics");  // FXC: X4503, output FOO0 used more than once
    fails("UIp ui;", "has no semantic");
}

void TestUnsizedArray() {
    const auto desc = fx::Parse("float2 W[] = { float2(1,2), float2(3,4), float2(5,6) }; float After = 7;");
    const auto* w = desc.FindVariable("W");
    const auto* after = desc.FindVariable("After");
    CHECK(w && w->arraySize == 3 && w->bufferSize == 40);
    CHECK(after && after->bufferOffset == 40);
}

/** @brief A state block that leaves its keys out has the values FX11's block constructors give them. */
void TestStateDefaults() {
    const auto desc = fx::Parse(R"(
SamplerState Edge { AddressU = Border; AddressV = Border; };
SamplerState Set { AddressU = Border; BorderColor = float4(1, 0.5, 0, 1); };
BlendState Blend { BlendEnable[0] = TRUE; };
DepthStencilState Depth { StencilEnable = FALSE; };
RasterizerState Raster { ScissorEnable = FALSE; };
)");
    CHECK(FirstError(desc.diagnostics).empty());
    const auto* edge = desc.FindState("Edge");
    const auto* set = desc.FindState("Set");
    const auto* blend = desc.FindState("Blend");
    const auto* depth = desc.FindState("Depth");
    const auto* raster = desc.FindState("Raster");
    CHECK(edge && set && blend && depth && raster);
    if (!edge || !set || !blend || !depth || !raster) {
        return;
    }

    const auto& s = edge->sampler;
    CHECK(s.addressU == fx::AddressMode::Border && s.addressV == fx::AddressMode::Border && s.addressW == fx::AddressMode::Clamp);
    CHECK((s.borderColor == std::array<float, 4>{ 0.0f, 0.0f, 0.0f, 0.0f }));
    CHECK(s.minFilter == fx::FilterMode::Linear && s.magFilter == fx::FilterMode::Linear && s.mipFilter == fx::FilterMode::Linear);
    CHECK(!s.anisotropic && s.reduction == fx::FilterReduction::Standard && s.maxAnisotropy == 16 && s.mipLodBias == 0.0f);
    CHECK(s.compare == fx::CompareFunc::Never && s.minLod == -FLT_MAX && s.maxLod == FLT_MAX);
    CHECK((set->sampler.borderColor == std::array<float, 4>{ 1.0f, 0.5f, 0.0f, 1.0f }));

    CHECK(!blend->blend.alphaToCoverage && blend->blend.independentBlend);
    CHECK(blend->blend.targets[0].enable && !blend->blend.targets[1].enable);
    for (const auto& t : blend->blend.targets) {
        CHECK(t.src == fx::BlendFactor::One && t.dest == fx::BlendFactor::Zero && t.op == fx::BlendOp::Add);
        CHECK(t.srcAlpha == fx::BlendFactor::One && t.destAlpha == fx::BlendFactor::Zero && t.opAlpha == fx::BlendOp::Add);
        CHECK(t.writeMask == 0xF);
    }

    const auto& d = depth->depthStencil;
    CHECK(d.depthEnable && d.depthWrite && d.depthFunc == fx::CompareFunc::Less);
    CHECK(!d.stencilEnable && d.stencilReadMask == 0xFF && d.stencilWriteMask == 0xFF);
    for (const auto* face : { &d.front, &d.back }) {
        CHECK(face->fail == fx::StencilOp::Keep && face->depthFail == fx::StencilOp::Keep && face->pass == fx::StencilOp::Keep);
        CHECK(face->func == fx::CompareFunc::Always);
    }

    const auto& r = raster->rasterizer;
    CHECK(r.fill == fx::FillMode::Solid && r.cull == fx::CullMode::Back && !r.frontCounterClockwise && r.depthClip);
    CHECK(r.depthBias == 0 && r.depthBiasClamp == 0.0f && r.slopeScaledDepthBias == 0.0f);
    CHECK(!r.scissor && !r.multisample && !r.antialiasedLine);
}

}  // namespace

int main() {
    TestIndices();
    TestInitializers();
    TestDefaultArguments();
    TestUniformIndex();
    TestStateArrays();
    TestNestedStructs();
    TestUnsizedArray();
    TestStateDefaults();
    if (failures) {
        return 1;
    }
    std::printf("FxLowerTests: all passed\n");
    return 0;
}
