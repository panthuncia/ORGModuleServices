// Values against FX11's variable accessors (EffectVariable.inl): defaults, scalar conversions, vectors, raw bounds and
// cbuffer members. CPU only.

#include <ORGModuleServices/Fx/FxParser.h>
#include <ORGModuleServices/Fx/FxValues.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>

namespace fx = org::services::fx;

namespace {

int failures = 0;

void Check(bool a_ok, const char* a_what, int a_line) {
    if (!a_ok) {
        std::printf("FAIL line %d: %s\n", a_line, a_what);
        ++failures;
    }
}

#define CHECK(x) Check((x), #x, __LINE__)

constexpr const char* kSource = R"(
float Gain = 2.5;
int Steps = 3;
bool Enabled = true;
float3 Tint = float3(0.25, 0.5, 0.75);
float Weights[2] = {1.0, 2.0};
float Next = 9.0;
static const float Hidden = 4.0;
Texture2D TextureColor;
cbuffer Params { float4 ParamsA = float4(1, 2, 3, 4); }
float4 PS() : SV_Target { return Gain * ParamsA * Weights[1] + Next + Hidden + Tint.x + (Enabled ? Steps : 0); }
technique11 T { pass P { SetPixelShader(CompileShader(ps_5_0, PS())); } }
)";

std::int32_t RawInt(fx::ValueRef a_ref) {
    std::int32_t v = 0;
    a_ref.GetRawValue(&v, 0, 4);
    return v;
}

}  // namespace

int main() {
    auto desc = std::make_shared<fx::EffectDesc>(fx::Parse(kSource));
    CHECK(desc->Count(fx::Severity::Error) == 0);
    fx::Values values(desc);

    // Defaults are FXC's: true is all bits set.
    float f = 0;
    int i = 0;
    bool b = false;
    CHECK(values.Find("Gain").GetFloat(f) && f == 2.5f);
    CHECK(values.Find("Steps").GetInt(i) && i == 3);
    CHECK(values.Find("Enabled").GetBool(b) && b);
    CHECK(RawInt(values.Find("Enabled")) == -1);

    // Not values: statics, resources, unknown names.
    CHECK(!values.Find("Hidden"));
    CHECK(!values.Find("TextureColor"));
    CHECK(!values.Find("Missing"));
    CHECK(!values.Find("Missing").SetFloat(1.0f));

    // Conversions follow CopyScalarValue.
    auto steps = values.Find("Steps");
    CHECK(steps.SetFloat(7.9f) && steps.GetInt(i) && i == 7);
    CHECK(steps.GetFloat(f) && f == 7.0f);
    auto enabled = values.Find("Enabled");
    CHECK(enabled.SetInt(5) && RawInt(enabled) == -1);
    CHECK(enabled.SetFloat(0.0f) && RawInt(enabled) == 0);
    CHECK(enabled.GetFloat(f) && f == 0.0f);
    CHECK(enabled.SetBool(true) && enabled.GetFloat(f) && f == 1.0f);
    auto gain = values.Find("Gain");
    CHECK(gain.SetInt(4) && gain.GetFloat(f) && f == 4.0f);

    // Vectors: scalar calls fail, the vector call covers the columns.
    auto tint = values.Find("Tint");
    CHECK(tint.IsVector() && !tint.IsScalar());
    CHECK(!tint.SetFloat(1.0f));
    float v4[4] = {};
    CHECK(tint.GetFloatVector(v4) && v4[0] == 0.25f && v4[1] == 0.5f && v4[2] == 0.75f);
    const float set[4] = { 1, 2, 3, 99 };
    CHECK(tint.SetFloatVector(set) && tint.GetFloatVector(v4) && v4[2] == 3.0f);
    CHECK(!gain.SetFloatVector(set));

    // A scalar array reads element 0 through the scalar calls.
    auto weights = values.Find("Weights");
    CHECK(weights.GetFloat(f) && f == 1.0f);

    // Raw bytes are the packed layout: each array element starts a 16-byte row, so Weights is 20 bytes and Next follows it.
    // Raw writes stop at the variable's end, and say so; the next variable keeps its value.
    const float row[5] = { 5, 0, 0, 0, 6 };
    CHECK(weights.SetRawValue(row, 0, sizeof(row)));
    const float six[6] = { 5, 0, 0, 0, 6, 7 };
    CHECK(!weights.SetRawValue(six, 0, sizeof(six)));
    CHECK(values.Find("Next").GetFloat(f) && f == 9.0f);

    // cbuffer members live in their own buffer.
    auto params = values.Find("ParamsA");
    CHECK(params.GetFloatVector(v4) && v4[3] == 4.0f);
    CHECK(values.Bytes("Params").size() >= 16);
    float first = 0;
    std::memcpy(&first, values.Bytes("Params").data(), 4);
    CHECK(first == 1.0f);
    CHECK(values.Bytes("").size() > 0);  // $Globals
    CHECK(values.Bytes("NoSuchBuffer").empty());

    if (failures) {
        return 1;
    }
    std::printf("FxValuesTests: all passed\n");
    return 0;
}
