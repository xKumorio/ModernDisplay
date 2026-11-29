// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Hardware NVIDIA DLAA Input Prep (100% Native 3D Color + Exact Pixel-Space Motion Vectors + Depth)
// Entry point:
//   ps_dlss_prep (MRT: SV_Target0 = 3D Lit+AO+SSR+SSGI Color, SV_Target1 = Pixel-Space MVs, SV_Target2 = Raw Depth)

Texture2D<float4> srcColorTex : register(t0);
Texture2D<float>  rawDepthTex : register(t1);
Texture2D<float>  aoTex       : register(t2);
Texture2D<float4> ssrTex      : register(t3);
Texture2D<float4> ssgiTex     : register(t4);

SamplerState smpPoint  : register(s0);
SamplerState smpLinear : register(s1);

cbuffer DlssPrepParams : register(b0) {
	row_major float4x4 currToPrevClip; // unjittered currClip -> prevClip
	float2 renderSize;
	float2 invRenderSize;
	float  aoStrength;
	float  giStrength;
	uint   flags; // bit 0=hasAo, bit 1=hasSsr, bit 2=hasSsgi, bit 3=hasHistory
	float  pad0;
};

struct DlssPrepOut {
	float4 color  : SV_Target0;
	float2 motion : SV_Target1;
	float  depth  : SV_Target2;
};

static float3 ToLinearSrgb(float3 s)
{
	float3 c = saturate(s);
	return c * (c * (c * 0.305306011 + 0.682171111) + 0.012522878);
}

static float3 FromLinearSrgb(float3 l)
{
	float3 c = max(l, 0.0);
	float3 s1 = sqrt(c);
	float3 s2 = sqrt(s1);
	float3 s3 = sqrt(s2);
	return saturate(0.585122381 * s1 + 0.783140355 * s2 - 0.368262736 * s3);
}

DlssPrepOut ps_dlss_prep(float4 pos : SV_Position, float2 uv : TEXCOORD0)
{
	DlssPrepOut o;
	float3 col = srcColorTex.SampleLevel(smpPoint, uv, 0).rgb;
	float  rawZ = rawDepthTex.SampleLevel(smpPoint, uv, 0).r;
	bool   isSky = (rawZ >= 0.99985);

	// Composite XeGTAO, SSR, and SSGI cleanly in 3D space BEFORE native NVIDIA DLAA
	if (!isSky) {
		if ((flags & 1u) != 0u && aoStrength > 0.001) {
			float aoVal = aoTex.SampleLevel(smpLinear, uv, 0).r;
			float occ = saturate(1.0 - (1.0 - aoVal) * aoStrength);
			// Colored ambient occlusion tint matching post_ps
			float3 aoTint = lerp(float3(occ * occ * 0.85, occ * 0.92, occ), float3(occ, occ, occ), 0.75);
			col *= aoTint;
		}
		if ((flags & 4u) != 0u && giStrength > 0.001) {
			float3 gi = ssgiTex.SampleLevel(smpLinear, uv, 0).rgb;
			float3 lin = ToLinearSrgb(col);
			lin += lin * gi * (giStrength * 1.15) + gi * (giStrength * 0.14);
			col = FromLinearSrgb(lin);
		}
		if ((flags & 2u) != 0u) {
			float4 ssr = ssrTex.SampleLevel(smpLinear, uv, 0);
			col = lerp(col, ssr.rgb, saturate(ssr.a));
		}
	}

	// Exact pixel-space Motion Vectors matching NVIDIA DLSS Section 3.6.1.1:
	// MV = prevPixel - currPixel = (prevUV - currUV) * renderSize
	float2 mv = float2(0.0, 0.0);
	if ((flags & 8u) != 0u) {
		float  zSample = min(rawZ, 0.99995);
		float4 clipPos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, zSample, 1.0);
		float4 prevClip = mul(clipPos, currToPrevClip);
		if (prevClip.w > 1e-4) {
			float2 prevNdc = prevClip.xy / prevClip.w;
			float2 prevUv  = float2(prevNdc.x * 0.5 + 0.5, 0.5 - prevNdc.y * 0.5);
			mv = (prevUv - uv) * renderSize;
			if (any(isnan(mv)) || any(isinf(mv))) mv = float2(0.0, 0.0);
		}
	}

	o.color  = float4(saturate(col), 1.0);
	o.motion = mv;
	o.depth  = rawZ;
	return o;
}
