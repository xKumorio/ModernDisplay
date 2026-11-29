// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Render-Thread True 3D Planar World Reflections (0% game CPU, hardware SV_ClipDistance0)
// Renders the entire captured 3D world mirrored across the road plane Z = groundZ so puddles
// keep crisp, true-perspective reflections of buildings, windows, signs, lamps, trees, cars,
// and peds at ANY camera pitch angle (0..89 deg) with zero screen-edge cutoffs or smearing.

struct PlanarVsIn {
	float4 pos      : POSITION0;
	float3 normal   : NORMAL0;
	float4 diffuse  : COLOR0;
	float4 specular : COLOR1;
	float4 tex0     : TEXCOORD0;
	float4 tex1     : TEXCOORD1;
	float4 tex2     : TEXCOORD2;
	float4 tex3     : TEXCOORD3;
};

struct PlanarVsOut {
	float4 pos      : SV_POSITION;
	float2 uv       : TEXCOORD0;
	float4 col      : COLOR0;
	float  fog      : TEXCOORD1;
	float  clipDist : SV_ClipDistance0;
};

// Matches universal FFP/transpiled D3D9 VS -> PS ABI for skinned peds
struct SkinVsToPs {
	float4 pos  : SV_POSITION;
	float4 col0 : COLOR0;
	float4 col1 : COLOR1;
	float4 tex0 : TEXCOORD0;
	float4 tex1 : TEXCOORD1;
	float4 tex2 : TEXCOORD2;
	float4 tex3 : TEXCOORD3;
	float4 tex4 : TEXCOORD4;
	float4 tex5 : TEXCOORD5;
	float4 tex6 : TEXCOORD6;
	float4 tex7 : TEXCOORD7;
	float  fog  : TEXCOORD8;
};

cbuffer PlanarFrameCB : register(b0) {
	row_major float4x4 mMirrorVP;   // M_mirror(groundZ) * sceneViewProj
	float4 planeParams;             // x = groundZ, y = clipBias, z = fogStart, w = invFogSpan
	float4 fogColor;                // rgb = horizon fog color, a = fogStrength
	float4 lightDirAmb;             // xyz = sunDirWorld, w = ambientBase
	float4 camPosW;                 // xyz = camera world pos, w = 0
};

cbuffer PlanarDrawCB : register(b1) {
	uint4  drawInfo;                // x = baseWorldIdx, y = asuint(alphaRef), z = flags, w = 0
	float4 matDiff;                 // rgb = diffuse/vehicle tint
	float4 matEmis;                 // rgb = material emissive (ONLY when kPlanarEmisMat set)
	float4 matAmb;                  // rgb = matAmbient * globalAmbient
};

struct WorldEntry {
	row_major float4x4 mWorld;
};

StructuredBuffer<WorldEntry> g_worlds : register(t0);

static const uint kPlanarHasTex     = 1u << 0;
static const uint kPlanarCutout     = 1u << 1;
static const uint kPlanarHasDiffuse = 1u << 2;
static const uint kPlanarIsLit      = 1u << 3;
static const uint kPlanarHasNormal  = 1u << 4;
static const uint kPlanarDiffVert   = 1u << 5;
static const uint kPlanarEmisVert   = 1u << 6;
static const uint kPlanarEmisMat    = 1u << 7;
static const uint kPlanarAmbVert    = 1u << 8;

PlanarVsOut vs_planar_inst(PlanarVsIn inp, uint instId : SV_InstanceID)
{
	PlanarVsOut o;
	row_major float4x4 mWorld = g_worlds[drawInfo.x + instId].mWorld;
	float4 posW = mul(float4(inp.pos.xyz, 1.0f), mWorld);
	o.pos = mul(posW, mMirrorVP);
	o.uv  = inp.tex0.xy;

	// Hardware clip plane: discard road surface itself and anything underneath it
	o.clipDist = posW.z - (planeParams.x + planeParams.y);

	uint f = drawInfo.z;
	float3 vCol = ((f & kPlanarHasDiffuse) != 0u) ? inp.diffuse.rgb : float3(1.0f, 1.0f, 1.0f);
	if ((f & kPlanarIsLit) != 0u) {
		float3 baseDiff = ((f & kPlanarDiffVert) != 0u) ? vCol : matDiff.rgb;
		float3 baseEmis = ((f & kPlanarEmisVert) != 0u) ? vCol
		                : (((f & kPlanarEmisMat) != 0u) ? matEmis.rgb : float3(0.0f, 0.0f, 0.0f));
		float3 baseAmb  = ((f & kPlanarAmbVert)  != 0u) ? (vCol * lightDirAmb.w) : matAmb.rgb;
		float3 nw = float3(0.0f, 0.0f, 1.0f);
		if ((f & kPlanarHasNormal) != 0u) {
			float3 tn = mul(inp.normal, (float3x3)mWorld);
			float l2 = dot(tn, tn);
			if (l2 > 1e-8f) nw = tn * rsqrt(l2);
		}
		float sunFactor = saturate(dot(nw, lightDirAmb.xyz)) * 0.70f + (nw.z * 0.5f + 0.5f) * 0.30f;
		o.col = float4(saturate(baseEmis + baseAmb + baseDiff * (sunFactor * lightDirAmb.w)), 1.0f);
	} else {
		o.col = float4(vCol, 1.0f);
	}

	float dist = length(posW.xyz - camPosW.xyz);
	o.fog = saturate((dist - planeParams.z) * planeParams.w);
	return o;
}

Texture2D    g_tex0 : register(t0);
SamplerState g_smp0 : register(s0);

float4 ps_planar(PlanarVsOut inp) : SV_TARGET
{
	uint f = drawInfo.z;
	float4 tex = ((f & kPlanarHasTex) != 0u) ? g_tex0.Sample(g_smp0, inp.uv) : float4(1.0f, 1.0f, 1.0f, 1.0f);
	if ((f & kPlanarCutout) != 0u) {
		float refVal = max(asfloat(drawInfo.y), 0.12f);
		if (tex.a < refVal) discard;
	}
	float3 rgb = tex.rgb * inp.col.rgb;
	rgb = lerp(rgb, fogColor.rgb, inp.fog * fogColor.a);
	return float4(rgb, 1.0f);
}

float4 ps_planar_skin(SkinVsToPs inp) : SV_TARGET
{
	uint f = drawInfo.z;
	float4 tex = ((f & kPlanarHasTex) != 0u) ? g_tex0.Sample(g_smp0, inp.tex0.xy) : float4(1.0f, 1.0f, 1.0f, 1.0f);
	if ((f & kPlanarCutout) != 0u) {
		float refVal = max(asfloat(drawInfo.y), 0.12f);
		if (tex.a < refVal) discard;
	}
	float3 rgb = tex.rgb * inp.col0.rgb;
	return float4(rgb, 1.0f);
}
