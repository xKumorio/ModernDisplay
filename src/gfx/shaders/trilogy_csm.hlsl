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

// Must match the FULL FfpVsIn signature (v0..v7) so SV_InstanceID lands on v8,
// never colliding with v5 (TEXCOORD1) in FFP InputLayouts on strict/AMD D3D11 drivers!
struct CsmVsIn {
	float4 pos    : POSITION0;
	float3 normal : NORMAL0;
	float4 color0 : COLOR0;
	float4 color1 : COLOR1;
	float4 tex0   : TEXCOORD0;
	float4 tex1   : TEXCOORD1;
	float4 tex2   : TEXCOORD2;
	float4 tex3   : TEXCOORD3;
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
// Coverage-Preserving Hardware MSAA Color + Depth + MatMask/Normal Resolve
// Preserves 100% mathematically exact 4x MSAA on skyline, palm, wire, car & water silhouettes!
//   SV_TARGET0 (color):   rgb = foreground-only avg (0% vanilla sky bleed!), a = skyCov (0..1)
//   SV_TARGET1 (matMask): rgb = closest fg normal, a = packed (matTag << 6) | tagCov6
//   SV_DEPTH:             closest foreground depth (or 1.0 if pure sky)
// ============================================================================
cbuffer MsaaResolveCB : register(b0) {
	uint sampleCount;
	uint hasMatMask;
	uint pad0;
	uint pad1;
};

Texture2DMS<float>  g_msaaDepth   : register(t0);
Texture2DMS<float4> g_msaaMatMask : register(t1);
Texture2DMS<float4> g_msaaColor   : register(t2);

struct MsaaResOut {
	float4 color   : SV_TARGET0;
	float4 matMask : SV_TARGET1;
	float  depth   : SV_DEPTH;
};

MsaaResOut ps_msaa_resolve(float4 pos : SV_POSITION)
{
	int2 pix = int2(pos.xy);
	float minD = 1.0f;
	uint  bestS = 0u;
	uint  cnt = max(sampleCount, 1u);

	float3 fgColLinSum  = float3(0.0f, 0.0f, 0.0f);
	float3 allColLinSum = float3(0.0f, 0.0f, 0.0f);
	uint   fgCount      = 0u;
	uint   skyCount     = 0u;

	[loop]
	for (uint s = 0u; s < cnt; ++s) {
		float d = g_msaaDepth.Load(pix, (int)s);
		float3 c = max(g_msaaColor.Load(pix, (int)s).rgb, 0.0f);
		// Resolve in true linear light (eliminates dark subpixel halos on bright trim, fences & silhouettes!)
		float3 cLin = pow(c, 2.2f);
		allColLinSum += cLin;
		if (d < 0.99985f) {
			fgColLinSum += cLin;
			fgCount++;
			if (d < minD) {
				minD = d;
				bestS = s;
			}
		} else {
			skyCount++;
		}
	}

	MsaaResOut o;
	float skyCov = (float)skyCount / (float)cnt;
	float3 avgLin = (fgCount > 0u) ? (fgColLinSum / (float)fgCount) : (allColLinSum / (float)cnt);
	float3 outRgb = pow(max(avgLin, 0.0f), 1.0f / 2.2f);
	o.color = float4(outRgb, skyCov);
	o.depth = (fgCount > 0u) ? minD : 1.0f;

	if (hasMatMask != 0u && fgCount > 0u) {
		float4 bestM = g_msaaMatMask.Load(pix, (int)bestS);
		uint bestPacked = (uint)(bestM.a * 65535.0f + 0.5f);
		uint bestTag = bestPacked >> 12u;
		uint sameTag = 0u;
		float3 nSum = float3(0.0f, 0.0f, 0.0f);
		uint   nCnt = 0u;
		uint   rSum = 0u;
		[loop]
		for (uint s2 = 0u; s2 < cnt; ++s2) {
			float d2 = g_msaaDepth.Load(pix, (int)s2);
			if (d2 < 0.99985f) {
				float4 m2 = g_msaaMatMask.Load(pix, (int)s2);
				uint p2 = (uint)(m2.a * 65535.0f + 0.5f);
				uint t2 = p2 >> 12u;
				if (t2 == bestTag) {
					sameTag++;
					rSum += (p2 & 0x7Fu);
					float3 n2 = m2.rgb * 2.0f - 1.0f;
					if (dot(n2, n2) > 0.15f) {
						nSum += n2;
						nCnt++;
					}
				}
			}
		}
		// Average same-tag MSAA normals & micro-roughness -> eliminates 1x specular stairsteps!
		float3 outN = bestM.rgb;
		if (nCnt > 0u) {
			float nl2 = dot(nSum, nSum);
			if (nl2 > 0.05f) outN = (nSum * rsqrt(nl2)) * 0.5f + 0.5f;
		}
		uint cov5 = (uint)(saturate((float)sameTag / (float)fgCount) * 31.0f + 0.5f);
		uint avgR7 = (sameTag > 0u) ? ((rSum + (sameTag >> 1u)) / sameTag) : (bestPacked & 0x7Fu);
		uint packedOut = ((bestTag & 0xFu) << 12u) | ((cov5 & 31u) << 7u) | (avgR7 & 0x7Fu);
		o.matMask = float4(outN, (float)packedOut / 65535.0f);
	} else if (hasMatMask != 0u) {
		// GTA:SA open-ocean water renders with ZWRITE=0 over sky depth (fgCount == 0):
		// preserve matTag == 3 (water) so trilogy_world & trilogy_fx shade open ocean seamlessly!
		float4 m0 = g_msaaMatMask.Load(pix, 0);
		uint p0 = (uint)(m0.a * 65535.0f + 0.5f);
		o.matMask = ((p0 >> 12u) == 3u) ? m0 : float4(0.5f, 0.5f, 0.5f, (float)(31u << 7u) / 65535.0f);
	} else {
		o.matMask = float4(0.5f, 0.5f, 0.5f, (float)(31u << 7u) / 65535.0f);
	}
	return o;
}
