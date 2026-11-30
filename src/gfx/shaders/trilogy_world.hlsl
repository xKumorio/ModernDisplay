// ModernDisplay (Trilogy Branch) — Pass 2A: Base 3D Lighting, Sky/VGD Clouds,
// 3-Cascade Soft CSM + Contact Shadows, UE4 GTAO Multi-Bounce, Classic Lighting Uplighting/SkyLight,
// Vehicle ClearCoat, Ped Skin SSS & Foliage Backlit Translucency.
// Runs strictly at ReplayKind::Snapshot3D (0% HUD/chat impact).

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

Texture2D<float4>       g_colorTex   : register(t0);
Texture2D<float>        g_hwDepth    : register(t1);
Texture2D<float>        g_linDepth   : register(t2);
Texture2D<float4>       g_matMask    : register(t3);
Texture2D<float>        g_aoTex      : register(t4);
Texture2DArray<float>   g_csmTex     : register(t5);

SamplerState            g_smpPoint   : register(s0);
SamplerState            g_smpLinear  : register(s1);
SamplerComparisonState  g_smpCmp     : register(s2);

RWTexture2D<float4>     g_outHdr     : register(u0); // rgb = Linear HDR, a = packed (ssrMask | csmVis bit)

static const float PI = 3.14159265f;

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

float3 ReconstructNormalFromDepth(int2 pix, float3 posW)
{
	int2 maxP = int2(sizeInv.xy) - 1;
	int2 pL = clamp(pix + int2(-1, 0), 0, maxP);
	int2 pR = clamp(pix + int2( 1, 0), 0, maxP);
	int2 pU = clamp(pix + int2( 0,-1), 0, maxP);
	int2 pD = clamp(pix + int2( 0, 1), 0, maxP);

	float dC = g_linDepth.Load(int3(pix, 0));
	float dL = g_linDepth.Load(int3(pL, 0));
	float dR = g_linDepth.Load(int3(pR, 0));
	float dU = g_linDepth.Load(int3(pU, 0));
	float dD = g_linDepth.Load(int3(pD, 0));

	float3 posL = ReconstructWorldPos((float2(pL) + 0.5f) * sizeInv.zw, g_hwDepth.Load(int3(pL, 0)));
	float3 posR = ReconstructWorldPos((float2(pR) + 0.5f) * sizeInv.zw, g_hwDepth.Load(int3(pR, 0)));
	float3 posU = ReconstructWorldPos((float2(pU) + 0.5f) * sizeInv.zw, g_hwDepth.Load(int3(pU, 0)));
	float3 posD = ReconstructWorldPos((float2(pD) + 0.5f) * sizeInv.zw, g_hwDepth.Load(int3(pD, 0)));

	float3 dX = (abs(dR - dC) < abs(dC - dL)) ? (posR - posW) : (posW - posL);
	float3 dY = (abs(dD - dC) < abs(dC - dU)) ? (posD - posW) : (posW - posU);
	float3 n = cross(dY, dX);
	float nl = dot(n, n);
	if (nl < 1e-10f) return float3(0.0f, 0.0f, 1.0f);
	n *= rsqrt(nl);
	if (dot(n, camPosW.xyz - posW) < 0.0f) n = -n;
	return n;
}

float3 GtaoMultiBounce(float vis, float3 albedo)
{
	float3 a =  2.0404f * albedo - 0.3324f;
	float3 b = -4.7951f * albedo + 0.6417f;
	float3 c =  2.7552f * albedo + 0.6903f;
	return max(float3(vis, vis, vis), ((vis * a + b) * vis + c) * vis);
}

static const float2 kPoisson8[8] = {
	float2(-0.326212f, -0.405810f), float2(-0.840144f, -0.073580f),
	float2(-0.695914f,  0.457137f), float2(-0.203345f,  0.620716f),
	float2( 0.962340f, -0.194983f), float2( 0.473434f, -0.480026f),
	float2( 0.519456f,  0.767022f), float2( 0.185461f, -0.893124f)
};

float EvalCsmShadow(float3 posW, float3 normW, float viewZ, float ndotl, float2 pix)
{
	float result = 1.0f;
	int numCasc = (int)(csmSplitDist.w + 0.5f);
	float maxDist = (numCasc >= 3) ? csmSplitDist.z : csmSplitDist.y;

	[branch]
	if (shadowParams.x > 0.5f && ndotl > 0.02f && viewZ < maxDist) {
		float ign = IGN(pix + float2(depthTime.w * 7.3f, depthTime.w * 11.1f));
		float rotAng = ign * (2.0f * PI);
		int c = 0;
		if (numCasc >= 3 && viewZ > lerp(csmSplitDist.y * 0.88f, csmSplitDist.y, ign)) c = 2;
		else if (numCasc >= 2 && viewZ > lerp(csmSplitDist.x * 0.88f, csmSplitDist.x, ign)) c = 1;

		float texelW = (c == 0) ? csmWorldTexel.x : ((c == 1) ? csmWorldTexel.y : csmWorldTexel.z);
		float slopeBias = (1.0f - saturate(ndotl)) * 1.8f + 0.85f;
		float3 biasedP = posW + normW * (texelW * slopeBias) + sunDirW.xyz * (texelW * 0.45f);
		float4 lp = (c == 0) ? mul(float4(biasedP, 1.0f), mCsmVP0)
		          : ((c == 1) ? mul(float4(biasedP, 1.0f), mCsmVP1)
		                      : mul(float4(biasedP, 1.0f), mCsmVP2));
		float2 uv = float2(lp.x * 0.5f + 0.5f, 0.5f - lp.y * 0.5f);
		float z = lp.z;

		[branch]
		if (uv.x >= 0.005f && uv.x <= 0.995f && uv.y >= 0.005f && uv.y <= 0.995f && z > 0.0f && z < 1.0f) {
			float s, cs;
			sincos(rotAng, s, cs);
			float radiusPx = (c == 0) ? 2.1f : ((c == 1) ? 1.8f : 1.4f);
			float stepUv = radiusPx * shadowParams.z;
			float cmpZ = z - (c == 0 ? 0.00025f : (c == 1 ? 0.00045f : 0.00075f));

			float sum = 0.0f;
			[unroll]
			for (int i = 0; i < 8; ++i) {
				float2 p = kPoisson8[i];
				float2 off = float2(p.x * cs - p.y * s, p.x * s + p.y * cs) * stepUv;
				sum += g_csmTex.SampleCmpLevelZero(g_smpCmp, float3(uv + off, (float)c), cmpZ);
			}
			float vis = sum * 0.125f;
			float fadeStart = maxDist * 0.72f;
			float distFade = 1.0f - saturate((viewZ - fadeStart) / max(maxDist - fadeStart, 1.0f));
			result = lerp(1.0f, vis, distFade);
		}
	}
	return result;
}

float EvalContactShadow(float2 uv, float viewZ, float3 lightDirW, float2 pix)
{
	float result = 1.0f;
	[branch]
	if (shadowParams.w > 0.5f && viewZ <= 36.0f && viewZ >= 0.8f && sunPosScreen.z > 0.5f) {
		float2 screenDir = sunPosScreen.xy - uv;
		float dirLen = length(screenDir);
		if (dirLen > 1e-4f) {
			screenDir /= dirLen;
			float jitter = IGN(pix + float2(19.0f, 37.0f) * frac(depthTime.w * 0.13f));
			float rayLen = lerp(0.42f, 0.75f, saturate(viewZ / 35.0f));
			float maxScreenPx = clamp(22.0f / max(viewZ * 0.25f, 1.0f), 4.0f, 16.0f);
			float2 stepUv = screenDir * (maxScreenPx * sizeInv.zw / 6.0f);
			float stepZ = -dot(lightDirW, camFwdW.xyz) * (rayLen / 6.0f);
			float thickness = clamp(0.14f + viewZ * 0.008f, 0.14f, 0.45f);

			float occ = 0.0f;
			[loop]
			for (int i = 1; i <= 6; ++i) {
				float t = ((float)i - 0.5f + (jitter - 0.5f) * 0.5f);
				float2 suv = uv + stepUv * t;
				if (all(suv >= 0.002f) && all(suv <= 0.998f)) {
					float sampleZ = g_linDepth.SampleLevel(g_smpPoint, suv, 0);
					float dz = (viewZ - stepZ * t) - sampleZ;
					if (dz > 0.04f && dz < thickness)
						occ = max(occ, 1.0f - (float)i / 7.5f);
				}
			}
			result = 1.0f - occ * 0.52f * (1.0f - smoothstep(22.0f, 36.0f, viewZ));
		}
	}
	return result;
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

float3 EvalTrilogySky(float3 viewDir, float3 origSkyLin)
{
	float elev = saturate(viewDir.z);
	float3 gradSky = lerp(skyUpper.rgb, skyLower.rgb, pow(1.0f - elev, 2.8f));
	float3 sky = lerp(origSkyLin, gradSky, (skyReflCol.w > 0.5f) ? 0.72f : 0.45f);

	// Night city horizon glow (Trilogy CityGlowAmount)
	float cityGlow = skyLower.w * skylightCol.w;
	if (cityGlow > 0.005f) {
		float glowBand = pow(1.0f - elev, 5.5f) * smoothstep(-0.08f, 0.04f, viewDir.z);
		sky += float3(1.0f, 0.62f, 0.34f) * (cityGlow * glowBand * 0.28f);
	}

	// Stars at night
	float starsVis = skyUpper.w * smoothstep(0.06f, 0.38f, viewDir.z) * (1.0f - saturate(weatherParams.x * 1.4f));
	if (starsVis > 0.01f && cloudLower.w > 0.5f) {
		float2 starGrid = viewDir.xy / (viewDir.z + 0.35f) * 140.0f;
		float2 cell = floor(starGrid);
		float2 f = frac(starGrid) - 0.5f;
		float rnd = Hash21(cell);
		if (rnd > 0.986f) {
			float twinkle = 0.65f + 0.35f * sin(depthTime.z * (2.5f + rnd * 5.0f) + rnd * 62.8f);
			sky += float3(0.88f, 0.93f, 1.0f) * (smoothstep(0.18f, 0.01f, length(f)) * twinkle * starsVis * 1.15f);
		}
	}

	// Sun or Moon disc + Mie scattering aureole
	float vDotS = dot(viewDir, sunDirW.xyz);
	if (sunDirW.w < 0.5f) {
		float sunAmt = max(sunColor.w, 0.15f) * (1.0f - saturate(weatherParams.x * 0.85f));
		float mie = pow(saturate(vDotS), 8.0f) * 0.22f + pow(saturate(vDotS), 96.0f) * 0.65f + smoothstep(0.99935f, 0.99975f, vDotS) * 3.8f;
		sky += sunColor.rgb * (mie * sunAmt * smoothstep(-0.04f, 0.08f, viewDir.z));
	} else {
		float moon = pow(saturate(vDotS), 28.0f) * 0.16f + smoothstep(0.99945f, 0.99978f, vDotS) * 1.85f;
		sky += sunColor.rgb * (moon * (1.0f - saturate(weatherParams.x * 0.9f)) * smoothstep(0.0f, 0.08f, viewDir.z));
	}

	// 2-Layer VGD Classic Clouds
	if (cloudLower.w > 0.5f && viewDir.z > 0.015f) {
		float cloudDens = clamp(cloudUpper.w, 0.08f, 0.95f);
		float2 domeUv = viewDir.xy / (viewDir.z + 0.18f);
		float t = depthTime.z * 0.0045f;
		float n1 = Fbm3(domeUv * 1.15f + float2(t * 0.7f, t * 0.25f));
		float n2 = Fbm3(domeUv * 2.15f - float2(t * 1.1f, -t * 0.45f) + float2(7.3f, 2.1f));
		float cCov = saturate((lerp(n1, n2, 0.55f) - (0.62f - cloudDens * 0.42f)) * 2.8f);
		cCov *= smoothstep(0.015f, 0.22f, viewDir.z) * saturate(cloudDens * 1.65f);
		float hg = pow(saturate(vDotS), 5.0f) * 0.55f + 0.45f;
		float3 cLit = lerp(cloudLower.rgb, cloudUpper.rgb * (1.15f + 0.35f * hg), saturate(n2 * 1.15f + 0.15f));
		cLit += sunColor.rgb * (pow(saturate(vDotS), 18.0f) * 0.32f * (1.0f - cCov * 0.5f));
		sky = lerp(sky, cLit, cCov * 0.82f);
	}

	// Post-rain Rainbow (Trilogy M_Rainbow)
	if (cloudLower.w > 0.5f && weatherParams.y > 0.22f && weatherParams.x < 0.40f && sunDirW.w < 0.5f && sunDirW.z > 0.06f && sunDirW.z < 0.55f) {
		float band = (dot(viewDir, -sunDirW.xyz) - 0.725f) / 0.038f;
		if (band > 0.0f && band < 1.0f && viewDir.z > 0.03f) {
			float3 rb = saturate(float3(
				smoothstep(0.0f, 0.35f, band) * (1.0f - smoothstep(0.45f, 0.75f, band)),
				smoothstep(0.20f, 0.50f, band) * (1.0f - smoothstep(0.65f, 0.90f, band)),
				smoothstep(0.50f, 0.80f, band) * (1.0f - smoothstep(0.85f, 1.0f, band))
			));
			float fade = sin(band * PI) * smoothstep(0.03f, 0.18f, viewDir.z) * weatherParams.y * (1.0f - weatherParams.x * 2.2f);
			sky += rb * (fade * 0.22f);
		}
	}
	return sky;
}

[numthreads(8, 8, 1)]
void cs_trilogy_base(uint3 dtid : SV_DispatchThreadID)
{
	uint w = (uint)sizeInv.x;
	uint h = (uint)sizeInv.y;
	if (dtid.x >= w || dtid.y >= h) return;

	int2 pix = int2(dtid.xy);
	float2 uv = (float2(pix) + 0.5f) * sizeInv.zw;

	float2 sampleUv = uv;
	float underW = camFwdW.w;
	if (underW > 0.01f && waterParams.y > 0.5f) {
		float2 warp = float2(sin(uv.y * 18.0f + depthTime.z * 3.1f), cos(uv.x * 14.0f + depthTime.z * 2.6f)) * (0.0045f * underW);
		sampleUv = clamp(uv + warp, sizeInv.zw, 1.0f - sizeInv.zw);
	}

	float3 rawSrgb = g_colorTex.SampleLevel(g_smpLinear, sampleUv, 0).rgb;
	if (underW > 0.01f && waterParams.y > 0.5f) {
		float ca = 0.0022f * underW;
		rawSrgb.r = g_colorTex.SampleLevel(g_smpLinear, clamp(sampleUv + float2(ca, 0.0f), 0.0f, 1.0f), 0).r;
		rawSrgb.b = g_colorTex.SampleLevel(g_smpLinear, clamp(sampleUv - float2(ca, 0.0f), 0.0f, 1.0f), 0).b;
	}
	float3 colorLin = SrgbToLinear(rawSrgb);

	float hwDepth = g_hwDepth.Load(int3(pix, 0));
	float viewZ   = g_linDepth.Load(int3(pix, 0));
	bool  isSky   = (hwDepth >= 0.99985f) || (viewZ >= depthTime.y * 0.96f);

	// AO Debug visualization bypass
	if (featureFlags.z > 0.5f && featureFlags.x > 0.5f) {
		float aoD = isSky ? 1.0f : g_aoTex.Load(int3(pix, 0));
		g_outHdr[pix] = float4(aoD, aoD, aoD, 0.0f);
		return;
	}

	float3 posW = ReconstructWorldPos(uv, isSky ? 0.9999f : hwDepth);
	float3 camToP = posW - camPosW.xyz;
	float  distW  = length(camToP);
	float3 rayDir = camToP / max(distW, 1e-4f);
	float3 V      = -rayDir;

	[branch]
	if (isSky) {
		float3 skyCol = (camPosW.w < 0.5f) ? EvalTrilogySky(rayDir, colorLin) : colorLin;
		g_outHdr[pix] = float4(max(skyCol, 0.0f), 1.0f); // a=1 encodes csmVis=1 for sky
		return;
	}

	float4 matEnc = g_matMask.Load(int3(pix, 0));
	uint matTag = (uint)(matEnc.a * (255.0f / 64.0f) + 0.5f);
	float3 encN = matEnc.rgb * 2.0f - 1.0f;
	float encLen2 = dot(encN, encN);
	float3 geomN = ReconstructNormalFromDepth(pix, posW);
	float3 N = (encLen2 > 0.15f) ? (encN * rsqrt(encLen2)) : geomN;
	if (dot(N, V) < -0.25f) N = geomN;

	float ndotl = saturate(dot(N, sunDirW.xyz));
	float ndotv = saturate(dot(N, V));
	float origLuma = Luma(colorLin);
	float emissiveProtect = smoothstep(0.68f, 0.96f, max(rawSrgb.r, max(rawSrgb.g, rawSrgb.b)));

	// 1) 3-Cascade UE4 CSM Shadows + Screen-Space Contact Shadows
	float csmVis = 1.0f;
	[branch]
	if (camPosW.w < 0.5f && shadowParams.x > 0.5f) {
		csmVis = EvalCsmShadow(posW, N, viewZ, ndotl, float2(pix));
		if (shadowParams.w > 0.5f && matTag != 2u && matTag != 3u) {
			csmVis = min(csmVis, EvalContactShadow(uv, viewZ, sunDirW.xyz, float2(pix)));
		}
	}

	float3 lit = colorLin;

	// 2) Trilogy UE4 GTAO Multi-Bounce (branchless)
	float aoVal = (featureFlags.x > 0.5f && matTag != 3u) ? g_aoTex.Load(int3(pix, 0)) : 1.0f;
	float aoFinal = lerp(aoVal, 1.0f, emissiveProtect * 0.72f);
	float3 aoMul = (featureFlags.y > 0.5f) ? GtaoMultiBounce(aoFinal, saturate(colorLin)) : float3(aoFinal, aoFinal, aoFinal);
	lit *= aoMul;

	// 3) Soft UE4 Shadows with Trilogy Skylight ambient fill (never crushed black!)
	float shEnable = (shadowParams.x > 0.5f && camPosW.w < 0.5f && matTag != 3u) ? 1.0f : 0.0f;
	float shAmt = shadowParams.y * (sunDirW.w > 0.5f ? 0.52f : 1.0f) * shEnable;
	float shadowMask = (1.0f - csmVis) * smoothstep(0.00f, 0.16f, ndotl) * (1.0f - emissiveProtect * 0.85f);
	float3 shFill = lerp(float3(0.42f, 0.46f, 0.54f), saturate(skylightCol.rgb * 0.75f + float3(0.24f, 0.26f, 0.30f)), 0.50f);
	lit = lerp(lit, lit * shFill, shadowMask * shAmt * 0.76f);

	// 4) Classic Lighting Direct Harmony, Universal Ground Bounce & SkyLight Hemisphere
	float atm = (camPosW.w < 0.5f && matTag != 3u) ? skylightCol.w : 0.0f;
	float sunLift = ndotl * csmVis * (1.0f - saturate(weatherParams.x * 0.75f)) * (sunDirW.w < 0.5f ? 0.22f : 0.08f);
	lit += lit * sunColor.rgb * (sunLift * atm * (1.0f - emissiveProtect * 0.6f));
	float upFactor = saturate(-N.z * 0.65f + 0.35f) * (1.0f - saturate(N.z * 0.8f));
	float3 groundBounce = float3(0.035f, 0.0317f, 0.028f) * 1.8f + uplightCol.rgb * 0.085f;
	lit += colorLin * groundBounce * (upFactor * atm);
	float3 hemiTint = lerp(float3(0.125f, 0.1187f, 0.10f), skylightCol.rgb, saturate(N.z * 0.5f + 0.5f));
	lit += colorLin * hemiTint * (0.065f * atm * (1.0f - emissiveProtect));

	// 5-7) Material-specific PBR: Vehicle ClearCoat / Ped Skin SSS / Foliage Backlit Transmission
	[branch]
	if (matTag == 1u) {
		if (featureFlags2.x > 0.5f) {
			// Gate out dark matte rubber tires (low luma + non-upward normal) so wheels NEVER get glowing Fresnel rims!
			float glossMask = saturate(smoothstep(0.020f, 0.085f, origLuma) * 0.82f + smoothstep(0.42f, 0.80f, N.z) * 0.85f);
			float fresCoat = (0.04f + 0.24f * pow(1.0f - ndotv, 4.5f)) * glossMask;
			float3 reflDir = reflect(-V, N);
			float3 skyEnv = lerp(lerp(skyLower.rgb, skyUpper.rgb, saturate(reflDir.z * 1.4f + 0.1f)), skyReflCol.rgb, 0.45f);
			// Subtle reflection desaturation (authentic automotive lacquer)
			float envL = Luma(skyEnv);
			skyEnv = lerp(float3(envL, envL, envL), skyEnv, 0.65f);
			float carSpec = EvalGgxSpec(N, V, sunDirW.xyz, 0.20f) * csmVis * glossMask * (1.0f - saturate(weatherParams.x * 0.7f));
			lit += skyEnv * (fresCoat * 0.65f * (camPosW.w > 0.5f ? 0.35f : 1.0f));
			lit += sunColor.rgb * min(carSpec * (sunDirW.w < 0.5f ? 0.90f : 0.32f), 2.0f);
		}
	} else if (matTag == 2u) {
		if (featureFlags2.z > 0.5f) {
			float wrapNdotL = saturate((dot(N, sunDirW.xyz) + 0.35f) / 1.35f);
			float sssBand = saturate(wrapNdotL - ndotl) * csmVis;
			lit += colorLin * float3(0.42f, 0.16f, 0.09f) * (sssBand * 0.32f);
			float peach = pow(1.0f - ndotv, 4.2f) * (0.25f + 0.75f * wrapNdotL);
			lit += skylightCol.rgb * colorLin * (peach * 0.18f);
		}
	} else if (matTag == 0u) {
		if (featureFlags2.z > 0.5f && camPosW.w < 0.5f && sunDirW.w < 0.5f) {
			bool looksGreen = (rawSrgb.g > rawSrgb.r * 1.12f) && (rawSrgb.g > rawSrgb.b * 1.15f) && (origLuma > 0.02f) && (origLuma < 0.45f);
			if (looksGreen) {
				float backLit = pow(saturate(dot(-V, sunDirW.xyz)), 3.0f) * 0.75f + 0.25f * saturate(sunDirW.z);
				lit += float3(0.245f, 0.44f, 0.155f) * sunColor.rgb * (backLit * csmVis * 0.28f);
			}
		}
	}

	// Pass csmVis in alpha channel to Pass 2B (trilogy_fx.hlsl)
	g_outHdr[pix] = float4(max(lit, 0.0f), csmVis);
}
