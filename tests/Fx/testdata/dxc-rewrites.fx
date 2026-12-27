// The DXC rewrites (src/Fx/FxRewrite.cpp): FXC compiles this text as it is, DXC only after the rewrites, or with undefined
// values. The test expects exactly 12: the two captures in Tint, the Atlas initializer (NAT 3.1.1C's enbeffect.fx has the same
// shapes), and the values without a start: six locals and the out parameter of Blur, and a local each in VS and PS. Plain and
// the struct without a texture need no rewrite and must be left alone.

Texture2D TextureColor;
Texture2D TextureLut;
SamplerState Point { Filter = MIN_MAG_MIP_POINT; };
float4 Params;

struct VS_OUTPUT
{
	float4 pos : SV_POSITION;
	float2 uv : TEXCOORD0;
};

// A struct that holds a texture, made by a brace initializer: DXC does not implement that initializer.
class Atlas
{
	Texture2D tex;
	int slice;

	float4 Load(int2 pos) { return tex.Load(int3(pos.x, pos.y + slice, 0)); }

	static Atlas ctor(Texture2D t, int k)
	{
		Atlas r = { t, k };
		return r;
	}
};

// A struct without a texture: DXC takes its brace initializer, so it is left alone.
struct Pair
{
	float a;
	float b;
};

float3 Tint(float3 color, int slice)
{
	float scale = Params.x;
	// The methods read the function's values: DXC rejects that, so they become parameters.
	class lookup_t
	{
		static float3 run(Texture2D t)
		{
			return Atlas::ctor(t, slice).Load(int2(color.xy * 4.0)).rgb;
		}
		static float3 scaled() { return color * scale; }
		// Reads nothing of the function: left alone.
		static float3 plain(float3 c) { return c * 0.5; }
	};
	Pair p = { 1.0, 2.0 };
	return lookup_t::run(TextureLut) + lookup_t::scaled() + lookup_t::plain(color) * (p.a + p.b);
}

// Values that are read before a write: FXC starts them at zero, DXC leaves them undefined.
void Blur(float2 uv, out float weight)
{
	float3 sum;
	float3x3 rows;
	Pair pair, pairs[2];
	float w[4];
	for (int i = 0; i < 4; i++)
	{
		sum += TextureColor.SampleLevel(Point, uv + i * Params.zw, 0).rgb;
		rows[i % 3] += sum;
		pair.b += sum.x;
		pairs[i & 1].a += sum.y;
		w[i] += sum.z;
	}
	float2 half2;
	half2 = uv * 0.5;
	if (Params.x > 0.5)
		return;
	weight = dot(sum + rows[2] + pair.b + pairs[1].a + w[int(Params.y) & 3], 1) + half2.x;
}

VS_OUTPUT VS(float3 pos : POSITION, float2 uv : TEXCOORD0)
{
	VS_OUTPUT o;
	o.pos = float4(pos, 1.0);
	o.uv = uv;
	return o;
}

float4 PS(VS_OUTPUT i) : SV_Target
{
	float4 c = TextureColor.Sample(Point, i.uv);
	float weight;
	Blur(i.uv, weight);
	return float4(Tint(c.rgb, int(Params.y)) * weight, c.a);
}

technique11 Rewrites
{
	pass p0
	{
		SetVertexShader(CompileShader(vs_5_0, VS()));
		SetPixelShader(CompileShader(ps_5_0, PS()));
	}
}
