// ModernDisplay (Trilogy Branch) — Pass 2B: Trilogy Water (MI_Water_SA + Horizon Anti-Sparkle),
// Wet Roads (MI_WetRoads_Base) + Screen-Space Ground Raindrop Ripples (M_RainDLSS),
// Live CPointLights + IES Headlights + Analytical Coronas, 2-Layer Exponential Height Fog,
// VGD Moving Fog, Sun Light Shafts, Underwater Beer-Lambert, HeatHaze, Sandstorm & 3-Layer HDR Rain.

cbuffer TrilogyWorldCB : register(b0) {
	float4 sizeInv;          // w, h, 1/w, 1/h
	float4 projInfo;         // projScaleX, projScaleY, projA, projB
	float4 depthTime;        // nearZ, farZ, timeSec, frameIdx
	float4 camPosW;          // xyz = camera world pos, w = inInterior (0/1)
	float4 camFwdW;          // xyz = camera forward, w = underWater (0..1)
	float4 sunDirW;          // xyz = sun/moon light dir (normalized), w = isMoon (0/1)
	float4 sunPosScreen;     // xy = sun screen UV, z = sunVisible (>0), w = sunDotFwd
	float4 sunColor;         // rgb = Trilogy Sun/Moon color, w = sunshineAmount
	float4 skyUpper;         // rgb = Trilogy SkyUpperColor, w = starsIntensity
	float4 skyLower;         // rgb = Trilogy SkyLowerColor, w = cityGlow
	float4 skylightCol;      // rgb = Trilogy SkylightColor, w = atmosphereScale
	float4 skyReflCol;       // rgb = Trilogy SkyReflectionColor, w = classicLighting (0/1)
	float4 uplightCol;       // rgb = Trilogy UplightingColor, w = movingFogIntensity
	float4 fogColor;         // rgb = Trilogy GTAFogColor_Override, w = fogIntensityScale
	float4 fogParams;        // x = density, y = heightFalloff, z = startDist, w = maxOpacity
	float4 cloudUpper;       // rgb = CloudUpperColor, w = cloudsDensity
	float4 cloudLower;       // rgb = CloudLowerColor, w = skyCloudsEnabled
	float4 weatherParams;    // x = rain, y = wetRoads, z = heatHaze, w = sandstorm
	float4 waterParams;      // x = waterLevel, y = waterEnabled, z = wetRoadsEnabled, w = rainRipplesEnabled
	float4 shadowParams;     // x = csmValid, y = shadowStrength, z = csmInvRes, w = contactShadowsEnabled
	float4 csmSplitDist;     // x = split0, y = split1, z = split2, w = numCascades
	float4 csmWorldTexel;    // x = texel0, y = texel1, z = texel2, w = lightShaftsScale
	float4 featureFlags;     // x = aoEnabled, y = aoMultiBounce, z = aoDebug, w = aoStrength
	float4 featureFlags2;    // x = carPbr, y = dynLightsScale, z = foliageSss, w = weatherFx
	float4 ssrFlags;         // x = ssrEnabled, y = maxRoughness, z = weatherId, w = clockHours
	row_major float4x4 mInvViewProj;
	row_major float4x4 mCsmVP0;
	row_major float4x4 mCsmVP1;
	row_major float4x4 mCsmVP2;
	float4 lightPosRad[16];
	float4 lightDirType[16];
	float4 lightColInt[16];
	float4 lightMeta;
};

Texture2D<float4> g_baseHdr  : register(t0); // rgb = Pass 2A HDR, a = csmVis
Texture2D<float4> g_colorTex : register(t1); // original sRGB 3D color
Texture2D<float>  g_hwDepth  : register(t2);
Texture2D<float>  g_linDepth : register(t3);
Texture2D<float4> g_matMask  : register(t4);

SamplerState      g_smpPoint  : register(s0);
SamplerState      g_smpLinear : register(s1);

RWTexture2D<float4> g_outHdr  : register(u0); // rgb = HDR radiance, a = SSR reflectivity mask

static const float PI = 3.14159265f;
static const float kRainLayerZ[3]     = { 3.5f, 10.0f, 18.0f };
static const float kRainLayerScale[3] = { 74.0f, 122.0f, 180.0f };
static const float kRainLayerSpeed[3] = { 3.1f, 2.4f, 1.8f };
static const float kRainLayerAlpha[3] = { 0.105f, 0.072f, 0.042f };

float3 SrgbToLinear(float3 c) { return pow(max(c, 0.0f), 2.2f); }
float  Luma(float3 c) { return dot(c, float3(0.2126f, 0.7152f, 0.0722f)); }

float IGN(float2 pix)
{
	return frac(52.9829189f * frac(dot(pix, float2(0.06711056f, 0.00583715f))));
}

float Hash21(float2 p)
{
	p = frac(p * float2(123.34f, 456.21f));
	p += dot(p, p + 45.32f);
	return frac(p.x * p.y);
}

float ValueNoise2D(float2 p)
{
	float2 i = floor(p);
	float2 f = frac(p);
	f = f * f * (3.0f - 2.0f * f);
	float a = Hash21(i);
	float b = Hash21(i + float2(1.0f, 0.0f));
	float c = Hash21(i + float2(0.0f, 1.0f));
	float d = Hash21(i + float2(1.0f, 1.0f));
	return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

float Fbm3(float2 p)
{
	float v = 0.50f * ValueNoise2D(p);
	p = float2(p.x * 1.63f - p.y * 1.22f, p.x * 1.22f + p.y * 1.63f) + float2(17.1f, 31.7f);
	v += 0.25f * ValueNoise2D(p);
	p = float2(p.x * 1.63f - p.y * 1.22f, p.x * 1.22f + p.y * 1.63f) + float2(11.3f, 23.9f);
	v += 0.125f * ValueNoise2D(p);
	return v / 0.875f;
}

float3 ReconstructWorldPos(float2 uv, float hwDepth)
{
	float2 ndc = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
	float4 worldP = mul(float4(ndc, hwDepth, 1.0f), mInvViewProj);
	return worldP.xyz / max(abs(worldP.w), 1e-6f);
}

float EvalGgxSpec(float3 N, float3 V, float3 L, float rough)
{
	float3 H = normalize(V + L);
	float ndoth = saturate(dot(N, H));
	float ndotl = saturate(dot(N, L));
	float ndotv = max(dot(N, V), 0.001f);
	float a = max(rough * rough, 0.004f);
	float a2 = a * a;
	float denom = ndoth * ndoth * (a2 - 1.0f) + 1.0f;
	float D = a2 / (PI * denom * denom + 1e-6f);
	float k = (rough + 1.0f);
	k = (k * k) * 0.125f;
	float G = (ndotv / (ndotv * (1.0f - k) + k)) * (ndotl / (ndotl * (1.0f - k) + k));
	return (D * G) / (4.0f * ndotv * ndotl + 1e-4f) * ndotl;
}

// Trilogy M_RainDLSS Screen-Space World-Aligned Ground Raindrop Impact Ripples
float2 EvalRainRipplesNormal(float2 worldXY, float timeSec, float rainAmt)
{
	float2 totalN = float2(0.0f, 0.0f);
	[loop]
	for (int l = 0; l < 2; ++l) {
		float scale = (l == 0) ? 1.85f : 2.75f;
		float2 p = worldXY * scale + float2(l * 13.7f, l * 29.3f);
		float2 cell = floor(p);
		float2 f = frac(p) - 0.5f;
		float rnd = Hash21(cell);
		float rnd2 = Hash21(cell + 19.37f);
		float2 d = f - (float2(rnd, rnd2) - 0.5f) * 0.55f;
		float dist = length(d);
		float phase = frac(timeSec * (1.45f + l * 0.35f) + rnd * 6.7f);
		float ringDelta = dist - phase * 0.44f;
		float wave = sin(ringDelta * 42.0f) * exp(-abs(ringDelta) * 28.0f);
		float life = (1.0f - phase) * (1.0f - phase) * smoothstep(0.0f, 0.08f, phase);
		float2 dir = (dist > 1e-4f) ? (d / dist) : float2(0.0f, 0.0f);
		totalN += dir * (wave * life * 0.22f);
	}
	return totalN * saturate(rainAmt * 1.4f);
}

// Trilogy Water (MI_Water_SA + Horizon Anti-Sparkle)
float3 EvalTrilogyWater(float3 posW, float3 V, float dist, float3 baseLin, float csmVis, out float outSsrMask)
{
	float t = depthTime.z;
	float2 uv1 = posW.xy * 0.16f + float2(t * 0.28f, t * 0.17f);
	float2 uv2 = posW.xy * 0.42f - float2(t * 0.22f, -t * 0.31f);
	float h0 = Fbm3(uv1) * 0.65f + Fbm3(uv2) * 0.35f;
	float hx = Fbm3(uv1 + float2(0.08f, 0.0f)) * 0.65f + Fbm3(uv2 + float2(0.08f, 0.0f)) * 0.35f;
	float hy = Fbm3(uv1 + float2(0.0f, 0.08f)) * 0.65f + Fbm3(uv2 + float2(0.0f, 0.08f)) * 0.35f;

	float distAtten = exp(-dist * 0.0045f);
	float2 grad = float2(hx - h0, hy - h0) * (1.35f * distAtten);
	if (weatherParams.x > 0.05f && waterParams.w > 0.5f && dist < 45.0f) {
		grad += EvalRainRipplesNormal(posW.xy, t, weatherParams.x) * (1.0f - saturate(dist / 45.0f)) * 0.8f;
	}
	float3 Nw = normalize(float3(-grad.x, -grad.y, 1.0f));

	float3 waterBase = float3(0.0413f, 0.1134f, 0.1200f);
	float3 waveCrest = float3(0.6350f, 0.9392f, 1.0000f);
	// Exact Trilogy Horizon Anti-Sparkle roughness ramp!
	float  roughness = clamp(0.175f + saturate(dist * 0.0005f) * 0.40f + (1.0f - distAtten) * 0.18f, 0.14f, 0.72f);

	float dayFactor = (sunDirW.w < 0.5f) ? saturate(sunDirW.z * 2.5f + 0.25f) : 0.18f;
	float3 deepTint = waterBase * (0.45f + 0.85f * dayFactor) * lerp(float3(1,1,1), skylightCol.rgb * 1.4f, 0.45f);
	float3 col = lerp(baseLin * 0.65f + deepTint * 0.55f, deepTint, 0.55f);

	float crest = smoothstep(0.58f, 0.88f, h0) * distAtten * dayFactor;
	col += waveCrest * (crest * 0.09f);

	float ndotv = saturate(dot(Nw, V));
	float fresnel = 0.025f + 0.975f * pow(1.0f - ndotv, 5.0f);
	float3 reflDir = reflect(-V, Nw);
	float3 skyEnv = lerp(lerp(skyLower.rgb, skyUpper.rgb, saturate(reflDir.z * 1.6f)), skyReflCol.rgb, 0.45f);
	col = lerp(col, skyEnv, saturate(fresnel * 0.82f));

	float spec = EvalGgxSpec(Nw, V, sunDirW.xyz, roughness) * csmVis * (1.0f - saturate(weatherParams.x * 0.8f));
	col += sunColor.rgb * min(spec * (sunDirW.w < 0.5f ? 1.45f : 0.45f), 2.5f);

	outSsrMask = saturate(fresnel * 0.90f * (1.0f - roughness * 0.6f));
	return col;
}

float3 EvalHdrRain(float2 uv, float viewZ, float rainAmt, float3 skyTint)
{
	if (rainAmt <= 0.04f || waterParams.w < 0.5f || camPosW.w > 0.5f) return float3(0.0f, 0.0f, 0.0f);
	float t = depthTime.z;
	float acc = 0.0f;
	[loop]
	for (int i = 0; i < 3; ++i) {
		if (viewZ > kRainLayerZ[i]) {
			float2 ruv = uv * float2(kRainLayerScale[i], kRainLayerScale[i] * 0.12f);
			ruv.x += ruv.y * 0.24f + sin(t * 0.5f + i) * 0.12f;
			ruv.y -= t * kRainLayerSpeed[i] + i * 7.3f;
			float2 cell = floor(ruv);
			float2 f = frac(ruv);
			float rnd = Hash21(cell + i * 31.7f);
			if (rnd > (0.93f - rainAmt * 0.16f)) {
				float xDist = abs(f.x - 0.5f - (rnd - 0.5f) * 0.3f);
				float streak = smoothstep(0.032f, 0.0f, xDist) * smoothstep(0.0f, 0.25f, f.y) * smoothstep(1.0f, 0.35f, f.y);
				acc += streak * kRainLayerAlpha[i];
			}
		}
	}
	return (skyTint * 0.7f + 0.3f) * (acc * rainAmt);
}

[numthreads(8, 8, 1)]
void cs_trilogy_fx(uint3 dtid : SV_DispatchThreadID)
{
	uint w = (uint)sizeInv.x;
	uint h = (uint)sizeInv.y;
	if (dtid.x >= w || dtid.y >= h) return;

	int2 pix = int2(dtid.xy);
	float2 uv = (float2(pix) + 0.5f) * sizeInv.zw;

	float4 baseIn = g_baseHdr.Load(int3(pix, 0));
	float3 lit    = baseIn.rgb;
	float  csmVis = baseIn.a;

	// AO debug bypass
	if (featureFlags.z > 0.5f && featureFlags.x > 0.5f) {
		g_outHdr[pix] = float4(lit, 0.0f);
		return;
	}

	float hwDepth = g_hwDepth.Load(int3(pix, 0));
	float viewZ   = g_linDepth.Load(int3(pix, 0));
	bool  isSky   = (hwDepth >= 0.99985f) || (viewZ >= depthTime.y * 0.96f);
	float underW  = camFwdW.w;

	if (isSky) {
		if (underW > 0.01f && waterParams.y > 0.5f) {
			float3 uwShallow = float3(0.17f, 0.623f, 0.85f);
			lit = lerp(lit, lit * uwShallow * 1.15f + uwShallow * 0.12f, underW * 0.65f);
		}
		lit += EvalHdrRain(uv, 50.0f, weatherParams.x, skyLower.rgb);
		g_outHdr[pix] = float4(max(lit, 0.0f), 0.0f);
		return;
	}

	float3 posW   = ReconstructWorldPos(uv, hwDepth);
	float3 camToP = posW - camPosW.xyz;
	float  distW  = length(camToP);
	float3 rayDir = camToP / max(distW, 1e-4f);
	float3 V      = -rayDir;

	float3 rawSrgb = g_colorTex.Load(int3(pix, 0)).rgb;
	float3 colorLin = SrgbToLinear(rawSrgb);
	float4 matEnc = g_matMask.Load(int3(pix, 0));
	uint   matTag = (uint)(matEnc.a * (255.0f / 64.0f) + 0.5f);
	float3 encN   = matEnc.rgb * 2.0f - 1.0f;
	float  eLen2  = dot(encN, encN);
	float3 N      = (eLen2 > 0.15f) ? (encN * rsqrt(eLen2)) : float3(0.0f, 0.0f, 1.0f);

	float ssrMask = 0.0f;
	float surfRough = (matTag == 1u) ? 0.21f : 0.72f;

	// Detect Water surface (matTag == 3 OR ocean plane Z ~= waterLevel with flat normal & water chroma)
	bool isWater = (matTag == 3u);
	if (!isWater && waterParams.y > 0.5f && camPosW.w < 0.5f && matTag == 0u) {
		float origLuma = Luma(colorLin);
		if (abs(posW.z - waterParams.x) < 1.35f && N.z > 0.94f && rawSrgb.b > rawSrgb.r * 1.06f && rawSrgb.g > rawSrgb.r * 0.98f && origLuma < 0.48f)
			isWater = true;
	}

	// 1) Trilogy Water (MI_Water_SA)
	[branch]
	if (isWater && waterParams.y > 0.5f) {
		lit = EvalTrilogyWater(posW, V, distW, colorLin, csmVis, ssrMask);
	} else {
		// Vehicle ClearCoat SSR mask
		if (featureFlags2.x > 0.5f && matTag == 1u) {
			float fresCoat = 0.04f + 0.96f * pow(1.0f - saturate(dot(N, V)), 5.0f);
			ssrMask = saturate(fresCoat * 0.72f * (0.35f + 0.65f * saturate(N.z + 0.35f)));
		}

		// 2) Wet Roads (MI_WetRoads_Base) & Screen-Space Ground Raindrop Ripples (M_RainDLSS)
		[branch]
		if (waterParams.z > 0.5f && camPosW.w < 0.5f && weatherParams.y > 0.02f && matTag == 0u) {
			float upMask = pow(saturate(N.z), 6.0f); // ZBias=6.0: only horizontal ground gets wet!
			if (upMask > 0.05f) {
				float puddleN = Fbm3(posW.xy * 0.045f);
				float wetAmt = weatherParams.y * upMask;
				float puddleMask = smoothstep(0.54f - wetAmt * 0.24f, 0.68f - wetAmt * 0.18f, puddleN) * wetAmt;
				float dampMask = saturate(wetAmt * 0.85f);

				lit *= lerp(1.0f, 0.64f, dampMask * 0.65f + puddleMask * 0.35f);

				float3 Nwet = N;
				if (waterParams.w > 0.5f && weatherParams.x > 0.04f && distW < 42.0f) {
					float2 rN = EvalRainRipplesNormal(posW.xy, depthTime.z, weatherParams.x) * (1.0f - saturate(distW / 42.0f));
					Nwet = normalize(float3(N.x + rN.x * puddleMask, N.y + rN.y * puddleMask, N.z));
				}

				float wetRough = lerp(0.42f, 0.15f, puddleMask);
				surfRough = lerp(surfRough, wetRough, dampMask);
				float fresW = 0.04f + 0.96f * pow(1.0f - saturate(dot(Nwet, V)), 5.0f);
				float3 envRefl = lerp(skyLower.rgb, skyReflCol.rgb, 0.55f);
				lit = lerp(lit, envRefl * 0.65f, saturate(fresW * puddleMask * 0.58f));

				float wetSpec = EvalGgxSpec(Nwet, V, sunDirW.xyz, wetRough) * csmVis;
				lit += sunColor.rgb * min(wetSpec * (0.28f * dampMask + 0.55f * puddleMask), 1.6f);
				ssrMask = max(ssrMask, saturate(puddleMask * (0.45f + 0.50f * fresW)));
			}
		}

		// 3) Live GTA:SA CPointLights + IES Headlights + Analytical Dual-Lobe Coronas
		int nLights = (int)(lightMeta.x + 0.5f);
		[branch]
		if (nLights > 0 && featureFlags2.y > 0.001f) {
			float nightBoost = (sunDirW.w > 0.5f) ? 1.15f : 0.55f;
			float3 lAcc = float3(0.0f, 0.0f, 0.0f);
			[loop]
			for (int i = 0; i < nLights; ++i) {
				float3 lPos = lightPosRad[i].xyz;
				float  lRad = max(lightPosRad[i].w, 1.0f);
				float3 lCol = lightColInt[i].rgb * lightColInt[i].w;
				float  lType = lightDirType[i].w;

				float3 toL = lPos - posW;
				float d2 = dot(toL, toL);
				if (d2 < lRad * lRad) {
					float d = sqrt(max(d2, 1e-4f));
					float3 L = toL / d;
					float fall = saturate(1.0f - d / lRad);
					float att = (fall * fall) / (1.0f + d2 * 0.06f);
					if (lType > 0.5f) {
						float3 sDir = normalize(lightDirType[i].xyz + float3(0.0f, 0.0f, 1e-5f));
						float cone = saturate(dot(-L, sDir));
						att *= smoothstep(0.42f, 0.88f, cone) * (0.75f + 0.25f * pow(cone, 6.0f));
					}
					float ndl = saturate(dot(N, L));
					float spc = EvalGgxSpec(N, V, L, surfRough) * 0.35f;
					lAcc += lCol * (colorLin * ndl * 0.55f + spc) * att;
				}

				// Analytical Dual-Lobe Corona (depth-occluded!)
				float3 camToL = lPos - camPosW.xyz;
				float tProj = dot(camToL, rayDir);
				if (tProj > 1.5f && tProj < min(viewZ + 0.35f, 160.0f)) {
					float angDist = length(lPos - (camPosW.xyz + rayDir * tProj)) / max(tProj, 1.0f);
					if (angDist < 0.075f) {
						float core = exp(-angDist * angDist * 26000.0f) * 1.15f;
						float aura = exp(-angDist * 48.0f) * 0.14f;
						lAcc += lCol * (core + aura) * (1.0f - smoothstep(100.0f, 160.0f, tProj)) * 0.45f;
					}
				}
			}
			lit += lAcc * (nightBoost * featureFlags2.y);
		}
	}

	// 4) 2-Layer Exponential Height Fog (BP_ExteriorHeightFog) + VGD Moving Fog
	[branch]
	if (fogColor.w > 0.001f && camPosW.w < 0.5f && underW < 0.5f) {
		float dFog = max(distW - max(fogParams.z, 18.0f), 0.0f);
		if (dFog > 0.0f) {
			float dens = fogParams.x * fogColor.w;
			float hFall = max(fogParams.y, 0.02f);
			float expArg = clamp((posW.z - camPosW.z) * hFall * 0.025f, -8.0f, 8.0f);
			float hInt = (abs(expArg) > 1e-4f) ? ((1.0f - exp(-expArg)) / expArg) : 1.0f;
			float fogAmt = 1.0f - exp(-max(dens * dFog * exp(-max(camPosW.z, 0.0f) * hFall * 0.012f) * hInt, 0.0f));
			if (uplightCol.w > 0.02f) {
				float mf = Fbm3(posW.xy * 0.018f + float2(depthTime.z * 0.08f, depthTime.z * 0.03f));
				fogAmt += mf * uplightCol.w * saturate(dFog / 90.0f) * 0.22f;
			}
			fogAmt = min(fogAmt, fogParams.w);
			float inScatter = pow(saturate(dot(rayDir, sunDirW.xyz)), 6.0f) * (sunDirW.w < 0.5f ? 0.35f : 0.12f);
			float3 fCol = fogColor.rgb + sunColor.rgb * (inScatter * (1.0f - saturate(weatherParams.x * 0.8f)));
			lit = lerp(lit, fCol, fogAmt);
			ssrMask *= (1.0f - fogAmt * 0.8f);
		}
	}

	// 5) Underwater Beer-Lambert Absorption (MI_Underwater_VGD)
	if (underW > 0.01f && waterParams.y > 0.5f) {
		float3 uwShallow = float3(0.17f, 0.623f, 0.85f);
		float3 uwDeep    = float3(0.16f, 0.373f, 0.80f);
		float uwFog = 1.0f - exp(-distW * 0.032f);
		float3 uwCol = lerp(uwShallow, uwDeep, saturate(distW / 35.0f));
		lit = lerp(lit * lerp(float3(1,1,1), uwShallow * 1.15f, underW * 0.55f), uwCol * 0.55f, uwFog * underW * 0.88f);
		ssrMask = 0.0f;
	}

	// 6) Sandstorm & Hunter Quarry dust sphere ((590.3, -870.3, -44.3) m, R = 250 m)
	if (featureFlags2.w > 0.5f && camPosW.w < 0.5f) {
		float qDist = length(camPosW.xyz - float3(590.3f, -870.3f, -44.3f));
		float stormAmt = max(weatherParams.w, (1.0f - smoothstep(140.0f, 250.0f, qDist)) * 0.65f);
		if (stormAmt > 0.02f) {
			float dustN = Fbm3(uv * 5.0f + float2(depthTime.z * 0.45f, depthTime.z * 0.12f));
			float dustF = saturate((1.0f - exp(-distW * 0.018f)) * stormAmt * (0.65f + 0.35f * dustN));
			float3 sandCol = float3(0.58f, 0.41f, 0.24f) * (0.45f + 0.55f * saturate(sunDirW.z * 2.0f + 0.25f));
			lit = lerp(lit, sandCol, dustF * 0.72f);
		}
	}

	// 7) Soft Sun Light Shafts
	[branch]
	if (csmWorldTexel.w > 0.01f && sunPosScreen.z > 0.5f && sunPosScreen.w > 0.25f && camPosW.w < 0.5f && sunDirW.w < 0.5f) {
		float2 toSun = sunPosScreen.xy - uv;
		float sunScreenDist = length(toSun);
		if (sunScreenDist < 0.85f) {
			float jitter = IGN(float2(pix) + float2(3.7f, 9.1f) * frac(depthTime.w * 0.17f));
			float shaft = 0.0f;
			float2 stepUv = toSun * (0.36f / 8.0f);
			[loop]
			for (int s = 1; s <= 8; ++s) {
				float2 suv = uv + stepUv * ((float)s - 0.5f + (jitter - 0.5f) * 0.6f);
				if (any(suv < 0.0f) || any(suv > 1.0f)) break;
				if (g_hwDepth.SampleLevel(g_smpPoint, suv, 0) >= 0.9997f)
					shaft += (1.0f - (float)s / 9.5f);
			}
			shaft *= 0.125f;
			float lowSunBoost = lerp(1.25f, 0.45f, saturate(sunDirW.z * 1.8f));
			float radialFade = pow(1.0f - saturate(sunScreenDist / 0.85f), 2.0f);
			lit += sunColor.rgb * (shaft * radialFade * lowSunBoost * csmWorldTexel.w * sunPosScreen.w * (1.0f - saturate(weatherParams.x * 0.85f)) * 0.24f);
		}
	}

	// 8) 3-Layer Depth-Banded Linear HDR Rain
	lit += EvalHdrRain(uv, viewZ, weatherParams.x, skyLower.rgb);

	ssrMask = (ssrFlags.x > 0.5f) ? ssrMask : 0.0f;
	g_outHdr[pix] = float4(max(lit, 0.0f), ssrMask);
}
