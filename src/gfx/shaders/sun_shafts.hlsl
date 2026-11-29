// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Volumetric Sun Shafts (3D CSM-Occluded God-Rays + Volumetric Haze) & Night Neon Emissive Glow / Radiance Bounce
// Entry points:
//   ps_volumetric_shafts   (half-res 3D raymarch against real 2-cascade CSM + screen-space occlusion fallback)
//   ps_volumetric_blur     (half-res separable depth-aware bilateral blur, zero halo bleed)
//   ps_neon_extract        (quarter-res 3D-only saturated emissive extraction for night neon/lamps/headlights)
//   ps_neon_blur           (quarter-res wide separable Gaussian glow + local radiance bounce field)
//   ps_volumetric_composite(full-res linear HDR composite of shafts + neon bounce into 3D world buffer)

Texture2D<float4>      world3dTex  : register(t0);
Texture2D<float>       linDepthTex : register(t1);
Texture2D<float>       rawDepthTex : register(t2);
Texture2DArray<float>  csmTex      : register(t3);
Texture2D<float4>      volTex      : register(t4);
Texture2D<float4>      neonTex     : register(t5);
Texture2D<float4>      matMaskTex  : register(t6);

SamplerState           smpPoint     : register(s0);
SamplerState           smpLinear    : register(s1);
SamplerComparisonState smpShadowCmp : register(s2);

cbuffer VolNeonParams : register(b0) {
	row_major float4x4 invViewProj;
	row_major float4x4 viewProj;
	row_major float4x4 csmLightVP[2];
	float3 camPosW;       float nearZ;
	float3 sunDirW;       float farZ;
	float2 invRes;        float2 blurDir;      // blurDir = (invW, 0) or (0, invH)
	float4 csmParams;     // x = hasCsm, y = invCsmRes, z = split0, w = split1
	float4 fxParams;      // x = sunShaftsStr, y = neonGlowStr, z = rain, w = wetRoads
	float4 envParams;     // x = dayFactor, y = nightFactor, z = inInterior, w = compareSplitNorm
	float4 skyTint;       // rgb = horizon/sky fog tint, a = weatherFog
};

static const float PI = 3.14159265359;

float Luma(float3 c)
{
	return dot(c, float3(0.2126, 0.7152, 0.0722));
}

float3 ToLinear(float3 srgb)
{
	float3 c = saturate(srgb);
	return c * (c * (c * 0.305306011 + 0.682171111) + 0.012522878);
}

float3 ToSrgb(float3 lin)
{
	float3 c = max(lin, 0.0);
	float3 s1 = sqrt(c);
	float3 s2 = sqrt(s1);
	float3 s3 = sqrt(s2);
	return saturate(0.585122381 * s1 + 0.783140355 * s2 - 0.368262736 * s3);
}

float InterleavedGradientNoise(float2 px)
{
	return frac(52.9829189 * frac(dot(px, float2(0.06711056, 0.00583715))));
}

float3 PhysicalSunColor(float sunElev)
{
	float t = saturate((sunElev - 0.02) / 0.42);
	float3 lowSun  = float3(1.00, 0.42, 0.12);
	float3 midSun  = float3(1.00, 0.80, 0.50);
	float3 highSun = float3(1.00, 0.96, 0.88);
	return (t < 0.45) ? lerp(lowSun, midSun, t / 0.45) : lerp(midSun, highSun, (t - 0.45) / 0.55);
}

// Henyey-Greenstein Mie forward scattering phase function (normalized for artistic volume stability)
float PhaseHG(float cosTheta, float g)
{
	float g2 = g * g;
	float denom = max(1.0 + g2 - 2.0 * g * cosTheta, 0.08);
	return (1.0 - g2) / (4.0 * PI * pow(denom, 1.5));
}

float SampleCsmPoint(float3 pW)
{
	float vis = 1.0;
	float4 c0 = mul(float4(pW, 1.0), csmLightVP[0]);
	float2 uv0 = float2(c0.x * 0.5 + 0.5, 0.5 - c0.y * 0.5);
	if (uv0.x > 0.015 && uv0.x < 0.985 && uv0.y > 0.015 && uv0.y < 0.985 && c0.z > 0.0005 && c0.z < 0.9995) {
		vis = csmTex.SampleCmpLevelZero(smpShadowCmp, float3(uv0, 0.0), c0.z);
	} else {
		float4 c1 = mul(float4(pW, 1.0), csmLightVP[1]);
		float2 uv1 = float2(c1.x * 0.5 + 0.5, 0.5 - c1.y * 0.5);
		if (uv1.x > 0.015 && uv1.x < 0.985 && uv1.y > 0.015 && uv1.y < 0.985 && c1.z > 0.0005 && c1.z < 0.9995) {
			vis = csmTex.SampleCmpLevelZero(smpShadowCmp, float3(uv1, 1.0), c1.z);
		}
	}
	return vis;
}

// ============================================================================
// 1. Half-Res 3D Volumetric Sun Shafts (CSM-Occluded + Screen-Space Fallback)
// ============================================================================
float4 ps_volumetric_shafts(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
	float shaftStr = fxParams.x;
	if (shaftStr <= 0.001 || envParams.z > 0.5 || envParams.x <= 0.01)
		return float4(0.0, 0.0, 0.0, 0.0);

	float rain = fxParams.z;
	float sunActive = envParams.x * saturate(1.0 - rain * 0.80);
	if (sunActive <= 0.01) return float4(0.0, 0.0, 0.0, 0.0);

	float rawZ = rawDepthTex.SampleLevel(smpPoint, uv, 0).r;
	float linZ = linDepthTex.SampleLevel(smpPoint, uv, 1).r;
	bool  isSky = (rawZ >= 0.99985);

	float4 clipP = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, min(rawZ, 0.9995), 1.0);
	float4 wpH   = mul(clipP, invViewProj);
	float3 wp    = wpH.xyz * rcp(max(abs(wpH.w), 1e-5));
	float3 toPt  = wp - camPosW;
	float  dist  = length(toPt);
	float3 Vdir  = toPt * rcp(max(dist, 1e-4));

	float3 sunDir = normalize(sunDirW);
	float  cosTheta = dot(Vdir, sunDir);
	// Golden hour boosts warm volumetric scattering while midday stays crisp & subtle
	float  goldenBoost = 1.0 + 1.15 * (1.0 - smoothstep(0.14, 0.45, sunDir.z));
	float  phase = PhaseHG(cosTheta, 0.68) * 1.10 + PhaseHG(cosTheta, 0.25) * 0.35 + 0.04;
	phase = min(phase, 1.55);

	float3 sunCol = PhysicalSunColor(sunDir.z);
	float  jitter = InterleavedGradientNoise(pos.xy);
	float  shaftVal = 0.0;

	if (csmParams.x > 0.5) {
		// Real 3D CSM-occluded volumetric raymarch (works at ANY camera angle, even with sun off-screen!)
		float maxMarch = isSky ? 115.0 : min(dist, 115.0);
		float startDist = 2.5;
		if (maxMarch > startDist + 0.5) {
			static const int kSteps = 24;
			float span = maxMarch - startDist;
			float accumLit = 0.0;
			float accumTot = 0.0;

			[loop]
			for (int i = 0; i < kSteps; ++i) {
				float f = ((float)i + jitter) / (float)kSteps;
				// Mild quadratic bias: denser near buildings/palms, still reaches distant canyons
				float t = startDist + span * (f * f * 0.45 + f * 0.55);
				float3 pW = camPosW + Vdir * t;

				// Physical height-attenuated urban atmospheric haze (thicker near street level)
				float relH = max(pW.z - (camPosW.z - 4.0), 0.0);
				float density = exp(-relH * 0.025) * (1.0 + skyTint.a * 0.70);
				float vis = SampleCsmPoint(pW);
				accumLit += vis * density;
				accumTot += density;
			}

			float avgVis = accumLit / max(accumTot, 1e-4);
			// Optical depth increases smoothly with distance through sunlit air (preserves foreground punch!)
			float optDepth = (1.0 - exp(-maxMarch * (0.0072 + skyTint.a * 0.005))) * smoothstep(5.0, 24.0, maxMarch);
			// Emphasize contrast between sunlit shafts and shadowed alleys so rays read crisply without milky haze!
			float shaftContrast = pow(saturate(avgVis), 1.55);
			shaftVal = shaftContrast * optDepth * phase * goldenBoost * 0.19;
		}
	} else {
		// Fallback screen-space crepuscular rays when CSM is disabled
		float4 sunClip = mul(float4(camPosW + sunDir * 500.0, 1.0), viewProj);
		if (sunClip.w > 0.01 && cosTheta > 0.15) {
			float2 sunUv = float2(sunClip.x / sunClip.w * 0.5 + 0.5, 0.5 - sunClip.y / sunClip.w * 0.5);
			float2 delta = (sunUv - uv);
			float  dLen  = length(delta);
			float  clampedLen = min(dLen, 0.75);
			float2 stepUv = (delta / max(dLen, 1e-4)) * (clampedLen / 20.0);
			float  occ = 0.0;
			float  decay = 1.0;
			float2 curUv = uv + stepUv * jitter;
			[unroll]
			for (int i = 0; i < 20; ++i) {
				if (all(curUv >= 0.0) && all(curUv <= 1.0)) {
					float rz = rawDepthTex.SampleLevel(smpPoint, curUv, 0).r;
					occ += (rz >= 0.9995 ? 1.0 : 0.0) * decay;
				}
				curUv += stepUv;
				decay *= 0.93;
			}
			shaftVal = (occ / 12.0) * smoothstep(0.15, 0.75, cosTheta) * goldenBoost * 0.32;
		}
	}

	float3 volRgb = sunCol * (shaftVal * shaftStr * sunActive);
	// Softly blend subtle warm horizon haze so distant silhouettes feel atmospheric
	float3 hazeCol = lerp(ToLinear(skyTint.rgb), sunCol, 0.35);
	volRgb = lerp(volRgb, volRgb * 0.75 + hazeCol * (shaftVal * shaftStr * sunActive * 0.35), 0.35);
	return float4(max(volRgb, 0.0), linZ);
}

// ============================================================================
// 2. Half-Res Separable Depth-Aware Bilateral Blur (Zero Halo Bleed!)
// ============================================================================
float4 ps_volumetric_blur(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
	float4 center = volTex.SampleLevel(smpPoint, uv, 0);
	float  centerZ = center.a;
	float3 sumRgb = center.rgb * 0.24;
	float  sumW   = 0.24;

	static const float kOfs[4] = { -3.0, -1.5, 1.5, 3.0 };
	static const float kWts[4] = { 0.14, 0.24, 0.24, 0.14 };
	float depthTol = max(centerZ * 0.14, 2.5);

	[unroll]
	for (int i = 0; i < 4; ++i) {
		float2 suv = saturate(uv + blurDir * kOfs[i]);
		float4 s = volTex.SampleLevel(smpLinear, suv, 0);
		float dz = abs(s.a - centerZ);
		float dw = exp(-(dz * dz) / (depthTol * depthTol + 1e-4));
		float w = kWts[i] * dw;
		sumRgb += s.rgb * w;
		sumW   += w;
	}
	return float4(sumRgb / max(sumW, 1e-4), centerZ);
}

// ============================================================================
// 3. Quarter-Res 3D-Only Night Neon & Emissive Extraction
// ============================================================================
float4 ps_neon_extract(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
	float neonStr = fxParams.y;
	float nightF  = envParams.y;
	if (neonStr <= 0.001 || nightF <= 0.02)
		return float4(0.0, 0.0, 0.0, 0.0);

	// Full 4x4 full-res box coverage via 4 hardware bilinear taps at +-1.0 full-res px
	// (eliminates 75% blind-hole pixel skipping that caused small streetlamps & colored lights to strobe on/off!)
	float2 h = invRes * 1.0;
	float2 offs[4] = { float2(-h.x, -h.y), float2(h.x, -h.y), float2(-h.x, h.y), float2(h.x, h.y) };
	float  rz0 = rawDepthTex.SampleLevel(smpPoint, uv + offs[0], 0).r;
	float  rz1 = rawDepthTex.SampleLevel(smpPoint, uv + offs[1], 0).r;
	float  rz2 = rawDepthTex.SampleLevel(smpPoint, uv + offs[2], 0).r;
	float  rz3 = rawDepthTex.SampleLevel(smpPoint, uv + offs[3], 0).r;
	// Reject pure sky cells only when ALL 4 corners are sky (prevents lamp bulbs silhouetted against sky from strobing)
	if (min(min(rz0, rz1), min(rz2, rz3)) >= 0.99985)
		return float4(0.0, 0.0, 0.0, 0.0);

	float3 accum = 0.0;
	[unroll]
	for (int i = 0; i < 4; ++i) {
		float2 suv = uv + offs[i];
		// Never extract white-clothed pedestrians as glowing lamps!
		float mCode = matMaskTex.SampleLevel(smpPoint, suv, 0).a;
		if (mCode > 0.38) continue;

		float3 c = world3dTex.SampleLevel(smpLinear, suv, 0).rgb;
		float  mx = max(c.r, max(c.g, c.b));
		float  mn = min(c.r, min(c.g, c.b));
		float  chroma = mx - mn;
		float  luma   = Luma(c);

		// Two physical night emissive classes (smooth thresholds to avoid binary flicker):
		float neonMask = smoothstep(0.20, 0.52, chroma) * smoothstep(0.26, 0.62, mx);
		float lampMask = smoothstep(0.84, 0.98, luma);

		float emissiveW = max(neonMask * 1.25, lampMask * 0.62);
		if (emissiveW > 0.005) {
			float3 lin = ToLinear(c);
			float linLuma = Luma(lin);
			float3 vivid = max(lerp(linLuma.xxx, lin, 1.32), 0.0);
			accum += vivid * emissiveW;
		}
	}

	return float4(accum * (0.25 * neonStr * nightF), 1.0);
}

// ============================================================================
// 4. Quarter-Res Wide Separable Neon Radiance Blur (Soft Aura + Local Bounce!)
// ============================================================================
float4 ps_neon_blur(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
	// 9-tap wide Gaussian covering ~12 quarter-res px (= ~48 full-res px radiance pool!)
	static const float kOfs[9] = { -10.5, -7.5, -5.0, -2.5, 0.0, 2.5, 5.0, 7.5, 10.5 };
	static const float kWts[9] = { 0.032, 0.072, 0.125, 0.175, 0.192, 0.175, 0.125, 0.072, 0.032 };

	float3 sum = 0.0;
	[unroll]
	for (int i = 0; i < 9; ++i) {
		float2 suv = saturate(uv + blurDir * kOfs[i]);
		sum += neonTex.SampleLevel(smpLinear, suv, 0).rgb * kWts[i];
	}
	return float4(sum, 1.0);
}

// ============================================================================
// 5. Full-Res Linear Composite into 3D World Buffer (Zero HUD Bleed!)
// ============================================================================
float4 ps_volumetric_composite(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
	float3 baseSrgb = world3dTex.SampleLevel(smpPoint, uv, 0).rgb;
	if (envParams.w >= 0.0 && uv.x < envParams.w)
		return float4(baseSrgb, 1.0);

	float3 litLin = ToLinear(baseSrgb);
	float  rawZ   = rawDepthTex.SampleLevel(smpPoint, uv, 0).r;
	bool   isSky  = (rawZ >= 0.99985);

	// 1) Volumetric Sun Shafts (depth-weighted bilateral 2x2 upsample from half-res)
	if (fxParams.x > 0.001 && envParams.z < 0.5 && envParams.x > 0.01) {
		float  linZ = linDepthTex.SampleLevel(smpPoint, uv, 0).r;
		float2 hOfs = invRes * 0.75;
		float2 offs[4] = { float2(-hOfs.x, -hOfs.y), float2(hOfs.x, -hOfs.y), float2(-hOfs.x, hOfs.y), float2(hOfs.x, hOfs.y) };
		float3 volSum = 0.0;
		float  wSum   = 0.0;
		float  tol    = max(linZ * 0.15, 2.5);
		[unroll]
		for (int i = 0; i < 4; ++i) {
			float4 s = volTex.SampleLevel(smpLinear, saturate(uv + offs[i]), 0);
			float dz = abs(s.a - linZ);
			float w  = exp(-(dz * dz) / (tol * tol + 1e-4)) + 0.02;
			volSum += s.rgb * w;
			wSum   += w;
		}
		float3 shafts = volSum / max(wSum, 1e-4);
		// Soft filmic roll-off so sunbeams never clip bright white walls/sky
		litLin += shafts * (1.0 / (1.0 + litLin * 0.45));
	}

	// 2) Night Neon Emissive Aura + Local Colored Radiance Bounce onto nearby surfaces
	if (fxParams.y > 0.001 && envParams.y > 0.02) {
		float3 neonWide = neonTex.SampleLevel(smpLinear, uv, 0).rgb;
		float  wetBoost = max(fxParams.z, fxParams.w);
		if (isSky) {
			// Subtle atmospheric glow bleeding off top of neon towers into night sky
			litLin += neonWide * 0.18;
		} else {
			// Direct atmospheric emissive glow + surface-albedo-modulated colored light bounce!
			float3 bounce = litLin * neonWide * (0.65 + 0.75 * wetBoost);
			float3 aura   = neonWide * (0.28 + 0.14 * wetBoost);
			litLin += (aura + bounce) * (1.0 / (1.0 + litLin * 0.65));
		}
	}

	return float4(saturate(ToSrgb(litLin)), 1.0);
}
