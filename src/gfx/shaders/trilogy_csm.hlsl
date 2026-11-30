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

struct CsmVsIn {
	float4 pos  : POSITION0;
	float4 tex0 : TEXCOORD0;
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
