// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Render-Thread Cascaded Shadow Maps (CSM): Depth-Only + Alpha-Test Cutout Shaders (0% game CPU)

struct CsmVsIn {
	float4 pos      : POSITION0;
	float3 normal   : NORMAL0;
	float4 diffuse  : COLOR0;
	float4 specular : COLOR1;
	float4 tex0     : TEXCOORD0;
	float4 tex1     : TEXCOORD1;
	float4 tex2     : TEXCOORD2;
	float4 tex3     : TEXCOORD3;
};

struct CsmVsOut {
	float4 pos : SV_POSITION;
	float2 uv  : TEXCOORD0;
};

cbuffer CsmFrameCB : register(b0) {
	row_major float4x4 mLightVP;
};

cbuffer CsmDrawCB : register(b1) {
	uint4 csmDrawInfo; // x = baseWorldIdx, y = asuint(alphaRef), z = alphaFunc, w = flags
};

struct CsmWorldEntry {
	row_major float4x4 mWorld;
};

StructuredBuffer<CsmWorldEntry> g_csmWorlds : register(t0);

CsmVsOut vs_csm_inst(CsmVsIn inp, uint instId : SV_InstanceID)
{
	CsmVsOut o;
	row_major float4x4 mWorld = g_csmWorlds[csmDrawInfo.x + instId].mWorld;
	float4 posW = mul(float4(inp.pos.xyz, 1.0f), mWorld);
	o.pos = mul(posW, mLightVP);
	o.uv  = inp.tex0.xy;
	return o;
}

Texture2D    g_tex0 : register(t0);
SamplerState g_smp0 : register(s0);

void ps_csm_cutout(CsmVsOut inp)
{
	float a = g_tex0.Sample(g_smp0, inp.uv).a;
	float refVal = max(asfloat(csmDrawInfo.y), 0.35f);
	if (a < refVal) discard;
}
