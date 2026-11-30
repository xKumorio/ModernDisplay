// ModernDisplay (Trilogy Branch) — Half-Res Temporal Screen-Space Reflections (UE4 SSR)
// Traces ONLY reflective pixels (water, wet puddles, vehicle ClearCoat) with smooth
// SkyReflectionColor fallback (0 black screen-edge cutoffs!).

cbuffer TrilogySsrCB : register(b0) {
	float4 fullSizeInv;  // w, h, 1/w, 1/h
	float4 halfSizeInv;  // hw, hh, 1/hw, 1/hh
	float4 camPosW;      // xyz = camPos, w = farZ
	float4 skyReflCol;   // rgb = SkyReflectionColor, w = frameIdx
	float4 ssrParams;    // x = hasPrevVP, y = inInterior, z = maxRoughness, w = 0
	row_major float4x4 mViewProj;
	row_major float4x4 mInvViewProj;
	row_major float4x4 mReproj; // invCurVP * prevVP
};

Texture2D<float4> g_tex0       : register(t0); // trace: hdrIn | temporal: ssrRaw | composite: hdrBase
Texture2D<float4> g_tex1       : register(t1); // temporal: ssrPrev | composite: ssrFinal
Texture2D<float>  g_hwDepth    : register(t2);
Texture2D<float>  g_linDepth   : register(t3);
Texture2D<float4> g_matMask    : register(t4);
Texture2D<float>  g_prevDepth  : register(t5);

SamplerState g_smpPoint  : register(s0);
SamplerState g_smpLinear : register(s1);

RWTexture2D<float4> g_outSsr   : register(u0);

float IGN(float2 p)
{
	return frac(52.9829189f * frac(dot(p, float2(0.06711056f, 0.00583715f))));
}

float3 ReconstructWorldPos(float2 uv, float hwDepth)
{
	float2 ndc = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
	float4 wp = mul(float4(ndc, hwDepth, 1.0f), mInvViewProj);
	return wp.xyz / max(abs(wp.w), 1e-6f);
}

// Pass 1: Half-res screen-space raymarch with binary refinement
[numthreads(8, 8, 1)]
void cs_ssr_trace(uint3 dtid : SV_DispatchThreadID)
{
	uint hw = (uint)halfSizeInv.x;
	uint hh = (uint)halfSizeInv.y;
	if (dtid.x >= hw || dtid.y >= hh) return;

	float2 uv = (float2(dtid.xy) + 0.5f) * halfSizeInv.zw;
	float4 hdr = g_tex0.SampleLevel(g_smpLinear, uv, 0);
	float mask = hdr.a;
	if (mask < 0.03f) {
		g_outSsr[dtid.xy] = float4(0.0f, 0.0f, 0.0f, 0.0f);
		return;
	}

	float hwD = g_hwDepth.SampleLevel(g_smpPoint, uv, 0);
	float viewZ = g_linDepth.SampleLevel(g_smpPoint, uv, 0);
	if (hwD >= 0.9998f || viewZ > 220.0f) {
		g_outSsr[dtid.xy] = float4(0.0f, 0.0f, 0.0f, 0.0f);
		return;
	}

	float3 posW = ReconstructWorldPos(uv, hwD);
	float4 matEnc = g_matMask.SampleLevel(g_smpPoint, uv, 0);
	float3 encN = matEnc.rgb * 2.0f - 1.0f;
	float3 N = (dot(encN, encN) > 0.15f) ? normalize(encN) : float3(0.0f, 0.0f, 1.0f);
	float3 V = normalize(camPosW.xyz - posW);
	float3 R = reflect(-V, N);
	if (dot(R, N) < 0.02f) {
		g_outSsr[dtid.xy] = float4(0.0f, 0.0f, 0.0f, 0.0f);
		return;
	}

	// Project start & end of reflection ray into screen UV + linear depth
	float rayDist = clamp(viewZ * 1.4f, 16.0f, 85.0f);
	float3 startW = posW + N * 0.06f;
	float3 endW   = startW + R * rayDist;

	float4 clip0 = mul(float4(startW, 1.0f), mViewProj);
	float4 clip1 = mul(float4(endW,   1.0f), mViewProj);
	if (clip1.w <= 0.1f) {
		// Clip ray to near plane behind camera
		float tClip = (clip0.w - 0.15f) / max(clip0.w - clip1.w, 1e-4f);
		clip1 = lerp(clip0, clip1, saturate(tClip));
	}
	float2 uv0 = float2(clip0.x / clip0.w * 0.5f + 0.5f, 0.5f - clip0.y / clip0.w * 0.5f);
	float2 uv1 = float2(clip1.x / clip1.w * 0.5f + 0.5f, 0.5f - clip1.y / clip1.w * 0.5f);
	float  z0  = clip0.w;
	float  z1  = clip1.w;

	float jitter = IGN(float2(dtid.xy) + float2(13.1f, 29.7f) * frac(skyReflCol.w * 0.11f));
	static const int kSteps = 20;
	bool hit = false;
	float hitT = 0.0f;
	float prevT = 0.0f;

	[loop]
	for (int i = 1; i <= kSteps; ++i) {
		float t = ((float)i - 0.5f + (jitter - 0.5f) * 0.7f) / (float)kSteps;
		// Perspective-correct interpolation along ray
		float invW = lerp(1.0f / max(z0, 0.1f), 1.0f / max(z1, 0.1f), t);
		float curZ = 1.0f / max(invW, 1e-5f);
		float2 suv = lerp(uv0, uv1, t);
		if (any(suv < 0.004f) || any(suv > 0.996f)) break;

		float sceneZ = g_linDepth.SampleLevel(g_smpPoint, suv, 1); // mip 1 = half-res pyramid!
		float dz = curZ - sceneZ;
		float thick = clamp(0.45f + curZ * 0.035f, 0.45f, 5.5f);
		if (dz > 0.05f && dz < thick && sceneZ < camPosW.w * 0.95f) {
			hit = true;
			hitT = t;
			break;
		}
		prevT = t;
	}

	if (!hit) {
		g_outSsr[dtid.xy] = float4(0.0f, 0.0f, 0.0f, 0.0f);
		return;
	}

	// 3-iteration binary search refinement for crisp reflections
	float lo = prevT, hi = hitT;
	[unroll]
	for (int b = 0; b < 3; ++b) {
		float mid = 0.5f * (lo + hi);
		float invW = lerp(1.0f / max(z0, 0.1f), 1.0f / max(z1, 0.1f), mid);
		float curZ = 1.0f / max(invW, 1e-5f);
		float2 suv = lerp(uv0, uv1, mid);
		float sceneZ = g_linDepth.SampleLevel(g_smpPoint, suv, 0);
		if (curZ > sceneZ + 0.04f) hi = mid;
		else lo = mid;
	}

	float2 hitUv = lerp(uv0, uv1, hi);
	float3 reflCol = g_tex0.SampleLevel(g_smpLinear, hitUv, 0).rgb;

	// Smooth screen-edge fade (ZERO harsh black screen-border cutoffs!)
	float2 edgeD = min(hitUv, 1.0f - hitUv);
	float edgeFade = smoothstep(0.01f, 0.14f, min(edgeD.x, edgeD.y));
	float rayFade = 1.0f - smoothstep(0.75f, 1.0f, hi);
	float conf = saturate(edgeFade * rayFade);

	g_outSsr[dtid.xy] = float4(reflCol, conf);
}

// Pass 2: Temporal SSR Stabilization
[numthreads(8, 8, 1)]
void cs_ssr_temporal(uint3 dtid : SV_DispatchThreadID)
{
	uint hw = (uint)halfSizeInv.x;
	uint hh = (uint)halfSizeInv.y;
	if (dtid.x >= hw || dtid.y >= hh) return;

	float2 uv = (float2(dtid.xy) + 0.5f) * halfSizeInv.zw;
	float4 cur = g_tex0.Load(int3(dtid.xy, 0));

	if (ssrParams.x < 0.5f) {
		g_outSsr[dtid.xy] = cur;
		return;
	}

	float hwD = g_hwDepth.SampleLevel(g_smpPoint, uv, 0);
	float2 ndc = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
	float4 prevClip = mul(float4(ndc, hwD, 1.0f), mReproj);
	float2 prevUv = float2(prevClip.x / prevClip.w * 0.5f + 0.5f, 0.5f - prevClip.y / prevClip.w * 0.5f);

	if (prevClip.w <= 0.0f || any(prevUv < 0.005f) || any(prevUv > 0.995f)) {
		g_outSsr[dtid.xy] = cur;
		return;
	}

	float curZ  = g_linDepth.SampleLevel(g_smpPoint, uv, 0);
	float prevZ = g_prevDepth.SampleLevel(g_smpPoint, prevUv, 0);
	if (abs(curZ - prevZ) > max(curZ * 0.08f, 0.35f)) {
		g_outSsr[dtid.xy] = cur;
		return;
	}

	float4 hist = g_tex1.SampleLevel(g_smpLinear, prevUv, 0);
	// 3x3 neighborhood clamp on current SSR to kill ghosting
	float4 nMin = cur, nMax = cur;
	int2 maxP = int2(hw - 1, hh - 1);
	[unroll]
	for (int dy = -1; dy <= 1; ++dy) {
		[unroll]
		for (int dx = -1; dx <= 1; ++dx) {
			float4 s = g_tex0.Load(int3(clamp(int2(dtid.xy) + int2(dx, dy), 0, maxP), 0));
			nMin = min(nMin, s);
			nMax = max(nMax, s);
		}
	}
	hist = clamp(hist, nMin, nMax);
	g_outSsr[dtid.xy] = lerp(hist, cur, 0.18f);
}

// Pass 3: Composite Temporal SSR cleanly into Full-Res HDR buffer (in-place R/W via SRV->UAV)
[numthreads(8, 8, 1)]
void cs_ssr_composite(uint3 dtid : SV_DispatchThreadID)
{
	uint w = (uint)fullSizeInv.x;
	uint h = (uint)fullSizeInv.y;
	if (dtid.x >= w || dtid.y >= h) return;

	float2 uv = (float2(dtid.xy) + 0.5f) * fullSizeInv.zw;
	float4 hdr = g_tex0.Load(int3(dtid.xy, 0));
	float mask = hdr.a;
	if (mask > 0.02f) {
		float4 ssr = g_tex1.SampleLevel(g_smpLinear, uv, 0);
		float blend = saturate(mask * ssr.a * 0.78f);
		hdr.rgb = lerp(hdr.rgb, ssr.rgb, blend);
	}
	g_outSsr[dtid.xy] = float4(hdr.rgb, 1.0f);
}
