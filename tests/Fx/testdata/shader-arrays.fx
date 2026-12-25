// Shader and state arrays, default uniform arguments and nested structs in the vertex outputs, as FX11 takes them.
// ORGFxParseCheck --fx5 also compiles it with FXC's fx_5_0, so what the parser accepts here is what FX11 accepts.

Texture2D RenderTargetRGBA64;
Texture2D RenderTargetRGBA64F;
float Strength = 1.0;
uint Quality = 1;
static const int Last = 1;
float2 Taps[] = { float2(1, 2), float2(3, 4), float2(5, 6) };
float AfterTaps = 7.0;

SamplerState Smp
{
	Filter = MIN_MAG_MIP_LINEAR;
};

BlendState Blends[2]
{
	{ BlendEnable[0] = FALSE; },
	{ BlendEnable[0] = TRUE; SrcBlend = ONE; DestBlend = ONE; }
};

RasterizerState Rasters[]
{
	{ CullMode = NONE; },
	{ CullMode = BACK; }
};

struct UiItem
{
	float4 color : TEXCOORD4;
	nointerpolation float2 size : TEXCOORD5;
};

struct Ray
{
	float4 dir;
	float2 ends[2];
	float4 tint;
};

struct VertexShaderOutput
{
	float4 pos : SV_POSITION;
	float2 uv : TEXCOORD0;
	UiItem UITM;
	nointerpolation Ray rays[2] : RAY1;
};

VertexShaderOutput VS_Ghosts(float4 pos : POSITION, float2 uv : TEXCOORD0, uniform float2 scale, uniform float2 offset)
{
	VertexShaderOutput o = (VertexShaderOutput)0;
	o.pos = float4(pos.xy * scale + offset, 0.0, 1.0);
	o.uv = uv;
	o.UITM.color = float4(uv, Strength, 1.0);
	o.UITM.size = scale;
	o.rays[1].tint = offset.xyxy;
	return o;
}

float4 PS_Gauss(VertexShaderOutput IN, uniform Texture2D source, uniform float gain = 2.0) : SV_Target
{
	return source.Sample(Smp, IN.uv) * gain + IN.UITM.color + IN.UITM.size.xyxy + IN.rays[1].tint + IN.rays[0].ends[1].xyxy;
}

float4 PS_Uniforms(VertexShaderOutput IN) : SV_Target
{
	return Taps[1].xyxy + AfterTaps + Strength;
}

VertexShader Ghosts[3] = { CompileShader(vs_5_0, VS_Ghosts(float2(1.0, 1.0), float2(0.5, 0.5))),
	CompileShader(vs_5_0, VS_Ghosts(float2(0.5, 0.5), float2(0.0, 0.0))), CompileShader(vs_5_0, VS_Ghosts(float2(-1.0, 0.0), float2(0.5, 1.0))) };
PixelShader Blurs[] = { CompileShader(ps_5_0, PS_Gauss(RenderTargetRGBA64)), CompileShader(ps_5_0, PS_Gauss(RenderTargetRGBA64F, 0.5)), };
GeometryShader None[2] = { NULL, NULL };

technique11 Constant
{
	pass p0
	{
		SetVertexShader(Ghosts[0]);
		SetGeometryShader(None[1]);
		SetPixelShader(Blurs[1]);
		SetBlendState(Blends[0], float4(0, 0, 0, 0), 0xFFFFFFFF);
		SetRasterizerState(Rasters[0]);
	}
	pass p1
	{
		SetVertexShader(Ghosts[1 + Last]);
		SetPixelShader(Blurs[Last]);
		SetBlendState(Blends[Last], float4(0, 0, 0, 0), 0xFFFFFFFF);
		SetRasterizerState(Rasters[1]);
	}
}

technique11 ByUniform
{
	pass p0
	{
		SetVertexShader(Ghosts[Quality]);
		SetPixelShader(Blurs[Quality]);
		SetBlendState(Blends[Quality], float4(0, 0, 0, 0), 0xFFFFFFFF);
		SetRasterizerState(Rasters[Quality]);
	}
}

technique11 Uniforms
{
	pass p0
	{
		SetVertexShader(Ghosts[0]);
		SetPixelShader(CompileShader(ps_5_0, PS_Uniforms()));
	}
}
