// ModernDisplay (Trilogy Branch) — 3-Cascade Sun/Moon Shadow Map Shader (Instanced + Cutout)

cbuffer CsmFrameCB : register(b0) {
	row_major float4x4 mLightVP;
};

cbuffer CsmDrawCB : register(b1) {
	uint4 csmDrawInfo; // x = baseWorld, y = asuint(alphaRef), z = isCutout, w = 0
};

struct CsmWorldMat {
	row_major float4x4 m;
};

StructuredBuffer<CsmWorldMat> g_csmWorlds : register(t0);

// Must match FfpVsIn prefix (v0..v4) because RenderCsmShadowMaps binds FFP InputLayouts!
struct CsmVsIn {
	float4 pos    : POSITION0;
	float3 normal : NORMAL0;
	float4 color0 : COLOR0;
	float4 color1 : COLOR1;
	float4 tex0   : TEXCOORD0;
};

struct CsmVsOut {
	float4 pos : SV_POSITION;
	float2 uv  : TEXCOORD0;
};

CsmVsOut vs_csm_inst(CsmVsIn inp, uint instId : SV_InstanceID)
{
	row_major float4x4 mWorld = g_csmWorlds[csmDrawInfo.x + instId].m;
	float4 posW = mul(float4(inp.pos.xyz, 1.0f), mWorld);
	CsmVsOut o;
	o.pos = mul(posW, mLightVP);
	o.uv  = inp.tex0.xy;
	return o;
}

Texture2D    g_cutTex : register(t0);
SamplerState g_cutSmp : register(s0);

void ps_csm_cutout(CsmVsOut inp)
{
	float a = g_cutTex.Sample(g_cutSmp, inp.uv).a;
	float refVal = max(asfloat(csmDrawInfo.y), 0.25f);
	clip(a - refVal);
}

// ============================================================================
// Closest-Foreground-Sample Hardware MSAA Depth + MatMask/Normal Resolve
// ============================================================================
cbuffer MsaaResolveCB : register(b0) {
	uint sampleCount;
	uint hasMatMask;
	uint pad0;
	uint pad1;
};

Texture2DMS<float>  g_msaaDepth   : register(t0);
Texture2DMS<float4> g_msaaMatMask : register(t1);

struct MsaaResOut {
	float4 matMask : SV_TARGET0;
	float  depth   : SV_DEPTH;
};

MsaaResOut ps_msaa_resolve(float4 pos : SV_POSITION)
{
	int2 pix = int2(pos.xy);
	float minD = 1.0f;
	uint  bestS = 0u;
	uint  cnt = max(sampleCount, 1u);
	[loop]
	for (uint s = 0u; s < cnt; ++s) {
		float d = g_msaaDepth.Load(pix, (int)s);
		if (d < minD) {
			minD = d;
			bestS = s;
		}
	}
	MsaaResOut o;
	o.depth   = minD;
	o.matMask = (hasMatMask != 0u) ? g_msaaMatMask.Load(pix, (int)bestS) : float4(0.5f, 0.5f, 0.5f, 0.0f);
	return o;
}
