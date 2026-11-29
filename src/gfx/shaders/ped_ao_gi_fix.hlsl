// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Eliminates flat per-triangle depth-normal faceting from XeGTAO and SSGI on low-poly skinned peds
// using the material G-buffer mask (matCode > 0.38 == skinned ped). World, buildings, interiors,
// props, vehicles, and ped-to-floor contact shadows remain 100% bit-identical passthrough.

Texture2D<float4> srcTex     : register(t0);
Texture2D<float4> matMaskTex : register(t1);

SamplerState smpPoint  : register(s0);
SamplerState smpLinear : register(s1);

float4 ps_ao_ped_filter(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
	// 5-tap footprint check so half-res AO (ao=1) and MSAA silhouette edges never bleed faceted ped AO
	float m0 = matMaskTex.SampleLevel(smpPoint, uv, 0).a;
	float m1 = matMaskTex.SampleLevel(smpPoint, uv + float2( 0.0008,  0.0014), 0).a;
	float m2 = matMaskTex.SampleLevel(smpPoint, uv + float2(-0.0008,  0.0014), 0).a;
	float m3 = matMaskTex.SampleLevel(smpPoint, uv + float2( 0.0008, -0.0014), 0).a;
	float m4 = matMaskTex.SampleLevel(smpPoint, uv + float2(-0.0008, -0.0014), 0).a;
	float matCode = max(m0, max(max(m1, m2), max(m3, m4)));
	if (matCode <= 0.38)
		return srcTex.SampleLevel(smpPoint, uv, 0);

	// Low-poly 2004 skinned peds lack smooth G-buffer normals; depth-reconstructed XeGTAO
	// produces dark/bright flat polygon facets across torsos and arms. Keep GTA's smooth
	// per-vertex shading + CSM cast shadows on peds while keeping full ped-to-floor AO.
	return float4(1.0, 1.0, 1.0, 1.0);
}

float4 ps_ssgi_ped_filter(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
	// Check center + 4 half-res footprint corners so bilinear SSGI upsampling never bleeds
	// faceted ped-edge texels onto character silhouettes.
	float m0 = matMaskTex.SampleLevel(smpPoint, uv, 0).a;
	float m1 = matMaskTex.SampleLevel(smpPoint, uv + float2( 0.0010,  0.0018), 0).a;
	float m2 = matMaskTex.SampleLevel(smpPoint, uv + float2(-0.0010,  0.0018), 0).a;
	float m3 = matMaskTex.SampleLevel(smpPoint, uv + float2( 0.0010, -0.0018), 0).a;
	float m4 = matMaskTex.SampleLevel(smpPoint, uv + float2(-0.0010, -0.0018), 0).a;
	float matCode = max(m0, max(max(m1, m2), max(m3, m4)));

	if (matCode <= 0.38)
		return srcTex.SampleLevel(smpPoint, uv, 0);

	// Replace normal-faceted per-triangle SSGI on skinned peds with a smooth isotropic
	// ambient room-bounce average from the surrounding area (zero triangle seams).
	static const float2 kRing[8] = {
		float2( 0.028,  0.000), float2(-0.028,  0.000),
		float2( 0.000,  0.048), float2( 0.000, -0.048),
		float2( 0.020,  0.034), float2(-0.020,  0.034),
		float2( 0.020, -0.034), float2(-0.020, -0.034)
	};
	float3 sum = float3(0.0, 0.0, 0.0);
	[unroll]
	for (int i = 0; i < 8; ++i) {
		sum += srcTex.SampleLevel(smpLinear, saturate(uv + kRing[i]), 0).rgb;
	}
	return float4(sum * (0.28 / 8.0), 1.0);
}
