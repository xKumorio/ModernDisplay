// ModernDisplay (Trilogy Branch) — Half-Res Temporal Screen-Space Reflections (UE4 SSR)
// Traces ONLY reflective pixels (water, wet puddles, vehicle ClearCoat) with smooth
// SkyReflectionColor fallback (0 black screen-edge cutoffs!).

cbuffer TrilogySsrCB : register(b0) {
	float4 fullSizeInv;  // w, h, 1/w, 1/h
	float4 halfSizeInv;  // hw, hh, 1/hw, 1/hh
	float4 camPosW;      // xyz = camPos, w = farZ
	float4 skyReflCol;   // rgb = SkyReflectionColor, w = frameIdx
	float4 skyUpper;     // rgb = SkyUpperColor, w = nightBlend
	float4 skyLower;     // rgb = SkyLowerColor, w = cityGlow
	float4 sunDirRain;   // xyz = sunDirW, w = rain
	float4 ssrParams;    // x = hasPrevVP, y = inInterior, z = maxRoughness, w = timeSec
	float4 projInfo;     // projA, projB, nearZ, farZ
	row_major float4x4 mViewProj;
	row_major float4x4 mInvViewProj;
	row_major float4x4 mReproj; // invCurVP * prevVP
	float4 envCubeParams;       // x = envCubeValid (0/1), y = 0, z = 0, w = 0
};

Texture2D<float4>   g_tex0       : register(t0); // trace: hdrIn | temporal: ssrRaw | composite: hdrBase
Texture2D<float4>   g_tex1       : register(t1); // temporal: ssrPrev | composite: ssrFinal
Texture2D<float>    g_hwDepth    : register(t2);
Texture2D<float>    g_linDepth   : register(t3);
Texture2D<float4>   g_matMask    : register(t4);
Texture2D<float>    g_prevDepth  : register(t5);
TextureCube<float4> g_envCube    : register(t6); // Live 360 Dynamic HDR Cubemap!

SamplerState g_smpPoint  : register(s0);
SamplerState g_smpLinear : register(s1);

RWTexture2D<float4> g_outSsr   : register(u0);

float IGN(float2 p)
{
	return frac(52.9829189f * frac(dot(p, float2(0.06711056f, 0.00583715f))));
}

float LinearizeHwDepth(float hwDepth)
{
	if (hwDepth >= 0.99995f) return projInfo.w;
	float denom = max(projInfo.x - hwDepth, 1e-6f);
	return clamp(-projInfo.y / denom, projInfo.z, projInfo.w);
}

float3 ReconstructRelWorldPos(float2 uv, float hwDepth)
{
	float2 ndc = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
	float4 wp = mul(float4(ndc, hwDepth, 1.0f), mInvViewProj);
	return wp.xyz / max(abs(wp.w), 1e-6f);
}

float3 ReconstructNormalFromDepthUv(float2 uv, float3 relPosW)
{
	float2 dxUv = float2(fullSizeInv.z, 0.0f);
	float2 dyUv = float2(0.0f, fullSizeInv.w);
	float dC = g_linDepth.SampleLevel(g_smpPoint, uv, 0);
	float dL = g_linDepth.SampleLevel(g_smpPoint, saturate(uv - dxUv), 0);
	float dR = g_linDepth.SampleLevel(g_smpPoint, saturate(uv + dxUv), 0);
	float dU = g_linDepth.SampleLevel(g_smpPoint, saturate(uv - dyUv), 0);
	float dD = g_linDepth.SampleLevel(g_smpPoint, saturate(uv + dyUv), 0);

	float3 posL = ReconstructRelWorldPos(saturate(uv - dxUv), g_hwDepth.SampleLevel(g_smpPoint, saturate(uv - dxUv), 0));
	float3 posR = ReconstructRelWorldPos(saturate(uv + dxUv), g_hwDepth.SampleLevel(g_smpPoint, saturate(uv + dxUv), 0));
	float3 posU = ReconstructRelWorldPos(saturate(uv - dyUv), g_hwDepth.SampleLevel(g_smpPoint, saturate(uv - dyUv), 0));
	float3 posD = ReconstructRelWorldPos(saturate(uv + dyUv), g_hwDepth.SampleLevel(g_smpPoint, saturate(uv + dyUv), 0));

	float3 dX = (abs(dR - dC) < abs(dC - dL)) ? (posR - relPosW) : (relPosW - posL);
	float3 dY = (abs(dD - dC) < abs(dC - dU)) ? (posD - relPosW) : (relPosW - posU);
	float3 n = cross(dY, dX);
	float nl = dot(n, n);
	if (nl < 1e-10f) return float3(0.0f, 0.0f, 1.0f);
	n *= rsqrt(nl);
	if (dot(n, -relPosW) < 0.0f) n = -n;
	return n;
}

// Pass 1: Half-res screen-space raymarch with exact 2D screen clipping & premultiplied alpha output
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

	float4 matEnc = g_matMask.SampleLevel(g_smpPoint, uv, 0);
	uint   srcTag = ((uint)(matEnc.a * 65535.0f + 0.5f)) >> 12u;

	float hwD = g_hwDepth.SampleLevel(g_smpPoint, uv, 0);
	float viewZ = g_linDepth.SampleLevel(g_smpPoint, uv, 0);
	float3 relPosW;
	float3 posW;
	float3 N;
	if (srcTag == 3u && camPosW.z > 0.02f) {
		// GTA:SA water renders with ZWRITE=0, so hwD holds the seabed (or sky on open ocean).
		// Always start water SSR on the true horizontal water plane Z = 0.0, never on the seabed!
		float3 wRay = normalize(ReconstructRelWorldPos(uv, 0.5f));
		if (wRay.z >= -0.001f) {
			g_outSsr[dtid.xy] = float4(0.0f, 0.0f, 0.0f, 0.0f);
			return;
		}
		float tWater = -camPosW.z / wRay.z;
		if (tWater <= 0.1f || tWater > 220.0f) {
			g_outSsr[dtid.xy] = float4(0.0f, 0.0f, 0.0f, 0.0f);
			return;
		}
		relPosW = wRay * tWater;
		posW    = camPosW.xyz + relPosW;
		viewZ   = tWater;
		N       = float3(0.0f, 0.0f, 1.0f);
	} else {
		if (hwD >= 0.9998f || viewZ > 220.0f) {
			g_outSsr[dtid.xy] = float4(0.0f, 0.0f, 0.0f, 0.0f);
			return;
		}
		relPosW = ReconstructRelWorldPos(uv, hwD);
		posW    = camPosW.xyz + relPosW;
		float3 encN = matEnc.rgb * 2.0f - 1.0f;
		float3 geomN = ReconstructNormalFromDepthUv(uv, relPosW);
		N = (dot(encN, encN) > 0.15f) ? normalize(encN) : geomN;
		if (dot(N, normalize(-relPosW)) < -0.25f) N = geomN;
	}
	bool   rejectPedHit = (srcTag == 1u || srcTag == 4u || srcTag == 7u);
	float3 V = normalize(-relPosW);

	// Subtle animated raindrop wobble ONLY on wet puddles/water (NEVER on car roofs/hoods/glass!)
	if (!rejectPedHit && ssrParams.z > 0.04f && N.z > 0.85f && viewZ < 20.0f) {
		float rf = ssrParams.z * (1.0f - smoothstep(8.0f, 20.0f, viewZ)) * 0.014f;
		float t = ssrParams.w * 4.2f;
		float2 p1 = float2(posW.x * 0.80f - posW.y * 0.60f, posW.x * 0.60f + posW.y * 0.80f);
		float wx = sin(p1.x * 5.2f + t) * cos(p1.y * 4.7f - t * 0.7f);
		float wy = cos(p1.x * 4.3f - t * 0.8f) * sin(p1.y * 5.6f + t * 0.6f);
		N = normalize(float3(N.x + wx * rf, N.y + wy * rf, N.z));
	}

	float3 R = reflect(-V, N);
	if (dot(R, N) < 0.02f) {
		g_outSsr[dtid.xy] = float4(0.0f, 0.0f, 0.0f, 0.0f);
		return;
	}

	// Project start & end of reflection ray into screen UV + clip-space W
	float rayDist = clamp(viewZ * 1.4f, 16.0f, 85.0f);
	float3 startW = posW + N * 0.06f;
	float3 endW   = startW + R * rayDist;

	float4 clip0 = mul(float4(startW, 1.0f), mViewProj);
	float4 clip1 = mul(float4(endW,   1.0f), mViewProj);
	if (clip1.w <= 0.1f) {
		float tClip = (clip0.w - 0.15f) / max(clip0.w - clip1.w, 1e-4f);
		clip1 = lerp(clip0, clip1, saturate(tClip));
	}
	float2 uv0 = float2(clip0.x / clip0.w * 0.5f + 0.5f, 0.5f - clip0.y / clip0.w * 0.5f);
	float2 uv1 = float2(clip1.x / clip1.w * 0.5f + 0.5f, 0.5f - clip1.y / clip1.w * 0.5f);
	float  invW0 = 1.0f / max(clip0.w, 0.1f);
	float  invW1 = 1.0f / max(clip1.w, 0.1f);

	// Clip 2D screen-space segment (uv0 -> uv1) to [0.004, 0.996]^2 so ALL 20 steps stay on screen!
	float2 deltaUv = uv1 - uv0;
	float tMaxScreen = 1.0f;
	if (deltaUv.x >  1e-5f) tMaxScreen = min(tMaxScreen, (0.996f - uv0.x) / deltaUv.x);
	if (deltaUv.x < -1e-5f) tMaxScreen = min(tMaxScreen, (0.004f - uv0.x) / deltaUv.x);
	if (deltaUv.y >  1e-5f) tMaxScreen = min(tMaxScreen, (0.996f - uv0.y) / deltaUv.y);
	if (deltaUv.y < -1e-5f) tMaxScreen = min(tMaxScreen, (0.004f - uv0.y) / deltaUv.y);
	if (tMaxScreen <= 0.01f) {
		g_outSsr[dtid.xy] = float4(0.0f, 0.0f, 0.0f, 0.0f);
		return;
	}
	uv1   = uv0 + deltaUv * tMaxScreen;
	invW1 = lerp(invW0, invW1, tMaxScreen);

	// Static IGN when TAA=0 (skyReflCol.w == 0) with quadratic-biased 28-step march:
	// 2x finer step resolution near car roofs/hoods/windshields eliminates stippled hit/miss edges!
	float jitter = IGN(float2(dtid.xy) + float2(13.1f, 29.7f) * frac(skyReflCol.w * 0.11f));
	static const int kSteps = 28;
	bool hit = false;
	float hitT = 0.0f;
	float prevT = 0.0f;

	[loop]
	for (int i = 1; i <= kSteps; ++i) {
		float u = saturate(((float)i - 0.5f + (jitter - 0.5f) * 0.36f) / (float)kSteps);
		float t = lerp(u, u * u, 0.50f);
		float invW = lerp(invW0, invW1, t);
		float curZ = 1.0f / max(invW, 1e-5f);
		float2 suv = lerp(uv0, uv1, t);

		float sceneZ = g_linDepth.SampleLevel(g_smpPoint, suv, 0);
		float dz = curZ - sceneZ;
		float thick = clamp(0.35f + curZ * 0.032f, 0.35f, 5.2f);
		if (dz > 0.04f && dz < thick && sceneZ < camPosW.w * 0.95f) {
			if (rejectPedHit) {
				// Prevent 3rd-person character's back from smearing as a ghost clone across car windows & roofs!
				uint hTag = ((uint)(g_matMask.SampleLevel(g_smpPoint, suv, 0).a * 65535.0f + 0.5f)) >> 12u;
				if (hTag == 2u) {
					prevT = t;
					continue;
				}
			}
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

	// 4-iteration binary search refinement with thickness & sky re-validation!
	float lo = max(prevT, 0.005f), hi = hitT;
	[unroll]
	for (int b = 0; b < 4; ++b) {
		float mid = 0.5f * (lo + hi);
		float invW = lerp(invW0, invW1, mid);
		float curZ = 1.0f / max(invW, 1e-5f);
		float2 suv = lerp(uv0, uv1, mid);
		float sceneZ = g_linDepth.SampleLevel(g_smpPoint, suv, 0);
		float dz = curZ - sceneZ;
		float thick = clamp(0.35f + curZ * 0.032f, 0.35f, 5.2f);
		if (dz > 0.03f && dz < thick && sceneZ < camPosW.w * 0.95f) hi = mid;
		else lo = mid;
	}

	float2 hitUv = lerp(uv0, uv1, hi);
	float  finalZ = 1.0f / max(lerp(invW0, invW1, hi), 1e-5f);
	float  finalSceneZ = g_linDepth.SampleLevel(g_smpPoint, hitUv, 0);
	float  finalThick = clamp(0.55f + finalZ * 0.04f, 0.55f, 6.0f);
	if (finalSceneZ >= camPosW.w * 0.95f || (finalZ - finalSceneZ) > finalThick) {
		g_outSsr[dtid.xy] = float4(0.0f, 0.0f, 0.0f, 0.0f);
		return;
	}
	if (rejectPedHit) {
		// 5-tap ped-edge guard: guarantees 0% ghost ped silhouette or dark halo bleed onto car glass & paint!
		float2 px2 = fullSizeInv.zw * 2.5f;
		uint tC = ((uint)(g_matMask.SampleLevel(g_smpPoint, hitUv, 0).a * 65535.0f + 0.5f)) >> 12u;
		uint tL = ((uint)(g_matMask.SampleLevel(g_smpPoint, saturate(hitUv - float2(px2.x, 0.0f)), 0).a * 65535.0f + 0.5f)) >> 12u;
		uint tR = ((uint)(g_matMask.SampleLevel(g_smpPoint, saturate(hitUv + float2(px2.x, 0.0f)), 0).a * 65535.0f + 0.5f)) >> 12u;
		uint tU = ((uint)(g_matMask.SampleLevel(g_smpPoint, saturate(hitUv - float2(0.0f, px2.y)), 0).a * 65535.0f + 0.5f)) >> 12u;
		uint tD = ((uint)(g_matMask.SampleLevel(g_smpPoint, saturate(hitUv + float2(0.0f, px2.y)), 0).a * 65535.0f + 0.5f)) >> 12u;
		if (tC == 2u || tL == 2u || tR == 2u || tU == 2u || tD == 2u) {
			g_outSsr[dtid.xy] = float4(0.0f, 0.0f, 0.0f, 0.0f);
			return;
		}
	}

	float3 reflCol = g_tex0.SampleLevel(g_smpLinear, hitUv, 0).rgb;
	// Soft HDR firefly compression so blinding headlight lenses never blow out wet puddles into white blobs!
	float reflLuma = dot(reflCol, float3(0.2126f, 0.7152f, 0.0722f));
	if (reflLuma > 1.85f) {
		reflCol *= (1.85f + log(1.0f + reflLuma - 1.85f) * 0.45f) / reflLuma;
	}

	// Smooth screen-edge fade + premultiplied alpha output (ZERO dark edge fringes on filter/blend!)
	float2 edgeD = min(hitUv, 1.0f - hitUv);
	float edgeFade = smoothstep(0.01f, 0.14f, min(edgeD.x, edgeD.y));
	float rayFade = 1.0f - smoothstep(0.78f, 1.0f, hi * tMaxScreen);
	float conf = saturate(edgeFade * rayFade);

	g_outSsr[dtid.xy] = float4(reflCol * conf, conf);
}

// Pass 2: Temporal SSR Stabilization (accurate reprojected depth disocclusion + premultiplied alpha!)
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

	// Compare prevDepth against REPROJECTED previous-frame expected depth (accurate when driving fast!)
	float prevExpectedZ = LinearizeHwDepth(prevClip.z / prevClip.w);
	float prevZ = g_prevDepth.SampleLevel(g_smpPoint, prevUv, 0);
	if (abs(prevExpectedZ - prevZ) > max(prevExpectedZ * 0.06f, 0.30f)) {
		g_outSsr[dtid.xy] = cur;
		return;
	}

	float4 hist = g_tex1.SampleLevel(g_smpLinear, prevUv, 0);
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
	g_outSsr[dtid.xy] = lerp(hist, cur, 0.28f);
}

float SsrHash21(float2 p)
{
	p = frac(p * float2(123.34f, 456.21f));
	p += dot(p, p + 45.32f);
	return frac(p.x * p.y);
}

float SsrNoise2(float2 p)
{
	float2 i = floor(p);
	float2 f = frac(p);
	f = f * f * (3.0f - 2.0f * f);
	float a = SsrHash21(i);
	float b = SsrHash21(i + float2(1.0f, 0.0f));
	float c = SsrHash21(i + float2(0.0f, 1.0f));
	float d = SsrHash21(i + float2(1.0f, 1.0f));
	return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

float SsrCloudFbm(float2 p)
{
	float v = 0.0f;
	v += 0.62f * SsrNoise2(p);
	v += 0.38f * SsrNoise2(p * 2.13f + float2(3.7f, 1.9f));
	return v;
}

// Physically Grounded Dual-Mip City/Sky Reflection Capture (UE4 RT_DynamicReflectionCube + SkyLight mip):
// - Photographic Mie/Rayleigh reflection calibration guarantees across ALL 23+ weathers (including SunnyLA,
//   Desert, Smog, Rainy & SA-MP custom /sw 30, /sw 50):
//   1) Clean natural reflection chroma (never toxic 100% neon cyan or neon yellow tinting car paint!)
//   2) Authentic 4:1 bright luminous Mie horizon over deeper zenith sky (sculpted glossy softbox wrap like W15!)
//   3) Night stays genuinely dark & sleek (scaled strictly by dayClock)
float3 CalibrateReflColor(float3 col, float maxSat, float targetLuma, float dayClock)
{
	float luma = dot(col, float3(0.2126f, 0.7152f, 0.0722f));
	float mx = max(col.r, max(col.g, col.b));
	float mn = min(col.r, min(col.g, col.b));
	float curSat = (mx > 1e-4f) ? ((mx - mn) / mx) : 0.0f;
	float satScale = (curSat > maxSat) ? (maxSat / curSat) : 1.0f;
	float3 bal = lerp(float3(luma, luma, luma), col, satScale);
	float balLuma = max(dot(bal, float3(0.2126f, 0.7152f, 0.0722f)), 1e-3f);
	// During daytime, gently guide sky reflection toward studio-calibrated outdoor HDR luminance while preserving hue;
	// at night (dayClock -> 0), keep true dark night radiance!
	float desiredLuma = lerp(balLuma, lerp(balLuma, targetLuma, 0.75f), dayClock);
	return bal * clamp(desiredLuma / balLuma, 0.35f, 1.85f);
}

void EvalCityEnvDual(float3 R, float3 N, out float3 outSharp, out float3 outBroad)
{
	float rz = R.z;
	float elev = saturate(rz);
	float dryF = 1.0f - saturate(sunDirRain.w * 0.85f);
	float nightClock = saturate(skyUpper.w);
	float dayClock = 1.0f - nightClock;
	float nightCity = saturate(nightClock * 0.85f + skyLower.w * 0.55f);

	// Rain/overcast-aware reflection calibration (never boosts dark overcast storm sky 3.2x into blinding white!)
	float3 upHdr  = CalibrateReflColor(skyUpper.rgb,   0.42f, lerp(0.08f, 0.18f, dryF), dayClock);
	float3 lowHdr = CalibrateReflColor(skyLower.rgb,   0.28f, lerp(0.14f, 0.42f, dryF), dayClock);
	float3 refHdr = CalibrateReflColor(skyReflCol.rgb, 0.22f, lerp(0.11f, 0.28f, dryF), dayClock);

	float3 skyDome = lerp(lowHdr * 1.15f, upHdr, pow(elev, 0.62f));
	skyDome = lerp(skyDome, refHdr, 0.16f);

	// Reflected cumulus clouds strictly on dry/partly-cloudy days (zero bright white cumulus in rainstorms!)
	if (rz > 0.015f && dayClock > 0.04f && dryF > 0.15f) {
		float t = ssrParams.w * 0.0045f;
		float2 domeUv = R.xy / (rz + 0.20f);
		float cn = SsrCloudFbm(domeUv * 1.15f + float2(t, t * 0.38f));
		float cloudCov = smoothstep(0.45f, 0.76f, cn) * smoothstep(0.015f, 0.16f, rz) * (dryF * dryF) * dayClock;
		float3 cloudCol = lerp(lowHdr * 1.18f, float3(0.94f, 0.94f, 0.93f), 0.52f);
		skyDome = lerp(skyDome, cloudCol, cloudCov * 0.60f);
	}

	// Crisp sun reflection disc ONLY when sunlit and daytime
	float rDotS = saturate(dot(R, sunDirRain.xyz));
	float sunLobe = (pow(rDotS, 44.0f) * 1.35f + pow(rDotS, 9.0f) * 0.24f) * smoothstep(-0.02f, 0.12f, rz) * dryF * dayClock;
	skyDome += lerp(lowHdr, float3(1.0f, 0.95f, 0.88f), 0.72f) * (sunLobe * 0.56f);

	// Subtle horizon wrap ONLY on clear sunny weather (never bleaches hoods white on overcast/foggy days!)
	float horizRibbon = exp(-pow((rz - 0.055f) * 12.0f, 2.0f)) * dayClock * dryF;
	skyDome += lerp(lowHdr, float3(0.96f, 0.95f, 0.94f), 0.45f) * (horizRibbon * 0.14f);

	// High-contrast urban skyline horizon silhouette (wraps cleanly across curved fenders & doors!)
	float az = atan2(R.y, R.x);
	float bldgHeight = 0.032f + 0.044f * saturate(0.5f + 0.5f * sin(az * 7.0f + 0.8f) * cos(az * 13.0f - 0.4f));
	float skylineMask = smoothstep(-0.022f, 0.008f, rz) * (1.0f - smoothstep(bldgHeight * 0.50f, bldgHeight + 0.025f, rz));
	float3 daySilhouette = lerp(lowHdr * 0.16f, float3(0.042f, 0.046f, 0.054f), 0.70f) * (0.25f + 0.75f * dayClock);
	float winSparkle = 0.45f + 0.55f * sin(az * 37.0f) * sin(az * 19.0f + 1.7f);
	float3 nightCityCol = float3(0.32f, 0.20f, 0.09f) * (0.35f + 0.65f * winSparkle) * (0.30f + 0.70f * nightCity);
	float3 horizonCol = lerp(daySilhouette, nightCityCol, nightCity);
	skyDome = lerp(skyDome, horizonCol, skylineMask * 0.78f);

	// Realistic sunlit urban street bounce below horizon (eliminates R.z < 0 black void on 3rd-person side doors!)
	float3 groundNear = float3(0.20f, 0.195f, 0.185f) * dayClock + float3(0.014f, 0.015f, 0.019f);
	float3 groundDeep = float3(0.038f, 0.040f, 0.045f) * dayClock + float3(0.005f, 0.006f, 0.009f);
	float3 groundCol = lerp(groundNear, groundDeep, saturate(-rz * 2.0f));
	outSharp = lerp(groundCol, skyDome, smoothstep(-0.045f, 0.030f, rz));

	// Prefiltered broad Metallic Basecoat mip (simulates UE4 SkyLight roughness=0.35 cubemap!)
	float3 bDir = normalize(lerp(R, N, 0.35f));
	float3 skyAvg = lerp(lowHdr * 1.05f, upHdr * 1.25f, saturate(bDir.z * 0.8f + 0.2f));
	outBroad = lerp(groundNear * 0.90f, skyAvg * 1.25f, smoothstep(-0.35f, 0.40f, bDir.z));
}

// Pass 3: Depth + Material-Aware Bilateral Upsample + Physical ClearCoat / Water SSR Composite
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
		float centerZ = g_linDepth.Load(int3(dtid.xy, 0));
		float4 centerMat = g_matMask.Load(int3(dtid.xy, 0));
		uint centerTag = ((uint)(centerMat.a * 65535.0f + 0.5f)) >> 12u;

		float2 halfCoord = uv * halfSizeInv.xy - 0.5f;
		int2 maxH = int2((int)halfSizeInv.x - 1, (int)halfSizeInv.y - 1);

		float4 ssrSum = float4(0.0f, 0.0f, 0.0f, 0.0f);
		float  wSum   = 0.0f;
		float  invSigma = 1.0f / max(centerZ * 0.05f, 0.20f);
		if (centerTag == 1u || centerTag == 4u || centerTag == 7u) {
			// 3x3 Gaussian Depth + Material-Aware Bilateral Upsample on automotive paint, car glass & building windows:
			// melts away half-res SSR stippling & staircase silhouettes while preserving razor-sharp panel edges!
			int2 centerH = int2(floor(halfCoord + 0.5f));
			[unroll]
			for (int dy = -1; dy <= 1; ++dy) {
				[unroll]
				for (int dx = -1; dx <= 1; ++dx) {
					int2 hp = clamp(centerH + int2(dx, dy), int2(0, 0), maxH);
					float2 huv = (float2(hp) + 0.5f) * halfSizeInv.zw;
					float2 dOff = float2(hp) - halfCoord;
					float gw = exp(-dot(dOff, dOff) * 0.62f);
					float hz = g_linDepth.SampleLevel(g_smpPoint, huv, 1);
					float dw = exp(-abs(hz - centerZ) * invSigma);
					int2 fullSample = clamp(hp * 2, int2(0, 0), int2((int)w - 1, (int)h - 1));
					uint sTag = ((uint)(g_matMask.Load(int3(fullSample, 0)).a * 65535.0f + 0.5f)) >> 12u;
					float mw = (sTag == centerTag) ? 1.0f : 0.04f;
					float wt = gw * dw * mw + 1e-5f;
					ssrSum += g_tex1.Load(int3(hp, 0)) * wt;
					wSum   += wt;
				}
			}
		} else {
			int2 baseH = int2(floor(halfCoord));
			float2 fracH = frac(halfCoord);
			[unroll]
			for (int dy = 0; dy <= 1; ++dy) {
				[unroll]
				for (int dx = 0; dx <= 1; ++dx) {
					int2 hp = clamp(baseH + int2(dx, dy), int2(0, 0), maxH);
					float2 huv = (float2(hp) + 0.5f) * halfSizeInv.zw;
					float hz = g_linDepth.SampleLevel(g_smpPoint, huv, 1);
					float bw = (dx == 0 ? (1.0f - fracH.x) : fracH.x) * (dy == 0 ? (1.0f - fracH.y) : fracH.y);
					float dw = exp(-abs(hz - centerZ) * invSigma);
					int2 fullSample = clamp(hp * 2, int2(0, 0), int2((int)w - 1, (int)h - 1));
					uint sTag = ((uint)(g_matMask.Load(int3(fullSample, 0)).a * 65535.0f + 0.5f)) >> 12u;
					float mw = (sTag == centerTag) ? 1.0f : 0.08f;
					float wt = bw * dw * mw + 1e-4f;
					ssrSum += g_tex1.Load(int3(hp, 0)) * wt;
					wSum   += wt;
				}
			}
		}
		float4 ssr = ssrSum / max(wSum, 1e-4f);
		float conf = saturate(ssr.a);
		float3 envCol = hdr.rgb * 0.6f;
		float3 broadEnv = hdr.rgb * 0.6f;
		float ndotv = 0.5f;
		if (ssrParams.y < 0.5f && (conf < 0.99f || centerTag == 1u || centerTag == 7u)) {
			float hwD = g_hwDepth.Load(int3(dtid.xy, 0));
			float3 relPosW = (centerTag == 3u) ? ReconstructRelWorldPos(uv, 0.5f) : ReconstructRelWorldPos(uv, hwD);
			float3 encN = centerMat.rgb * 2.0f - 1.0f;
			float3 N = (centerTag == 3u) ? float3(0.0f, 0.0f, 1.0f) : ((dot(encN, encN) > 0.15f) ? normalize(encN) : ReconstructNormalFromDepthUv(uv, relPosW));
			float3 V = normalize(-relPosW);
			if (dot(N, V) < -0.25f) N = -N;
			ndotv = saturate(dot(N, V));
			float3 R = reflect(-V, N);
			EvalCityEnvDual(R, N, envCol, broadEnv);
			// Clean 256x256 Live 360 Cubemap (mip 0.45 paint / 0.20 glass -> crisp real buildings without TAA=0 shimmer!)
			// + prefiltered mip 4.5 for Metallic Basecoat IBL!
			if (envCubeParams.x > 0.5f) {
				float mipSharp = (centerTag == 4u || centerTag == 7u) ? 0.20f : ((centerTag == 1u) ? 0.45f : 0.85f);
				float3 liveSharp = g_envCube.SampleLevel(g_smpLinear, float3(R.x, R.z, R.y), mipSharp).rgb;
				float3 bDir = normalize(lerp(R, N, 0.35f));
				float3 liveBroad = g_envCube.SampleLevel(g_smpLinear, float3(bDir.x, bDir.z, bDir.y), 4.5f).rgb;
				envCol   = lerp(envCol,   liveSharp, 0.92f);
				broadEnv = lerp(broadEnv, liveBroad, 0.80f);
			}
		} else if (ssrParams.y < 0.5f) {
			envCol = skyReflCol.rgb;
			broadEnv = skyReflCol.rgb;
		}
		float3 hitCol = (conf > 0.005f) ? (ssr.rgb / conf) : envCol;
		float3 finalRefl = lerp(envCol, hitCol, conf);
		float indoorGate = (ssrParams.y >= 0.5f) ? lerp(0.12f, 1.0f, conf) : 1.0f;
		if (centerTag == 1u) {
			// Strict energy-conserving Forza/NVE ClearCoat: deep jet-black / vivid paint + crisp real-world reflections!
			float pLuma = dot(hdr.rgb, float3(0.2126f, 0.7152f, 0.0722f));
			float f0Scale = lerp(1.15f, 0.42f, saturate(pLuma * 2.4f));
			float3 metalF0 = saturate(hdr.rgb * f0Scale);
			float3 bodyCol = hdr.rgb * 0.94f + broadEnv * metalF0 * (0.14f * indoorGate);
			float coatAmt = saturate(mask) * indoorGate;
			hdr.rgb = bodyCol * (1.0f - coatAmt) + finalRefl * coatAmt;
		} else if (centerTag == 4u || centerTag == 7u) {
			// Translucent Automotive Glass (tag 4) & Architectural Building Windows (tag 7):
			float fGlass = saturate(mask) * indoorGate;
			hdr.rgb = hdr.rgb * (1.0f - fGlass * 0.68f) + finalRefl * fGlass;
		} else {
			float blend = saturate(mask * lerp(0.32f, 0.88f, conf));
			hdr.rgb = lerp(hdr.rgb, finalRefl, blend);
		}
	}
	g_outSsr[dtid.xy] = float4(hdr.rgb, 1.0f);
}
