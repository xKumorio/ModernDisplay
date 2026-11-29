// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// 360-degree Upper-Hemisphere Temporal World Environment Probe (512x256, ~0.03ms GPU, 0% game CPU).
// Continuously captures real post-lit world geometry (buildings, lit windows, neon signs, streetlamps,
// trees, skyline) into a 360-degree panoramic hemisphere map so wet road puddles keep vivid,
// coherent reflections of surrounding architecture even when the camera pitches straight down (35..89 deg)
// and those buildings leave the main camera's frustum.

cbuffer EnvProbeParams : register(b0)
{
	row_major float4x4 viewProj;
	row_major float4x4 invViewProj;
	float3 camPosW;
	float  nearZ;
	float  farZ;
	float  groundZ;
	float  moveDecay;   // exp(-moveDist * 0.014) to smoothly retire old city blocks when driving
	uint   hasHistory;
};

Texture2D<float4> prevEnv    : register(t0);
Texture2D<float4> worldColor : register(t1);
Texture2D<float>  linDepth   : register(t2);
Texture2D<float>  rawDepth   : register(t3);

SamplerState smpPoint  : register(s0);
SamplerState smpLinear : register(s1);

static const float kEnvPi = 3.14159265359;

float3 ReconstructWorldPos(float2 uv, float depth)
{
	float2 ndc = uv * float2(2.0, -2.0) + float2(-1.0, 1.0);
	float4 w = mul(float4(ndc, depth, 1.0), invViewProj);
	return w.xyz * rcp(max(w.w, 1e-6));
}

float4 ps_env_probe(float4 position : SV_POSITION, float2 uv : TEXCOORD0) : SV_TARGET
{
	float4 prev = (hasHistory != 0u) ? prevEnv.SampleLevel(smpPoint, uv, 0) : float4(0.0, 0.0, 0.0, 0.0);
	prev.a *= moveDecay;

	// Map panoramic UV -> world upper-hemisphere direction:
	// u in [0, 1] -> azimuth phi in [-PI, +PI]
	// v in [0, 1] -> elevation in [-0.04, +1.54] rad (-2.3 deg to +88.2 deg)
	float phi  = (uv.x - 0.5) * (2.0 * kEnvPi);
	float elev = lerp(-0.04, 1.54, uv.y);
	float cosE = cos(elev);
	float3 dir = float3(cosE * cos(phi), cosE * sin(phi), sin(elev));

	// Project world direction directly into current camera screen space
	float4 clip = mul(float4(dir, 0.0), viewProj);
	if (clip.w <= 1e-4)
		return prev;

	float2 scrUV = clip.xy * rcp(clip.w) * float2(0.5, -0.5) + 0.5;
	float border = saturate(min(min(scrUV.x, 1.0 - scrUV.x), min(scrUV.y, 1.0 - scrUV.y)) * 14.0);
	if (border <= 0.001)
		return prev;

	float lz = linDepth.SampleLevel(smpPoint, scrUV, 1);
	if (lz >= farZ * 0.72) {
		// Open sky in this direction: smoothly retire stale geometry so procedural BC5 clouds take over.
		float skyBlend = (hasHistory != 0u) ? (0.14 * border) : 1.0;
		prev.a = lerp(prev.a, 0.0, skyBlend);
		return prev;
	}

	// Reject close foreground (player's own body/vehicle hood) so it never stamps into the far city dome
	if (lz < 3.5)
		return prev;

	float rz = rawDepth.SampleLevel(smpPoint, scrUV, 0);
	float3 hitW = ReconstructWorldPos(scrUV, rz);

	// Only capture structures/lights/trees cleanly above the road plane (never capture puddles/asphalt)
	if (hitW.z < groundZ + 0.35)
		return prev;

	// 4-tap box prefilter on the lit scene for clean, flicker-free reflection dome texels
	float2 tapOff = float2(1.0 / 640.0, 1.0 / 360.0);
	float3 c0 = worldColor.SampleLevel(smpLinear, scrUV + float2(-tapOff.x, -tapOff.y), 0).rgb;
	float3 c1 = worldColor.SampleLevel(smpLinear, scrUV + float2( tapOff.x, -tapOff.y), 0).rgb;
	float3 c2 = worldColor.SampleLevel(smpLinear, scrUV + float2(-tapOff.x,  tapOff.y), 0).rgb;
	float3 c3 = worldColor.SampleLevel(smpLinear, scrUV + float2( tapOff.x,  tapOff.y), 0).rgb;
	float3 col = (c0 + c1 + c2 + c3) * 0.25;

	float blend = (hasHistory == 0u) ? 1.0 : ((prev.a < 0.08) ? (0.68 * border) : (0.18 * border));
	float3 outRgb = (prev.a < 0.04) ? col : lerp(prev.rgb, col, blend);
	float  outA   = lerp(prev.a, 1.0, blend);
	return float4(outRgb, saturate(outA));
}
