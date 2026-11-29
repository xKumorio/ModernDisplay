// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Unified D3D11 World Lighting & Atmosphere Pass (ps_5_0, MRT: full + 3D-only)
//   1. Weather-lit photographic cloud layers (sky pixels only)
//   2. Screen-Space Sun Contact Shadows (SSS, jittered Z-buffer raymarch, 0% CPU)
//   3. Procedural PBR Micro-Relief Normals + Cook-Torrance GGX Specular
//   4. Deferred Dynamic Point Lights (live GTA:SA CPointLights, diffuse + GGX specular)

Texture2D<float4> fullTex     : register(t0);
Texture2D<float4> world3dTex  : register(t1);
Texture2D<float>  linDepthTex : register(t2);
Texture2D<float>  rawDepthTex : register(t3);

Texture2DArray<float2> skyLayers : register(t4);
Texture2DArray<float>  csmTex    : register(t5);
Texture2D<float4>      matMaskTex: register(t6);

SamplerState           smpPoint     : register(s0);
SamplerState           smpLinear    : register(s1);
SamplerComparisonState smpShadowCmp : register(s2);

cbuffer WorldLightParams : register(b0) {
	row_major float4x4 invViewProj;
	row_major float4x4 viewProj;
	float3 camPosW;      float nearZ;
	float2 invRes;       float farZ;          float cloudTurn;
	float3 sunDirW;      float sunShadowStr;
	float3 sunColor;     float pbrStr;
	float3 skyTop;       float skyCloudStr;
	float3 skyBot;       float dynLightStr;
	float  rain;         float weatherFog;    float cloudCoverage; float compareSplitNorm;
	uint   flags;        uint  pointLightCount; float wetRoads;    float clockHours;
	float4 lightPosRad[16];
	float4 lightColInt[16];
	row_major float4x4 csmLightVP[2];
	float4 csmParams;      // x = csmStrength, y = invRes, z = split0, w = split1
	float4 csmTexelWorld;  // x = worldTexel0, y = worldTexel1, z = carPbrStr, w = winReflStr
};

struct PSOut {
	float4 full    : SV_Target0;
	float4 world3d : SV_Target1;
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

float3 ReconstructWorldPos(float2 uv, float rawZ)
{
	float4 clipPos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, rawZ, 1.0);
	float4 wp = mul(clipPos, invViewProj);
	return wp.xyz / max(abs(wp.w), 1e-5);
}

// Physically accurate sun color from solar elevation (zero timecycle garbage tint)
float3 PhysicalSunColor(float sunElev)
{
	float t = saturate((sunElev - 0.02) / 0.42);
	float3 lowSun  = float3(1.00, 0.38, 0.11);
	float3 midSun  = float3(1.00, 0.82, 0.56);
	float3 highSun = float3(1.00, 0.97, 0.92);
	return (t < 0.45) ? lerp(lowSun, midSun, t / 0.45) : lerp(midSun, highSun, (t - 0.45) / 0.55);
}

// Cloud coverage and lighting derived from Poly Haven's CC0 Kloofendal 48d
// Partly Cloudy (Pure Sky) and Overcast Soil (Pure Sky) panoramas.
float3 RenderSkyAndClouds(float3 nativeSky, float3 V, float strength)
{
	float elevation = saturate(V.z);
	float daylight = smoothstep(5.0, 7.2, clockHours) * (1.0 - smoothstep(18.6, 20.9, clockHours));
	float dusk = max(1.0 - smoothstep(0.2, 1.8, abs(clockHours - 6.2)),
	                 1.0 - smoothstep(0.2, 1.8, abs(clockHours - 19.3)));
	float3 sun = normalize(sunDirW);
	float towardsSun = saturate(dot(V, sun));
	float horizon = exp2(-4.8 * elevation);
	float storm = saturate(max(rain, cloudCoverage * 0.64) + weatherFog * 0.26);
	float u = frac(atan2(V.y, V.x + 1e-8) / (2.0 * PI) + 0.75 + cloudTurn);
	float v = acos(elevation) * (2.0 / PI);
	// Texture footprint expands in longitude at the pole. Avoid a derivative
	// discontinuity where the panorama wraps around.
	float lod = max(0, log2(2048.0 * invRes.y / max(1.5, 6.0 * length(V.xy))));
	float2 clouds = skyLayers.SampleLevel(smpLinear, float3(u, v, 0), lod);
	float3 zenith = lerp(float3(.087,.11,.165), float3(.19,.43,.69), daylight);
	float3 rim = lerp(float3(.15,.17,.215), float3(.73,.82,.88), daylight);
	zenith = lerp(zenith, float3(.19,.25,.43), dusk * .74);
	rim = lerp(rim, lerp(float3(.76,.56,.56), float3(.98,.66,.40), towardsSun), dusk * .92);
	float3 clear = lerp(zenith, rim, horizon);
	clear += float3(.15,.115,.075) * pow(towardsSun, 16) * daylight;
	float3 shade = lerp(float3(.115,.14,.19), float3(.55,.62,.72), daylight);
	float3 light = lerp(float3(.23,.265,.32), float3(.99,.985,.96), daylight);
	shade = lerp(shade, float3(.42,.39,.51), dusk * .83);
	light = lerp(light, float3(1.0,.72,.53), dusk * .91);
	float3 bank = lerp(shade, light, clouds.y);
	float3 color = lerp(clear, bank, clouds.x);
	if (storm > .002) {
		float density = skyLayers.SampleLevel(smpLinear, float3(frac(u + .31), v, 1), lod).r;
		float3 overcast = lerp(float3(.30,.365,.445), float3(.795,.82,.83), density);
		overcast = lerp(overcast, float3(.61,.655,.70), horizon * .45);
		overcast *= lerp(.22, 1.0, daylight);
		color = lerp(color, overcast, smoothstep(.07,.96,storm));
	}
	// Keep the native moon, stars and solar core on clear nights and days.
	float celestial = smoothstep(.68,.97, Luma(nativeSky)) * (1.0 - daylight);
	color += float3(1.0,.86,.62) * smoothstep(.99979,.99996,towardsSun) * daylight * (1.0 - storm) * (1.0 - clouds.x);
	color = lerp(color, max(color,nativeSky), celestial * (1.0 - storm) * (1.0 - .8 * clouds.x));
	return lerp(nativeSky, saturate(color), strength * smoothstep(-.045,.035,V.z));
}

// Cook-Torrance GGX Specular BRDF
float3 SpecularGGX(float3 N, float3 V, float3 L, float roughness, float3 F0)
{
	float NdotL = saturate(dot(N, L));
	float NdotV = max(dot(N, V), 0.001);
	if (NdotL <= 0.0001) return 0.0;

	float3 H = normalize(V + L);
	float NdotH = saturate(dot(N, H));
	float VdotH = saturate(dot(V, H));

	float a = max(roughness * roughness, 0.02);
	float a2 = a * a;
	float d = (NdotH * NdotH) * (a2 - 1.0) + 1.0;
	float D = a2 / (PI * d * d + 1e-5);

	float k = (roughness + 1.0);
	k = (k * k) * 0.125;
	float G = (NdotV / (NdotV * (1.0 - k) + k)) * (NdotL / (NdotL * (1.0 - k) + k));

	float3 F = F0 + (1.0 - F0) * pow(1.0 - VdotH, 5.0);
	return (D * G * F) / (4.0 * NdotV * NdotL + 1e-4) * NdotL;
}

// 12-tap rotated Vogel-disk Hardware PCF evaluation on a single CSM cascade
float SampleCsmCascade(uint cascadeIdx, float3 wp, float3 N_geo, float3 shadowSunDir, float2 pixelPos, bool isPed)
{
	float texelW = (cascadeIdx == 0u) ? csmTexelWorld.x : csmTexelWorld.y;
	float3 biasedWp;
	if (isPed) {
		// Low-poly skinned peds are rasterized into CSM with CULL_NONE so they cast shadows on the ground/world.
		// Bias past ped torso/arm thickness (+0.65m along sunDir) so peds NEVER self-shadow their own flat
		// low-poly triangles while still cleanly receiving smooth cast shadows from roofs, buildings, and trees.
		biasedWp = wp + shadowSunDir * (texelW * 2.5 + 0.65);
	} else {
		float ndl = saturate(dot(N_geo, shadowSunDir));
		// Normal-offset bias proportional to texel size & grazing angle (eliminates acne without peter-panning!)
		float normBias = texelW * (1.25 + 2.2 * (1.0 - ndl));
		biasedWp = wp + N_geo * normBias + shadowSunDir * (texelW * 0.65);
	}

	float4 clipL = mul(float4(biasedWp, 1.0), csmLightVP[cascadeIdx]);
	float2 uvL = float2(clipL.x * 0.5 + 0.5, 0.5 - clipL.y * 0.5);
	float  zL  = clipL.z;
	if (any(uvL <= 0.004) || any(uvL >= 0.996) || zL <= 0.0001 || zL >= 0.9999)
		return 1.0;

	float angle = InterleavedGradientNoise(pixelPos) * (2.0 * PI);
	float filterRad = ((cascadeIdx == 0u) ? (isPed ? 2.20 : 1.65) : (isPed ? 2.65 : 2.15)) * csmParams.y;

	float vis = 0.0;
	static const int kTaps = 12;
	static const float kGoldenAngle = 2.39996323;
	[unroll]
	for (int i = 0; i < kTaps; ++i) {
		float r = sqrt(((float)i + 0.5) / (float)kTaps) * filterRad;
		float theta = (float)i * kGoldenAngle + angle;
		float2 ofs = float2(cos(theta), sin(theta)) * r;
		vis += csmTex.SampleCmpLevelZero(smpShadowCmp, float3(uvL + ofs, (float)cascadeIdx), zL);
	}
	return vis * (1.0 / (float)kTaps);
}

float ComputeCsmShadow(float3 wp, float3 N_geo, float3 N_shade, float linZ, float2 pixelPos, float3 sunDir, bool isPed)
{
	float split0 = csmParams.z;
	float split1 = csmParams.w;
	if (linZ >= split1) return 1.0;

	float3 shadowSunDir = normalize(float3(sunDir.x, sunDir.y, max(sunDir.z, 0.16)));
	float ndlFade = isPed ? 1.0 : smoothstep(-0.04, 0.14, dot(N_shade, shadowSunDir));
	if (ndlFade <= 0.001) return 1.0;

	// Check if point lies safely inside Cascade 0
	float4 c0Clip = mul(float4(wp, 1.0), csmLightVP[0]);
	float2 c0Uv = float2(c0Clip.x * 0.5 + 0.5, 0.5 - c0Clip.y * 0.5);
	float c0Edge = min(min(c0Uv.x, 1.0 - c0Uv.x), min(c0Uv.y, 1.0 - c0Uv.y));
	bool inC0 = (linZ < split0 && c0Edge > 0.025);

	float vis = 1.0;
	if (inC0) {
		float v0 = SampleCsmCascade(0u, wp, N_geo, shadowSunDir, pixelPos, isPed);
		float blend = max(smoothstep(split0 - 4.5, split0, linZ), 1.0 - smoothstep(0.025, 0.08, c0Edge));
		if (blend > 0.005) {
			float v1 = SampleCsmCascade(1u, wp, N_geo, shadowSunDir, pixelPos, isPed);
			vis = lerp(v0, v1, blend);
		} else {
			vis = v0;
		}
	} else {
		vis = SampleCsmCascade(1u, wp, N_geo, shadowSunDir, pixelPos, isPed);
	}

	float farFade = 1.0 - smoothstep(split1 - 18.0, split1, linZ);
	return lerp(1.0, vis, farFade * ndlFade);
}

// Screen-Space Sun Contact Shadows (16-step jittered Z-buffer raymarch)
// When CSM is already active, restrict strictly to tight short-range micro-contact grounding
// (eliminates long striped screen-space trails and angle-dependent shadow pop-in behind peds).
float ComputeScreenSpaceSunShadow(float3 wp, float3 N_geo, float linZ, float2 uv, float2 pixelPos, float3 sunDir, bool hasCsm)
{
	float3 raySunDir = hasCsm ? normalize(float3(sunDir.x, sunDir.y, max(sunDir.z, 0.16))) : sunDir;
	float NdotL = dot(N_geo, raySunDir);
	float maxDist = hasCsm ? 45.0 : 140.0;
	if (NdotL <= 0.04 || linZ > maxDist || linZ < nearZ + 0.15)
		return 1.0;

	float distFade    = hasCsm ? (1.0 - smoothstep(24.0, 45.0, linZ)) : (1.0 - smoothstep(85.0, 140.0, linZ));
	float maxRayWorld = hasCsm ? clamp(linZ * 0.025, 0.22, 0.85) : clamp(linZ * 0.14, 1.8, 12.0);
	float normalBias  = clamp(linZ * 0.0030, 0.022, 0.18);

	float3 startW = wp + N_geo * normalBias + raySunDir * (normalBias * 0.55);
	float3 endW   = startW + raySunDir * maxRayWorld;

	float4 clipStart = mul(float4(startW, 1.0), viewProj);
	float4 clipEnd   = mul(float4(endW,   1.0), viewProj);
	if (clipStart.w <= 0.05 || clipEnd.w <= 0.05)
		return 1.0;

	float2 uvStart = float2(clipStart.x / clipStart.w * 0.5 + 0.5, 0.5 - clipStart.y / clipStart.w * 0.5);
	float2 uvEnd   = float2(clipEnd.x   / clipEnd.w   * 0.5 + 0.5, 0.5 - clipEnd.y   / clipEnd.w   * 0.5);

	float2 uvDelta = uvEnd - uvStart;
	float  uvLen   = length(uvDelta / invRes);
	if (uvLen < 1.2) return 1.0;

	// Limit screen-space march length so contact rays stay tight and artifact-free
	float maxPx = hasCsm ? 18.0 : 96.0;
	if (uvLen > maxPx) {
		float s = maxPx / uvLen;
		uvEnd = uvStart + uvDelta * s;
		endW  = lerp(startW, endW, s);
		clipEnd = mul(float4(endW, 1.0), viewProj);
		if (clipEnd.w <= 0.05) return 1.0;
	}

	float startLinZ = clipStart.w;
	float endLinZ   = clipEnd.w;
	float jitter    = InterleavedGradientNoise(pixelPos);

	float shadow = 0.0;
	static const int kSteps = 16;
	[unroll]
	for (int i = 0; i < kSteps; ++i) {
		float t = ((float)i + 0.25 + jitter * 0.75) / (float)kSteps;
		// Quadratic distribution: dense near contact point, reaching out to buildings/cars
		float tQuad = t * t * 0.76 + t * 0.24;
		float2 suv = lerp(uvStart, uvEnd, tQuad);
		if (any(suv < 0.002) || any(suv > 0.998))
			break;

		float mip = (!hasCsm && tQuad > 0.55) ? 1.0 : 0.0;
		float sceneZ = linDepthTex.SampleLevel(smpPoint, suv, mip).r;

		// Perspective-correct linear depth along ray
		float rayZ = (startLinZ * endLinZ) / max(lerp(endLinZ, startLinZ, tQuad), 1e-4);
		float dz = rayZ - sceneZ;

		float minBias  = clamp(rayZ * 0.0022, 0.018, 0.24);
		float maxThick = hasCsm ? clamp(rayZ * 0.028, 0.16, 0.65) : clamp(rayZ * 0.075, 0.85, 6.0);

		if (dz > minBias && dz < maxThick) {
			float edgeFade  = smoothstep(0.0, 0.04, min(min(suv.x, 1.0 - suv.x), min(suv.y, 1.0 - suv.y)));
			float thickFade = hasCsm ? (1.0 - smoothstep(maxThick * 0.55, maxThick, dz)) : 1.0;
			float hitWeight = (1.0 - tQuad * (hasCsm ? 0.55 : 0.35)) * edgeFade * thickFade;
			shadow = max(shadow, hitWeight);
			if (shadow > 0.95) break;
		}
	}

	return 1.0 - shadow * distFade;
}

// World-Space Screen-Space Reflection raymarch for glossy vehicle bodies (20-step jittered depth trace)
float4 TraceVehicleSsr(float3 wp, float3 N_car, float3 R, float linZ, float2 pixelPos, bool has3d, float dayFactor)
{
	float startBias = clamp(linZ * 0.006, 0.04, 0.24);
	float maxRay    = clamp(linZ * 0.85, 14.0, 42.0);
	float3 startW   = wp + N_car * startBias + R * (startBias * 0.5);
	float3 endW     = startW + R * maxRay;

	float4 clipStart = mul(float4(startW, 1.0), viewProj);
	float4 clipEnd   = mul(float4(endW,   1.0), viewProj);
	if (clipStart.w <= nearZ + 0.05) return float4(0.0, 0.0, 0.0, 0.0);

	// Clip reflection ray safely in front of near plane when reflecting back toward camera
	if (clipEnd.w < nearZ + 0.25) {
		float tClip = saturate((clipStart.w - (nearZ + 0.25)) / max(clipStart.w - clipEnd.w, 1e-4));
		if (tClip < 0.08) return float4(0.0, 0.0, 0.0, 0.0);
		endW    = lerp(startW, endW, tClip);
		clipEnd = mul(float4(endW, 1.0), viewProj);
		if (clipEnd.w < nearZ + 0.10) return float4(0.0, 0.0, 0.0, 0.0);
	}

	float2 uvStart = float2(clipStart.x / clipStart.w * 0.5 + 0.5, 0.5 - clipStart.y / clipStart.w * 0.5);
	float2 uvEnd   = float2(clipEnd.x   / clipEnd.w   * 0.5 + 0.5, 0.5 - clipEnd.y   / clipEnd.w   * 0.5);
	float2 uvDelta = uvEnd - uvStart;
	float  pxLen   = length(uvDelta / invRes);
	if (pxLen < 2.0) return float4(0.0, 0.0, 0.0, 0.0);

	float startLinZ = clipStart.w;
	float endLinZ   = clipEnd.w;
	float jitter    = InterleavedGradientNoise(pixelPos + float2(17.0, 31.0));

	static const int kSteps = 20;
	[loop]
	for (int i = 0; i < kSteps; ++i) {
		float t     = ((float)i + 0.35 + jitter * 0.65) / (float)kSteps;
		float tQuad = t * t * 0.68 + t * 0.32;
		float2 suv  = lerp(uvStart, uvEnd, tQuad);
		if (any(suv < 0.004) || any(suv > 0.996))
			break;

		float mip    = (tQuad > 0.55) ? 1.0 : 0.0;
		float sceneZ = linDepthTex.SampleLevel(smpPoint, suv, mip).r;
		float rayZ   = (startLinZ * endLinZ) / max(lerp(endLinZ, startLinZ, tQuad), 1e-4);
		float dz     = rayZ - sceneZ;

		float minBias  = clamp(rayZ * 0.008, 0.05, 0.36);
		float maxThick = clamp(rayZ * 0.14,  1.2,  8.5);
		if (sceneZ < farZ * 0.88 && dz > minBias && dz < maxThick) {
			float3 hitRgb = has3d
				? world3dTex.SampleLevel(smpLinear, suv, 0).rgb
				: fullTex.SampleLevel(smpLinear, suv, 0).rgb;
			float edgeFade = smoothstep(0.004, 0.07, min(min(suv.x, 1.0 - suv.x), min(suv.y, 1.0 - suv.y)));
			float conf = edgeFade * (1.0 - tQuad * 0.28);
			float nightEmissiveBoost = lerp(1.38, 1.0, dayFactor);
			return float4(ToLinear(hitRgb) * nightEmissiveBoost, conf);
		}
	}
	return float4(0.0, 0.0, 0.0, 0.0);
}

// Physical Sky + Horizon + City Environment fallback for vehicle reflections
float3 SampleVehicleEnvFallback(float3 R, float dayFactor, bool inInt)
{
	if (inInt) {
		float3 intCeil  = float3(0.16, 0.15, 0.13);
		float3 intFloor = float3(0.05, 0.05, 0.06);
		return lerp(intFloor, intCeil, saturate(R.z * 0.5 + 0.5));
	}
	float3 skyDir = normalize(float3(R.x, R.y, max(R.z, 0.015)));
	float3 baseSkySrgb = lerp(skyBot, skyTop, saturate(skyDir.z * 1.4));
	float3 skySrgb = (skyCloudStr > 0.001)
		? RenderSkyAndClouds(baseSkySrgb, skyDir, max(skyCloudStr, 0.78))
		: baseSkySrgb;
	float3 skyLin = ToLinear(skySrgb);

	// Ground / asphalt urban bounce below horizon + warm night streetlamp horizon band
	float3 groundDay   = float3(0.08, 0.085, 0.095);
	float3 groundNight = float3(0.025, 0.028, 0.042);
	float3 groundLin   = lerp(groundNight, groundDay, dayFactor);
	float  horizonBand = exp(-abs(R.z) * 5.2);
	float3 cityGlow    = lerp(float3(0.16, 0.11, 0.085), float3(0.20, 0.18, 0.16), dayFactor) * horizonBand;
	float  upBlend     = smoothstep(-0.14, 0.06, R.z);
	return lerp(groundLin + cityGlow * 0.75, skyLin + cityGlow * 0.25, upBlend);
}

// Seamlessly preserve both opaque/dark 2D HUD (chat, textdraws, dialogs) and 1% semi-transparent 2D glows
// without ever leaking 3D lighting/relief through dark textdraws or creating hard polygon cutouts.
PSOut ComposeWith2dPreservation(float3 lit3d, float3 fullCol, float3 worldCol, float2 uv, bool has3d)
{
	PSOut o;
	if (!has3d) {
		o.full    = float4(lit3d, 1.0);
		o.world3d = float4(lit3d, 1.0);
		return o;
	}
	float3 delta2d = fullCol - worldCol;
	float  uiDiff  = max(abs(delta2d.r), max(abs(delta2d.g), abs(delta2d.b)));
	float  effDiff = uiDiff;

	// Only pay for 4-neighbor edge reads when the pixel actually differs from 3D (skips 8 fetches on ~95% of screen!)
	[branch]
	if (uiDiff > 0.012) {
		float2 dx = float2(invRes.x, 0.0);
		float2 dy = float2(0.0, invRes.y);
		float3 dL = fullTex.SampleLevel(smpPoint, uv - dx, 0).rgb - world3dTex.SampleLevel(smpPoint, uv - dx, 0).rgb;
		float3 dR = fullTex.SampleLevel(smpPoint, uv + dx, 0).rgb - world3dTex.SampleLevel(smpPoint, uv + dx, 0).rgb;
		float3 dU = fullTex.SampleLevel(smpPoint, uv - dy, 0).rgb - world3dTex.SampleLevel(smpPoint, uv - dy, 0).rgb;
		float3 dD = fullTex.SampleLevel(smpPoint, uv + dy, 0).rgb - world3dTex.SampleLevel(smpPoint, uv + dy, 0).rgb;
		float  nMax = max(
			max(max(abs(dL.r), max(abs(dL.g), abs(dL.b))), max(abs(dR.r), max(abs(dR.g), abs(dR.b)))),
			max(max(abs(dU.r), max(abs(dU.g), abs(dU.b))), max(abs(dD.r), max(abs(dD.g), abs(dD.b))))
		);
		effDiff = max(uiDiff, nMax * 0.65);
	}

	// Soft 1% textdraw glow (uiDiff < 0.016) blends additively; real textdraws/chat (effDiff >= 0.048) stay 100% pure fullCol
	float  solid2d = smoothstep(0.016, 0.048, effDiff);
	float3 fullOut = saturate(lerp(lit3d + delta2d, fullCol, solid2d));
	o.full    = float4(fullOut, 1.0);
	// Reflections, GI and bloom sample this target across the frame.
	o.world3d = float4(lit3d, 1.0);
	return o;
}

PSOut main(float4 pos : SV_Position, float2 uv : TEXCOORD0)
{
	PSOut o;
	bool   has3d       = (flags & 1u) != 0u;
	bool   inInt       = (flags & 2u) != 0u;
	bool   skipFullOut = (flags & 4u) != 0u;
	float3 worldCol    = has3d ? world3dTex.SampleLevel(smpPoint, uv, 0).rgb : fullTex.SampleLevel(smpPoint, uv, 0).rgb;
	float3 fullCol     = skipFullOut ? worldCol : (has3d ? fullTex.SampleLevel(smpPoint, uv, 0).rgb : worldCol);

	// Live Before/After split-screen passthrough on the left side
	if (compareSplitNorm >= 0.0 && uv.x < compareSplitNorm) {
		o.full    = float4(fullCol, 1.0);
		o.world3d = float4(worldCol, 1.0);
		return o;
	}

	float rawZ = rawDepthTex.SampleLevel(smpPoint, uv, 0).r;
	float4 clip0 = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, rawZ, 1.0);
	float4 wpH0  = mul(clip0, invViewProj);
	float3 wp    = wpH0.xyz * rcp(max(abs(wpH0.w), 1e-5));
	float3 camToPt = wp - camPosW;
	float  camDist = length(camToPt);
	float3 Vdir    = camToPt * rcp(max(camDist, 1e-4)); // From camera to point

	// --- SKY PIXELS ---
	if (rawZ >= 0.99985) {
		float3 skyOut = (!inInt && rawZ >= 0.999999 && skyCloudStr > 0.001)
			? RenderSkyAndClouds(worldCol, Vdir, skyCloudStr)
			: worldCol;
		if (skipFullOut) {
			o.full    = float4(skyOut, 1.0);
			o.world3d = float4(skyOut, 1.0);
			return o;
		}
		return ComposeWith2dPreservation(skyOut, fullCol, worldCol, uv, has3d);
	}

	// --- 3D WORLD PIXELS ---
	float linZ = linDepthTex.SampleLevel(smpPoint, uv, 0).r;
	float3 sunDir = normalize(sunDirW);
	float dayFactor = smoothstep(0.02, 0.18, sunDir.z);
	float sunActive = (!inInt) ? (dayFactor * saturate(1.0 - rain * 0.78)) : 0.0;
	float pbrFade = 1.0 - smoothstep(20.0, 95.0, linZ);
	float carPbrStr  = csmTexelWorld.z;
	float winReflStr = csmTexelWorld.w;
	bool hasMatMask = ((flags & 16u) != 0u);
	float4 gbuf = hasMatMask ? matMaskTex.SampleLevel(smpPoint, uv, 0) : float4(0.5, 0.5, 0.5, 0.0);
	float matCode = gbuf.a;
	bool isVeh = hasMatMask && (matCode > 0.12 && matCode < 0.38);
	bool isPed = hasMatMask && (matCode > 0.38);
	float3 vtxRawN = gbuf.rgb * 2.0 - 1.0;
	float  vtxNLen2 = dot(vtxRawN, vtxRawN);
	bool   hasSmoothN = hasMatMask && (vtxNLen2 > 0.09);
	float carDistFade = 1.0 - smoothstep(55.0, 115.0, linZ);
	bool needCarPbr = isVeh && hasSmoothN && (carPbrStr > 0.001) && (carDistFade > 0.001);
	float winDistFade = 1.0 - smoothstep(85.0, 165.0, linZ);
	bool needWinRefl = !isVeh && !isPed && (winReflStr > 0.001) && (winDistFade > 0.001);
	bool hasCsm  = ((flags & 8u) != 0u) && (csmParams.x > 0.001);
	bool needCsm = hasCsm && (sunActive > 0.01) && (linZ < csmParams.w);
	bool needPbr = !isVeh && !isPed && (pbrStr > 0.001 && pbrFade > 0.001);
	bool needSss = !isPed && (sunShadowStr > 0.001 && sunActive > 0.01);
	bool needDyn = (dynLightStr > 0.001 && pointLightCount > 0u);

	// Fast early-out: distant geometry (>95m) with no active shadows, no vehicle/window PBR, and no nearby point light
	// skips ALL 8 depth neighbor reads + world-pos derivatives + normal cross/normalize!
	if (!needPbr && !needSss && !needCsm && !needCarPbr && !needWinRefl) {
		if (needDyn) {
			bool anyLight = false;
			[loop]
			for (uint li = 0u; li < pointLightCount; ++li) {
				float3 d = lightPosRad[li].xyz - wp;
				float r = lightPosRad[li].w;
				if (dot(d, d) < r * r) { anyLight = true; break; }
			}
			needDyn = anyLight;
		}
		if (!needDyn) {
			if (skipFullOut) {
				o.full    = float4(worldCol, 1.0);
				o.world3d = float4(worldCol, 1.0);
				return o;
			}
			return ComposeWith2dPreservation(worldCol, fullCol, worldCol, uv, has3d);
		}
	}

	// 4-neighbor minimum-depth-difference geometric normal using linear clip-space deltas
	// (replaces two 4x4 matrix multiplies with 2 vector MADs — bit-identical world positions!)
	float2 dxUv = float2(invRes.x, 0.0);
	float2 dyUv = float2(0.0, invRes.y);
	float  rZL  = rawDepthTex.SampleLevel(smpPoint, uv - dxUv, 0).r;
	float  rZR  = rawDepthTex.SampleLevel(smpPoint, uv + dxUv, 0).r;
	float  rZU  = rawDepthTex.SampleLevel(smpPoint, uv - dyUv, 0).r;
	float  rZD  = rawDepthTex.SampleLevel(smpPoint, uv + dyUv, 0).r;

	float  zL = linDepthTex.SampleLevel(smpPoint, uv - dxUv, 0).r;
	float  zR = linDepthTex.SampleLevel(smpPoint, uv + dxUv, 0).r;
	float  zU = linDepthTex.SampleLevel(smpPoint, uv - dyUv, 0).r;
	float  zD = linDepthTex.SampleLevel(smpPoint, uv + dyUv, 0).r;

	float4 dClipX = invViewProj[0] * (2.0 * invRes.x);
	float4 dClipY = invViewProj[1] * (-2.0 * invRes.y);
	float3 wpX;
	if (abs(zR - linZ) < abs(zL - linZ)) {
		float4 hR = wpH0 + dClipX + invViewProj[2] * (rZR - rawZ);
		wpX = hR.xyz * rcp(max(abs(hR.w), 1e-5)) - wp;
	} else {
		float4 hL = wpH0 - dClipX + invViewProj[2] * (rZL - rawZ);
		wpX = wp - hL.xyz * rcp(max(abs(hL.w), 1e-5));
	}
	float3 wpY;
	if (abs(zD - linZ) < abs(zU - linZ)) {
		float4 hD = wpH0 + dClipY + invViewProj[2] * (rZD - rawZ);
		wpY = hD.xyz * rcp(max(abs(hD.w), 1e-5)) - wp;
	} else {
		float4 hU = wpH0 - dClipY + invViewProj[2] * (rZU - rawZ);
		wpY = wp - hU.xyz * rcp(max(abs(hU.w), 1e-5));
	}

	float3 N_geo = normalize(cross(wpY, wpX) + 1e-7);
	// Ensure normal always faces the camera
	float3 V = -Vdir; // From surface to camera
	if (dot(N_geo, V) < 0.0) N_geo = -N_geo;

	// True smooth interpolated world-space vertex normal from G-buffer (zero low-poly depth facets!)
	float3 N_vtx = hasSmoothN ? (vtxRawN * rsqrt(vtxNLen2)) : N_geo;
	if (hasSmoothN && dot(N_vtx, N_geo) < -0.25) N_vtx = -N_vtx;

	float3 litLin = ToLinear(worldCol);
	float3 sunLin = PhysicalSunColor(sunDir.z);
	float3 sTopLin = ToLinear(skyTop);

	// --- 1. PROCEDURAL PBR MICRO-RELIEF NORMALS ---
	float3 N_pbrBase = hasSmoothN ? N_vtx : N_geo;
	float3 N_pbr = N_pbrBase;
	float  roughness = 0.68;

	if (needPbr) {
		float3 cL = has3d ? world3dTex.SampleLevel(smpPoint, uv - dxUv, 0).rgb : fullTex.SampleLevel(smpPoint, uv - dxUv, 0).rgb;
		float3 cR = has3d ? world3dTex.SampleLevel(smpPoint, uv + dxUv, 0).rgb : fullTex.SampleLevel(smpPoint, uv + dxUv, 0).rgb;
		float3 cU = has3d ? world3dTex.SampleLevel(smpPoint, uv - dyUv, 0).rgb : fullTex.SampleLevel(smpPoint, uv - dyUv, 0).rgb;
		float3 cD = has3d ? world3dTex.SampleLevel(smpPoint, uv + dyUv, 0).rgb : fullTex.SampleLevel(smpPoint, uv + dyUv, 0).rgb;

		// Gate height gradient by depth continuity so object edges never produce false bumps
		float edgeThresh = max(linZ * 0.025, 0.12);
		float wX = (abs(zR - linZ) < edgeThresh && abs(zL - linZ) < edgeThresh) ? 1.0 : 0.0;
		float wY = (abs(zD - linZ) < edgeThresh && abs(zU - linZ) < edgeThresh) ? 1.0 : 0.0;

		float dHx = (Luma(cR) - Luma(cL)) * wX;
		float dHy = (Luma(cD) - Luma(cU)) * wY;

		// Orthonormal tangent basis aligned to screen-space surface derivatives
		float3 T = normalize(wpX - N_pbrBase * dot(wpX, N_pbrBase) + 1e-6);
		float3 B = normalize(cross(N_pbrBase, T) + 1e-6);

		float bumpScale = pbrStr * pbrFade * 1.45;
		N_pbr = normalize(N_pbrBase - (T * dHx + B * dHy) * bumpScale);

		// Material roughness cue: micro-textured surfaces (asphalt/brick) stay rougher, smooth surfaces (car paint/metal) glossier
		float gradMag = saturate(sqrt(dHx * dHx + dHy * dHy) * 5.0);
		float luma = Luma(worldCol);
		float chroma = max(worldCol.r, max(worldCol.g, worldCol.b)) - min(worldCol.r, min(worldCol.g, worldCol.b));
		roughness = lerp(0.36, 0.78, saturate(gradMag * 0.75 + (1.0 - chroma) * 0.25));
		// Wet horizontal surfaces in rain become noticeably glossier
		float wetMask = saturate((N_pbrBase.z - 0.65) * 3.0) * max(wetRoads, rain);
		roughness = lerp(roughness, 0.20, wetMask * 0.72);
		// Very dark/shadowed crevices stay matte
		roughness = lerp(0.82, roughness, smoothstep(0.03, 0.14, luma));
	}

	// --- 2. CASCADED SUN SHADOW MAPS (CSM) + SCREEN-SPACE CONTACT SHADOWS (SSS) ---
	float sunVis = 1.0;
	if ((needCsm || needSss) && sunActive > 0.01) {
		float3 N_csmShade = hasSmoothN ? N_vtx : N_geo;
		float csmVis = needCsm ? ComputeCsmShadow(wp, N_geo, N_csmShade, linZ, pos.xy, sunDir, isPed) : 1.0;
		float sssVis = needSss ? ComputeScreenSpaceSunShadow(wp, N_geo, linZ, uv, pos.xy, sunDir, needCsm) : 1.0;

		float csmOcc = needCsm ? ((1.0 - csmVis) * csmParams.x) : 0.0;
		float sssOcc = needSss ? ((1.0 - sssVis) * sunShadowStr * (needCsm ? 0.50 : 1.0)) : 0.0;
		float combinedOcc = max(csmOcc, sssOcc);
		sunVis = saturate(1.0 - combinedOcc);

		float shadowAmt = combinedOcc * sunActive * (isPed ? 0.44 : 0.74);
		// Deep cool sky-tinted sunlight shadow (readable and grounded, never muddy or crushed)
		float3 coolAmb = float3(0.18, 0.22, 0.30) + saturate(sTopLin) * 0.14;
		float3 shadowTint = lerp(float3(1.0, 1.0, 1.0), coolAmb, shadowAmt);
		litLin *= shadowTint;
	}

	// --- 3. PBR MICRO-RELIEF SUN DIFFUSE + GGX SPECULAR (World Surfaces Only; Never on Cars/Peds) ---
	if (needPbr) {
		if (sunActive > 0.01) {
			float ndlGeo = saturate(dot(N_pbrBase, sunDir));
			float ndlPbr = saturate(dot(N_pbr, sunDir));
			// Crisp raking micro-relief shading on sunlit brick, asphalt, and concrete
			float reliefRatio = clamp((ndlPbr + 0.18) / (ndlGeo + 0.18), 0.78, 1.24);
			litLin *= lerp(1.0, reliefRatio, pbrStr * pbrFade * sunActive * sunVis * 0.75);

			// Physical GGX sun specular highlight (neutral warm sun, zero green/cyan cast)
			float3 specSun = SpecularGGX(N_pbr, V, sunDir, roughness, float3(0.04, 0.04, 0.04));
			litLin += specSun * sunLin * (sunActive * sunVis * pbrStr * pbrFade * 0.55);
		}

		// Restrained neutral sky-hemisphere Fresnel sheen (never tints asphalt cyan/green)
		float NdotV = saturate(dot(N_pbr, V));
		float fresnel = pow(1.0 - NdotV, 5.0) * (1.0 - roughness) * 0.12;
		float3 envSky = lerp(float3(0.45, 0.50, 0.58), float3(0.35, 0.48, 0.72), saturate(N_pbr.z * 0.5 + 0.5)) * (0.25 + 0.75 * dayFactor);
		litLin += envSky * (fresnel * pbrStr * pbrFade * (inInt ? 0.25 : 0.70));
	}

	// --- 3B. TRUE DUAL-LOBE PBR CAR PAINT CLEARCOAT + WORLD-SPACE VEHICLE SSR (Smooth Vertex Normals) ---
	float3 N_car = N_vtx;
	float  carPaintMask = 0.0;
	if (needCarPbr) {
		float ndvRaw = dot(N_car, V);
		if (ndvRaw < 0.04)
			N_car = normalize(N_car + V * (0.04 - ndvRaw));

		// Distinguish painted bodywork / chrome from matte rubber tires, wheel wells & underbody
		float cLuma   = Luma(worldCol);
		float cChroma = max(worldCol.r, max(worldCol.g, worldCol.b)) - min(worldCol.r, min(worldCol.g, worldCol.b));
		float upperPanel   = smoothstep(0.18, 0.50, N_car.z);
		float coloredPaint = smoothstep(0.032, 0.11, cChroma);
		float brightBody   = smoothstep(0.095, 0.23, cLuma);
		float notUnderside = smoothstep(-0.20, 0.12, N_car.z);
		carPaintMask = notUnderside * saturate(max(max(coloredPaint, brightBody), upperPanel * smoothstep(0.010, 0.045, cLuma)));

		if (carPaintMask > 0.01) {
			float wetBoost = max(wetRoads, rain);
			float3 R_car = reflect(-V, N_car);
			float4 ssrHit = TraceVehicleSsr(wp, N_car, R_car, linZ, pos.xy, has3d, dayFactor);
			float3 envFallback = SampleVehicleEnvFallback(R_car, dayFactor, inInt);
			float3 envCol = lerp(envFallback, ssrHit.rgb, ssrHit.a * 0.78);

			float NdotV_car = saturate(dot(N_car, V));
			float F_coat = lerp(0.045, 0.88, pow(1.0 - NdotV_car, 4.2));
			float reflW = saturate(F_coat * (0.52 + 0.30 * wetBoost) * carPbrStr * carPaintMask * carDistFade);

			// Pure energy-conserving glossy clearcoat lacquer blend (deep showroom color, clean white paint)
			float3 deepPaint = litLin * lerp(1.0, 0.90, reflW * 0.55);
			litLin = lerp(deepPaint, envCol, reflW);

			// Dual-lobe automotive sunlight specular (metallic flake base + razor-sharp clearcoat lacquer)
			if (sunActive > 0.01) {
				float3 F0_flake = lerp(float3(0.04, 0.04, 0.04), saturate(ToLinear(worldCol) * 1.55), 0.62);
				float3 specFlake = SpecularGGX(N_car, V, sunDir, 0.25, F0_flake);
				float3 specCoat  = SpecularGGX(N_car, V, sunDir, lerp(0.075, 0.042, wetBoost), float3(0.045, 0.045, 0.045));
				litLin += (specFlake * 0.30 + specCoat * 0.68) * sunLin * (sunActive * sunVis * carPbrStr * carPaintMask * carDistFade);
			}
		}
	}

	// --- 3C. BUILDING WINDOW GLASS REFLECTIONS (Vertical World Facades Only) ---
	if (needWinRefl && abs(N_geo.z) < 0.28) {
		float verticalWall = 1.0 - smoothstep(0.16, 0.28, abs(N_geo.z));
		float wLuma = Luma(worldCol);
		float notGreenFoliage = 1.0 - smoothstep(0.045, 0.13, worldCol.g - max(worldCol.r, worldCol.b));
		if (verticalWall > 0.02 && wLuma < 0.36 && notGreenFoliage > 0.02) {
			// Compare pixel against 4 surrounding wall neighbors (±5px, depth-continuity gated) to isolate recessed glass window panes
			float2 wdx = dxUv * 5.0;
			float2 wdy = dyUv * 5.0;
			float  wThresh = max(linZ * 0.032, 0.28);
			float  wzL = linDepthTex.SampleLevel(smpPoint, uv - wdx, 0).r;
			float  wzR = linDepthTex.SampleLevel(smpPoint, uv + wdx, 0).r;
			float  wzU = linDepthTex.SampleLevel(smpPoint, uv - wdy, 0).r;
			float  wzD = linDepthTex.SampleLevel(smpPoint, uv + wdy, 0).r;

			float wallSum = 0.0;
			float wallCnt = 0.0;
			if (abs(wzL - linZ) < wThresh) { wallSum += Luma(has3d ? world3dTex.SampleLevel(smpPoint, uv - wdx, 0).rgb : fullTex.SampleLevel(smpPoint, uv - wdx, 0).rgb); wallCnt += 1.0; }
			if (abs(wzR - linZ) < wThresh) { wallSum += Luma(has3d ? world3dTex.SampleLevel(smpPoint, uv + wdx, 0).rgb : fullTex.SampleLevel(smpPoint, uv + wdx, 0).rgb); wallCnt += 1.0; }
			if (abs(wzU - linZ) < wThresh) { wallSum += Luma(has3d ? world3dTex.SampleLevel(smpPoint, uv - wdy, 0).rgb : fullTex.SampleLevel(smpPoint, uv - wdy, 0).rgb); wallCnt += 1.0; }
			if (abs(wzD - linZ) < wThresh) { wallSum += Luma(has3d ? world3dTex.SampleLevel(smpPoint, uv + wdy, 0).rgb : fullTex.SampleLevel(smpPoint, uv + wdy, 0).rgb); wallCnt += 1.0; }

			float wallAvg  = (wallCnt > 1.5) ? (wallSum / wallCnt) : wLuma;
			float paneDark = smoothstep(0.04, 0.16, wallAvg - wLuma) * smoothstep(0.015, 0.06, wLuma);
			float coolTint = smoothstep(0.01, 0.06, worldCol.b - worldCol.r * 0.92) * smoothstep(0.02, 0.08, wLuma) * (1.0 - smoothstep(0.22, 0.34, wLuma));
			float winMask  = verticalWall * notGreenFoliage * saturate(max(paneDark, coolTint * 0.85)) * winDistFade;

			if (winMask > 0.02) {
				float3 R_win = reflect(-V, N_geo);
				float3 winEnv = SampleVehicleEnvFallback(R_win, dayFactor, inInt);
				float  NdotV_w = saturate(dot(N_geo, V));
				float  F_win = lerp(0.09, 0.82, pow(1.0 - NdotV_w, 4.2));
				float  reflW = saturate(F_win * 0.72 * winReflStr * winMask);
				litLin = lerp(litLin, winEnv, reflW);
				if (sunActive > 0.01) {
					float3 winSpec = SpecularGGX(N_geo, V, sunDir, 0.11, float3(0.045, 0.045, 0.045));
					litLin += winSpec * sunLin * (sunActive * sunVis * winReflStr * winMask * 0.65);
				}
			}
		}
	}

	// --- 4. DEFERRED DYNAMIC POINT LIGHTS (Live GTA:SA CPointLights) ---
	if (dynLightStr > 0.001 && pointLightCount > 0u) {
		float3 dynDiff = 0.0;
		float3 dynSpec = 0.0;
		float3 F0 = float3(0.04, 0.04, 0.04);

		[loop]
		for (uint i = 0u; i < pointLightCount; ++i) {
			float3 lPos  = lightPosRad[i].xyz;
			float  lRad  = lightPosRad[i].w;
			float3 toL   = lPos - wp;
			float  distSq = dot(toL, toL);
			float  radSq  = lRad * lRad;
			if (distSq >= radSq || distSq < 1e-4)
				continue;

			float  dist = sqrt(distSq);
			float3 L    = toL / dist;

			// Smooth windowed inverse-square attenuation (zero hard radius ring)
			float ratio = dist / lRad;
			float r2 = ratio * ratio;
			float win = saturate(1.0 - r2 * r2);
			float att = (win * win) / (distSq * 0.14 + 1.0);

			float3 lCol = lightColInt[i].rgb;
			float wrapNdotL;
			if (isPed && !hasSmoothN) {
				// Avoid flat depth-reconstructed triangle facets on low-poly skinned peds near lamps/headlights
				wrapNdotL = saturate(0.68 + 0.24 * dot(V, L));
			} else {
				float3 N_dyn = (isVeh && hasSmoothN) ? N_car : N_pbr;
				wrapNdotL = saturate((dot(N_dyn, L) + 0.25) / 1.25);
			}
			dynDiff += lCol * (wrapNdotL * att);

			if (pbrFade > 0.01 && !isVeh && !isPed) {
				dynSpec += SpecularGGX(N_pbr, V, L, max(roughness * 0.80, 0.16), F0) * lCol * att;
			}
			if (carPaintMask > 0.01) {
				dynSpec += SpecularGGX(N_car, V, L, 0.095, float3(0.055, 0.055, 0.055)) * lCol * (att * carPaintMask * carPbrStr * 1.45);
			}
		}

		// Strong physical headlights & streetlamps at night/indoors; subtle in bright daylight
		float nightBoost = lerp(1.35, 0.14, sunActive);
		litLin += litLin * dynDiff * (dynLightStr * nightBoost * 0.95);
		litLin += dynSpec * (dynLightStr * nightBoost * 0.75);
	}

	float3 out3d = saturate(ToSrgb(litLin));
	if (skipFullOut) {
		o.full    = float4(out3d, 1.0);
		o.world3d = float4(out3d, 1.0);
		return o;
	}
	return ComposeWith2dPreservation(out3d, fullCol, worldCol, uv, has3d);
}
