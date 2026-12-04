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

Texture2D<float4>       g_colorTex   : register(t0);
Texture2D<float>        g_hwDepth    : register(t1);
Texture2D<float>        g_linDepth   : register(t2);
Texture2D<float4>       g_matMask    : register(t3);
Texture2D<float>        g_aoTex      : register(t4);
Texture2DArray<float>   g_csmTex     : register(t5);
TextureCube<float4>     g_envCube    : register(t6);

SamplerState            g_smpPoint   : register(s0);
SamplerState            g_smpLinear  : register(s1);
SamplerComparisonState  g_smpCmp     : register(s2);

RWTexture2D<float4>     g_outHdr     : register(u0); // rgb = Linear HDR, a = packed (ssrMask | csmVis bit)

static const float PI = 3.14159265f;

// Exact IEC 61966-2-1 sRGB -> Linear EOTF (1:1 mathematical inverse of trilogy_post Linear -> sRGB OETF!)
float3 SrgbToLinear(float3 c)
{
	c = max(c, 0.0f);
	return (c <= 0.04045f) ? (c / 12.92f) : pow((c + 0.055f) / 1.055f, 2.4f);
}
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

float LinearizeHwDepth(float hwDepth)
{
	if (hwDepth >= 0.99995f) return depthTime.y;
	float denom = max(projInfo.z - hwDepth, 1e-6f);
	return clamp(-projInfo.w / denom, depthTime.x, depthTime.y);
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

float EvalCsmShadow(float3 posW, float3 normW, float viewZ, float ndotl, float2 pix, uint matTag)
{
	float result = 1.0f;
	int numCasc = (int)(csmSplitDist.w + 0.5f);
	float maxDist = (numCasc >= 3) ? csmSplitDist.z : csmSplitDist.y;

	[branch]
	if (shadowParams.x > 0.5f && (ndotl > 0.06f || matTag == 2u || matTag == 9u) && viewZ < maxDist) {
		int c = 0;
		if (numCasc >= 3 && viewZ > csmSplitDist.y) c = 2;
		else if (numCasc >= 2 && viewZ > csmSplitDist.x) c = 1;

		float nd = saturate(ndotl);
		float sinTheta = sqrt(max(1.0f - nd * nd, 0.0f));
		float texelW = (c == 0) ? csmWorldTexel.x : ((c == 1) ? csmWorldTexel.y : csmWorldTexel.z);
		float pedMul = (matTag == 2u) ? 1.35f : 1.0f;
		float slopeBias = (0.55f + 1.10f * sinTheta) * pedMul;
		float sunOff = (matTag == 2u) ? 0.65f : (0.25f + 0.35f * sinTheta);
		float3 biasedP = posW + normW * (texelW * slopeBias) + sunDirW.xyz * (texelW * sunOff);
		float4x4 mCsm = (c == 0) ? mCsmVP0 : ((c == 1) ? mCsmVP1 : mCsmVP2);
		float4 lp = mul(float4(biasedP, 1.0f), mCsm);
		float2 uv = float2(lp.x * 0.5f + 0.5f, 0.5f - lp.y * 0.5f);
		float z = lp.z;

		// Screen-edge cascade fallback: if cascade c falls outside shadow map, promote cleanly to c + 1!
		if ((uv.x < 0.008f || uv.x > 0.992f || uv.y < 0.008f || uv.y > 0.992f) && (c + 1 < numCasc)) {
			c = c + 1;
			texelW = (c == 1) ? csmWorldTexel.y : csmWorldTexel.z;
			biasedP = posW + normW * (texelW * slopeBias) + sunDirW.xyz * (texelW * sunOff);
			mCsm = (c == 1) ? mCsmVP1 : mCsmVP2;
			lp = mul(float4(biasedP, 1.0f), mCsm);
			uv = float2(lp.x * 0.5f + 0.5f, 0.5f - lp.y * 0.5f);
			z = lp.z;
		}

		[branch]
		if (uv.x >= 0.005f && uv.x <= 0.995f && uv.y >= 0.005f && uv.y <= 0.995f && z > 0.0f && z < 1.0f) {
			// Exact Analytical Receiver-Plane Depth Bias (dz/du, dz/dv from surface normal N & cascade matrix):
			// Eliminates ALL shadow acne on vertical walls, stairs & railings WITHOUT any IGN static grain!
			float3 colX = float3(mCsm._11, mCsm._21, mCsm._31);
			float3 colY = float3(mCsm._12, mCsm._22, mCsm._32);
			float3 colZ = float3(mCsm._13, mCsm._23, mCsm._33);
			float invRad   = max(length(colX), 1e-5f);
			float invZSpan = max(length(colZ), 1e-6f);
			float nr = dot(normW, colX / invRad);
			float nu = dot(normW, colY / invRad);
			float slopeFactor = (2.0f * invZSpan) / (invRad * max(nd, 0.22f));
			float2 dzdUv = float2(slopeFactor * nr, -slopeFactor * nu);

			// Noise-free 3x3 Tent Hardware Bilinear PCF (36 filtered taps -> 0% static grain, silky soft penumbra!)
			float radiusPx = (c == 0) ? 1.35f : ((c == 1) ? 1.20f : 1.05f);
			float stepUv = radiusPx * shadowParams.z;
			float baseZBias = (c == 0 ? 0.00018f : (c == 1 ? 0.00032f : 0.00055f));
			float cmpZ = z - baseZBias * (1.0f + 0.95f * sinTheta);
			float maxTapDz = (c == 0 ? 0.0032f : (c == 1 ? 0.0055f : 0.0090f));

			float sum = 0.0f;
			static const float kW[3] = { 1.0f, 2.0f, 1.0f };
			[unroll]
			for (int dy = -1; dy <= 1; ++dy) {
				[unroll]
				for (int dx = -1; dx <= 1; ++dx) {
					float2 off = float2((float)dx, (float)dy) * stepUv;
					float tapDz = clamp(dot(off, dzdUv), -maxTapDz, maxTapDz);
					float wTap = kW[dx + 1] * kW[dy + 1];
					sum += g_csmTex.SampleCmpLevelZero(g_smpCmp, float3(uv + off, (float)c), cmpZ + tapDz) * wTap;
				}
			}
			float vis = sum * (1.0f / 16.0f);
			float fadeStart = maxDist * 0.72f;
			float distFade = 1.0f - saturate((viewZ - fadeStart) / max(maxDist - fadeStart, 1.0f));
			result = lerp(1.0f, vis, distFade);
		}
	}
	return result;
}

// Smooth 3D world-space projected Contact Shadows (noise-free when TAA=0, normal-offset -> ZERO grain under overhangs!)
float EvalContactShadow(float3 posW, float3 normW, float viewZ, float3 lightDirW, float2 pix)
{
	float result = 1.0f;
	[branch]
	if (shadowParams.w > 0.5f && viewZ <= 30.0f && viewZ >= 0.8f) {
		float jitter = (lightMeta.z > 0.5f) ? IGN(pix + float2(19.0f, 37.0f) * frac(depthTime.w * 0.13f)) : 0.5f;
		float rayLen = lerp(0.36f, 0.64f, saturate(viewZ / 30.0f));
		float thickness = clamp(0.14f + viewZ * 0.007f, 0.14f, 0.42f);
		float3 startW = posW + normW * (0.045f + viewZ * 0.0015f);

		float occ = 0.0f;
		[loop]
		for (int i = 1; i <= 6; ++i) {
			float fracT = ((float)i - 0.5f + (jitter - 0.5f) * 0.35f) / 6.0f;
			float3 sampleW = startW + lightDirW * (rayLen * fracT);
			float4 clipP = mul(float4(sampleW, 1.0f), mViewProj);
			if (clipP.w > 0.05f) {
				float2 suv = float2((clipP.x / clipP.w) * 0.5f + 0.5f, 0.5f - (clipP.y / clipP.w) * 0.5f);
				if (all(suv >= 0.002f) && all(suv <= 0.998f)) {
					float rayZ = LinearizeHwDepth(clipP.z / clipP.w);
					float sceneZ = g_linDepth.SampleLevel(g_smpPoint, suv, 0);
					float dz = rayZ - sceneZ;
					float hitW = smoothstep(0.06f, 0.14f, dz) * (1.0f - smoothstep(thickness * 0.65f, thickness, dz));
					occ = max(occ, hitW * (1.0f - (float)i / 7.5f));
				}
			}
		}
		result = 1.0f - occ * 0.68f * (1.0f - smoothstep(16.0f, 30.0f, viewZ));
	}
	return result;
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
	float a = max(rough * rough, 0.008f);
	float a2 = a * a;
	float denom = ndoth * ndoth * (a2 - 1.0f) + 1.0f;
	float D = a2 / (PI * denom * denom + 1e-8f);
	float k = (rough + 1.0f);
	k = (k * k) * 0.125f;
	float G = (ndotv / (ndotv * (1.0f - k) + k)) * (ndotl / (ndotl * (1.0f - k) + k));
	return (D * G) / (4.0f * ndotv * ndotl + 1e-4f) * ndotl;
}

// Procedural 0-MB GPU 3D Micro-Relief (Albedo-Derived Normal + Roughness Modulation)
// Depth-discontinuity guarded + distance/grazing faded -> tactile brick/asphalt/stone relief with ZERO shimmer!
float3 EvalWorldMicroRelief(int2 pix, float3 posW, float3 N, float3 V, float viewZ, float3 rawSrgb, float emissiveProtect, out float outRoughDelta)
{
	outRoughDelta = 0.0f;
	float distFade = 1.0f - smoothstep(8.0f, 24.0f, viewZ);
	float angleFade = smoothstep(0.28f, 0.65f, saturate(dot(N, V)));
	float maxC = max(rawSrgb.r, max(rawSrgb.g, rawSrgb.b));
	float minC = min(rawSrgb.r, min(rawSrgb.g, rawSrgb.b));
	float sat = (maxC > 1e-4f) ? ((maxC - minC) / maxC) : 0.0f;
	float matGuard = (1.0f - emissiveProtect) * (1.0f - smoothstep(0.42f, 0.72f, sat));
	float weight = distFade * angleFade * matGuard;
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

float3 EvalTrilogySky(float3 viewDir, float3 origSkyLin)
{
	// Keep pure vanilla sky untouched when neither Sky & Clouds nor Classic Lighting is enabled
	if (cloudLower.w <= 0.5f && skyReflCol.w <= 0.5f) {
		float3 skyVanilla = origSkyLin;
		float cityGlowV = skyLower.w * skylightCol.w;
		if (cityGlowV > 0.005f) {
			float elevV = saturate(viewDir.z);
			float glowBandV = pow(1.0f - elevV, 5.0f) * smoothstep(-0.08f, 0.04f, viewDir.z);
			skyVanilla += float3(1.0f, 0.62f, 0.34f) * (cityGlowV * glowBandV * 0.34f);
		}
		return skyVanilla;
	}

	float elev = saturate(viewDir.z);
	// Rich UE4 Trilogy sky gradient: deep California zenith fading into luminous atmospheric horizon
	float3 gradSky = lerp(skyUpper.rgb, skyLower.rgb, pow(1.0f - elev, 2.25f));
	// Soft luminous California horizon scatter band (adds real aerial perspective depth!)
	float horizGlow = pow(1.0f - elev, 5.2f) * (1.0f - lightMeta.w * 0.72f) * (1.0f - saturate(weatherParams.x * 0.85f));
	gradSky += lerp(skyLower.rgb, sunColor.rgb, 0.28f) * (horizGlow * 0.22f);
	float3 sky = lerp(origSkyLin, gradSky, (skyReflCol.w > 0.5f) ? 0.96f : 0.55f);

	// Night city horizon glow (Trilogy CityGlowAmount)
	float cityGlow = skyLower.w * skylightCol.w;
	if (cityGlow > 0.005f) {
		float glowBand = pow(1.0f - elev, 5.0f) * smoothstep(-0.08f, 0.04f, viewDir.z);
		sky += float3(1.0f, 0.62f, 0.34f) * (cityGlow * glowBand * 0.34f);
	}

	// Stars at night (stochastic per-cell jitter -> zero Cartesian grid lattice!)
	float starsVis = skyUpper.w * smoothstep(0.06f, 0.38f, viewDir.z) * (1.0f - saturate(weatherParams.x * 1.4f));
	if (starsVis > 0.01f && cloudLower.w > 0.5f) {
		float2 starGrid = viewDir.xy / (viewDir.z + 0.35f) * 140.0f;
		float2 cell = floor(starGrid);
		float2 jitOff = (float2(Hash21(cell + 13.7f), Hash21(cell + 41.3f)) - 0.5f) * 0.65f;
		float2 f = frac(starGrid) - 0.5f - jitOff;
		float rnd = Hash21(cell);
		if (rnd > 0.985f) {
			float twinkle = 0.65f + 0.35f * sin(depthTime.z * (2.5f + rnd * 5.0f) + rnd * 62.8f);
			sky += float3(0.88f, 0.93f, 1.0f) * (smoothstep(0.11f, 0.01f, length(f)) * twinkle * starsVis * 1.25f);
		}
	}

	// Sun or Moon disc + Mie scattering aureole
	float vDotS = dot(viewDir, sunDirW.xyz);
	if (sunDirW.w < 0.5f) {
		float sunAmt = max(sunColor.w, 0.20f) * (1.0f - saturate(weatherParams.x * 0.85f));
		float mie = pow(saturate(vDotS), 6.0f) * 0.28f + pow(saturate(vDotS), 64.0f) * 0.72f + smoothstep(0.99930f, 0.99972f, vDotS) * 4.2f;
		sky += sunColor.rgb * (mie * sunAmt * smoothstep(-0.04f, 0.08f, viewDir.z));
	} else {
		float moon = pow(saturate(vDotS), 24.0f) * 0.20f + smoothstep(0.99945f, 0.99978f, vDotS) * 2.1f;
		sky += sunColor.rgb * (moon * (1.0f - saturate(weatherParams.x * 0.9f)) * smoothstep(0.0f, 0.08f, viewDir.z));
	}

	// Expressive 2-Layer VGD Volumetric-Style Clouds (clean directional lighting, zero fake sun glow in rain/night!)
	if (cloudLower.w > 0.5f && viewDir.z > 0.03f) {
		float cloudDens = saturate(cloudUpper.w);
		if (cloudDens > 0.04f) {
			float2 domeUv = viewDir.xy / (viewDir.z + 0.16f);
			float t = depthTime.z * 0.0045f;
			float n1 = Fbm3(domeUv * 1.05f + float2(t * 0.6f, t * 0.22f));
			float n2Fade = smoothstep(0.06f, 0.28f, viewDir.z);
			float n2 = Fbm3(domeUv * 2.45f - float2(t * 1.0f, -t * 0.42f) + float2(7.3f, 2.1f));
			float shape = lerp(n1, n1 * 0.60f + n2 * 0.40f, n2Fade);
			float cCov = smoothstep(0.51f - cloudDens * 0.26f, 0.81f - cloudDens * 0.14f, shape);
			cCov *= smoothstep(0.04f, 0.22f, viewDir.z) * saturate(cloudDens * 1.65f);

			float2 sunDir2 = normalize(sunDirW.xy + float2(1e-4f, 0.0f));
			float nSun = Fbm3((domeUv + sunDir2 * 0.085f) * 1.05f + float2(t * 0.6f, t * 0.22f));
			float selfLit = saturate(0.56f + (n1 - nSun) * 2.6f + n2 * 0.20f * n2Fade);
			float hg = pow(saturate(vDotS), 4.0f) * 0.62f + 0.38f;
			float3 cLit = lerp(cloudLower.rgb, cloudUpper.rgb * (1.22f + 0.42f * hg), selfLit);
			float silverGate = (1.0f - saturate(weatherParams.x * 0.85f)) * (1.0f - lightMeta.w * 0.85f);
			cLit += sunColor.rgb * (pow(saturate(vDotS), 14.0f) * 0.46f * (1.0f - cCov * 0.42f) * silverGate);
			cLit = lerp(cLit, skyLower.rgb, pow(1.0f - elev, 4.0f) * 0.65f);
			sky = lerp(sky, cLit, cCov * 0.96f);
		}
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

	// Load foreground-resolved color + exact 4x MSAA skyCov in .a (0% vanilla sky bleed on silhouettes!)
	float4 rawCol = g_colorTex.Load(int3(pix, 0));
	float3 rawSrgb = rawCol.rgb;
	float3 colorLin = SrgbToLinear(rawSrgb);

	float hwDepth = g_hwDepth.Load(int3(pix, 0));
	float viewZ   = g_linDepth.Load(int3(pix, 0));
	bool  isSky   = (hwDepth >= 0.99985f) || (viewZ >= depthTime.y * 0.996f);
	float skyCov  = (weatherParams.z > 0.5f) ? rawCol.a : (isSky ? 1.0f : 0.0f);
	if (isSky) skyCov = 1.0f;

	// AO Debug visualization bypass (reflects live ao_power & ao_strength!)
	if (featureFlags.z > 0.5f && featureFlags.x > 0.5f) {
		float aoRaw = isSky ? 1.0f : g_aoTex.Load(int3(pix, 0));
		float aoD = saturate(1.0f - (1.0f - pow(saturate(aoRaw), max(lightMeta.y, 0.1f))) * featureFlags.w);
		g_outHdr[pix] = float4(aoD, aoD, aoD, 0.0f);
		return;
	}

	float3 skyRay = normalize(ReconstructRelWorldPos(uv, 0.5f));

	float4 matEnc = g_matMask.Load(int3(pix, 0));
	uint packedMat = (uint)(matEnc.a * 65535.0f + 0.5f);
	uint matTag    = packedMat >> 12u;
	float tagCov   = saturate((float)((packedMat >> 7u) & 31u) / 31.0f);
	float matRough = (float)(packedMat & 127u) / 127.0f;
	if (weatherParams.z < 0.5f) tagCov = 1.0f;

	[branch]
	if (skyCov >= 0.995f) {
		// Open-ocean water renders with ZWRITE=0 over sky depth: preserve colorLin for trilogy_fx EvalTrilogyWater!
		if (matTag == 3u && waterParams.y > 0.5f && camFwdW.w < 0.5f && camPosW.z > waterParams.x + 0.02f && skyRay.z < -0.001f) {
			g_outHdr[pix] = float4(max(colorLin, 0.0f), 1.0f);
			return;
		}
		float3 skyCol = (camPosW.w < 0.5f) ? EvalTrilogySky(skyRay, colorLin) : colorLin;
		g_outHdr[pix] = float4(max(skyCol, 0.0f), 1.0f); // a=1 encodes csmVis=1 for sky
		return;
	}

	float3 relPosW = ReconstructRelWorldPos(uv, hwDepth);
	float3 posW    = camPosW.xyz + relPosW;
	float  distW   = length(relPosW);
	float3 rayDir  = relPosW / max(distW, 1e-4f);
	float3 V       = -rayDir;

	float3 encN = matEnc.rgb * 2.0f - 1.0f;
	float encLen2 = dot(encN, encN);
	float3 geomN = ReconstructNormalFromDepth(pix, relPosW);
	float3 N = (encLen2 > 0.15f) ? (encN * rsqrt(encLen2)) : geomN;
	if (dot(N, V) < -0.25f) N = geomN;

	float ndotlGeom = dot(N, sunDirW.xyz);
	float ndotl = saturate(ndotlGeom);
	float ndotv = saturate(dot(N, V));
	float origLuma = Luma(colorLin);
	float emissiveProtect = smoothstep(0.84f, 0.98f, max(rawSrgb.r, max(rawSrgb.g, rawSrgb.b)));

	// True indoor check only (cam.sheltered / CCullZones::CamNoRain is rain-only and must NEVER kill vehicle reflections or CSM shadows!)
	bool isIndoor = (camPosW.w > 0.5f);

	// 1) 3-Cascade UE4 CSM Shadows + Smooth 3D-Projected Contact Shadows + Drifting UE4 Cloud Shadows
	float csmVis = 1.0f;
	[branch]
	if (!isIndoor && shadowParams.x > 0.5f && matTag != 3u) {
		csmVis = EvalCsmShadow(posW, N, viewZ, ndotlGeom, float2(pix), matTag);
		if (shadowParams.w > 0.5f && (matTag == 0u || matTag == 5u || matTag == 9u) && ndotlGeom > 0.12f) {
			csmVis = min(csmVis, EvalContactShadow(posW, N, viewZ, sunDirW.xyz, float2(pix)));
		}
		// Subtle drifting California cumulus cloud shadows across sunny daytime roads & facades
		if (cloudLower.w > 0.5f && lightMeta.w < 0.55f && weatherParams.x < 0.45f && sunDirW.z > 0.14f && posW.z < 400.0f) {
			float cloudDens = saturate(cloudUpper.w);
			float projT = (420.0f - posW.z) / max(sunDirW.z, 0.24f);
			float2 cUv = (posW.xy + sunDirW.xy * projT) * 0.00145f + float2(depthTime.z * 0.0042f, depthTime.z * 0.0016f);
			float cNoise = Fbm3(cUv);
			float cSh = smoothstep(0.56f - cloudDens * 0.16f, 0.84f - cloudDens * 0.10f, cNoise);
			float distFade = 1.0f - smoothstep(220.0f, 520.0f, distW);
			float dayFade = (1.0f - smoothstep(0.25f, 0.55f, lightMeta.w)) * (1.0f - saturate(weatherParams.x * 2.2f));
			csmVis *= lerp(1.0f, 0.78f, cSh * distFade * dayFade * 0.80f);
		}
	}

	float3 lit = colorLin;

	// 2) Trilogy UE4 GTAO Multi-Bounce (aligned strength/power for crisp architectural crevice grounding!)
	// Disable GTAO on water surfaces and ALL underwater/submerged seabed geometry (posW.z <= waterLevel
	// or camera underwater): GTA:SA water renders with ZWRITE=0, so hwDepth holds the seabed behind the
	// ocean — computing GTAO on submerged seabed creates a dark shadow band through the water & horizon!
	const bool isUnderwaterOrSeabed = (waterParams.y > 0.5f) && ((posW.z < waterParams.x + 0.08f) || (camFwdW.w > 0.01f));
	float aoRaw = (featureFlags.x > 0.5f && matTag != 3u && !isUnderwaterOrSeabed) ? g_aoTex.Load(int3(pix, 0)) : 1.0f;
	float aoEff = min(featureFlags.w * 0.88f, 1.0f);
	float aoVal = (featureFlags.x > 0.5f && matTag != 3u && !isUnderwaterOrSeabed)
		? saturate(1.0f - (1.0f - pow(saturate(aoRaw), max(lightMeta.y, 0.1f))) * aoEff)
		: 1.0f;
	// Fade AO smoothly to 1.0 well before the world far-clip horizon and on partial-sky MSAA edges
	// so AO never leaves a dark band along the horizon or shows through distance fog.
	float aoFarFade = smoothstep(depthTime.y * 0.45f, depthTime.y * 0.78f, viewZ);
	aoVal = lerp(aoVal, 1.0f, aoFarFade);
	aoVal = lerp(1.0f, aoVal, 1.0f - skyCov);
	if (matTag == 1u) aoVal = lerp(1.0f, aoVal, 0.42f);
	else if (matTag == 2u) aoVal = lerp(1.0f, aoVal, 0.45f);
	else if (matTag == 4u) aoVal = lerp(1.0f, aoVal, 0.18f); // Translucent glass shouldn't darken driver ped inside!
	float aoFinal = lerp(aoVal, 1.0f, emissiveProtect * 0.72f);
	float3 aoMul = (featureFlags.y > 0.5f) ? GtaoMultiBounce(aoFinal, saturate(colorLin)) : float3(aoFinal, aoFinal, aoFinal);
	lit *= aoMul;

	// 3) Tier-1 Directional Sunlight vs Deep Cool Skylight Shadows (RDR2 / GTA V warm-key vs cool-shadow separation!)
	float rainDamp = 1.0f - saturate(weatherParams.x * 0.90f);
	float shEnable = (shadowParams.x > 0.5f && !isIndoor && matTag != 3u && matTag != 4u) ? 1.0f : 0.0f;
	float shAmt = shadowParams.y * lerp(1.0f, 0.48f, lightMeta.w) * shEnable * rainDamp;
	float shadowMask = (1.0f - csmVis) * smoothstep(0.06f, 0.24f, ndotlGeom) * (1.0f - emissiveProtect * 0.85f);
	float3 shFill = lerp(float3(0.24f, 0.30f, 0.42f), saturate(skylightCol.rgb * 0.52f + float3(0.12f, 0.17f, 0.27f)), 0.50f);
	lit = lerp(lit, lit * shFill, shadowMask * shAmt * 0.86f);

	// 4) Energy-Conserving Direct Sun Warmth, Golden-Hour Glow & Clean Dielectric Micro-Specular
	float microRoughDelta = 0.0f;
	bool isWorldOrRoad = (matTag == 0u || matTag == 5u);
	float3 Nshade = (isWorldOrRoad && matRough <= 0.01f) ? EvalWorldMicroRelief(pix, relPosW, N, V, viewZ, rawSrgb, emissiveProtect, microRoughDelta) : N;
	float ndotlShade = saturate(dot(Nshade, sunDirW.xyz));
	float atm = (!isIndoor && matTag != 3u && matTag != 4u && matTag != 8u) ? skylightCol.w : 0.0f;
	float goldenHour = smoothstep(0.46f, 0.14f, sunDirW.z) * smoothstep(0.02f, 0.10f, sunDirW.z) * (1.0f - lightMeta.w) * rainDamp;
	float sunDirect = ndotlShade * csmVis * rainDamp * (lerp(0.54f, 0.10f, lightMeta.w) + goldenHour * 0.30f);
	float highlightGuard = 1.0f - smoothstep(0.45f, 0.92f, origLuma) * 0.55f;
	lit += lit * sunColor.rgb * (sunDirect * atm * highlightGuard * (1.0f - emissiveProtect * 0.75f));

	// Physically-based dielectric specular on dry world/asphalt (EvalGgxSpec already includes * ndotl!)
	if (isWorldOrRoad && !isIndoor && lightMeta.w < 0.75f && atm > 0.05f && ndotlShade > 0.01f) {
		float dayF = 1.0f - smoothstep(0.35f, 0.75f, lightMeta.w);
		float baseR = (matRough > 0.01f) ? matRough : lerp(0.78f, 0.92f, saturate(origLuma * 1.2f));
		if (matTag == 5u) baseR = clamp(baseR, 0.62f, 0.80f); // Dry tarmac catches subtle velvety sunlit road sheen
		else              baseR = max(baseR, 0.76f);         // Dry concrete/brick/wood stays genuinely matte!
		float surfRough = clamp(baseR + microRoughDelta + saturate(viewZ * 0.004f) * 0.12f, 0.60f, 0.96f);
		float3 hW = normalize(V + sunDirW.xyz);
		float fDielectric = 0.03f + 0.18f * pow(1.0f - saturate(dot(V, hW)), 5.0f);
		float worldSpec = EvalGgxSpec(Nshade, V, sunDirW.xyz, surfRough) * csmVis * rainDamp * dayF;
		float specGain = (matTag == 5u) ? 0.55f : 0.28f;
		lit += sunColor.rgb * min(worldSpec * fDielectric * (specGain + goldenHour * 0.25f), 0.28f) * atm * (1.0f - emissiveProtect);
	}

	// Clean Albedo-Proportional Ground Bounce & Night-Attenuated SkyLight Hemisphere (ZERO night grey wash!)
	float dayWeight = 1.0f - lightMeta.w * 0.78f;
	float nightHemi = lerp(1.0f, 0.26f, lightMeta.w);
	float upFactor = saturate(-N.z * 0.65f + 0.25f) * (1.0f - saturate(N.z * 0.85f));
	float3 groundBounce = (float3(0.042f, 0.040f, 0.038f) * 1.45f * nightHemi) + uplightCol.rgb * 0.10f;
	lit += colorLin * groundBounce * (upFactor * atm * rainDamp * aoFinal);
	float3 hemiSky = lerp(float3(0.20f, 0.24f, 0.30f) * nightHemi, saturate(skylightCol.rgb * 1.05f + float3(0.04f, 0.06f, 0.10f) * nightHemi), 0.68f);
	float3 hemiGround = lerp(float3(0.14f, 0.13f, 0.12f) * nightHemi, saturate(uplightCol.rgb * 0.55f + float3(0.04f, 0.036f, 0.032f) * nightHemi), 0.50f);
	float3 hemiTint = lerp(hemiGround, hemiSky, saturate(N.z * 0.5f + 0.5f));
	float shadowSideBoost = 1.0f - ndotl * csmVis * 0.65f;
	float hemiGain = (matTag == 1u) ? 0.07f : 0.13f;
	lit += colorLin * hemiTint * (hemiGain * shadowSideBoost * atm * aoFinal * nightHemi * (1.0f - emissiveProtect));

	// 5-7) Material-specific PBR (weighted by exact 4x MSAA tagCov -> ZERO 1x jagged car/ped outlines!)
	[branch]
	if (matTag == 1u) {
		// Authentic UE4 Trilogy M_Vehicle_Paint (MSM_ClearCoat):
		// - Dual-layer PBR: Metallic flake basecoat (Metallic=0.8..1.0) + Dielectric ClearCoat (Roughness=0.14)
		// - Preserves DEEP jet-black obsidian on black cars & rich emerald/crimson/white volume on colored cars
		// - Unified metallic basecoat + ClearCoat env/SSR reflection (in trilogy_ssr when ssr=1, fallback here when ssr=0!)
		if (featureFlags2.x > 0.5f) {
			float glossMask = tagCov;
			float underGuard = smoothstep(-0.55f, -0.10f, N.z);
			float extScale = (!isIndoor) ? 1.0f : 0.25f;

			// 2) Fallback dual-layer UE4 ClearCoat environment reflection ONLY when SSR pass is disabled
			if (ssrFlags.x <= 0.5f && !isIndoor) {
				float3 R = reflect(-V, N);
				float rz = R.z;
				float dayClock = 1.0f - lightMeta.w;
				// Photographic Mie/Rayleigh reflection calibration (matches EvalCityEnvDual across ALL 23+ weathers!)
				float3 upRaw = skyUpper.rgb;
				float upL = max(Luma(upRaw), 1e-3f);
				float upMx = max(upRaw.r, max(upRaw.g, upRaw.b));
				float upSat = (upMx > 1e-4f) ? ((upMx - min(upRaw.r, min(upRaw.g, upRaw.b))) / upMx) : 0.0f;
				float3 upBal = lerp(float3(upL, upL, upL), upRaw, (upSat > 0.42f) ? (0.42f / upSat) : 1.0f);
				float upBalL = max(Luma(upBal), 1e-3f);
				float3 upHdr = upBal * clamp(lerp(upBalL, lerp(upBalL, 0.18f, 0.75f), dayClock) / upBalL, 0.35f, 3.2f);

				float3 loRaw = skyLower.rgb;
				float loL = max(Luma(loRaw), 1e-3f);
				float loMx = max(loRaw.r, max(loRaw.g, loRaw.b));
				float loSat = (loMx > 1e-4f) ? ((loMx - min(loRaw.r, min(loRaw.g, loRaw.b))) / loMx) : 0.0f;
				float3 loBal = lerp(float3(loL, loL, loL), loRaw, (loSat > 0.28f) ? (0.28f / loSat) : 1.0f);
				float loBalL = max(Luma(loBal), 1e-3f);
				float3 lowHdr = loBal * clamp(lerp(loBalL, lerp(loBalL, 0.72f, 0.75f), dayClock) / loBalL, 0.35f, 3.2f);

				float3 skyDome = lerp(lowHdr * 1.15f, upHdr, pow(saturate(rz), 0.62f));
				if (rz > 0.02f && cloudLower.w > 0.5f && dayClock > 0.05f) {
					float2 cUv = R.xy / (rz + 0.22f) * 1.15f + float2(depthTime.z * 0.004f, depthTime.z * 0.0015f);
					float cn = Fbm3(cUv);
					float cc = smoothstep(0.45f, 0.76f, cn) * smoothstep(0.02f, 0.18f, rz);
					float3 cloudCol = lerp(lowHdr * 1.18f, float3(0.94f, 0.94f, 0.93f), 0.52f);
					skyDome = lerp(skyDome, cloudCol, cc * 0.65f * dayClock);
				}
				float horizBand = exp(-pow((rz - 0.055f) * 12.0f, 2.0f)) * dayClock * rainDamp;
				skyDome += lerp(lowHdr, float3(0.96f, 0.95f, 0.94f), 0.45f) * (horizBand * 0.14f);
				float az = atan2(R.y, R.x);
				float bH = 0.032f + 0.042f * saturate(0.5f + 0.5f * sin(az * 7.0f + 0.8f) * cos(az * 13.0f - 0.4f));
				float skySil = smoothstep(-0.02f, 0.008f, rz) * (1.0f - smoothstep(bH * 0.5f, bH + 0.025f, rz));
				float3 bldgCol = lerp(float3(0.042f, 0.046f, 0.054f) * (0.25f + 0.75f * dayClock), float3(0.24f, 0.15f, 0.07f), lightMeta.w);
				skyDome = lerp(skyDome, bldgCol, skySil * 0.78f);
				float3 gNear = float3(0.20f, 0.195f, 0.185f) * dayClock + float3(0.014f, 0.015f, 0.019f);
				float3 gDeep = float3(0.038f, 0.040f, 0.045f) * dayClock + float3(0.005f, 0.006f, 0.009f);
				float3 groundBounceCar = lerp(gNear, gDeep, saturate(-rz * 2.0f));
				float3 sharpEnv = lerp(groundBounceCar, skyDome, smoothstep(-0.045f, 0.030f, rz));
				// Broad Metallic Basecoat IBL (bent direction lets curved upper doors catch sky wrap!)
				float3 bDir = normalize(lerp(R, N, 0.35f));
				float3 skyAvg = lerp(lowHdr * 1.05f, upHdr * 1.25f, saturate(bDir.z * 0.8f + 0.2f));
				float3 broadEnv = lerp(gNear * 0.90f, skyAvg * 1.25f, smoothstep(-0.35f, 0.40f, bDir.z));
				float pLuma = Luma(colorLin);
				float f0Scale = lerp(1.65f, 0.58f, saturate(pLuma * 2.4f));
				float3 metalF0 = saturate(colorLin * f0Scale);
				float3 metalFres = lerp(metalF0, saturate(metalF0 * 1.18f + 0.015f * saturate(pLuma * 15.0f)), pow(1.0f - ndotv, 3.5f));
				float3 bodyCol = lit * 0.88f + broadEnv * metalFres * (0.42f * glossMask * underGuard * extScale);
				float fresCoat = (0.04f + 0.56f * pow(1.0f - ndotv, 5.0f)) * glossMask * underGuard * extScale;
				lit = bodyCol * (1.0f - fresCoat * 0.78f) + sharpEnv * fresCoat;
			}

			if (!isIndoor) {
				// 3) Jewel-Sharp Forza/GTA V ClearCoat Dual-Lobe Sun Specular (crisp narrow coat glint + subtle metallic flake!)
				float coatRough = clamp(0.10f + saturate(viewZ * 0.0018f) * 0.10f, 0.10f, 0.22f);
				float baseRough = clamp(0.32f + saturate(viewZ * 0.0025f) * 0.16f, 0.32f, 0.48f);
				float3 hSun = normalize(V + sunDirW.xyz);
				float vdoth = saturate(dot(V, hSun));
				float fSpecCoat = 0.04f + 0.52f * pow(1.0f - vdoth, 5.0f);
				float coatSpec = EvalGgxSpec(N, V, sunDirW.xyz, coatRough);
				float baseSpec = EvalGgxSpec(N, V, sunDirW.xyz, baseRough);
				float sunPeak = max(sunColor.r, max(sunColor.g, sunColor.b));
				float3 sunNorm = (sunPeak > 0.08f) ? (sunColor.rgb / sunPeak) : float3(1.0f, 0.94f, 0.86f);
				float3 sunSpecCol = lerp(sunNorm, float3(1.0f, 0.95f, 0.88f), 0.58f * (1.0f - goldenHour * 0.65f));
				float3 paintTint = lerp(float3(1.0f, 1.0f, 1.0f), saturate(colorLin * 4.5f + 0.10f), 0.78f);
				float specVis = csmVis * glossMask * underGuard * rainDamp * lerp(1.0f, 0.28f, lightMeta.w);
				lit += sunSpecCol * min(coatSpec * fSpecCoat * 1.65f, 2.40f) * specVis;
				lit += sunSpecCol * paintTint * min(baseSpec * 0.22f, 0.48f) * specVis;
			}
		}
	} else if (matTag == 4u) {
		// Translucent Automotive Glass (MI_Vehicle_Glass_SA_VGD):
		if (featureFlags2.x > 0.5f && !isIndoor) {
			float glossMask = tagCov;
			float underGuard = smoothstep(-0.35f, 0.05f, N.z);
			if (ssrFlags.x <= 0.5f) {
				float3 R = reflect(-V, N);
				float dayClock = 1.0f - lightMeta.w;
				float skyLuma = Luma(skyUpper.rgb + skyLower.rgb) * 0.5f;
				float hdrBoost = lerp(1.0f, clamp(0.48f / max(skyLuma, 0.05f), 1.0f, 3.0f), dayClock);
				float3 skyRef = lerp(skyLower.rgb * hdrBoost * 1.25f, skyUpper.rgb * hdrBoost, pow(saturate(R.z), 0.7f));
				float fGlass = (0.04f + 0.76f * pow(1.0f - ndotv, 5.0f)) * glossMask * underGuard;
				lit = lit * (1.0f - fGlass * 0.50f) + skyRef * fGlass;
			}
			float glassSpec = EvalGgxSpec(N, V, sunDirW.xyz, 0.09f);
			float sunPeak = max(sunColor.r, max(sunColor.g, sunColor.b));
			float3 sunNorm = (sunPeak > 0.08f) ? (sunColor.rgb / sunPeak) : float3(1.0f, 0.94f, 0.86f);
			float3 sunSpecCol = lerp(sunNorm, float3(1.0f, 0.96f, 0.90f), 0.65f);
			float specVis = csmVis * glossMask * underGuard * rainDamp * lerp(1.0f, 0.30f, lightMeta.w);
			lit += sunSpecCol * min(glassSpec * 0.22f, 2.40f) * specVis;
		}
	} else if (matTag == 2u) {
		// Native UE4-style character shading powered by TRUE per-vertex skinned world-space normals!
		if (featureFlags2.z > 0.5f && !isIndoor) {
			// Subtle albedo-proportional fill (zero chalky silhouette rim or grey shadow lift on dark clothes!)
			float pedShade = (1.0f - ndotl * csmVis * 0.55f) * dayWeight * atm * aoFinal * tagCov;
			lit += colorLin * hemiTint * (0.10f * pedShade);

			float skinMask = smoothstep(0.07f, 0.26f, rawSrgb.r - rawSrgb.b) * smoothstep(0.02f, 0.65f, origLuma) * tagCov;
			float wrapNdotL = saturate((dot(N, sunDirW.xyz) + 0.42f) / 1.42f);
			float sssBand = saturate(wrapNdotL - ndotl) * csmVis * rainDamp * skinMask;
			lit += colorLin * float3(0.42f, 0.16f, 0.08f) * (sssBand * 0.36f * (1.0f - lightMeta.w * 0.65f));
			float rimStrength = (encLen2 > 0.15f) ? 0.14f : 0.06f;
			float peach = pow(1.0f - ndotv, 4.2f) * (0.15f + 0.85f * wrapNdotL * csmVis) * aoFinal * atm * tagCov;
			float3 rimCol = lerp(hemiSky, sunColor.rgb, saturate(ndotl * csmVis * rainDamp * 0.45f));
			lit += rimCol * colorLin * (peach * rimStrength * dayWeight);
		}
	} else if (matTag == 6u) {
		// True Metallic & Held Weapon PBR (RenderWeaponCB Deagle/M4/AK + Chrome):
		if (featureFlags2.x > 0.5f && !isIndoor) {
			float roughM = (matRough > 0.01f) ? clamp(matRough * 0.82f, 0.16f, 0.42f) : 0.24f;
			float3 R = reflect(-V, N);
			float3 envM = lerp(skyLower.rgb, skyUpper.rgb, pow(saturate(R.z), 0.7f)) * (1.0f - lightMeta.w * 0.72f);
			if (envCubeMeta.x > 0.5f) {
				float mipM = lerp(0.8f, 3.2f, saturate((roughM - 0.14f) / 0.30f));
				float3 liveCube = g_envCube.SampleLevel(g_smpLinear, float3(R.x, R.z, R.y), mipM).rgb;
				envM = lerp(envM, liveCube, 0.65f);
			}
			float3 metalF0 = lerp(float3(0.48f, 0.50f, 0.54f), saturate(colorLin * 2.1f + 0.05f), 0.72f);
			float3 metalFres = lerp(metalF0, float3(0.92f, 0.94f, 0.96f), pow(1.0f - ndotv, 4.5f));
			lit = lit * 0.78f + envM * metalFres * (0.40f * tagCov * aoFinal);
			float mSpec = EvalGgxSpec(N, V, sunDirW.xyz, roughM) * csmVis * rainDamp * lerp(1.0f, 0.25f, lightMeta.w);
			lit += sunColor.rgb * metalF0 * min(mSpec * 0.75f, 1.5f) * tagCov;
		}
	} else if (matTag == 7u) {
		// Architectural Building Glass & Shopfronts (CBaseModelInfo glass + RwTexture windows):
		if (featureFlags2.x > 0.5f && !isIndoor) {
			float3 R = reflect(-V, N);
			float3 envG = lerp(skyLower.rgb, skyUpper.rgb, pow(saturate(R.z), 0.65f)) * (1.0f - lightMeta.w * 0.75f);
			if (envCubeMeta.x > 0.5f) {
				envG = lerp(envG, g_envCube.SampleLevel(g_smpLinear, float3(R.x, R.z, R.y), 0.6f).rgb, 0.85f);
			}
			float fWin = (0.05f + 0.80f * pow(1.0f - ndotv, 5.0f)) * tagCov;
			if (ssrFlags.x <= 0.5f) {
				lit = lit * (1.0f - fWin * 0.55f) + envG * fWin;
			}
			float gSpec = EvalGgxSpec(N, V, sunDirW.xyz, 0.10f) * csmVis * rainDamp * lerp(1.0f, 0.25f, lightMeta.w);
			lit += sunColor.rgb * min(gSpec * 0.28f, 2.2f) * tagCov;
			// Subtle warm interior amber glow on lit skyscraper windows at night
			if (lightMeta.w > 0.25f && origLuma > 0.08f) {
				lit += colorLin * float3(1.15f, 0.88f, 0.55f) * (smoothstep(0.08f, 0.35f, origLuma) * lightMeta.w * 0.65f * tagCov);
			}
		}
	} else if (matTag == 8u) {
		// Exact Emissive Neon, Lit Windows, Traffic Signals, Casino Signs & Vehicle Light Lenses:
		// Only boost when Atmosphere or Dynamic Lights is enabled (neutral otherwise!)
		if (skylightCol.w > 0.005f || featureFlags2.y > 0.005f) {
			float peak = max(rawSrgb.r, max(rawSrgb.g, rawSrgb.b));
			float emitMask = smoothstep(0.62f, 0.92f, peak) * tagCov;
			float emitGain = lerp(0.18f, 1.35f, lightMeta.w);
			lit += colorLin * (emitMask * emitGain);
		}
	} else if (matTag == 9u) {
		// Exact Foliage & Palm Leaves (masked by leaf greenness so brown tree trunks NEVER glow lime-green!)
		if (featureFlags2.z > 0.5f && !isIndoor && lightMeta.w < 0.65f) {
			float leafMask = smoothstep(0.0f, 0.12f, rawSrgb.g - max(rawSrgb.r, rawSrgb.b) * 0.85f);
			float backLit = pow(saturate(dot(-V, sunDirW.xyz)), 2.6f) * 0.72f + 0.28f * saturate(sunDirW.z);
			lit += colorLin * float3(1.15f, 1.45f, 0.55f) * sunColor.rgb * (backLit * leafMask * aoFinal * lerp(0.30f, 1.0f, csmVis) * rainDamp * 0.42f * tagCov);
		}
	} else if (matTag == 0u) {
		if (featureFlags2.z > 0.5f && !isIndoor && lightMeta.w < 0.65f) {
			float maxC = max(rawSrgb.r, max(rawSrgb.g, rawSrgb.b));
			float minC = min(rawSrgb.r, min(rawSrgb.g, rawSrgb.b));
			float sat  = (maxC > 1e-4f) ? ((maxC - minC) / maxC) : 0.0f;
			bool looksFoliage = (rawSrgb.g > rawSrgb.r * 1.15f) && (rawSrgb.g > rawSrgb.b * 1.22f) &&
			                    (origLuma > 0.015f) && (origLuma < 0.35f) && (sat < 0.78f);
			if (looksFoliage) {
				float backLit = pow(saturate(dot(-V, sunDirW.xyz)), 2.8f) * 0.72f + 0.28f * saturate(sunDirW.z);
				lit += colorLin * float3(1.10f, 1.35f, 0.55f) * sunColor.rgb * (backLit * aoFinal * lerp(0.30f, 1.0f, csmVis) * rainDamp * 0.28f);
			}
		}
	}

	// Coverage-preserving 4x MSAA Skyline Composite: blends shaded foreground cleanly with Trilogy Sky!
	// Gate by (1 - underW) so underwater MSAA silhouettes (player & fish) never get bright daytime sky
	// composited into their edge pixels (underwater sky is composited in trilogy_fx.hlsl).
	float drySkyCov = skyCov * (1.0f - saturate(camFwdW.w));
	if (drySkyCov > 0.005f && camPosW.w < 0.5f) {
		float3 skyCol = EvalTrilogySky(skyRay, colorLin);
		lit = lerp(lit, skyCol, drySkyCov);
	}

	// Pass csmVis in alpha channel to Pass 2B (trilogy_fx.hlsl)
	g_outHdr[pix] = float4(max(lit, 0.0f), csmVis);
}
