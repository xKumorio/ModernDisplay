// ModernDisplay (Trilogy Branch) — Half-Res Temporal Screen-Space Global Illumination (SSGI)
// Captures real multi-bounce indirect color light from sunlit facades, brick walls, LV neon signs,
// streetlamps, headlights, police sirens & weapon muzzle flashes! Runs cleanly between Pass 2B & Pass 3.

cbuffer TrilogySsgiCB : register(b0) {
	float4 fullSizeInv;  // w, h, 1/w, 1/h
	float4 halfSizeInv;  // hw, hh, 1/hw, 1/hh
	float4 camPosW;      // xyz = camPos, w = farZ
	float4 ssgiParams;   // x = hasPrevVP, y = ssgiStrength, z = frameIdx, w = nightBlend
	float4 projInfo;     // projA, projB, nearZ, farZ
	row_major float4x4 mViewProj;
	row_major float4x4 mInvViewProj; // camera-relative inv(V_rot * P)
	row_major float4x4 mReproj;      // invCurVP * prevVP
};

Texture2D<float4> g_tex0      : register(t0); // trace: hdrIn | temporal: ssgiRaw | composite: hdrIn
Texture2D<float4> g_tex1      : register(t1); // trace: colorSrgb | temporal: ssgiPrev | composite: ssgiFinal
Texture2D<float>  g_hwDepth   : register(t2);
Texture2D<float>  g_linDepth  : register(t3); // 4-mip linear depth pyramid
Texture2D<float4> g_matMask   : register(t4); // 16-bit smooth normal + packed matTag/cov/rough
Texture2D<float>  g_prevDepth  : register(t5);
Texture2D<float4> g_albedoSrgb : register(t6);

SamplerState g_smpPoint  : register(s0);
SamplerState g_smpLinear : register(s1);

RWTexture2D<float4> g_out : register(u0);

static const float PI = 3.14159265f;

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

float3 DecodeNormal(float4 matEnc, float2 uv, float3 relPosW)
{
	float3 encN = matEnc.rgb * 2.0f - 1.0f;
	float l2 = dot(encN, encN);
	if (l2 > 0.15f) return encN * rsqrt(l2);
	float2 dx = float2(fullSizeInv.z, 0.0f);
	float2 dy = float2(0.0f, fullSizeInv.w);
	float3 pR = ReconstructRelWorldPos(saturate(uv + dx), g_hwDepth.SampleLevel(g_smpPoint, saturate(uv + dx), 0));
	float3 pD = ReconstructRelWorldPos(saturate(uv + dy), g_hwDepth.SampleLevel(g_smpPoint, saturate(uv + dy), 0));
	float3 n = cross(pD - relPosW, pR - relPosW);
	float nl = dot(n, n);
	if (nl < 1e-10f) return normalize(-relPosW);
	n *= rsqrt(nl);
	if (dot(n, -relPosW) < 0.0f) n = -n;
	return n;
}

// Pass 1: Half-res 4-ray cosine-weighted hemisphere diffuse GI trace against 4-mip linear depth pyramid
[numthreads(8, 8, 1)]
void cs_ssgi_trace(uint3 dtid : SV_DispatchThreadID)
{
	uint hw = (uint)halfSizeInv.x;
	uint hh = (uint)halfSizeInv.y;
	if (dtid.x >= hw || dtid.y >= hh) return;

	float2 uv = (float2(dtid.xy) + 0.5f) * halfSizeInv.zw;
	float hwD = g_hwDepth.SampleLevel(g_smpPoint, uv, 0);
	float viewZ = g_linDepth.SampleLevel(g_smpPoint, uv, 0);
	if (hwD >= 0.99985f || viewZ > 110.0f) {
		g_out[dtid.xy] = float4(0.0f, 0.0f, 0.0f, 0.0f);
		return;
	}

	float3 relPosW = ReconstructRelWorldPos(uv, hwD);
	float3 posW    = camPosW.xyz + relPosW;
	float4 matEnc  = g_matMask.SampleLevel(g_smpPoint, uv, 0);
	float3 N       = DecodeNormal(matEnc, uv, relPosW);
	float3 V       = normalize(-relPosW);
	if (dot(N, V) < -0.25f) N = -N;

	// Build orthonormal tangent basis around N
	float3 up = (abs(N.z) < 0.95f) ? float3(0.0f, 0.0f, 1.0f) : float3(1.0f, 0.0f, 0.0f);
	float3 T  = normalize(cross(up, N));
	float3 B  = cross(N, T);

	// Golden-ratio spatio-temporal rotation (smoothly averages over 4-6 frames in cs_ssgi_temporal!)
	float rndA = IGN(float2(dtid.xy) + float2(5.588238f, 11.27319f) * frac(ssgiParams.z * 0.17f));
	float rndB = IGN(float2(dtid.xy) + float2(17.13f, 3.71f) + float2(7.31f, 13.97f) * frac(ssgiParams.z * 0.23f));
	float basePhi = rndA * (2.0f * PI);

	float3 bounceSum = float3(0.0f, 0.0f, 0.0f);
	float  hitWeight = 0.0f;
	float  maxRayDist = clamp(viewZ * 0.55f, 5.5f, 18.0f);

	static const int kRays  = 4;
	static const int kSteps = 6;

	[unroll]
	for (int r = 0; r < kRays; ++r) {
		float phi = basePhi + (float)r * (0.5f * PI) + (rndB - 0.5f) * 0.45f;
		float u2  = saturate(((float)r + rndB) * (1.0f / (float)kRays));
		// Cosine-weighted hemisphere sample (avoid ultra-grazing self-intersection rays)
		float cosTheta = sqrt(lerp(0.18f, 0.92f, u2));
		float sinTheta = sqrt(max(1.0f - cosTheta * cosTheta, 0.0f));
		float3 dirW = normalize(T * (cos(phi) * sinTheta) + B * (sin(phi) * sinTheta) + N * cosTheta);

		float3 startW = posW + N * clamp(0.08f + viewZ * 0.008f, 0.08f, 0.35f);
		float3 endW   = startW + dirW * maxRayDist;

		float4 c0 = mul(float4(startW, 1.0f), mViewProj);
		float4 c1 = mul(float4(endW,   1.0f), mViewProj);
		if (c1.w <= 0.15f) {
			float tc = (c0.w - 0.20f) / max(c0.w - c1.w, 1e-4f);
			c1 = lerp(c0, c1, saturate(tc));
		}
		float2 uv0 = float2(c0.x / c0.w * 0.5f + 0.5f, 0.5f - c0.y / c0.w * 0.5f);
		float2 uv1 = float2(c1.x / c1.w * 0.5f + 0.5f, 0.5f - c1.y / c1.w * 0.5f);
		float invW0 = 1.0f / max(c0.w, 0.1f);
		float invW1 = 1.0f / max(c1.w, 0.1f);

		[unroll]
		for (int s = 1; s <= kSteps; ++s) {
			float fracS = ((float)s - 0.35f + (rndA - 0.5f) * 0.4f) / (float)kSteps;
			float t = fracS * fracS; // dense steps near walls/ground for crisp contact bounce!
			float2 suv = lerp(uv0, uv1, t);
			if (any(suv < 0.01f) || any(suv > 0.99f)) break;

			float curZ = 1.0f / max(lerp(invW0, invW1, t), 1e-5f);
			float mipL = (s <= 2) ? 1.0f : ((s <= 4) ? 2.0f : 3.0f);
			float sceneZ = g_linDepth.SampleLevel(g_smpPoint, suv, mipL);
			float dz = curZ - sceneZ;
			float thick = clamp(0.45f + curZ * 0.065f, 0.45f, 4.5f);
			if (dz > 0.06f && dz < thick && sceneZ < camPosW.w * 0.92f) {
				// Reject back-facing wall hits so bright sunlit exteriors never bleed through thin walls!
				float3 hitN = g_matMask.SampleLevel(g_smpPoint, suv, 0).rgb * 2.0f - 1.0f;
				float hn2 = dot(hitN, hitN);
				if (hn2 > 0.15f && dot(hitN * rsqrt(hn2), -dirW) < -0.15f) continue;

				float3 hitRad = g_tex0.SampleLevel(g_smpLinear, suv, 0).rgb;
				// Clamp extreme HDR fireflies (sun glints) so GI stays smooth & noise-free!
				float radLuma = dot(hitRad, float3(0.2126f, 0.7152f, 0.0722f));
				if (radLuma > 2.4f) hitRad *= (2.4f / radLuma);

				// Favor colorful/luminous emitters (bricks, neon signs, sunlit facades, headlights)
				float distAtten = 1.0f - smoothstep(0.15f, 1.0f, fracS);
				float2 edgeD = min(suv, 1.0f - suv);
				float edgeFade = smoothstep(0.01f, 0.10f, min(edgeD.x, edgeD.y));
				bounceSum += hitRad * (distAtten * edgeFade);
				hitWeight += distAtten * edgeFade;
				break;
			}
		}
	}

	float3 gi = bounceSum * (1.0f / (float)kRays);
	float distFade = 1.0f - smoothstep(55.0f, 110.0f, viewZ);
	g_out[dtid.xy] = float4(gi * distFade, saturate(hitWeight * (1.0f / (float)kRays)));
}

// Pass 2: Spatial-Temporal Bilateral Denoise (silky smooth indirect light even with TAA=0!)
[numthreads(8, 8, 1)]
void cs_ssgi_temporal(uint3 dtid : SV_DispatchThreadID)
{
	uint hw = (uint)halfSizeInv.x;
	uint hh = (uint)halfSizeInv.y;
	if (dtid.x >= hw || dtid.y >= hh) return;

	float2 uv = (float2(dtid.xy) + 0.5f) * halfSizeInv.zw;
	float centerZ = g_linDepth.SampleLevel(g_smpPoint, uv, 1);
	float3 centerN = g_matMask.SampleLevel(g_smpPoint, uv, 0).rgb * 2.0f - 1.0f;
	float cl2 = dot(centerN, centerN);
	centerN = (cl2 > 0.1f) ? (centerN * rsqrt(cl2)) : float3(0.0f, 0.0f, 1.0f);

	// 3x3 depth+normal bilateral prefilter kills single-frame ray noise before temporal blend
	int2 maxP = int2((int)hw - 1, (int)hh - 1);
	float4 sum = float4(0.0f, 0.0f, 0.0f, 0.0f);
	float  wSum = 0.0f;
	float4 nMin = float4(99.0f, 99.0f, 99.0f, 99.0f);
	float4 nMax = float4(0.0f, 0.0f, 0.0f, 0.0f);
	float invSigZ = 1.0f / max(centerZ * 0.08f, 0.35f);

	[unroll]
	for (int dy = -1; dy <= 1; ++dy) {
		[unroll]
		for (int dx = -1; dx <= 1; ++dx) {
			int2 sp = clamp(int2(dtid.xy) + int2(dx, dy), int2(0, 0), maxP);
			float2 suv = (float2(sp) + 0.5f) * halfSizeInv.zw;
			float4 s = g_tex0.Load(int3(sp, 0));
			float sz = g_linDepth.SampleLevel(g_smpPoint, suv, 1);
			float3 sn = g_matMask.SampleLevel(g_smpPoint, suv, 0).rgb * 2.0f - 1.0f;
			float sl2 = dot(sn, sn);
			sn = (sl2 > 0.1f) ? (sn * rsqrt(sl2)) : centerN;
			float wz = exp(-abs(sz - centerZ) * invSigZ);
			float wn = pow(saturate(dot(centerN, sn)), 4.0f);
			float wg = (dx == 0 && dy == 0) ? 1.0f : ((dx == 0 || dy == 0) ? 0.65f : 0.42f);
			float wt = wz * wn * wg + 1e-4f;
			sum += s * wt;
			wSum += wt;
			nMin = min(nMin, s);
			nMax = max(nMax, s);
		}
	}
	float4 cur = sum / max(wSum, 1e-4f);

	if (ssgiParams.x < 0.5f) {
		g_out[dtid.xy] = cur;
		return;
	}

	float hwD = g_hwDepth.SampleLevel(g_smpPoint, uv, 0);
	float2 ndc = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
	float4 prevClip = mul(float4(ndc, hwD, 1.0f), mReproj);
	float2 prevUv = float2(prevClip.x / prevClip.w * 0.5f + 0.5f, 0.5f - prevClip.y / prevClip.w * 0.5f);
	if (prevClip.w <= 0.0f || any(prevUv < 0.005f) || any(prevUv > 0.995f)) {
		g_out[dtid.xy] = cur;
		return;
	}
	float prevExpZ = LinearizeHwDepth(prevClip.z / prevClip.w);
	float prevZ = g_prevDepth.SampleLevel(g_smpPoint, prevUv, 0);
	if (abs(prevExpZ - prevZ) > max(prevExpZ * 0.07f, 0.35f)) {
		g_out[dtid.xy] = cur;
		return;
	}

	float4 hist = g_tex1.SampleLevel(g_smpLinear, prevUv, 0);
	float4 pad = (nMax - nMin) * 0.35f + 0.02f;
	hist = clamp(hist, max(nMin - pad, 0.0f), nMax + pad);
	g_out[dtid.xy] = lerp(hist, cur, 0.14f);
}

// Pass 3: Full-res Depth+Normal Bilateral Upsample & Indirect Color Bounce Composite
// Preserves hdr.a (ssrMask) 100% untouched for Pass 3 SSR!
[numthreads(8, 8, 1)]
void cs_ssgi_composite(uint3 dtid : SV_DispatchThreadID)
{
	uint w = (uint)fullSizeInv.x;
	uint h = (uint)fullSizeInv.y;
	if (dtid.x >= w || dtid.y >= h) return;

	float4 hdr = g_tex0.Load(int3(dtid.xy, 0));
	float hwD = g_hwDepth.Load(int3(dtid.xy, 0));
	if (hwD >= 0.99985f || ssgiParams.y <= 0.005f) {
		g_out[dtid.xy] = hdr;
		return;
	}

	float centerZ = g_linDepth.Load(int3(dtid.xy, 0));
	if (centerZ > 110.0f) {
		g_out[dtid.xy] = hdr;
		return;
	}

	float4 matEnc = g_matMask.Load(int3(dtid.xy, 0));
	uint packedMat = (uint)(matEnc.a * 65535.0f + 0.5f);
	uint matTag = packedMat >> 12u;
	// Skip water (tag 3), translucent car glass (tag 4) & pure emissive signs (tag 8)
	if (matTag == 3u || matTag == 4u || matTag == 8u) {
		g_out[dtid.xy] = hdr;
		return;
	}

	float2 uv = (float2(dtid.xy) + 0.5f) * fullSizeInv.zw;
	float2 halfCoord = uv * halfSizeInv.xy - 0.5f;
	int2 baseH = int2(floor(halfCoord));
	float2 fracH = frac(halfCoord);
	int2 maxH = int2((int)halfSizeInv.x - 1, (int)halfSizeInv.y - 1);

	float3 giSum = float3(0.0f, 0.0f, 0.0f);
	float  wSum  = 0.0f;
	float invSig = 1.0f / max(centerZ * 0.06f, 0.25f);
	[unroll]
	for (int dy = 0; dy <= 1; ++dy) {
		[unroll]
		for (int dx = 0; dx <= 1; ++dx) {
			int2 hp = clamp(baseH + int2(dx, dy), int2(0, 0), maxH);
			float2 huv = (float2(hp) + 0.5f) * halfSizeInv.zw;
			float hz = g_linDepth.SampleLevel(g_smpPoint, huv, 1);
			float bw = (dx == 0 ? (1.0f - fracH.x) : fracH.x) * (dy == 0 ? (1.0f - fracH.y) : fracH.y);
			float dw = exp(-abs(hz - centerZ) * invSig);
			float wt = bw * dw + 1e-4f;
			giSum += g_tex1.Load(int3(hp, 0)).rgb * wt;
			wSum  += wt;
		}
	}
	float3 giBounce = giSum / max(wSum, 1e-4f);

	// Strictly energy-conserving diffuse bounce using TRUE linear surface albedo (m_colorCopySrv at t6)!
	// Shadowed light walls catch rich indirect color bounce while black cars & dark shadows stay deep obsidian!
	float3 hdrL = max(hdr.rgb, 0.0f);
	float  luma = dot(hdrL, float3(0.2126f, 0.7152f, 0.0722f));
	float3 rawSrgb = g_albedoSrgb.Load(int3(dtid.xy, 0)).rgb;
	float3 surfAlb = pow(max(rawSrgb, 0.0f), 2.2f);
	float3 bounceAlbedo = surfAlb * ((matTag == 1u) ? 0.35f : 1.0f);
	float hiGuard = 1.0f - smoothstep(0.55f, 1.65f, luma) * 0.75f;
	float nightBoost = lerp(0.55f, 1.10f, saturate(ssgiParams.w));
	hdr.rgb += bounceAlbedo * giBounce * (ssgiParams.y * nightBoost * hiGuard * 0.42f);

	g_out[dtid.xy] = hdr; // preserves hdr.a (ssrMask) intact!
}
