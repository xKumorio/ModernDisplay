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

SamplerState smpPoint  : register(s0);
SamplerState smpLinear : register(s1);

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

// Screen-Space Sun Contact Shadows (12-step jittered Z-buffer raymarch)
float ComputeScreenSpaceSunShadow(float3 wp, float3 N_geo, float linZ, float2 uv, float2 pixelPos, float3 sunDir)
{
	float NdotL = dot(N_geo, sunDir);
	if (NdotL <= 0.02 || linZ > 140.0 || linZ < nearZ + 0.15)
		return 1.0;

	float distFade = 1.0 - smoothstep(85.0, 140.0, linZ);
	float maxRayWorld = clamp(linZ * 0.14, 1.8, 12.0);
	float normalBias  = clamp(linZ * 0.0035, 0.025, 0.22);

	float3 startW = wp + N_geo * normalBias + sunDir * (normalBias * 0.6);
	float3 endW   = startW + sunDir * maxRayWorld;

	float4 clipStart = mul(float4(startW, 1.0), viewProj);
	float4 clipEnd   = mul(float4(endW,   1.0), viewProj);
	if (clipStart.w <= 0.05 || clipEnd.w <= 0.05)
		return 1.0;

	float2 uvStart = float2(clipStart.x / clipStart.w * 0.5 + 0.5, 0.5 - clipStart.y / clipStart.w * 0.5);
	float2 uvEnd   = float2(clipEnd.x   / clipEnd.w   * 0.5 + 0.5, 0.5 - clipEnd.y   / clipEnd.w   * 0.5);

	float2 uvDelta = uvEnd - uvStart;
	float  uvLen   = length(uvDelta / invRes);
	if (uvLen < 1.2) return 1.0;

	// Limit screen-space march length so far rays don't undersample
	float maxPx = 96.0;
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

		float mip = (tQuad > 0.55) ? 1.0 : 0.0;
		float sceneZ = linDepthTex.SampleLevel(smpPoint, suv, mip).r;

		// Perspective-correct linear depth along ray
		float rayZ = (startLinZ * endLinZ) / max(lerp(endLinZ, startLinZ, tQuad), 1e-4);
		float dz = rayZ - sceneZ;

		float minBias = clamp(rayZ * 0.0022, 0.02, 0.26);
		float maxThick = clamp(rayZ * 0.075, 0.85, 6.0);

		if (dz > minBias && dz < maxThick) {
			float edgeFade = smoothstep(0.0, 0.04, min(min(suv.x, 1.0 - suv.x), min(suv.y, 1.0 - suv.y)));
			float hitWeight = (1.0 - tQuad * 0.35) * edgeFade;
			shadow = max(shadow, hitWeight);
			if (shadow > 0.95) break;
		}
	}

	return 1.0 - shadow * distFade;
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
	bool needPbr = (pbrStr > 0.001 && pbrFade > 0.001);
	bool needSss = (sunShadowStr > 0.001 && sunActive > 0.01);
	bool needDyn = (dynLightStr > 0.001 && pointLightCount > 0u);

	// Fast early-out: distant geometry (>95m) with no active SSS and no nearby point light
	// skips ALL 8 depth neighbor reads + world-pos derivatives + normal cross/normalize!
	if (!needPbr && !needSss) {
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

	float3 litLin = ToLinear(worldCol);
	float3 sunLin = PhysicalSunColor(sunDir.z);
	float3 sTopLin = ToLinear(skyTop);

	// --- 1. PROCEDURAL PBR MICRO-RELIEF NORMALS ---
	float3 N_pbr = N_geo;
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
		float3 T = normalize(wpX - N_geo * dot(wpX, N_geo) + 1e-6);
		float3 B = normalize(cross(N_geo, T) + 1e-6);

		float bumpScale = pbrStr * pbrFade * 1.45;
		N_pbr = normalize(N_geo - (T * dHx + B * dHy) * bumpScale);

		// Material roughness cue: micro-textured surfaces (asphalt/brick) stay rougher, smooth surfaces (car paint/metal) glossier
		float gradMag = saturate(sqrt(dHx * dHx + dHy * dHy) * 5.0);
		float luma = Luma(worldCol);
		float chroma = max(worldCol.r, max(worldCol.g, worldCol.b)) - min(worldCol.r, min(worldCol.g, worldCol.b));
		roughness = lerp(0.36, 0.78, saturate(gradMag * 0.75 + (1.0 - chroma) * 0.25));
		// Wet horizontal surfaces in rain become noticeably glossier
		float wetMask = saturate((N_geo.z - 0.65) * 3.0) * max(wetRoads, rain);
		roughness = lerp(roughness, 0.20, wetMask * 0.72);
		// Very dark/shadowed crevices stay matte
		roughness = lerp(0.82, roughness, smoothstep(0.03, 0.14, luma));
	}

	// --- 2. SCREEN-SPACE SUN CONTACT SHADOWS (SSS) ---
	float sunVis = 1.0;
	if (sunShadowStr > 0.001 && sunActive > 0.01) {
		sunVis = ComputeScreenSpaceSunShadow(wp, N_geo, linZ, uv, pos.xy, sunDir);
		float shadowAmt = (1.0 - sunVis) * sunShadowStr * sunActive * 0.74;
		// Deep cool sky-tinted contact shadow (readable and grounded, never muddy or invisible)
		float3 coolAmb = float3(0.14, 0.17, 0.23) + saturate(sTopLin) * 0.12;
		float3 shadowTint = lerp(float3(1.0, 1.0, 1.0), coolAmb, shadowAmt);
		litLin *= shadowTint;
	}

	// --- 3. PBR MICRO-RELIEF SUN DIFFUSE + GGX SPECULAR ---
	if (pbrStr > 0.001 && pbrFade > 0.001) {
		if (sunActive > 0.01) {
			float ndlGeo = saturate(dot(N_geo, sunDir));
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
			float  wrapNdotL = saturate((dot(N_pbr, L) + 0.25) / 1.25);
			dynDiff += lCol * (wrapNdotL * att);

			if (pbrFade > 0.01) {
				dynSpec += SpecularGGX(N_pbr, V, L, max(roughness * 0.80, 0.16), F0) * lCol * att;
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
