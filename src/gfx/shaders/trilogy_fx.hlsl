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
	row_major float4x4 mViewProj;
	row_major float4x4 mCsmVP0;
	row_major float4x4 mCsmVP1;
	row_major float4x4 mCsmVP2;
	float4 lightPosRad[64];
	float4 lightDirType[64];
	float4 lightColInt[64];
	float4 lightMeta;        // x = numLights, y = aoPower, z = taaEnabled, w = nightBlend
	float4 envCubeMeta;      // x = envCubeValid (0/1), y = ssgiStrength, z = 0, w = 0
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

// Camera-relative world offset reconstruction via inv(V_rot * P) (ZERO float32 cancellation at x=2500m!)
float3 ReconstructRelWorldPos(float2 uv, float hwDepth)
{
	float2 ndc = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
	float4 relP = mul(float4(ndc, hwDepth, 1.0f), mInvViewProj);
	return relP.xyz / max(abs(relP.w), 1e-6f);
}

// Smooth depth-weighted plane normal in camera-relative coordinates (ZERO float32 cancellation stripes!)
float3 ReconstructNormalFromDepth(int2 pix, float3 relPosW)
{
	int2 maxP = int2(sizeInv.xy) - 1;
	float dC = g_linDepth.Load(int3(pix, 0));
	float invZTol = 1.0f / max(dC * 0.022f, 0.06f);

	int2 pL1 = clamp(pix + int2(-1, 0), 0, maxP);
	int2 pR1 = clamp(pix + int2( 1, 0), 0, maxP);
	int2 pU1 = clamp(pix + int2( 0,-1), 0, maxP);
	int2 pD1 = clamp(pix + int2( 0, 1), 0, maxP);
	int2 pL2 = clamp(pix + int2(-2, 0), 0, maxP);
	int2 pR2 = clamp(pix + int2( 2, 0), 0, maxP);
	int2 pU2 = clamp(pix + int2( 0,-2), 0, maxP);
	int2 pD2 = clamp(pix + int2( 0, 2), 0, maxP);

	float wL1 = exp(-abs(g_linDepth.Load(int3(pL1, 0)) - dC) * invZTol);
	float wR1 = exp(-abs(g_linDepth.Load(int3(pR1, 0)) - dC) * invZTol);
	float wU1 = exp(-abs(g_linDepth.Load(int3(pU1, 0)) - dC) * invZTol);
	float wD1 = exp(-abs(g_linDepth.Load(int3(pD1, 0)) - dC) * invZTol);
	float wL2 = exp(-abs(g_linDepth.Load(int3(pL2, 0)) - dC) * invZTol * 0.70f) * 0.65f;
	float wR2 = exp(-abs(g_linDepth.Load(int3(pR2, 0)) - dC) * invZTol * 0.70f) * 0.65f;
	float wU2 = exp(-abs(g_linDepth.Load(int3(pU2, 0)) - dC) * invZTol * 0.70f) * 0.65f;
	float wD2 = exp(-abs(g_linDepth.Load(int3(pD2, 0)) - dC) * invZTol * 0.70f) * 0.65f;

	float3 posL1 = ReconstructRelWorldPos((float2(pL1) + 0.5f) * sizeInv.zw, g_hwDepth.Load(int3(pL1, 0)));
	float3 posR1 = ReconstructRelWorldPos((float2(pR1) + 0.5f) * sizeInv.zw, g_hwDepth.Load(int3(pR1, 0)));
	float3 posU1 = ReconstructRelWorldPos((float2(pU1) + 0.5f) * sizeInv.zw, g_hwDepth.Load(int3(pU1, 0)));
	float3 posD1 = ReconstructRelWorldPos((float2(pD1) + 0.5f) * sizeInv.zw, g_hwDepth.Load(int3(pD1, 0)));
	float3 posL2 = ReconstructRelWorldPos((float2(pL2) + 0.5f) * sizeInv.zw, g_hwDepth.Load(int3(pL2, 0)));
	float3 posR2 = ReconstructRelWorldPos((float2(pR2) + 0.5f) * sizeInv.zw, g_hwDepth.Load(int3(pR2, 0)));
	float3 posU2 = ReconstructRelWorldPos((float2(pU2) + 0.5f) * sizeInv.zw, g_hwDepth.Load(int3(pU2, 0)));
	float3 posD2 = ReconstructRelWorldPos((float2(pD2) + 0.5f) * sizeInv.zw, g_hwDepth.Load(int3(pD2, 0)));

	float3 dX = (posR1 - relPosW) * wR1 + (relPosW - posL1) * wL1 + (posR2 - relPosW) * (wR2 * 0.5f) + (relPosW - posL2) * (wL2 * 0.5f);
	float3 dY = (posD1 - relPosW) * wD1 + (relPosW - posU1) * wU1 + (posD2 - relPosW) * (wD2 * 0.5f) + (relPosW - posU2) * (wU2 * 0.5f);
	float3 n = cross(dY, dX);
	float nl = dot(n, n);
	if (nl < 1e-10f) return normalize(-relPosW);
	n *= rsqrt(nl);
	if (dot(n, -relPosW) < 0.0f) n = -n;
	return n;
}

float EvalGgxSpec(float3 N, float3 V, float3 L, float rough)
{
	float3 hVec = V + L;
	float hLen2 = dot(hVec, hVec);
	if (hLen2 < 1e-8f) return 0.0f;
	float3 H = hVec * rsqrt(hLen2);
	float ndoth = saturate(dot(N, H));
	float ndotl = saturate(dot(N, L));
	float ndotv = max(dot(N, V), 0.001f);
	float a = max(rough * rough, 0.012f);
	float a2 = a * a;
	float denom = ndoth * ndoth * (a2 - 1.0f) + 1.0f;
	float D = a2 / (PI * denom * denom + 1e-6f);
	float k = (rough + 1.0f);
	k = (k * k) * 0.125f;
	float G = (ndotv / (ndotv * (1.0f - k) + k)) * (ndotl / (ndotl * (1.0f - k) + k));
	return (D * G) / (4.0f * ndotv * ndotl + 1e-4f) * ndotl;
}

// Procedural 0-MB GPU 3D Micro-Relief for dynamic streetlights, headlights & damp asphalt (zero shimmer!)
float3 EvalWorldMicroRelief(int2 pix, float3 posW, float3 N, float3 V, float viewZ, float3 rawSrgb, out float outRoughDelta)
{
	outRoughDelta = 0.0f;
	float distFade = 1.0f - smoothstep(8.0f, 24.0f, viewZ);
	float angleFade = smoothstep(0.28f, 0.65f, saturate(dot(N, V)));
	float maxC = max(rawSrgb.r, max(rawSrgb.g, rawSrgb.b));
	float minC = min(rawSrgb.r, min(rawSrgb.g, rawSrgb.b));
	float sat = (maxC > 1e-4f) ? ((maxC - minC) / maxC) : 0.0f;
	float emisGuard = 1.0f - smoothstep(0.84f, 0.98f, maxC);
	float weight = distFade * angleFade * emisGuard * (1.0f - smoothstep(0.42f, 0.72f, sat));
	if (weight <= 0.01f) return N;

	int2 maxP = int2(sizeInv.xy) - 1;
	int2 pL = clamp(pix + int2(-1,  0), 0, maxP);
	int2 pR = clamp(pix + int2( 1,  0), 0, maxP);
	int2 pU = clamp(pix + int2( 0, -1), 0, maxP);
	int2 pD = clamp(pix + int2( 0,  1), 0, maxP);

	float zTol = max(viewZ * 0.016f, 0.045f);
	float wL = (abs(g_linDepth.Load(int3(pL, 0)) - viewZ) < zTol) ? 1.0f : 0.0f;
	float wR = (abs(g_linDepth.Load(int3(pR, 0)) - viewZ) < zTol) ? 1.0f : 0.0f;
	float wU = (abs(g_linDepth.Load(int3(pU, 0)) - viewZ) < zTol) ? 1.0f : 0.0f;
	float wD = (abs(g_linDepth.Load(int3(pD, 0)) - viewZ) < zTol) ? 1.0f : 0.0f;
	if ((wL + wR) < 0.5f || (wU + wD) < 0.5f) return N;

	float lC = dot(rawSrgb, float3(0.299f, 0.587f, 0.114f));
	float lL = (wL > 0.5f) ? dot(g_colorTex.Load(int3(pL, 0)).rgb, float3(0.299f, 0.587f, 0.114f)) : lC;
	float lR = (wR > 0.5f) ? dot(g_colorTex.Load(int3(pR, 0)).rgb, float3(0.299f, 0.587f, 0.114f)) : lC;
	float lU = (wU > 0.5f) ? dot(g_colorTex.Load(int3(pU, 0)).rgb, float3(0.299f, 0.587f, 0.114f)) : lC;
	float lD = (wD > 0.5f) ? dot(g_colorTex.Load(int3(pD, 0)).rgb, float3(0.299f, 0.587f, 0.114f)) : lC;

	float gx = clamp((lR - lL) * (wL * wR > 0.5f ? 0.5f : 1.0f), -0.22f, 0.22f);
	float gy = clamp((lD - lU) * (wU * wD > 0.5f ? 0.5f : 1.0f), -0.22f, 0.22f);
	float lap = lC - 0.25f * (lL + lR + lU + lD);
	outRoughDelta = clamp(-lap * 1.15f, -0.09f, 0.12f) * weight;

	float3 pRight = ReconstructRelWorldPos((float2(pR) + 0.5f) * sizeInv.zw, g_hwDepth.Load(int3(pR, 0)));
	float3 pLeft  = ReconstructRelWorldPos((float2(pL) + 0.5f) * sizeInv.zw, g_hwDepth.Load(int3(pL, 0)));
	float3 pDown  = ReconstructRelWorldPos((float2(pD) + 0.5f) * sizeInv.zw, g_hwDepth.Load(int3(pD, 0)));
	float3 pUp    = ReconstructRelWorldPos((float2(pU) + 0.5f) * sizeInv.zw, g_hwDepth.Load(int3(pU, 0)));

	float3 tX = (wR > 0.5f && wL > 0.5f) ? (pRight - pLeft) : ((wR > 0.5f) ? (pRight - posW) : (posW - pLeft));
	float3 tY = (wD > 0.5f && wU > 0.5f) ? (pDown  - pUp)   : ((wD > 0.5f) ? (pDown  - posW) : (posW - pUp));
	tX -= N * dot(tX, N);
	tY -= N * dot(tY, N);
	float lx2 = dot(tX, tX);
	float ly2 = dot(tY, tY);
	if (lx2 < 1e-8f || ly2 < 1e-8f) return N;
	tX *= rsqrt(lx2);
	tY *= rsqrt(ly2);

	float strength = 0.55f * weight;
	return normalize(N - tX * (gx * strength) - tY * (gy * strength));
}

// Stochastic 2-Layer Rotated Capillary Raindrop Ripples (ZERO Cartesian dot grid, pure physical normal rings!)
float3 EvalRainRippleLayer(float2 p, float timeSec, float rainAmt, float distW, float rate, float seedOff)
{
	float2 baseCell = floor(p);
	float2 baseFrac = frac(p);
	float2 totalN = float2(0.0f, 0.0f);
	float  totalRing = 0.0f;
	float  occThresh = lerp(0.18f, 0.52f, rainAmt);
	[unroll]
	for (int cy = -1; cy <= 1; ++cy) {
		[unroll]
		for (int cx = -1; cx <= 1; ++cx) {
			float2 cell = baseCell + float2((float)cx, (float)cy);
			float tCell = timeSec * rate + Hash21(cell + seedOff) * 13.7f;
			float cycle = floor(tCell);
			float phase = frac(tCell);
			float spawnRnd = Hash21(cell + cycle * 73.13f + seedOff);
			if (spawnRnd > occThresh) continue;
			float2 jit = (float2(Hash21(cell + cycle * 19.3f + seedOff), Hash21(cell + cycle * 47.9f + seedOff)) - 0.5f) * 0.78f;
			float2 center = float2((float)cx, (float)cy) + float2(0.5f, 0.5f) + jit;
			float2 d = baseFrac - center;
			float dist = length(d);
			float maxR = lerp(0.24f, 0.42f, frac(spawnRnd * 17.3f));
			if (dist < maxR) {
				float radius = lerp(0.06f, maxR, sqrt(phase));
				float dr = dist - radius;
				float w = 0.026f + distW * 0.0012f;
				float env = exp(-(dr * dr) / (w * w)) * (1.0f - smoothstep(maxR * 0.80f, maxR, dist));
				float life = (1.0f - phase) * (1.0f - phase) * smoothstep(0.0f, 0.08f, phase);
				float2 dir = (dist > 1e-4f) ? (d / dist) : float2(0.0f, 0.0f);
				float slope = sin(clamp(dr / w, -1.5f, 1.5f) * PI) * env * life;
				totalN += dir * (slope * 0.14f);
				totalRing += env * life;
			}
		}
	}
	return float3(totalN, totalRing);
}

float3 EvalRainRipples(float2 worldXY, float timeSec, float rainAmt, float distW)
{
	float distFade = 1.0f - smoothstep(6.0f, 18.0f, distW);
	if (distFade <= 0.01f) return float3(0.0f, 0.0f, 0.0f);
	// Layer A + Layer B rotated 37 deg at prime ratio -> completely destroys any axis-aligned lattice!
	float3 rA = EvalRainRippleLayer(worldXY * 0.85f, timeSec, rainAmt, distW, 1.35f, 0.0f);
	float2 rotXY = float2(worldXY.x * 0.7986f - worldXY.y * 0.6018f, worldXY.x * 0.6018f + worldXY.y * 0.7986f);
	float3 rB = EvalRainRippleLayer(rotXY * 1.45f, timeSec, rainAmt, distW, 1.65f, 31.7f);
	float2 totalN = rA.xy + float2(rB.x * 0.7986f + rB.y * 0.6018f, -rB.x * 0.6018f + rB.y * 0.7986f) * 0.75f;
	float scale = saturate(rainAmt * 1.25f) * distFade;
	return float3(totalN * scale, saturate(rA.z + rB.z * 0.7f) * scale);
}

// Crisp animated underwater/shallow caustics pattern (two counter-drifting warped wave lattices)
float EvalWaterCaustics(float2 p, float t)
{
	float2 a = p * 0.55f + float2(t * 0.22f, t * 0.14f);
	float2 b = p * 0.82f - float2(t * 0.18f, -t * 0.25f) + float2(3.7f, 8.1f);
	float n1 = ValueNoise2D(a + float2(ValueNoise2D(a * 1.4f + t * 0.15f), ValueNoise2D(a * 1.4f - t * 0.12f)) * 0.65f);
	float n2 = ValueNoise2D(b + float2(ValueNoise2D(b * 1.3f - t * 0.14f), ValueNoise2D(b * 1.3f + t * 0.16f)) * 0.65f);
	float ridge1 = 1.0f - abs(n1 * 2.0f - 1.0f);
	float ridge2 = 1.0f - abs(n2 * 2.0f - 1.0f);
	return pow(saturate(ridge1 * ridge2 * 1.35f), 2.4f);
}

// Reworked GTA V / California Ocean Water:
// - Evaluates waves on the TRUE horizontal water plane (Z = waterLevel), never stretched onto underwater walls!
// - Preserves original water texture + transparent shallows with animated caustics & subtle shoreline foam
// - Rich turquoise-to-deep-ocean Beer-Lambert depth absorption + crisp multi-scale normal waves + GGX sun sparkle
float3 EvalTrilogyWater(float3 surfacePosW, float3 floorPosW, float3 V, float surfDist, float waterDepth,
                        float3 baseLin, float csmVis, out float outSsrMask)
{
	float t = depthTime.z;
	// 3-layer directional wave heightfield on true horizontal surfacePosW.xy
	float2 p0 = surfacePosW.xy * 0.11f + float2(t * 0.18f, t * 0.11f);
	float2 p1 = float2(surfacePosW.x * 0.866f - surfacePosW.y * 0.500f,
	                   surfacePosW.x * 0.500f + surfacePosW.y * 0.866f) * 0.29f - float2(t * 0.26f, -t * 0.19f);
	float2 p2 = surfacePosW.xy * 0.72f + float2(-t * 0.34f, t * 0.28f);

	float h0 = Fbm3(p0) * 0.52f + Fbm3(p1) * 0.32f + ValueNoise2D(p2) * 0.16f;
	float eps = 0.055f;
	float hx = Fbm3(p0 + float2(eps, 0.0f)) * 0.52f + Fbm3(p1 + float2(eps * 1.6f, 0.0f)) * 0.32f + ValueNoise2D(p2 + float2(eps * 2.6f, 0.0f)) * 0.16f;
	float hy = Fbm3(p0 + float2(0.0f, eps)) * 0.52f + Fbm3(p1 + float2(0.0f, eps * 1.6f)) * 0.32f + ValueNoise2D(p2 + float2(0.0f, eps * 2.6f)) * 0.16f;

	float distAtten = exp(-surfDist * 0.0042f);
	float microAtten = exp(-surfDist * 0.016f);
	float2 grad = float2(hx - h0, hy - h0) * (2.85f * distAtten);
	// Add gentle directional swell ribs so water reads unmistakably as moving liquid even from high altitude
	float swell = sin(surfacePosW.x * 0.48f + surfacePosW.y * 0.31f + t * 1.55f) * 0.032f
	            + sin(surfacePosW.x * 0.27f - surfacePosW.y * 0.62f - t * 1.15f) * 0.024f;
	grad += float2(swell, swell * 0.75f) * distAtten;

	if (weatherParams.x > 0.05f && waterParams.w > 0.5f && ssrFlags.z < 0.5f && surfDist < 22.0f) {
		grad += EvalRainRipples(surfacePosW.xy, t, weatherParams.x, surfDist).xy * 0.90f;
	}
	float3 Nw = normalize(float3(-grad.x, -grad.y, 1.0f));

	float dayFactor  = (sunDirW.w < 0.5f) ? saturate(sunDirW.z * 2.4f + 0.16f) : 0.0f;
	float nightScale = lerp(0.18f, 1.0f, dayFactor);
	float rainCloud  = saturate(weatherParams.x * 0.85f);

	// Physical Beer-Lambert depth absorption: crystal-clear shallows -> California turquoise -> deep ocean navy
	float3 shallowCol = lerp(float3(0.045f, 0.235f, 0.265f), float3(0.035f, 0.095f, 0.115f), rainCloud) * nightScale;
	float3 deepCol    = lerp(float3(0.008f, 0.052f, 0.095f), float3(0.012f, 0.032f, 0.048f), rainCloud) * nightScale;
	deepCol *= lerp(float3(1.0f, 1.0f, 1.0f), saturate(skylightCol.rgb * 1.35f + 0.15f), 0.35f);

	// Keep original texture/floor clearly readable in shallows (0..5m), and fully absorb ugly deep
	// GTA:SA seabed drop-off walls & world-edge polygons in deep ocean (>12m) via Beer-Lambert opacity!
	float depthT = 1.0f - exp(-max(waterDepth, 0.0f) * 0.28f);
	float3 bodyCol = lerp(shallowCol, deepCol, depthT);

	// Subtle animated sunlight caustics visible through shallow water on floor/submerged objects
	float causticsMask = (1.0f - smoothstep(0.4f, 9.5f, waterDepth)) * dayFactor * csmVis * (1.0f - rainCloud * 0.85f) * microAtten;
	float caustics = (causticsMask > 0.01f) ? EvalWaterCaustics(floorPosW.xy, t) : 0.0f;
	float3 refractedBase = baseLin * lerp(float3(0.92f, 0.98f, 1.00f), float3(0.48f, 0.78f, 0.86f), depthT);
	refractedBase += refractedBase * sunColor.rgb * (caustics * causticsMask * 0.75f);

	float waterOpacity = lerp(0.24f, 0.98f, depthT);
	float3 col = lerp(refractedBase, bodyCol, waterOpacity);

	// Subtle wave trough/crest shading so waves have tangible volume
	float waveShade = clamp((h0 - 0.50f) * 0.45f * distAtten, -0.14f, 0.18f);
	col *= (1.0f + waveShade);

	// Backlit turquoise subsurface scattering on wave crests + soft shoreline foam ONLY where waterDepth < 0.55m
	float sssW = pow(saturate(dot(V, normalize(-sunDirW.xyz + Nw * 0.45f))), 3.2f) * dayFactor * csmVis;
	col += shallowCol * (sssW * 0.34f);

	float shoreNoise = ValueNoise2D(surfacePosW.xy * 1.35f + float2(t * 0.35f, -t * 0.25f));
	float shoreFoam = (1.0f - smoothstep(0.02f, 0.55f, waterDepth)) * smoothstep(0.32f, 0.72f, shoreNoise + (0.35f - waterDepth)) * distAtten;
	float crestFoam = smoothstep(0.74f, 0.92f, h0) * distAtten * dayFactor * 0.22f;
	float3 foamCol = lerp(float3(0.32f, 0.38f, 0.44f), float3(0.88f, 0.93f, 0.96f), dayFactor) * lerp(1.0f, 0.65f, rainCloud);
	col = lerp(col, foamCol, saturate((shoreFoam * 0.55f + crestFoam) * 0.75f));

	// Physical Schlick Fresnel (F0 = 0.02): looking down sees clear water & floor, grazing angles reflect sky/world
	float ndotv = saturate(dot(Nw, V));
	float fresnel = 0.02f + 0.96f * pow(1.0f - ndotv, 5.0f);
	float3 reflDir = reflect(-V, Nw);
	float3 skyEnv = lerp(lerp(skyLower.rgb, skyUpper.rgb, pow(saturate(reflDir.z), 0.65f)), skyReflCol.rgb, 0.35f);
	float envAmt = (ssrFlags.x > 0.5f) ? saturate(fresnel * 0.42f + 0.04f) : saturate(fresnel * 0.82f + 0.06f);
	col = lerp(col, skyEnv, envAmt);

	// Crisp sun/moon sparkle highlights across wave facets (anti-aliased with distance)
	float roughness = clamp(0.045f + saturate(surfDist * 0.0012f) * 0.38f + (1.0f - distAtten) * 0.14f, 0.045f, 0.65f);
	float spec = EvalGgxSpec(Nw, V, sunDirW.xyz, roughness) * csmVis * (1.0f - rainCloud * 0.90f);
	col += sunColor.rgb * min(spec * (sunDirW.w < 0.5f ? 1.75f : 0.45f), 2.8f);

	outSsrMask = saturate(fresnel * 0.92f * (1.0f - roughness * 0.42f));
	return col;
}

// True 3D World-Space Ray-Plane Volumetric Rain (exact world X/Y vertical rain curtains!)
// Every drop lives at a real 3D (X,Y,Z) world point: true camera motion parallax when driving,
// true 3D perspective shrinking with distance, and exact per-drop Z-buffer occlusion behind cars/buildings!
float EvalRainPlaneAxis(float camAxis, float rayAxis, float3 camP, float3 rayDir, float viewZ,
                        float rainAmt, float timeSec, float spacing, float maxRange, int axisId)
{
	float absR = abs(rayAxis);
	float angleFade = smoothstep(0.18f, 0.48f, absR);
	if (angleFade <= 0.01f) return 0.0f;

	float stepDir = (rayAxis > 0.0f) ? 1.0f : -1.0f;
	float baseIdx = (rayAxis > 0.0f) ? ceil(camAxis / spacing) : floor(camAxis / spacing);
	float occ = lerp(0.16f, 0.44f, saturate(rainAmt));
	float sum = 0.0f;

	[unroll]
	for (int k = 0; k < 5; ++k) {
		float idx = baseIdx + stepDir * (float)k;
		float planePos = idx * spacing;
		float t = (planePos - camAxis) / rayAxis;
		if (t <= 1.4f || t >= min(viewZ + 0.5f, maxRange)) continue;

		float3 P = camP + rayDir * t;
		float distFade = smoothstep(1.4f, 3.0f, t) * (1.0f - smoothstep(maxRange * 0.62f, maxRange, t));
		float occVis   = smoothstep(t - 0.35f, t + 0.55f, viewZ);
		if (distFade * occVis <= 0.01f) continue;

		// True 3D world-space wind slant along the plane's horizontal tangent
		float hCoord = (axisId == 0) ? (P.y + P.z * 0.07f) : (P.x + P.z * 0.05f);
		float cellW  = 0.58f;
		float u      = hCoord / cellW;
		float colId  = floor(u);
		float colF   = frac(u) - 0.5f;

		// Wrap hash coordinates cleanly so precision stays razor-sharp at +/-3000m across San Andreas
		float hCol = colId - floor(colId * (1.0f / 512.0f)) * 512.0f;
		float hIdx = idx   - floor(idx   * (1.0f / 256.0f)) * 256.0f;
		float colRnd = Hash21(float2(hCol, hIdx * 13.7f + (float)axisId * 41.3f));

		// Real-world raindrop fall velocity (~12-16 m/s) in world Z
		float fallSpeed = 12.5f + colRnd * 4.5f;
		float cellH     = 2.65f;
		float v         = (P.z + timeSec * fallSpeed) / cellH + colRnd * 19.3f;
		float rowId     = floor(v);
		float rowF      = frac(v);
		float hRow      = rowId - floor(rowId * (1.0f / 512.0f)) * 512.0f;

		float dropRnd = Hash21(float2(hCol * 1.37f + hIdx * 7.13f, hRow * 2.19f + (float)axisId * 67.1f));
		if (dropRnd < occ) {
			float xOff = (Hash21(float2(hCol * 3.1f + hIdx, hRow * 5.7f + (float)axisId * 19.0f)) - 0.5f) * 0.72f;
			float dxMeters = abs(colF - xOff) * cellW;
			// Anti-aliased physical droplet width (~5.5mm near, scales smoothly to ~1.3px far)
			float halfW = max(0.0055f, t * 0.00095f);
			float xMask = smoothstep(halfW, halfW * 0.12f, dxMeters);
			// Tapered motion-blurred droplet tail (brighter bottom head, soft upper fade)
			float streakLen = lerp(0.24f, 0.48f, frac(dropRnd * 13.7f));
			float yMask = smoothstep(0.0f, 0.07f, rowF) * (1.0f - smoothstep(streakLen * 0.35f, streakLen, rowF));
			float persp = saturate(5.5f / max(t, 2.8f));
			sum += xMask * yMask * distFade * occVis * persp * (0.50f + 0.50f * frac(dropRnd * 29.3f));
		}
	}
	return sum * angleFade;
}

float3 EvalRainStreaks(float3 rayDir, float viewZ, float rainAmt, float3 baseLit, float underW)
{
	float dryMask = 1.0f - saturate(underW * 2.0f);
	if (rainAmt <= 0.05f || camPosW.w > 0.5f || ssrFlags.z > 0.5f || camPosW.z > 950.0f || dryMask <= 0.01f)
		return float3(0.0f, 0.0f, 0.0f);

	float t = depthTime.z;
	// Intersect 5 world X-planes + 5 world Y-planes (3.6m spacing, covers 1.4m..20m in true 3D space!)
	float dropX = EvalRainPlaneAxis(camPosW.x, rayDir.x, camPosW.xyz, rayDir, viewZ, rainAmt, t, 3.6f, 20.0f, 0);
	float dropY = EvalRainPlaneAxis(camPosW.y, rayDir.y, camPosW.xyz, rayDir, viewZ, rainAmt, t, 3.6f, 20.0f, 1);
	float totalDrop = saturate(dropX + dropY);
	if (totalDrop <= 0.001f) return float3(0.0f, 0.0f, 0.0f);

	// Silvery rain threads lit by overcast sky + local streetlamps/headlights
	float3 rainCol = lerp(float3(0.22f, 0.26f, 0.32f), skyLower.rgb * 1.25f + float3(0.12f, 0.15f, 0.20f), 0.60f);
	float localLight = saturate(Luma(baseLit) * 1.7f);
	rainCol = rainCol * lerp(0.45f, 1.0f, 1.0f - lightMeta.w * 0.52f) + baseLit * (0.58f * localLight);
	return rainCol * (totalDrop * saturate(rainAmt * 1.25f) * dryMask * 0.48f);
}

float EvalLightContactShadow(float3 posW, float3 N, float3 L, float lightDist, float viewZ, float2 pix)
{
	if (viewZ > 36.0f || lightDist < 1.2f) return 1.0f;
	float anim = (lightMeta.z > 0.5f) ? frac(depthTime.w * 0.6180339f) : 0.0f;
	float jitter = IGN(pix + float2(11.3f, 27.7f) * anim);
	float maxLen = min(lightDist * 0.55f, 1.45f);
	float stepLen = maxLen * 0.25f;
	float thickness = clamp(0.14f + viewZ * 0.014f, 0.14f, 0.52f);
	float occ = 0.0f;
	[unroll]
	for (int s = 1; s <= 4; ++s) {
		float t = ((float)s - 0.5f + (jitter - 0.5f) * 0.40f) * stepLen;
		float3 spW = posW + N * 0.045f + L * t;
		float4 clipP = mul(float4(spW, 1.0f), mViewProj);
		if (clipP.w > 0.05f) {
			float2 suv = float2(clipP.x / clipP.w * 0.5f + 0.5f, 0.5f - clipP.y / clipP.w * 0.5f);
			if (all(suv >= 0.002f) && all(suv <= 0.998f)) {
				float sampleZ = g_linDepth.SampleLevel(g_smpPoint, suv, 0);
				float dz = clipP.w - sampleZ;
				if (dz > 0.045f && dz < thickness) {
					float hitW = smoothstep(0.045f, 0.11f, dz) * (1.0f - smoothstep(thickness * 0.65f, thickness, dz));
					occ = max(occ, hitW * (1.0f - (float)s / 5.2f));
				}
			}
		}
	}
	return 1.0f - occ * 0.66f * (1.0f - smoothstep(22.0f, 36.0f, viewZ));
}

float EvalLightVolumetric(float3 camP, float3 rayDir, float maxDist, float3 lPos, float lRad, float3 lDir, float lType, float volAtm)
{
	if (volAtm <= 0.01f) return 0.0f;
	if (lType > 1.5f && lDir.z < -0.5f) {
		// Streetlamp atmospheric downward mist cone + bulb halo
		float3 coneCenter = lPos + float3(0.0f, 0.0f, -2.2f);
		float tRaw = dot(coneCenter - camP, rayDir);
		if (tRaw <= 0.6f || tRaw >= min(maxDist + 3.5f, 145.0f)) return 0.0f;
		float tC = clamp(tRaw, 0.6f, min(maxDist, 145.0f));
		float3 v = (camP + rayDir * tC) - lPos;
		float r = length(v);
		float maxR = max(lRad * 0.72f, 5.5f);
		if (r >= maxR) return 0.0f;
		float downMask = smoothstep(-0.10f, 0.72f, -v.z / max(r, 0.25f));
		float radial = exp(-(r * r) / max(lRad * lRad * 0.085f, 3.2f));
		float occFade = smoothstep(-2.0f, 2.5f, maxDist - tRaw);
		// Fade out near camera so standing under a streetlamp NEVER bathes the player/cars in milky fog!
		float nearFade = smoothstep(3.5f, 10.5f, tC);
		float dFade = 1.0f - smoothstep(75.0f, 140.0f, tC);
		return radial * (0.28f + 0.72f * downMask) * occFade * nearFade * dFade * volAtm * 0.028f;
	}
	if (lType > 0.5f && lType < 1.5f) {
		// Vehicle directional headlight volumetric beam in mist/rain/night (sleek collimated NVE beam!)
		float3 sDir = normalize(lDir + float3(0.0f, 0.0f, 1e-5f));
		float3 beamCenter = lPos + sDir * min(lRad * 0.34f, 6.5f);
		float tRaw = dot(beamCenter - camP, rayDir);
		if (tRaw <= 1.2f || tRaw >= min(maxDist + 3.0f, 110.0f)) return 0.0f;
		float tC = clamp(tRaw, 1.2f, min(maxDist, 110.0f));
		float t0 = clamp(tC - 2.0f, 1.2f, maxDist);
		float t1 = clamp(tC + 2.0f, 1.2f, maxDist);
		float3 v0 = (camP + rayDir * t0) - lPos;
		float3 v1 = (camP + rayDir * t1) - lPos;
		float d0 = length(v0);
		float d1 = length(v1);
		float c0 = smoothstep(0.84f, 0.99f, dot(v0 / max(d0, 0.1f), sDir)) * smoothstep(-1.4f, -0.2f, v0.z);
		float c1 = smoothstep(0.84f, 0.99f, dot(v1 / max(d1, 0.1f), sDir)) * smoothstep(-1.4f, -0.2f, v1.z);
		float b0 = (c0 * c0) * exp(-d0 * 0.19f) * smoothstep(0.55f, 2.2f, d0);
		float b1 = (c1 * c1) * exp(-d1 * 0.19f) * smoothstep(0.55f, 2.2f, d1);
		float3 camFromL = camP - lPos;
		float camDistL = length(camFromL);
		float camInCone = smoothstep(0.45f, 0.85f, dot(camFromL / max(camDistL, 0.1f), sDir)) *
		                  (1.0f - smoothstep(4.0f, 14.0f, camDistL));
		float nearFade = smoothstep(2.8f, 8.5f, tC) * (1.0f - camInCone * 0.88f);
		float phase = 0.55f + 0.35f * pow(saturate(dot(-rayDir, sDir)), 3.0f);
		float occFade = smoothstep(-2.0f, 2.5f, maxDist - tRaw);
		float dFade = 1.0f - smoothstep(55.0f, 100.0f, tC);
		return 0.5f * (b0 + b1) * phase * occFade * nearFade * dFade * volAtm * 0.036f;
	}
	return 0.0f;
}

float3 EvalSunLightShafts(float2 uv, int2 pix, float underW)
{
	float dryMask = 1.0f - saturate(underW * 2.0f);
	float dirFade = smoothstep(0.12f, 0.48f, sunPosScreen.w);
	if (csmWorldTexel.w <= 0.01f || sunPosScreen.z < 0.5f || dirFade <= 0.001f ||
	    camPosW.w > 0.5f || ssrFlags.z > 0.5f || camPosW.z > 950.0f || lightMeta.w > 0.75f || dryMask <= 0.01f)
		return float3(0.0f, 0.0f, 0.0f);

	float2 toSun = sunPosScreen.xy - uv;
	float sunScreenDist = length(toSun);
	if (sunScreenDist >= 0.92f) return float3(0.0f, 0.0f, 0.0f);

	float anim = (lightMeta.z > 0.5f) ? frac(depthTime.w * 0.17f) : 0.0f;
	float jitter = IGN(float2(pix) + float2(3.7f, 9.1f) * anim);
	float shaft = 0.0f;
	float2 stepUv = toSun * (0.42f / 12.0f);
	[loop]
	for (int s = 1; s <= 12; ++s) {
		float2 suv = uv + stepUv * ((float)s - 0.5f + (jitter - 0.5f) * 0.50f);
		float2 clamped = clamp(suv, 0.002f, 0.998f);
		float inBounds = (all(suv >= 0.0f) && all(suv <= 1.0f)) ? 1.0f : 0.35f;
		float d = g_hwDepth.SampleLevel(g_smpPoint, clamped, 0);
		shaft += smoothstep(0.9994f, 0.99985f, d) * (1.0f - (float)s / 13.5f) * inBounds;
	}
	shaft *= (1.0f / 12.0f);
	float dayF = 1.0f - smoothstep(0.35f, 0.75f, lightMeta.w);
	float lowSunBoost = lerp(1.20f, 0.45f, saturate(sunDirW.z * 1.8f));
	float radialFade = pow(1.0f - saturate(sunScreenDist / 0.92f), 2.0f);
	return sunColor.rgb * (shaft * radialFade * lowSunBoost * csmWorldTexel.w * dirFade * dayF * dryMask * (1.0f - saturate(weatherParams.x * 0.85f)) * 0.22f);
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
	bool  isSky   = (hwDepth >= 0.99985f) || (viewZ >= depthTime.y * 0.996f);
	float underW  = camFwdW.w;
	float4 rawCol = g_colorTex.Load(int3(pix, 0));
	float skyCov  = (weatherParams.z > 0.5f) ? rawCol.a : (isSky ? 1.0f : 0.0f);
	if (isSky) skyCov = 1.0f;
	float fgCov   = 1.0f - skyCov;

	float3 relPosW = ReconstructRelWorldPos(uv, (skyCov >= 0.995f) ? 0.5f : hwDepth);
	float3 posW    = camPosW.xyz + relPosW;
	float  distW   = length(relPosW);
	float3 rayDir  = relPosW / max(distW, 1e-4f);
	float3 V       = -rayDir;

	float4 matEnc = g_matMask.Load(int3(pix, 0));
	uint packedMat = (uint)(matEnc.a * 65535.0f + 0.5f);
	uint matTag    = packedMat >> 12u;
	float tagCov   = (weatherParams.z > 0.5f) ? saturate((float)((packedMat >> 7u) & 31u) / 31.0f) : 1.0f;
	float matRough = (float)(packedMat & 127u) / 127.0f;

	// Open-ocean water renders with ZWRITE=0 over sky depth (no seabed mesh below):
	// never early-out as sky; intersect the horizontal water plane Z = waterParams.x instead!
	const bool isOpenOcean = (skyCov >= 0.995f) && (matTag == 3u) && (waterParams.y > 0.5f) &&
	                         (underW < 0.5f) && (camPosW.z > waterParams.x + 0.02f) && (rayDir.z < -0.001f);

	if (skyCov >= 0.995f && !isOpenOcean) {
		int nLights = (int)(lightMeta.x + 0.5f);
		if (nLights > 0 && featureFlags2.y > 0.001f) {
			float nightBoost = lerp(0.50f, 1.05f, lightMeta.w);
			float volAtm = saturate(weatherParams.x * 0.55f + uplightCol.w * 0.35f) *
			               (1.0f - saturate(underW * 2.0f));
			float3 cAcc = float3(0.0f, 0.0f, 0.0f);
			[loop]
			for (int i = 0; i < nLights; ++i) {
				float3 lPos = lightPosRad[i].xyz;
				float  lRad = max(lightPosRad[i].w, 1.0f);
				float3 lCol = SrgbToLinear(lightColInt[i].rgb) * lightColInt[i].w;
				float  lType = lightDirType[i].w;
				if (volAtm > 0.01f) {
					float vAmt = EvalLightVolumetric(camPosW.xyz, rayDir, 145.0f, lPos, lRad, lightDirType[i].xyz, lType, volAtm);
					cAcc += lCol * vAmt;
				}
				if (lType > 1.5f) continue; // CCorona lights already have native GTA:SA coronas + HDR bloom!
				float faceS = 1.0f;
				if (lType > 0.5f && lType < 1.5f) {
					faceS = smoothstep(0.35f, 0.88f, dot(-rayDir, normalize(lightDirType[i].xyz + 1e-5f)));
					if (faceS <= 0.01f) continue;
				}
				float3 camToL = lPos - camPosW.xyz;
				float tProj = dot(camToL, rayDir);
				if (tProj > 1.5f && tProj < 160.0f) {
					float worldPerp = length(lPos - (camPosW.xyz + rayDir * tProj));
					float angDist = max(worldPerp / max(tProj, 1.0f), worldPerp * 0.018f);
					if (angDist < 0.055f) {
						float core = exp(-angDist * angDist * 55000.0f) * 0.45f;
						float aura = exp(-angDist * 95.0f) * 0.045f;
						cAcc += lCol * (core + aura) * (1.0f - smoothstep(90.0f, 155.0f, tProj)) * (0.095f * faceS);
					}
				}
			}
			lit += cAcc * (nightBoost * featureFlags2.y);
		}
		if (underW > 0.01f && waterParams.y > 0.5f) {
			float dayUW = (sunDirW.w < 0.5f) ? saturate(sunDirW.z * 2.2f + 0.18f) : 0.12f;
			float3 uwDeepCol = float3(0.012f, 0.075f, 0.115f) * lerp(0.28f, 1.0f, dayUW);
			float3 uwBright  = float3(0.055f, 0.245f, 0.305f) * lerp(0.25f, 1.0f, dayUW);
			// Snell's window overhead when looking up through the water surface; seamless deep water at horizon (NO hard blue box!)
			float snell = smoothstep(0.18f, 0.72f, rayDir.z);
			float2 surfUv = camPosW.xy + rayDir.xy * (abs(waterParams.x - camPosW.z) / max(rayDir.z, 0.15f));
			float ripple = ValueNoise2D(surfUv * 0.35f + float2(depthTime.z * 0.25f, -depthTime.z * 0.18f));
			float3 skyFiltered = lit * float3(0.42f, 0.82f, 0.92f) * (0.75f + 0.35f * ripple);
			float3 uwSky = lerp(uwDeepCol, lerp(uwBright, skyFiltered, 0.65f), snell);
			lit = lerp(lit, uwSky, underW);
		}
		lit += EvalSunLightShafts(uv, pix, underW);
		lit += EvalRainStreaks(rayDir, depthTime.y, weatherParams.x, lit, underW);
		g_outHdr[pix] = float4(max(lit, 0.0f), 0.0f);
		return;
	}

	float3 rawSrgb = rawCol.rgb;
	float3 colorLin = SrgbToLinear(rawSrgb);
	if (isOpenOcean) {
		float tOcean = min((waterParams.x - camPosW.z) / rayDir.z, depthTime.y * 0.99f);
		relPosW = rayDir * max(tOcean, 0.1f);
		posW    = camPosW.xyz + relPosW;
		distW   = length(relPosW);
		viewZ   = distW;
		skyCov  = 0.0f;
		fgCov   = 1.0f;
		tagCov  = 1.0f;
	}
	float3 encN   = matEnc.rgb * 2.0f - 1.0f;
	float  eLen2  = dot(encN, encN);
	float3 geomN  = ReconstructNormalFromDepth(pix, relPosW);
	float3 N      = (eLen2 > 0.15f) ? (encN * rsqrt(eLen2)) : geomN;
	if (dot(N, V) < -0.25f) N = geomN;
	float microRoughDelta = 0.0f;
	bool isWorldOrRoad = (matTag == 0u || matTag == 5u);
	float3 Nrelief = (isWorldOrRoad && matRough <= 0.01f) ? EvalWorldMicroRelief(pix, relPosW, N, V, viewZ, rawSrgb, microRoughDelta) : N;
	float3 Nshade = Nrelief;

	float ssrMask = 0.0f;
	float defaultR = (matRough > 0.01f) ? matRough : clamp(0.72f + microRoughDelta, 0.45f, 0.92f);
	float surfRough = (matTag == 1u) ? 0.18f : ((matTag == 4u || matTag == 7u) ? 0.10f : ((matTag == 6u) ? clamp(defaultR * 0.7f, 0.16f, 0.36f) : defaultR));
	float rainDamp  = 1.0f - saturate(weatherParams.x * 0.90f);
	bool  sheltered = (ssrFlags.z > 0.5f);
	bool  isIndoor  = (camPosW.w > 0.5f);

	// Exact Water detection: pixel-exact CWaterLevel::RenderWater tag (matTag == 3) + flat ocean fallback
	bool isWater = (matTag == 3u) && (underW < 0.5f);
	if (!isWater && waterParams.y > 0.5f && camPosW.w < 0.5f && matTag == 0u && underW < 0.5f) {
		float origLuma = Luma(colorLin);
		if (abs(posW.z - waterParams.x) < 1.25f && N.z > 0.96f && rawSrgb.b > rawSrgb.r * 1.08f && rawSrgb.g > rawSrgb.r * 0.98f && origLuma < 0.45f)
			isWater = true;
	}

	// 1) Reworked Trilogy Water (true water-plane ray intersection + Beer-Lambert depth + caustics + waves!)
	[branch]
	if (isWater && waterParams.y > 0.5f) {
		float3 surfPosW = posW;
		float  surfDist = distW;
		float  wDepth   = 2.2f;
		// GTA:SA water renders with ZWRITEENABLE=0, so hwDepth holds the seabed/submerged object behind the water!
		// Intersect the view ray with the horizontal water plane Z = waterParams.x to get exact surface pos & true water depth.
		if (isOpenOcean) {
			surfDist = distW;
			surfPosW = posW;
			wDepth   = 40.0f;
		} else if (camPosW.z > waterParams.x + 0.02f && rayDir.z < -0.001f) {
			float tPlane = (waterParams.x - camPosW.z) / rayDir.z;
			if (tPlane > 0.1f && tPlane <= distW + 1.5f) {
				surfDist = tPlane;
				surfPosW = camPosW.xyz + rayDir * tPlane;
				wDepth   = max(waterParams.x - posW.z, 0.0f);
			}
		} else {
			wDepth = max(waterParams.x - posW.z, 0.0f);
		}
		float wSsr = 0.0f;
		float3 waterCol = EvalTrilogyWater(surfPosW, posW, V, surfDist, wDepth, colorLin, csmVis, wSsr);
		float wBlend = tagCov * fgCov;
		lit = lerp(lit, waterCol, wBlend);
		ssrMask = wSsr * wBlend;
	} else {
		// Vehicle Paint (tag 1), Vehicle Glass (tag 4) & Building Glass (tag 7) SSR + Cubemap masks
		if (featureFlags2.x > 0.5f && (matTag == 1u || matTag == 4u || matTag == 7u)) {
			float ndvCar = saturate(dot(N, V));
			float underGuard = (matTag == 4u || matTag == 7u) ? smoothstep(-0.35f, 0.05f, N.z) : smoothstep(-0.55f, -0.10f, N.z);
			float fresCoat = (matTag == 4u)
				? (0.04f + 0.76f * pow(1.0f - ndvCar, 5.0f))
				: ((matTag == 7u)
					? (0.05f + 0.80f * pow(1.0f - ndvCar, 5.0f))
					: (0.04f + 0.82f * pow(1.0f - ndvCar, 5.0f)));
			ssrMask = saturate(fresCoat * underGuard) * tagCov * fgCov;
		}

		// 2) Authentic Tier-1 Wet Roads & Organic Puddles (strictly outdoors, zero puddles in garages/SA-MP interiors!)
		[branch]
		if (waterParams.z > 0.5f && !isIndoor && weatherParams.y > 0.02f && isWorldOrRoad && underW < 0.5f) {
			float upMask = pow(saturate(N.z), 6.0f);
			if (upMask > 0.05f) {
				bool isGrass = (matTag != 5u) && (rawSrgb.g > rawSrgb.r * 1.12f && rawSrgb.g > rawSrgb.b * 1.15f);
				float roadMask = (matTag == 5u) ? 1.0f : (isGrass ? 0.0f : 0.72f);
				float distFade = exp(-distW * 0.008f);
				float wetAmt = weatherParams.y * upMask * fgCov;
				float roadWet = wetAmt * roadMask;

				// Organic 25-40% puddle pools with crisp meniscus edge (never a 70% flooded uniform mirror!)
				float puddleN = Fbm3(posW.xy * 0.055f) * 0.82f + ValueNoise2D(posW.xy * 0.21f) * 0.18f - Luma(rawSrgb) * 0.06f;
				float puddleMask = smoothstep(0.50f - roadWet * 0.09f, 0.59f - roadWet * 0.07f, puddleN) * roadWet * distFade;
				float dampMask = saturate(wetAmt * lerp(0.25f, 0.65f, roadMask));

				// Physical thin-film darkening + subtle saturation deepening (preserves yellow road lines & warm light!)
				lit *= lerp(1.0f, 0.48f, dampMask * 0.65f + puddleMask * 0.35f);
				if (roadWet > 0.02f) {
					float wetL = Luma(lit);
					lit = lerp(float3(wetL, wetL, wetL), lit, 1.0f + 0.16f * dampMask);

					// Smooth mirror puddles stay glassy flat while damp rough asphalt keeps tactile micro-relief!
					float3 Nwet = normalize(lerp(Nrelief, N, puddleMask * 0.90f));
					float  ripRing = 0.0f;
					float  ripMask = smoothstep(0.18f, 0.55f, puddleMask);
					if (waterParams.w > 0.5f && weatherParams.x > 0.04f && ripMask > 0.01f && distW < 18.0f) {
						float3 rip = EvalRainRipples(posW.xy, depthTime.z, weatherParams.x, distW);
						Nwet = normalize(float3(Nwet.x + rip.x * ripMask, Nwet.y + rip.y * ripMask, Nwet.z));
						ripRing = rip.z * ripMask;
					}
					Nshade = Nwet;

					float wetRough = clamp(lerp(0.36f, 0.05f, puddleMask) + microRoughDelta * (1.0f - puddleMask * 0.90f) + (1.0f - distFade) * 0.22f, 0.05f, 0.65f);
					surfRough = lerp(surfRough, wetRough, roadWet);
					float fresW = 0.02f + 0.98f * pow(1.0f - saturate(dot(Nwet, V)), 4.5f);
					float3 envRefl = lerp(skyLower.rgb, skyReflCol.rgb, 0.55f);
					// Avoid double reflection when SSR is active; subtle grazing sky glint on puddle ripple crests ONLY!
					float envBlend = (ssrFlags.x > 0.5f) ? (fresW * puddleMask * 0.14f) : (fresW * puddleMask * 0.55f);
					lit = lerp(lit, envRefl * 0.80f, saturate(envBlend));
					lit += envRefl * (ripRing * fresW * 0.06f);

					float wetSpec = EvalGgxSpec(Nwet, V, sunDirW.xyz, wetRough) * csmVis * rainDamp;
					lit += sunColor.rgb * min(wetSpec * (0.20f * roadWet + 0.42f * puddleMask), 1.2f);

					// Physical water Fresnel SSR mask (no 65% liquid-mercury floor straight down!)
					ssrMask = max(ssrMask, saturate(puddleMask * clamp(fresW * 1.15f + 0.06f, 0.06f, 0.96f)));
				}
			}
		}
	}

	// 3) Live GTA:SA CPointLights + CCoronas Streetlamps/Headlights/Taillights
	// (real PBR light pools, wet-asphalt spec, volumetric mist cones & soft contact shadows!)
	int nLights = (int)(lightMeta.x + 0.5f);
	[branch]
	if (nLights > 0 && featureFlags2.y > 0.001f) {
		float nightBoost = lerp(0.50f, 1.05f, lightMeta.w);
		float coronaBoost = lerp(0.12f, 0.82f, saturate(lightMeta.w * 1.15f + weatherParams.x * 0.45f));
		// Volumetric streetlamp cones ONLY in actual rain/fog (NEVER milky haze on clear dry nights!)
		float volAtm = saturate(weatherParams.x * 0.55f + uplightCol.w * 0.35f) *
		               (1.0f - saturate(underW * 2.0f)) * ((camPosW.w < 0.5f) ? 1.0f : 0.20f);
		float3 lAcc = float3(0.0f, 0.0f, 0.0f);
		[loop]
		for (int i = 0; i < nLights; ++i) {
			float3 lPos = lightPosRad[i].xyz;
			float  lRad = max(lightPosRad[i].w, 1.0f);
			float3 lCol = SrgbToLinear(lightColInt[i].rgb) * lightColInt[i].w;
			float  lType = lightDirType[i].w;
			bool   isCoronaLight = (lType > 1.5f);

			float3 toL = lPos - posW;
			float d2 = dot(toL, toL);
			if (d2 < lRad * lRad) {
				float d = sqrt(max(d2, 1e-4f));
				float3 L = toL / d;
				float fall = saturate(1.0f - d / lRad);
				float att = (fall * fall) / (1.0f + d2 * (isCoronaLight ? 0.065f : 0.14f));
				if (lType > 0.5f && lType < 1.5f) {
					// Tight NVE/ECE low-beam headlight cone (~72 deg spread + crisp core + horizontal top cutoff!)
					float3 sDir = normalize(lightDirType[i].xyz + float3(0.0f, 0.0f, 1e-5f));
					float cone = saturate(dot(-L, sDir));
					float outerCone = smoothstep(0.76f, 0.94f, cone);
					float hotCore   = pow(saturate((cone - 0.86f) / 0.14f), 2.0f);
					float topCut    = 1.0f - smoothstep(0.02f, 0.24f, (-L).z);
					att *= outerCone * (0.62f + 0.38f * hotCore) * topCut;
				} else if (isCoronaLight && lightDirType[i].z < -0.5f) {
					// World streetlamp: warm downward-biased pool onto asphalt, curbs, cars & peds below!
					float downDot = saturate(dot(-L, float3(0.0f, 0.0f, -1.0f)));
					att *= (0.28f + 0.72f * smoothstep(0.05f, 0.65f, downDot));
				} else if (isCoronaLight && dot(lightDirType[i].xyz, lightDirType[i].xyz) > 0.25f) {
					// Directional taillights/brakelights: cast crimson glow rearward, never washing car's own roof!
					float backCone = smoothstep(-0.05f, 0.55f, dot(-L, normalize(lightDirType[i].xyz)));
					att *= backCone;
				}
				float ndl = saturate(dot(Nshade, L));
				if (i < 4 && shadowParams.w > 0.5f && !isWater && ndl > 0.08f && att > 0.03f && d < lRad * 0.85f) {
					att *= EvalLightContactShadow(posW, Nshade, L, d, viewZ, float2(pix));
				}
				// Real dielectric Schlick Fresnel + soft Reinhard specular compression (ZERO 81% chrome pancakes on roads!)
				float3 H = normalize(V + L);
				float f0 = (matTag == 1u || matTag == 6u) ? 0.06f : lerp(0.02f, 0.04f, saturate(ssrMask));
				float fresL = f0 + (1.0f - f0) * pow(1.0f - saturate(dot(V, H)), 5.0f);
				float rawSpc = EvalGgxSpec(Nshade, V, L, surfRough) * fresL;
				float spc = rawSpc / (1.0f + rawSpc * 0.45f);
				float scale = isCoronaLight ? coronaBoost : nightBoost;
				float diffW = isWater ? 0.12f : (isCoronaLight ? 0.24f : 0.32f);
				float specW = isCoronaLight ? 0.55f : 0.70f;
				lAcc += lCol * (colorLin * ndl * diffW + spc * specW) * (att * fgCov * scale);
			}

			// Closed-form O(1) volumetric streetlamp mist halos & car headlight cones
			if (volAtm > 0.01f) {
				float vAmt = EvalLightVolumetric(camPosW.xyz, rayDir, distW, lPos, lRad, lightDirType[i].xyz, lType, volAtm);
				lAcc += lCol * (vAmt * nightBoost);
			}

			// Facing-gated pinpoint analytical corona for headlights/sirens (never bleeds through hoods!)
			if (!isCoronaLight) {
				float faceF = 1.0f;
				if (lType > 0.5f && lType < 1.5f) {
					faceF = smoothstep(0.35f, 0.88f, dot(-rayDir, normalize(lightDirType[i].xyz + 1e-5f)));
				}
				if (faceF > 0.01f) {
					float3 camToL = lPos - camPosW.xyz;
					float tProj = dot(camToL, rayDir);
					if (tProj > 1.5f && tProj < min(distW + 0.12f, 160.0f)) {
						float worldPerp = length(lPos - (camPosW.xyz + rayDir * tProj));
						float angDist = max(worldPerp / max(tProj, 1.0f), worldPerp * 0.018f);
						if (angDist < 0.055f) {
							float core = exp(-angDist * angDist * 55000.0f) * 0.45f;
							float aura = exp(-angDist * 95.0f) * 0.045f;
							lAcc += lCol * (core + aura) * (1.0f - smoothstep(90.0f, 155.0f, tProj)) * (0.095f * faceF * nightBoost);
						}
					}
				}
			}
		}
		lit += lAcc * featureFlags2.y;
	}

	// 4) Cinema Atmospheric Aerial Perspective + Seamless Far-Clip Horizon Dissolve
	//    (Strictly outdoors: keep fog active across full aircraft flight ceiling up to 950m,
	//     only gating SA-MP sky-box interiors above Z > 950m!)
	float farDissolveOut = 0.0f;
	[branch]
	if (fogColor.w > 0.001f && camPosW.w < 0.5f && camPosW.z <= 950.0f && underW < 0.99f) {
		float farZ = max(depthTime.y, 120.0f);
		float dFog = max(distW - max(fogParams.z, 0.0f), 0.0f);

		// A) Physically-based mid-range aerial perspective (smooth exponential height-integrated haze)
		float aerialFog = 0.0f;
		if (dFog > 0.0f) {
			float dens = fogParams.x * fogColor.w;
			float kFall = max(fogParams.y, 0.02f) * 0.0085f;
			float z0 = max(camPosW.z, 0.0f);
			float dz = posW.z - camPosW.z;
			float expArg = clamp(dz * kFall, -6.0f, 6.0f);
			float hInt = (abs(expArg) > 1e-4f) ? ((1.0f - exp(-expArg)) / expArg) : 1.0f;
			aerialFog = 1.0f - exp(-max(dens * dFog * exp(-z0 * kFall) * hInt, 0.0f));
			if (uplightCol.w > 0.02f) {
				float mf = Fbm3(posW.xy * 0.018f + float2(depthTime.z * 0.08f, depthTime.z * 0.03f));
				aerialFog += mf * uplightCol.w * saturate(dFog / 90.0f) * 0.16f;
			}
			aerialFog = min(aerialFog, fogParams.w);
		}

		// B) Seamless Far-Clip Horizon Dissolve along viewZ (exact hardware clip-plane axis)
		float farStart = max(farZ * 0.56f, fogParams.z);
		float farEnd   = max(farZ * 0.985f, farStart + 40.0f);
		float farT     = saturate((viewZ - farStart) / max(farEnd - farStart, 1.0f));
		float farDissolve = farT * farT * farT * (farT * (farT * 6.0f - 15.0f) + 10.0f);
		farDissolve *= saturate(fogColor.w * 2.5f);
		farDissolveOut = farDissolve;

		float fogAmt = (1.0f - (1.0f - aerialFog) * (1.0f - farDissolve)) * (1.0f - underW) * fgCov;
		if (fogAmt > 1e-4f) {
			// Exact analytical sky color along rayDir (1:1 match with EvalTrilogySky at horizon!)
			float elev = saturate(rayDir.z);
			float3 skyTarget = lerp(skyUpper.rgb, skyLower.rgb, pow(1.0f - elev, 2.25f));
			float horizGlow = pow(1.0f - elev, 5.2f) * (1.0f - lightMeta.w * 0.72f) * (1.0f - saturate(weatherParams.x * 0.85f));
			skyTarget += lerp(skyLower.rgb, sunColor.rgb, 0.28f) * (horizGlow * 0.22f);

			float cityGlow = skyLower.w * skylightCol.w;
			if (cityGlow > 0.005f) {
				float glowBand = pow(1.0f - elev, 5.0f) * smoothstep(-0.08f, 0.04f, rayDir.z);
				skyTarget += float3(1.0f, 0.62f, 0.34f) * (cityGlow * glowBand * 0.34f);
			}

			float vDotS = saturate(dot(rayDir, sunDirW.xyz));
			if (sunDirW.w < 0.5f) {
				float sunAmt = max(sunColor.w, 0.20f) * (1.0f - saturate(weatherParams.x * 0.85f));
				float mie = pow(vDotS, 6.0f) * 0.28f + pow(vDotS, 32.0f) * 0.35f;
				skyTarget += sunColor.rgb * (mie * sunAmt * smoothstep(-0.04f, 0.08f, rayDir.z));
			} else {
				float moon = pow(vDotS, 24.0f) * 0.16f;
				skyTarget += sunColor.rgb * (moon * (1.0f - saturate(weatherParams.x * 0.9f)) * smoothstep(0.0f, 0.08f, rayDir.z));
			}

			// Avoid double-counting Mie scatter: skyTarget already includes forward Mie glow!
			float3 nearHaze = lerp(fogColor.rgb, skyTarget, 0.50f);
			float3 fCol = lerp(nearHaze, skyTarget, saturate(farDissolve * 1.35f));

			float litLuma = Luma(lit);
			lit = lerp(lit, float3(litLuma, litLuma, litLuma), saturate(fogAmt * 0.32f));

			lit = lerp(lit, fCol, fogAmt);
			ssrMask *= (1.0f - fogAmt * 0.90f);
		}
	}

	// 5) Reworked Underwater Volumetric Absorption + Animated Caustics (matches underwater sky horizon seamlessly!)
	if (underW > 0.01f && waterParams.y > 0.5f) {
		float dayUW = (sunDirW.w < 0.5f) ? saturate(sunDirW.z * 2.2f + 0.18f) : 0.12f;
		// Animated sun caustics projected onto upward-facing seabed & submerged vehicles/peds
		float caustVis = saturate(N.z * 0.85f + 0.15f) * exp(-distW * 0.038f) * dayUW * (1.0f - saturate(weatherParams.x * 0.85f));
		if (caustVis > 0.01f) {
			float cPat = EvalWaterCaustics(posW.xy, depthTime.z);
			lit += lit * float3(0.45f, 0.92f, 1.00f) * (cPat * caustVis * 0.85f * underW);
		}
		// True Beer-Lambert spectral absorption (red attenuates fastest, leaving clear turquoise/aqua near camera)
		float3 absorb = exp(-distW * float3(0.068f, 0.022f, 0.016f));
		float3 uwTinted = lit * lerp(float3(1.0f, 1.0f, 1.0f), absorb, underW);
		// Distance scatter into deep marine turquoise (exact match with uwDeepCol in sky pass -> zero hard horizon seam!)
		float3 uwDeepCol = float3(0.012f, 0.075f, 0.115f) * lerp(0.28f, 1.0f, dayUW);
		float uwFog = 1.0f - exp(-distW * 0.026f);
		lit = lerp(uwTinted, uwDeepCol, uwFog * underW * 0.94f);
		// Coverage-preserving 4x MSAA underwater silhouette composite: blend skyCov with exact uwSky
		// (matches lines 638-648) so underwater player & fish edges have zero bright halo!
		if (skyCov > 0.005f) {
			float3 uwBright = float3(0.055f, 0.245f, 0.305f) * lerp(0.25f, 1.0f, dayUW);
			float snell = smoothstep(0.18f, 0.72f, rayDir.z);
			float2 surfUv = camPosW.xy + rayDir.xy * (abs(waterParams.x - camPosW.z) / max(rayDir.z, 0.15f));
			float ripple = ValueNoise2D(surfUv * 0.35f + float2(depthTime.z * 0.25f, -depthTime.z * 0.18f));
			float3 uwSky = lerp(uwDeepCol, uwBright * (0.82f + 0.28f * ripple), snell);
			lit = lerp(lit, uwSky, skyCov * underW);
		}
		ssrMask = 0.0f;
	}

	// 6) Sandstorm & Hunter Quarry dust sphere ((590.3, -870.3, -44.3) m, R = 250 m)
	if (featureFlags2.w > 0.5f && !isIndoor && underW < 0.5f) {
		float qDist = length(camPosW.xyz - float3(590.3f, -870.3f, -44.3f));
		float stormAmt = max(weatherParams.w, (1.0f - smoothstep(140.0f, 250.0f, qDist)) * 0.65f);
		if (stormAmt > 0.02f) {
			float dustN = Fbm3(posW.xy * 0.035f + float2(depthTime.z * 0.45f, depthTime.z * 0.12f));
			float dustF = saturate((1.0f - exp(-distW * 0.018f)) * stormAmt * (0.65f + 0.35f * dustN)) * (1.0f - underW) * fgCov;
			float3 sandCol = float3(0.58f, 0.41f, 0.24f) * (0.45f + 0.55f * saturate(sunDirW.z * 2.0f + 0.25f));
			lit = lerp(lit, sandCol, dustF * 0.72f);
		}
	}

	// 7) Soft Sun Light Shafts & Crisp World-Anchored 3D Rain Streaks (ZERO milky close-range rain fog!)
	lit += EvalSunLightShafts(uv, pix, underW);
	lit += EvalRainStreaks(rayDir, viewZ, weatherParams.x, lit, underW);

	ssrMask = (ssrFlags.x > 0.5f) ? ssrMask : 0.0f;
	g_outHdr[pix] = float4(max(lit, 0.0f), ssrMask);
}
