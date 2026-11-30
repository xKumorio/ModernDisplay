// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Clean presentation blit + optional hardware gamma LUT + minimal telemetry HUD shaders.

struct BlitOut {
	float4 pos : SV_Position;
	float2 uv  : TEXCOORD0;
};

BlitOut vs_blit(uint vid : SV_VertexID)
{
	BlitOut o;
	o.uv  = float2((vid << 1) & 2, vid & 2);
	o.pos = float4(o.uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
	return o;
}

Texture2D<float4> tSrc   : register(t0);
Texture1D<float4> tGamma : register(t1);
SamplerState      sSrc   : register(s0);
SamplerState      sGamma : register(s1);

float4 ps_blit_gamma(BlitOut inp) : SV_Target
{
	float3 c = saturate(tSrc.SampleLevel(sSrc, inp.uv, 0).rgb);
	float3 g = float3(
		tGamma.SampleLevel(sGamma, c.r, 0).r,
		tGamma.SampleLevel(sGamma, c.g, 0).g,
		tGamma.SampleLevel(sGamma, c.b, 0).b
	);
	return float4(saturate(g), 1.0f);
}

cbuffer HudCB : register(b0) {
	float invSwapW;
	float invSwapH;
	float pad0;
	float pad1;
};

struct HudIn {
	float2 pos : POSITION0;
	float2 uv  : TEXCOORD0;
	float4 col : COLOR0;
};

struct HudOut {
	float4 pos : SV_Position;
	float2 uv  : TEXCOORD0;
	float4 col : COLOR0;
};

HudOut vs_hud(HudIn inp)
{
	HudOut o;
	o.pos = float4(inp.pos.x * invSwapW * 2.0f - 1.0f, 1.0f - inp.pos.y * invSwapH * 2.0f, 0.0f, 1.0f);
	o.uv  = inp.uv;
	o.col = inp.col;
	return o;
}

Texture2D<float> tFont : register(t0);

float4 ps_hud(HudOut inp) : SV_Target
{
	float cov = tFont.SampleLevel(sSrc, inp.uv, 0).r;
	return float4(inp.col.rgb, inp.col.a * cov);
}
