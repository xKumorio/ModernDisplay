// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Native D3D11 Fixed-Function Pipeline + Utility Shaders (3D FFP, 2D RHW, Multi-Stage TSS, Blit, Clear)

struct FfpVsIn {
	float4 pos      : POSITION0;
	float3 normal   : NORMAL0;
	float4 diffuse  : COLOR0;
	float4 specular : COLOR1;
	float4 tex0     : TEXCOORD0;
	float4 tex1     : TEXCOORD1;
	float4 tex2     : TEXCOORD2;
	float4 tex3     : TEXCOORD3;
};

// Universal VS -> PS ABI shared between FFP shaders and transpiled D3D9 SM1/2/3 shaders.
struct VsToPs {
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

struct GpuLight {
	float4 posType;   // xyz = world position, w = type (1=POINT, 2=SPOT, 3=DIRECTIONAL)
	float4 dirRange;  // xyz = world direction (normalized), w = range
	float4 diffuse;
	float4 ambient;
	float4 specular;
	float4 attenSpot; // x=a0, y=a1, z=a2, w=cos(Phi/2)
	float4 spotExtra; // x=cos(Theta/2), y=falloff, z=0, w=0
};

// Split FFP VS constant buffers for D3D11.1 CB1 ring efficiency:
// - b0 (FfpVsFrameCB): View/Proj/Viewport/Fog/Lights — changes ~1-4x/frame
// - b1 (FfpVsDrawCB):  World/WVP/InvT/Material/Flags — exact 256 bytes (16 float4s)
// - b2 (FfpVsTexCB):   mTex[4] — exact 256 bytes, only bound when texture transforms are active
cbuffer FfpVsFrameCB : register(b0) {
	row_major float4x4 mView;
	row_major float4x4 mProj;
	float4 viewport;      // x=vpX, y=vpY, z=1/vpW, w=1/vpH
	float4 globalAmbient;
	float4 fogParams;     // x=start, y=end, z=density, w=1/(end-start)
	float4 camPosWorld;   // xyz = camera world pos
	GpuLight lights[8];
};

cbuffer FfpVsDrawCB : register(b1) {
	row_major float4x4 mWorld;
	row_major float4x4 mWV;
	float4 mWorldInvT0;   // row 0 xyz
	float4 mWorldInvT1;   // row 1 xyz
	float4 mWorldInvT2;   // row 2 xyz
	float4 matDiffuse;
	float4 matAmbient;
	float4 matSpecular;   // w = power
	float4 matEmissive;
	uint4  flags;         // x=attr/state bits, y=matSrc+fogMode+lightCnt, z=tci, w=ttf
};

cbuffer FfpVsTexCB : register(b2) {
	row_major float4x4 mTex[4];
};

struct FfpInstanceData {
	row_major float4x4 mWorld;
	row_major float4x4 mWV;
	float4 mWorldInvT0;
	float4 mWorldInvT1;
	float4 mWorldInvT2;
};

StructuredBuffer<FfpInstanceData> g_instances : register(t0);

static const uint kAttrNormal      = 1u << 0;
static const uint kAttrDiffuse     = 1u << 1;
static const uint kAttrSpecular    = 1u << 2;
static const uint kAttrTex0        = 1u << 3;
static const uint kAttrTex1        = 1u << 4;
static const uint kAttrTex2        = 1u << 5;
static const uint kAttrTex3        = 1u << 6;
static const uint kStateLighting   = 1u << 7;
static const uint kStateColorVert  = 1u << 8;
static const uint kStateSpecEnable = 1u << 9;
static const uint kStateNormNorm   = 1u << 10;
static const uint kStateLocalView  = 1u << 11;
static const uint kStateFogEnable  = 1u << 12;
static const uint kStateRangeFog   = 1u << 13;
static const uint kStateWindSway   = 1u << 14;

float4 SelectMatColor(uint src, float4 matCol, float4 vDiff, float4 vSpec, uint f)
{
	if ((f & kStateColorVert) == 0u || src == 0u) return matCol;
	if (src == 1u) return (f & kAttrDiffuse) ? vDiff : matCol;
	if (src == 2u) return (f & kAttrSpecular) ? vSpec : matCol;
	return matCol;
}

float4 EvalTexStageCoord(uint stage, FfpVsIn inp, float3 posV, float3 normV)
{
	uint tciByte = (flags.z >> (stage * 8u)) & 0xFFu;
	uint ttfByte = (flags.w >> (stage * 8u)) & 0xFFu;
	uint srcIdx  = tciByte & 7u;
	uint genMode = (tciByte >> 4u) & 7u;
	uint ttfCnt  = ttfByte & 7u;

	float4 tc = float4(0.0f, 0.0f, 0.0f, 1.0f);
	bool is2dPassthru = false;
	if (genMode == 0u) {
		is2dPassthru = true;
		if (srcIdx == 0u)      tc = (flags.x & kAttrTex0) ? inp.tex0 : float4(0, 0, 0, 1);
		else if (srcIdx == 1u) tc = (flags.x & kAttrTex1) ? inp.tex1 : float4(0, 0, 0, 1);
		else if (srcIdx == 2u) tc = (flags.x & kAttrTex2) ? inp.tex2 : float4(0, 0, 0, 1);
		else                   tc = (flags.x & kAttrTex3) ? inp.tex3 : float4(0, 0, 0, 1);
	} else if (genMode == 1u) {
		// D3DTSS_TCI_CAMERASPACENORMAL
		tc = float4(normV, 1.0f);
	} else if (genMode == 2u) {
		// D3DTSS_TCI_CAMERASPACEPOSITION
		tc = float4(posV, 1.0f);
	} else if (genMode == 3u) {
		// D3DTSS_TCI_CAMERASPACEREFLECTIONVECTOR
		float3 vDir = normalize(posV + float3(0.0f, 0.0f, 1e-6f));
		float3 refl = reflect(vDir, normV);
		tc = float4(refl, 1.0f);
	} else if (genMode == 4u) {
		// D3DTSS_TCI_SPHEREMAP (LH view space)
		float3 vDir = normalize(posV + float3(0.0f, 0.0f, 1e-6f));
		float3 refl = reflect(vDir, normV);
		float3 s = float3(refl.x, refl.y, refl.z - 1.0f);
		float m = 2.0f * max(length(s), 1e-5f);
		tc = float4(refl.x / m + 0.5f, -refl.y / m + 0.5f, 0.0f, 1.0f);
		is2dPassthru = true;
	}

	if (ttfCnt > 0u) {
		// Per D3D9 spec, 2D input coords pad to (u, v, 1, 0) so row-2 translates without adding row-4.
		float4 src = is2dPassthru ? float4(tc.x, tc.y, 1.0f, 0.0f) : float4(tc.xyz, 1.0f);
		tc = mul(src, mTex[stage]);
	}
	return tc;
}

VsToPs EvalFfp3d(FfpVsIn inp, row_major float4x4 worldM, row_major float4x4 wvM,
                 float3 invT0, float3 invT1, float3 invT2)
{
	VsToPs o;
	float4 posLocal = float4(inp.pos.xyz, 1.0f);
	if (flags.x & kStateWindSway) {
		float hFactor = smoothstep(0.45f, 5.2f, posLocal.z);
		hFactor *= hFactor;
		float wAmp = globalAmbient.w;
		if (hFactor > 1e-4f && wAmp > 1e-4f) {
			float tW = camPosWorld.w;
			float phase = worldM._41 * 0.13f + worldM._42 * 0.17f;
			float gust = 0.72f + 0.28f * sin(tW * 0.45f + phase * 0.35f);
			float swayX = (sin(tW * 1.45f + phase + posLocal.z * 0.28f) +
			               0.38f * sin(tW * 3.10f + phase * 1.9f + posLocal.x * 0.55f)) * (0.11f * wAmp * gust * hFactor);
			float swayY = (cos(tW * 1.22f + phase * 1.3f + posLocal.z * 0.24f) +
			               0.32f * cos(tW * 2.85f + phase * 2.1f + posLocal.y * 0.55f)) * (0.085f * wAmp * gust * hFactor);
			posLocal.x += swayX;
			posLocal.y += swayY;
		}
	}
	float4 posW4 = mul(posLocal, worldM);
	// Transform to camera-relative view space via double-precision CPU World*View first,
	// then project with mProj. Pre-multiplying World*(View*Proj) in float32 causes 2-6mm
	// catastrophic depth cancellation at large GTA:SA world coordinates (~2000m from origin),
	// producing severe Z-fighting on wall-mounted maps, screens, and graffiti decals.
	float4 posV4 = mul(posLocal, wvM);
	o.pos = mul(posV4, mProj);
	// Direct3D 9 -> Direct3D 11 half-pixel center adjustment (+0.5px X, +0.5px Y in screen space).
	// Critical for ID3DXSprite / ID3DXFont (SA-MP chat, nametags, dialogs) which bake D3D9's -0.5px
	// offset into D3DTS_PROJECTION; without this, 1:1 bitmap text samples halfway between texels!
	o.pos.x += viewport.z * o.pos.w;
	o.pos.y -= viewport.w * o.pos.w;

	float3 posW = posW4.xyz;
	float3 posV = posV4.xyz;

	float3 normW = float3(0.0f, 0.0f, 0.0f);
	float3 normV = float3(0.0f, 0.0f, 0.0f);
	float3 smoothN = float3(0.0f, 0.0f, 0.0f);
	if (flags.x & kAttrNormal) {
		float3 nw = inp.normal.x * invT0 + inp.normal.y * invT1 + inp.normal.z * invT2;
		float nl2 = dot(nw, nw);
		if (nl2 > 1e-10f) {
			float3 nwUnit = nw * rsqrt(nl2);
			smoothN = nwUnit;
			normW = (flags.x & kStateNormNorm) ? nwUnit : nw;
		}
		float3 nv = mul(normW, (float3x3)mView);
		float nvl2 = dot(nv, nv);
		if (nvl2 > 1e-10f)
			normV = (flags.x & kStateNormNorm) ? (nv * rsqrt(nvl2)) : nv;
	}

	float4 vDiff = (flags.x & kAttrDiffuse)  ? inp.diffuse  : float4(1.0f, 1.0f, 1.0f, 1.0f);
	float4 vSpec = (flags.x & kAttrSpecular) ? inp.specular : float4(0.0f, 0.0f, 0.0f, 0.0f);

	if (flags.x & kStateLighting) {
		uint diffSrc = (flags.y >> 0u) & 3u;
		uint ambSrc  = (flags.y >> 2u) & 3u;
		uint specSrc = (flags.y >> 4u) & 3u;
		uint emisSrc = (flags.y >> 6u) & 3u;
		uint lightCnt = (flags.y >> 10u) & 15u;

		float4 mDiff = SelectMatColor(diffSrc, matDiffuse,  vDiff, vSpec, flags.x);
		float4 mAmb  = SelectMatColor(ambSrc,  matAmbient,  vDiff, vSpec, flags.x);
		float4 mSpec = SelectMatColor(specSrc, matSpecular, vDiff, vSpec, flags.x);
		float4 mEmis = SelectMatColor(emisSrc, matEmissive, vDiff, vSpec, flags.x);

		float3 accDiff = mEmis.rgb + mAmb.rgb * globalAmbient.rgb;
		float3 accSpec = float3(0.0f, 0.0f, 0.0f);
		bool doSpec = (flags.x & kStateSpecEnable) != 0u && matSpecular.w > 0.001f;
		float3 viewDirW = float3(0.0f, 0.0f, 1.0f);
		if (doSpec) {
			if (flags.x & kStateLocalView) {
				float3 toCam = camPosWorld.xyz - posW;
				float l2 = dot(toCam, toCam);
				viewDirW = (l2 > 1e-10f) ? (toCam * rsqrt(l2)) : float3(0.0f, 0.0f, 1.0f);
			} else {
				viewDirW = normalize(-float3(mView._13, mView._23, mView._33));
			}
		}

		[loop]
		for (uint i = 0u; i < lightCnt; ++i) {
			GpuLight lt = lights[i];
			float ltType = lt.posType.w;
			float3 L = float3(0.0f, 0.0f, 1.0f);
			float att = 1.0f;
			if (ltType > 2.5f) {
				// Directional
				L = -lt.dirRange.xyz;
			} else {
				float3 toL = lt.posType.xyz - posW;
				float d = length(toL);
				if (d >= lt.dirRange.w) continue;
				L = (d > 1e-5f) ? (toL / d) : float3(0.0f, 0.0f, 1.0f);
				float denom = lt.attenSpot.x + lt.attenSpot.y * d + lt.attenSpot.z * d * d;
				att = (denom > 1e-5f) ? rcp(denom) : 0.0f;
				if (ltType > 1.5f) {
					// Spot light cone
					float cosAlpha = dot(-L, lt.dirRange.xyz);
					float cosPhi = lt.attenSpot.w;
					float cosTheta = lt.spotExtra.x;
					if (cosAlpha <= cosPhi) continue;
					if (cosAlpha < cosTheta) {
						float t = saturate((cosAlpha - cosPhi) / max(cosTheta - cosPhi, 1e-5f));
						att *= pow(t, max(lt.spotExtra.y, 1e-3f));
					}
				}
			}

			accDiff += mAmb.rgb * lt.ambient.rgb * att;
			float ndotl = dot(normW, L);
			if (ndotl > 0.0f) {
				accDiff += mDiff.rgb * lt.diffuse.rgb * (ndotl * att);
				if (doSpec) {
					float3 H = normalize(L + viewDirW);
					float ndoth = max(dot(normW, H), 0.0f);
					if (ndoth > 0.0f)
						accSpec += mSpec.rgb * lt.specular.rgb * (pow(ndoth, matSpecular.w) * att);
				}
			}
		}

		o.col0 = float4(saturate(accDiff), saturate(mDiff.a));
		o.col1 = float4(saturate(accSpec), saturate(mSpec.a));
	} else {
		o.col0 = vDiff;
		o.col1 = vSpec;
	}

	o.tex0 = EvalTexStageCoord(0u, inp, posV, normV);
	o.tex1 = EvalTexStageCoord(1u, inp, posV, normV);
	o.tex2 = EvalTexStageCoord(2u, inp, posV, normV);
	o.tex3 = EvalTexStageCoord(3u, inp, posV, normV);
	o.tex4 = float4(posW - camPosWorld.xyz, 1.0f); // camera-relative world pos for derivative tangent frame (0 float32 cancellation!)
	o.tex5 = float4(0.0f, 0.0f, 0.0f, 1.0f);
	o.tex6 = float4(0.0f, 0.0f, 0.0f, 1.0f);
	o.tex7 = float4(smoothN, 1.0f);

	float fogFactor = 1.0f;
	if (flags.x & kStateFogEnable) {
		uint fogMode = (flags.y >> 8u) & 3u;
		float d = (flags.x & kStateRangeFog) ? length(posV) : posV.z;
		if (fogMode == 3u) {
			fogFactor = saturate((fogParams.y - d) * fogParams.w);
		} else if (fogMode == 1u) {
			fogFactor = saturate(exp(-fogParams.z * max(d, 0.0f)));
		} else if (fogMode == 2u) {
			float f = fogParams.z * max(d, 0.0f);
			fogFactor = saturate(exp(-f * f));
		} else if (flags.x & kAttrSpecular) {
			fogFactor = saturate(vSpec.a);
		}
	}
	o.fog = fogFactor;
	return o;
}

VsToPs vs_ffp_3d(FfpVsIn inp)
{
	return EvalFfp3d(inp, mWorld, mWV, mWorldInvT0.xyz, mWorldInvT1.xyz, mWorldInvT2.xyz);
}

VsToPs vs_ffp_3d_inst(FfpVsIn inp, uint instId : SV_InstanceID)
{
	uint baseInst = asuint(mWorldInvT0.w);
	FfpInstanceData inst = g_instances[baseInst + instId];
	return EvalFfp3d(inp, inst.mWorld, inst.mWV, inst.mWorldInvT0.xyz, inst.mWorldInvT1.xyz, inst.mWorldInvT2.xyz);
}

VsToPs vs_ffp_2d(FfpVsIn inp)
{
	VsToPs o;
	// D3D9 XYZRHW screen coordinates have pixel centers at (x + 0.5, y + 0.5).
	float nx = ((inp.pos.x + 0.5f - viewport.x) * viewport.z) * 2.0f - 1.0f;
	float ny = 1.0f - ((inp.pos.y + 0.5f - viewport.y) * viewport.w) * 2.0f;
	float nz = inp.pos.z;
	float invRhw = (inp.pos.w > 1e-6f) ? (1.0f / inp.pos.w) : 1.0f;
	o.pos  = float4(nx * invRhw, ny * invRhw, nz * invRhw, invRhw);
	o.col0 = (flags.x & kAttrDiffuse)  ? inp.diffuse  : float4(1.0f, 1.0f, 1.0f, 1.0f);
	o.col1 = (flags.x & kAttrSpecular) ? inp.specular : float4(0.0f, 0.0f, 0.0f, 0.0f);
	o.tex0 = EvalTexStageCoord(0u, inp, float3(0, 0, 0), float3(0, 0, 0));
	o.tex1 = EvalTexStageCoord(1u, inp, float3(0, 0, 0), float3(0, 0, 0));
	o.tex2 = EvalTexStageCoord(2u, inp, float3(0, 0, 0), float3(0, 0, 0));
	o.tex3 = EvalTexStageCoord(3u, inp, float3(0, 0, 0), float3(0, 0, 0));
	o.tex4 = float4(0.0f, 0.0f, 0.0f, 1.0f);
	o.tex5 = float4(0.0f, 0.0f, 0.0f, 1.0f);
	o.tex6 = float4(0.0f, 0.0f, 0.0f, 1.0f);
	o.tex7 = float4(0.0f, 0.0f, 0.0f, 1.0f);
	float fogFactor = 1.0f;
	if (flags.x & kStateFogEnable) {
		uint fogMode = (flags.y >> 8u) & 3u;
		if (fogMode == 3u) {
			fogFactor = saturate((fogParams.y - invRhw) * fogParams.w);
		} else if (fogMode == 1u) {
			fogFactor = saturate(exp(-fogParams.z * max(invRhw, 0.0f)));
		} else if (fogMode == 2u) {
			float f = fogParams.z * max(invRhw, 0.0f);
			fogFactor = saturate(exp(-f * f));
		} else if (flags.x & kAttrSpecular) {
			fogFactor = saturate(inp.specular.a);
		}
	}
	o.fog = fogFactor;
	return o;
}

// ============================================================================
// Fixed-Function Pixel Shader (4-Stage Texture Blending + Specular + Fog + AlphaTest)
// ============================================================================

Texture2D    g_tex0 : register(t0);
Texture2D    g_tex1 : register(t1);
Texture2D    g_tex2 : register(t2);
Texture2D    g_tex3 : register(t3);
Texture2D    g_tex4 : register(t4);
Texture2D    g_tex5 : register(t5);
Texture2D    g_tex6 : register(t6);
Texture2D    g_tex7 : register(t7);
Texture2D    g_tex8 : register(t8); // GPU auto-generated Tangent-Space Normal + Roughness + Cavity map!
SamplerState g_smp0 : register(s0);
SamplerState g_smp1 : register(s1);
SamplerState g_smp2 : register(s2);
SamplerState g_smp3 : register(s3);

struct Ffp2dBatchIn {
	float4 pos      : POSITION0;
	float3 normal   : NORMAL0;
	float4 diffuse  : COLOR0;
	float4 specular : COLOR1;
	float4 tex0     : TEXCOORD0;
	float4 tex1     : TEXCOORD1;
	float4 tex2     : TEXCOORD2;
	float4 tex3     : TEXCOORD3;
	uint   texSlot  : BLENDINDICES0;
};

VsToPs vs_ffp_2d_batch(Ffp2dBatchIn inp)
{
	FfpVsIn baseIn;
	baseIn.pos = inp.pos;
	baseIn.normal = inp.normal;
	baseIn.diffuse = inp.diffuse;
	baseIn.specular = inp.specular;
	baseIn.tex0 = inp.tex0;
	baseIn.tex1 = inp.tex1;
	baseIn.tex2 = inp.tex2;
	baseIn.tex3 = inp.tex3;
	VsToPs o = vs_ffp_2d(baseIn);
	o.tex7.x = (float)inp.texSlot + 0.5f;
	return o;
}

cbuffer FfpPsCB : register(b0) {
	float4 texFactor;
	float4 fogColor;
	float4 stageConst[4];
	uint4  psFlags;       // x = alphaFunc(0..8) | spec(bit8) | fog(bit9) | tableFogMode(bits10..11) | texBoundMask(bits16..19)
	                      // y = asuint(alphaRefFloat), z = activeStages(0..4), w = projMask
	uint4  stageOps[4];   // x=colorOp, y=cArg1|(cArg2<<8)|(cArg0<<16)|(resArg<<24), z=alphaOp, w=aArg1|(aArg2<<8)|(aArg0<<16)
	float4 psFogParams;   // x=start, y=end, z=density, w=1/(end-start)
};

float4 SampleStageTex(uint s, float4 tc, uint projMask)
{
	float2 uv = tc.xy;
	if (projMask & (1u << s)) {
		float denom = (projMask & (16u << s)) ? tc.w : tc.z;
		if (abs(denom) > 1e-6f) uv /= denom;
	}
	if (s == 0u) return g_tex0.Sample(g_smp0, uv);
	if (s == 1u) return g_tex1.Sample(g_smp1, uv);
	if (s == 2u) return g_tex2.Sample(g_smp2, uv);
	return g_tex3.Sample(g_smp3, uv);
}

float4 FetchArg(uint argDesc, float4 cur, float4 diff, float4 spec, float4 texCol, float4 tf, float4 stgConst, float4 tmpReg)
{
	uint sel = argDesc & 0x0Fu;
	float4 v = cur;
	if (sel == 0u)      v = diff;     // D3DTA_DIFFUSE
	else if (sel == 1u) v = cur;      // D3DTA_CURRENT
	else if (sel == 2u) v = texCol;   // D3DTA_TEXTURE
	else if (sel == 3u) v = tf;       // D3DTA_TFACTOR
	else if (sel == 4u) v = spec;     // D3DTA_SPECULAR
	else if (sel == 5u) v = tmpReg;   // D3DTA_TEMP
	else if (sel == 6u) v = stgConst; // D3DTA_CONSTANT

	if (argDesc & 0x10u) v = 1.0f - v; // D3DTA_COMPLEMENT
	if (argDesc & 0x20u) v = v.aaaa;   // D3DTA_ALPHAREPLICATE
	return v;
}

float3 EvalColorOp(uint op, float4 a1, float4 a2, float4 a0, float4 diff, float4 texCol, float4 tf, float4 cur)
{
	if (op == 2u)  return a1.rgb;                                              // SELECTARG1
	if (op == 3u)  return a2.rgb;                                              // SELECTARG2
	if (op == 4u)  return a1.rgb * a2.rgb;                                     // MODULATE
	if (op == 5u)  return saturate(a1.rgb * a2.rgb * 2.0f);                    // MODULATE2X
	if (op == 6u)  return saturate(a1.rgb * a2.rgb * 4.0f);                    // MODULATE4X
	if (op == 7u)  return saturate(a1.rgb + a2.rgb);                           // ADD
	if (op == 8u)  return saturate(a1.rgb + a2.rgb - 0.5f);                    // ADDSIGNED
	if (op == 9u)  return saturate((a1.rgb + a2.rgb - 0.5f) * 2.0f);           // ADDSIGNED2X
	if (op == 10u) return saturate(a1.rgb - a2.rgb);                           // SUBTRACT
	if (op == 11u) return saturate(a1.rgb + a2.rgb - a1.rgb * a2.rgb);         // ADDSMOOTH
	if (op == 12u) return lerp(a2.rgb, a1.rgb, diff.a);                        // BLENDDIFFUSEALPHA
	if (op == 13u) return lerp(a2.rgb, a1.rgb, texCol.a);                      // BLENDTEXTUREALPHA
	if (op == 14u) return lerp(a2.rgb, a1.rgb, tf.a);                          // BLENDFACTORALPHA
	if (op == 15u) return saturate(a1.rgb + a2.rgb * (1.0f - texCol.a));       // BLENDTEXTUREALPHAPM
	if (op == 16u) return lerp(a2.rgb, a1.rgb, cur.a);                         // BLENDCURRENTALPHA
	if (op == 18u) return saturate(a1.rgb + a1.a * a2.rgb);                    // MODULATEALPHA_ADDCOLOR
	if (op == 19u) return saturate(a1.rgb * a2.rgb + a1.a);                    // MODULATECOLOR_ADDALPHA
	if (op == 20u) return saturate((1.0f - a1.a) * a2.rgb + a1.rgb);           // MODULATEINVALPHA_ADDCOLOR
	if (op == 21u) return saturate((1.0f - a1.rgb) * a2.rgb + a1.a);           // MODULATEINVCOLOR_ADDALPHA
	if (op == 24u) {                                                           // DOTPRODUCT3
		float d = saturate(dot(a1.rgb * 2.0f - 1.0f, a2.rgb * 2.0f - 1.0f));
		return float3(d, d, d);
	}
	if (op == 25u) return saturate(a0.rgb + a1.rgb * a2.rgb);                  // MULTIPLYADD
	if (op == 26u) return lerp(a2.rgb, a1.rgb, a0.rgb);                        // LERP
	return a1.rgb;
}

float EvalAlphaOp(uint op, float a1, float a2, float a0, float diffA, float texA, float tfA, float curA)
{
	if (op == 2u)  return a1;
	if (op == 3u)  return a2;
	if (op == 4u)  return a1 * a2;
	if (op == 5u)  return saturate(a1 * a2 * 2.0f);
	if (op == 6u)  return saturate(a1 * a2 * 4.0f);
	if (op == 7u)  return saturate(a1 + a2);
	if (op == 8u)  return saturate(a1 + a2 - 0.5f);
	if (op == 9u)  return saturate((a1 + a2 - 0.5f) * 2.0f);
	if (op == 10u) return saturate(a1 - a2);
	if (op == 11u) return saturate(a1 + a2 - a1 * a2);
	if (op == 12u) return lerp(a2, a1, diffA);
	if (op == 13u) return lerp(a2, a1, texA);
	if (op == 14u) return lerp(a2, a1, tfA);
	if (op == 15u) return saturate(a1 + a2 * (1.0f - texA));
	if (op == 16u) return lerp(a2, a1, curA);
	if (op == 25u) return saturate(a0 + a1 * a2);
	if (op == 26u) return lerp(a2, a1, a0);
	return a1;
}

void DoAlphaTest(float a, uint func, float refVal)
{
	if (func == 0u || func == 8u) return; // Disabled or ALWAYS
	if (func == 1u) discard;              // NEVER
	const float eps = 0.5f / 255.0f;
	bool passTest = true;
	if (func == 2u)      passTest = (a <  refVal - eps); // LESS
	else if (func == 3u) passTest = (abs(a - refVal) <= eps); // EQUAL
	else if (func == 4u) passTest = (a <= refVal + eps); // LESSEQUAL
	else if (func == 5u) passTest = (a >  refVal + eps); // GREATER
	else if (func == 6u) passTest = (abs(a - refVal) > eps); // NOTEQUAL
	else if (func == 7u) passTest = (a >= refVal - eps); // GREATEREQUAL
	if (!passTest) discard;
}

struct FfpPixelOutput {
	float4 color : SV_TARGET0;
	float4 coverage : SV_TARGET4;
};

// Exact Christian Schuler derivative cotangent frame (MikkTSpace-free tangent-space normal mapping!)
float3 PerturbNormalCotangent(float3 N, float3 posRelW, float2 uv, float2 mapXY, float strength)
{
	float3 dp1 = ddx(posRelW);
	float3 dp2 = ddy(posRelW);
	float2 duv1 = ddx(uv);
	float2 duv2 = ddy(uv);
	// D3D11 screen-space ddy() points down while GTA:SA world is right-handed -> cross(dp1, dp2) = -N!
	// Use cross(N, dp2) and cross(dp1, N) so auto-normal maps have exact outward brick/asphalt relief!
	float3 dp2perp = cross(N, dp2);
	float3 dp1perp = cross(dp1, N);
	float3 T = dp2perp * duv1.x + dp1perp * duv2.x;
	float3 B = dp2perp * duv1.y + dp1perp * duv2.y;
	float maxLen2 = max(dot(T, T), dot(B, B));
	if (maxLen2 < 1e-8f) return N;
	float invMax = rsqrt(maxLen2);
	float2 nxy = (mapXY * 2.0f - 1.0f) * strength;
	float  nz  = sqrt(max(1.0f - dot(nxy, nxy), 0.15f));
	return normalize(T * (invMax * nxy.x) + B * (invMax * nxy.y) + N * nz);
}

FfpPixelOutput MakeFfpOutput(float4 cur, float3 smoothN, float3 posRelW, float2 uv0)
{
	FfpPixelOutput o;
	uint rough7 = 0u;
	float3 finalN = smoothN;
	float nl2 = dot(finalN, finalN);
	if (nl2 > 0.01f) {
		finalN *= rsqrt(nl2);
	}
	if ((psFlags.x & (1u << 23u)) != 0u) {
		uint matTag = (psFlags.x >> 24u) & 0xFu;
		// GPU Auto-Generated Normal + Roughness + Micro-Cavity Map (bound to t8 when bit 14 set!)
		if ((psFlags.x & (1u << 14u)) != 0u) {
			float4 nr = g_tex8.Sample(g_smp0, uv0);
			float dist = length(posRelW);
			float distFade = 1.0f - smoothstep(14.0f, 46.0f, dist);
			if (distFade > 0.01f) {
				if (nl2 <= 0.01f) {
					float3 fn = cross(ddy(posRelW), ddx(posRelW));
					float fl2 = dot(fn, fn);
					if (fl2 > 1e-10f) {
						finalN = fn * rsqrt(fl2);
						if (dot(finalN, -posRelW) < 0.0f) finalN = -finalN;
						nl2 = 1.0f;
					}
				}
				if (nl2 > 0.01f) {
					finalN = PerturbNormalCotangent(finalN, posRelW, uv0, nr.rg, 0.44f * distFade);
				}
				// Subtle mortar / groove micro-cavity (refined tactile depth without oversharpening)
				cur.rgb *= lerp(1.0f, nr.a, 0.14f * distFade);
			}
			rough7 = clamp((uint)(saturate(nr.b) * 127.0f + 0.5f), 1u, 127u);
		}
		float3 encN = (nl2 > 0.01f) ? (finalN * 0.5f + 0.5f) : float3(0.5f, 0.5f, 0.5f);
		// Lossless 16-bit A16 G-Buffer packing: [15..12] = matTag (0..15), [11..7] = tagCov (31=1.0), [6..0] = rough7 (0..127)
		uint packed16 = ((matTag & 0xFu) << 12u) | (31u << 7u) | (rough7 & 0x7Fu);
		o.color = cur;
		o.coverage = float4(encN, (float)packed16 / 65535.0f);
	} else {
		o.color = cur;
		o.coverage = cur;
	}
	return o;
}

FfpPixelOutput ps_ffp(VsToPs inp)
{
	float4 diffIn = saturate(inp.col0);
	float4 specIn = saturate(inp.col1);
	float4 cur    = diffIn;
	float4 tmpReg = float4(0.0f, 0.0f, 0.0f, 0.0f);
	uint   nStg   = psFlags.z;
	uint   boundM = (psFlags.x >> 16u) & 0xFu;
	bool   carPbrClean = (psFlags.x & (1u << 13u)) != 0u;

	float4 tcs[4] = { inp.tex0, inp.tex1, inp.tex2, inp.tex3 };
	bool alphaActive = true;

	[unroll]
	for (uint s = 0u; s < 4u; ++s) {
		if (s >= nStg) break;
		uint cOp = stageOps[s].x;
		if (cOp <= 1u) break; // D3DTOP_DISABLE terminates stage cascade per D3D9 spec

		uint cArgs = stageOps[s].y;
		uint aOp   = stageOps[s].z;
		uint aArgs = stageOps[s].w;

		uint cA1 = (cArgs >> 0u) & 0xFFu;
		uint cA2 = (cArgs >> 8u) & 0xFFu;
		uint cA0 = (cArgs >> 16u) & 0xFFu;
		uint resArg = (cArgs >> 24u) & 0xFFu;

		uint aA1 = (aArgs >> 0u) & 0xFFu;
		uint aA2 = (aArgs >> 8u) & 0xFFu;
		uint aA0 = (aArgs >> 16u) & 0xFFu;

		if (aOp <= 1u) alphaActive = false;

		bool hasTex = ((boundM & (1u << s)) != 0u);
		bool needTexColor = ((cA1 & 0xFu) == 2u && cOp != 3u) || ((cA2 & 0xFu) == 2u && cOp != 2u) ||
		                    ((cA0 & 0xFu) == 2u && (cOp == 25u || cOp == 26u)) ||
		                    cOp == 13u || cOp == 15u;
		bool needTexAlpha = alphaActive && (((aA1 & 0xFu) == 2u && aOp != 3u) || ((aA2 & 0xFu) == 2u && aOp != 2u) ||
		                    ((aA0 & 0xFu) == 2u && (aOp == 25u || aOp == 26u)) ||
		                    aOp == 13u || aOp == 15u);
		float4 texCol = float4(1.0f, 1.0f, 1.0f, 1.0f);
		if ((needTexColor || needTexAlpha) && hasTex) {
			texCol = SampleStageTex(s, tcs[s], psFlags.w);
		}

		// When Trilogy Car PBR is active, completely remove GTA:SA's muddy 2004 128px vehicleenvmap128
		// (Stage 1 MULTIPLYADD) so true per-pixel HDR ClearCoat + 256x256 Cubemap + SSR replaces it cleanly!
		float4 stageTf = (carPbrClean && s == 1u && cOp == 25u) ? float4(0.0f, 0.0f, 0.0f, texFactor.a) : texFactor;

		float3 outRgb = cur.rgb;
		if (!hasTex && needTexColor) {
			// Per D3D9 spec: unbound texture stage referencing D3DTA_TEXTURE passes CURRENT through
			// without injecting white (prevents blown-out vehicle envmap/specmap ADD/MODULATE2X stages!).
			outRgb = cur.rgb;
		} else {
			float4 ca1 = FetchArg(cA1, cur, diffIn, specIn, texCol, stageTf, stageConst[s], tmpReg);
			float4 ca2 = FetchArg(cA2, cur, diffIn, specIn, texCol, stageTf, stageConst[s], tmpReg);
			float4 ca0 = FetchArg(cA0, cur, diffIn, specIn, texCol, stageTf, stageConst[s], tmpReg);
			outRgb = EvalColorOp(cOp, ca1, ca2, ca0, diffIn, texCol, stageTf, cur);
		}
		float outA = cur.a;
		if (alphaActive) {
			if (!hasTex && needTexAlpha) {
				outA = cur.a;
			} else {
				float4 aa1 = FetchArg(aA1, cur, diffIn, specIn, texCol, stageTf, stageConst[s], tmpReg);
				float4 aa2 = FetchArg(aA2, cur, diffIn, specIn, texCol, stageTf, stageConst[s], tmpReg);
				float4 aa0 = FetchArg(aA0, cur, diffIn, specIn, texCol, stageTf, stageConst[s], tmpReg);
				if (aOp == 24u)
					outA = saturate(dot(aa1.rgb * 2.0f - 1.0f, aa2.rgb * 2.0f - 1.0f));
				else
					outA = EvalAlphaOp(aOp, aa1.a, aa2.a, aa0.a, diffIn.a, texCol.a, stageTf.a, cur.a);
			}
		}

		if (resArg == 5u) tmpReg = float4(outRgb, outA);
		else              cur    = float4(outRgb, outA);
	}

	if (psFlags.x & (1u << 8u)) {
		// Completely remove GTA:SA's blurry low-power Gouraud plastic specular blob on Trilogy ClearCoat cars
		// (while keeping Light 1's bright ambient/diffuse 100% intact in diffIn!).
		float specScale = carPbrClean ? 0.0f : 1.0f;
		cur.rgb = saturate(cur.rgb + specIn.rgb * specScale);
	}
	if (psFlags.x & (1u << 9u)) {
		uint tblFogMode = (psFlags.x >> 10u) & 3u;
		float fogF = saturate(inp.fog);
		if (tblFogMode != 0u) {
			// True per-pixel W-fog matching D3D9 D3DRS_FOGTABLEMODE (eliminates banding/popping on large water/road quads)
			float d = 1.0f / max(inp.pos.w, 1e-6f);
			if (tblFogMode == 3u)      fogF = saturate((psFogParams.y - d) * psFogParams.w);
			else if (tblFogMode == 1u) fogF = saturate(exp(-psFogParams.z * d));
			else if (tblFogMode == 2u) { float fe = psFogParams.z * d; fogF = saturate(exp(-fe * fe)); }
		}
		cur.rgb = lerp(fogColor.rgb, cur.rgb, fogF);
	}

	uint alphaFunc = psFlags.x & 0xFu;
	if (alphaFunc != 0u) {
		if (psFlags.x & (1u << 12u)) {
			// Hardware MSAA Alpha-to-Coverage for binary cutouts: clip strictly at aRef so transparent
			// black-padded DXT borders are never expanded outward, ramp coverage over [aRef .. aRef + fw],
			// and gently un-darken bilinear DXT black-padding bleed on edge texels.
			float aRef = asfloat(psFlags.y);
			float rawA = cur.a;
			clip(rawA - aRef);
			float fw = clamp(fwidth(rawA), 0.04f, 0.22f);
			cur.a = saturate((rawA - aRef) / fw + 0.25f);
			if (rawA < 0.96f)
				cur.rgb = min(cur.rgb / lerp(1.0f, max(rawA, 0.50f), 0.55f), 1.0f);
		} else {
			DoAlphaTest(cur.a, alphaFunc, asfloat(psFlags.y));
		}
	}

	return MakeFfpOutput(cur, inp.tex7.xyz, inp.tex4.xyz, inp.tex0.xy);
}

// Fast specialized FFP pixel shaders (~95% of GTA:SA + SA-MP pixels; bit-identical to ps_ffp):
// 1) Single-stage MODULATE(TEX, DIFFUSE), no specular, no fog, no alpha-test
FfpPixelOutput ps_ffp_1tex_fast(VsToPs inp)
{
	float4 diffIn = saturate(inp.col0);
	float4 texCol = g_tex0.Sample(g_smp0, inp.tex0.xy);
	uint aOp = stageOps[0].z;
	float outA = (aOp == 4u) ? (diffIn.a * texCol.a) : ((aOp == 2u) ? texCol.a : diffIn.a);
	float4 cur = float4(diffIn.rgb * texCol.rgb, outA);
	return MakeFfpOutput(cur, inp.tex7.xyz, inp.tex4.xyz, inp.tex0.xy);
}

// 2) Single-stage MODULATE(TEX, DIFFUSE) + fog + optional alpha-test (no specular)
FfpPixelOutput ps_ffp_1tex_fog_at(VsToPs inp)
{
	float4 diffIn = saturate(inp.col0);
	float4 texCol = g_tex0.Sample(g_smp0, inp.tex0.xy);
	uint aOp = stageOps[0].z;
	float outA = (aOp == 4u) ? (diffIn.a * texCol.a) : ((aOp == 2u) ? texCol.a : diffIn.a);
	float4 cur = float4(diffIn.rgb * texCol.rgb, outA);
	if (psFlags.x & (1u << 9u)) {
		uint tblFogMode = (psFlags.x >> 10u) & 3u;
		float fogF = saturate(inp.fog);
		if (tblFogMode != 0u) {
			float d = 1.0f / max(inp.pos.w, 1e-6f);
			if (tblFogMode == 3u)      fogF = saturate((psFogParams.y - d) * psFogParams.w);
			else if (tblFogMode == 1u) fogF = saturate(exp(-psFogParams.z * d));
			else if (tblFogMode == 2u) { float fe = psFogParams.z * d; fogF = saturate(exp(-fe * fe)); }
		}
		cur.rgb = lerp(fogColor.rgb, cur.rgb, fogF);
	}
	uint alphaFunc = psFlags.x & 0xFu;
	if (alphaFunc != 0u) {
		if (psFlags.x & (1u << 12u)) {
			float aRef = asfloat(psFlags.y);
			float rawA = cur.a;
			clip(rawA - aRef);
			float fw = clamp(fwidth(rawA), 0.04f, 0.22f);
			cur.a = saturate((rawA - aRef) / fw + 0.25f);
			if (rawA < 0.96f)
				cur.rgb = min(cur.rgb / lerp(1.0f, max(rawA, 0.50f), 0.55f), 1.0f);
		} else {
			DoAlphaTest(cur.a, alphaFunc, asfloat(psFlags.y));
		}
	}
	return MakeFfpOutput(cur, inp.tex7.xyz, inp.tex4.xyz, inp.tex0.xy);
}

// 3) Untextured diffuse-only (no bound tex or 0 stages), no specular, optional fog + alpha-test
FfpPixelOutput ps_ffp_notex(VsToPs inp)
{
	float4 cur = saturate(inp.col0);
	if (psFlags.x & (1u << 9u)) {
		uint tblFogMode = (psFlags.x >> 10u) & 3u;
		float fogF = saturate(inp.fog);
		if (tblFogMode != 0u) {
			float d = 1.0f / max(inp.pos.w, 1e-6f);
			if (tblFogMode == 3u)      fogF = saturate((psFogParams.y - d) * psFogParams.w);
			else if (tblFogMode == 1u) fogF = saturate(exp(-psFogParams.z * d));
			else if (tblFogMode == 2u) { float fe = psFogParams.z * d; fogF = saturate(exp(-fe * fe)); }
		}
		cur.rgb = lerp(fogColor.rgb, cur.rgb, fogF);
	}
	uint alphaFunc = psFlags.x & 0xFu;
	if (alphaFunc != 0u) {
		DoAlphaTest(cur.a, alphaFunc, asfloat(psFlags.y));
	}
	return MakeFfpOutput(cur, inp.tex7.xyz, inp.tex4.xyz, inp.tex0.xy);
}

// 4) Multi-texture 2D RHW batch pixel shader (up to 8 distinct textures per draw call!)
FfpPixelOutput ps_ffp_2d_batch(VsToPs inp)
{
	float4 diffIn = saturate(inp.col0);
	uint slot = (uint)inp.tex7.x;
	float2 uv = inp.tex0.xy;
	float4 texCol = float4(1.0f, 1.0f, 1.0f, 1.0f);
	if (slot == 0u)      texCol = g_tex0.Sample(g_smp0, uv);
	else if (slot == 1u) texCol = g_tex1.Sample(g_smp0, uv);
	else if (slot == 2u) texCol = g_tex2.Sample(g_smp0, uv);
	else if (slot == 3u) texCol = g_tex3.Sample(g_smp0, uv);
	else if (slot == 4u) texCol = g_tex4.Sample(g_smp0, uv);
	else if (slot == 5u) texCol = g_tex5.Sample(g_smp0, uv);
	else if (slot == 6u) texCol = g_tex6.Sample(g_smp0, uv);
	else if (slot == 7u) texCol = g_tex7.Sample(g_smp0, uv);
	uint aOp = stageOps[0].z;
	float outA = (aOp == 4u) ? (diffIn.a * texCol.a) : ((aOp == 2u) ? texCol.a : diffIn.a);
	float4 cur = float4(diffIn.rgb * texCol.rgb, outA);
	uint alphaFunc = psFlags.x & 0xFu;
	if (alphaFunc != 0u) {
		DoAlphaTest(cur.a, alphaFunc, asfloat(psFlags.y));
	}
	FfpPixelOutput output;
	output.color = output.coverage = cur;
	return output;
}

// ============================================================================
// Utility Shaders: StretchRect Blit + Partial/Scissored Clear Quad
// ============================================================================

cbuffer UtilCB : register(b0) {
	float4 utilParam0; // Blit: uvMin.xy, uvSize.xy  | Clear: color.rgba
	float4 utilParam1; // Blit: dstNdcMin.xy, dstNdcSize.xy | Clear: rectNdcMin.xy, rectNdcSize.xy
	float4 utilParam2; // Clear: x = depth
};

struct BlitOut {
	float4 pos : SV_POSITION;
	float2 uv  : TEXCOORD0;
};

BlitOut vs_blit(uint vid : SV_VertexID)
{
	float2 corner = float2((vid == 1u || vid == 3u) ? 1.0f : 0.0f,
	                       (vid >= 2u) ? 1.0f : 0.0f);
	BlitOut o;
	float2 ndc = utilParam1.xy + corner * utilParam1.zw;
	o.pos = float4(ndc.x, ndc.y, 0.0f, 1.0f);
	o.uv  = utilParam0.xy + corner * utilParam0.zw;
	return o;
}

float4 ps_blit(BlitOut inp) : SV_TARGET0
{
	return g_tex0.SampleLevel(g_smp0, inp.uv, utilParam2.y);
}

float4 ps_simple_blit(BlitOut inp) : SV_TARGET0
{
	return float4(g_tex0.SampleLevel(g_smp0, inp.uv, 0.0f).rgb, 1.0f);
}

float4 vs_clear(uint vid : SV_VertexID) : SV_POSITION
{
	float2 corner = float2((vid == 1u || vid == 3u) ? 1.0f : 0.0f,
	                       (vid >= 2u) ? 1.0f : 0.0f);
	float2 ndc = utilParam1.xy + corner * utilParam1.zw;
	return float4(ndc.x, ndc.y, utilParam2.x, 1.0f);
}

struct ClearOut {
	float4 rt0 : SV_TARGET0;
	float4 rt1 : SV_TARGET1;
	float4 rt2 : SV_TARGET2;
	float4 rt3 : SV_TARGET3;
};

ClearOut ps_clear()
{
	ClearOut o;
	o.rt0 = o.rt1 = o.rt2 = o.rt3 = utilParam0;
	return o;
}
