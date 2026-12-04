// ModernDisplay (Trilogy Branch) — UE4-style Ground Truth Ambient Occlusion (GTAO)
// Exact Jimenez 2016 horizon-based visibility + UE4 ThicknessBlend + Jimenez Multi-Bounce
// + Edge-Aware Bilateral Spatial & Temporal Reprojection Denoise.
// Runs strictly at GTA:SA's 3D->2D boundary (zero effect on SA-MP chat, nametags, HUD, radar).

static const float kPi     = 3.14159265359;
static const float kHalfPi = 1.57079632679;

cbuffer GtaoCB : register(b0) {
	float4 g_sizeInv;       // (w, h, 1/w, 1/h) — full resolution
	float4 g_aoSizeInv;     // (aoW, aoH, 1/aoW, 1/aoH) — half or full res
	float4 g_projInfo;      // (abs(P._11), abs(P._22), P._33, P._43)
	float4 g_depthParams;   // (nearZ, farZ, fadeStart, fadeEnd)
	float4 g_aoParams;      // (radius, bias, thickness, power)
	float4 g_aoParams2;     // (strength, numSlices, stepsPerSide, frameIndex)
	float4 g_flags;         // (halfRes, multiBounce, temporal, debugView)
	float4 g_passDir;       // (dirX, dirY, srcMip, hasHistory)
	row_major float4x4 g_reprojMat; // invCurViewProj * prevViewProj (row-vector convention)
};

SamplerState s_pointClamp  : register(s0);
SamplerState s_linearClamp : register(s1);

// ============================================================================
// Helpers
// ============================================================================

float LinearizeDepth(float hwDepth)
{
	const float nearZ = g_depthParams.x;
	const float farZ  = g_depthParams.y;
	if (hwDepth >= 0.99995) return farZ;
	float denom = max(g_projInfo.z - hwDepth, 1e-6);
	float z = -g_projInfo.w / denom;
	return clamp(z, nearZ, farZ);
}

// View-space position with consistent screen-aligned axes: +X right, +Y up, +Z forward
float3 ReconstructViewPos(float2 uv, float linZ)
{
	float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
	return float3(ndc.x * linZ / g_projInfo.x, ndc.y * linZ / g_projInfo.y, linZ);
}

// Spatio-temporal Interleaved Gradient Noise (Jimenez 2014 + golden-ratio R2 temporal rotation)
float IgnNoise(float2 pix, float frameIdx)
{
	float2 p = pix + 5.588238 * (frameIdx * 0.61803398875);
	return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
}

float FastAcos(float x)
{
	float ax = abs(clamp(x, -1.0, 1.0));
	float res = -0.156583 * ax + kHalfPi;
	res *= sqrt(1.0 - ax);
	return (x >= 0.0) ? res : (kPi - res);
}

// Exact Jimenez 2016 Eq. 20 / UE4 GTAOMultiBounce (colored interreflection in crevices)
float3 GTAOMultiBounce(float vis, float3 albedo)
{
	float3 a =  2.0404 * albedo - 0.3324;
	float3 b = -4.7951 * albedo + 0.6417;
	float3 c =  2.7552 * albedo + 0.6903;
	return max(vis.xxx, ((vis * a + b) * vis + c) * vis);
}

float3 SrgbToLinear(float3 s)
{
	return (s <= 0.04045) ? (s / 12.92) : pow(max((s + 0.055) / 1.055, 0.0), 2.4);
}

float3 LinearToSrgb(float3 l)
{
	l = max(l, 0.0);
	return (l <= 0.0031308) ? (l * 12.92) : (1.055 * pow(l, 1.0 / 2.4) - 0.055);
}

// ============================================================================
// Pass 1A: Hardware Depth -> Full-Res Linear Depth (mip 0)
// ============================================================================

Texture2D<float>   t_hwDepth   : register(t0);
RWTexture2D<float> u_linDepth0 : register(u0);

[numthreads(8, 8, 1)]
void cs_prefilter_depth(uint3 tid : SV_DispatchThreadID)
{
	if (tid.x >= (uint)g_sizeInv.x || tid.y >= (uint)g_sizeInv.y) return;
	float d = t_hwDepth.Load(int3(tid.xy, 0));
	u_linDepth0[tid.xy] = LinearizeDepth(d);
}

// ============================================================================
// Pass 1B: Depth-Weighted 2x2 Downsample (builds linear depth mips 1..3)
// ============================================================================

Texture2D<float>   t_depthSrc : register(t0);
RWTexture2D<float> u_depthDst : register(u0);

[numthreads(8, 8, 1)]
void cs_downsample_depth(uint3 tid : SV_DispatchThreadID)
{
	uint dstW = (uint)g_passDir.x;
	uint dstH = (uint)g_passDir.y;
	if (tid.x >= dstW || tid.y >= dstH) return;

	int2 p = int2(tid.xy * 2);
	int2 maxP = int2((int)g_passDir.z - 1, (int)g_passDir.w - 1);
	float z00 = t_depthSrc.Load(int3(min(p + int2(0, 0), maxP), 0));
	float z10 = t_depthSrc.Load(int3(min(p + int2(1, 0), maxP), 0));
	float z01 = t_depthSrc.Load(int3(min(p + int2(0, 1), maxP), 0));
	float z11 = t_depthSrc.Load(int3(min(p + int2(1, 1), maxP), 0));

	// Smooth-plane-preserving 2x2 depth downsample:
	// On smooth sloped planes (walls, stairs, yards), use exact arithmetic average (ZERO zMin bias -> ZERO diagonal stripes!).
	// Only bias toward zMin across true depth discontinuities (silhouettes) to prevent background bleeding!
	float zMin = min(min(z00, z10), min(z01, z11));
	float zMax = max(max(z00, z10), max(z01, z11));
	if ((zMax - zMin) < max(zMin * 0.045, 0.06)) {
		u_depthDst[tid.xy] = 0.25 * (z00 + z10 + z01 + z11);
	} else {
		float invRange = 1.0 / max(zMin * 0.15, 0.05);
		float w00 = exp(-abs(z00 - zMin) * invRange);
		float w10 = exp(-abs(z10 - zMin) * invRange);
		float w01 = exp(-abs(z01 - zMin) * invRange);
		float w11 = exp(-abs(z11 - zMin) * invRange);
		u_depthDst[tid.xy] = (z00 * w00 + z10 * w10 + z01 * w01 + z11 * w11) / max(w00 + w10 + w01 + w11, 1e-5);
	}
}

// ============================================================================
// Pass 2: Main Horizon-Based GTAO (UE4 / Jimenez 2016 + ThicknessBlend)
// ============================================================================

Texture2D<float>   t_linDepth : register(t0);
RWTexture2D<float> u_aoOut    : register(u0);

float3 ReconstructBestNormal(int2 fullPix, float2 uv, float centerZ, float3 centerP)
{
	int2 maxP = int2((int)g_sizeInv.x - 1, (int)g_sizeInv.y - 1);
	float zL = t_linDepth.Load(int3(max(fullPix - int2(1, 0), int2(0, 0)), 0));
	float zR = t_linDepth.Load(int3(min(fullPix + int2(1, 0), maxP), 0));
	float zU = t_linDepth.Load(int3(max(fullPix - int2(0, 1), int2(0, 0)), 0));
	float zD = t_linDepth.Load(int3(min(fullPix + int2(0, 1), maxP), 0));

	// Edge-preserving best-pair selection (prevents smeared normals on ped/pole silhouettes!)
	float3 dx;
	if (abs(zR - centerZ) < abs(zL - centerZ)) {
		float3 pR = ReconstructViewPos(uv + float2(g_sizeInv.z, 0.0), zR);
		dx = pR - centerP;
	} else {
		float3 pL = ReconstructViewPos(uv - float2(g_sizeInv.z, 0.0), zL);
		dx = centerP - pL;
	}

	float3 dy;
	if (abs(zD - centerZ) < abs(zU - centerZ)) {
		float3 pD = ReconstructViewPos(uv + float2(0.0, g_sizeInv.w), zD);
		dy = pD - centerP; // points downward (-Y in view space)
	} else {
		float3 pU = ReconstructViewPos(uv - float2(0.0, g_sizeInv.w), zU);
		dy = centerP - pU; // points downward (-Y in view space)
	}

	// cross(+X, -Y) = (0, 0, -1) -> points toward the camera (-Z)
	float3 n = cross(dx, dy);
	float lenSq = dot(n, n);
	if (lenSq < 1e-12) return float3(0.0, 0.0, -1.0);
	return n * rsqrt(lenSq);
}

[numthreads(8, 8, 1)]
void cs_gtao(uint3 tid : SV_DispatchThreadID)
{
	const uint aoW = (uint)g_aoSizeInv.x;
	const uint aoH = (uint)g_aoSizeInv.y;
	if (tid.x >= aoW || tid.y >= aoH) return;

	const float2 rawUv = (float2(tid.xy) + 0.5) * g_aoSizeInv.zw;
	const int2 fullPix = clamp(int2(rawUv * g_sizeInv.xy), int2(0, 0), int2((int)g_sizeInv.x - 1, (int)g_sizeInv.y - 1));
	// Exact full-res texel center UV matching fullPix (eliminates 0.5px half-res misalignment!)
	const float2 uv = (float2(fullPix) + 0.5) * g_sizeInv.zw;
	const float viewZ = t_linDepth.Load(int3(fullPix, 0));

	const float farZ      = g_depthParams.y;
	const float fadeStart = g_depthParams.z;
	const float fadeEnd   = g_depthParams.w;

	// Immediate early-out for skybox / world-horizon / beyond fade distance
	if (viewZ >= farZ * 0.85 || viewZ >= fadeEnd) {
		u_aoOut[tid.xy] = 1.0;
		return;
	}

	const float aoRadius    = g_aoParams.x;
	const float aoBias      = g_aoParams.y;
	const float aoThickness = g_aoParams.z;

	// Screen-space radius in FULL-res pixels
	float screenRadiusPx = (aoRadius * g_projInfo.y * 0.5 * g_sizeInv.y) / max(viewZ, 0.25);
	if (screenRadiusPx < 1.25) {
		u_aoOut[tid.xy] = 1.0;
		return;
	}
	screenRadiusPx = min(screenRadiusPx, 96.0);

	const float3 viewPos = ReconstructViewPos(uv, viewZ);
	const float3 viewVec = normalize(-viewPos);
	float3 normal = ReconstructBestNormal(fullPix, uv, viewZ, viewPos);
	if (dot(normal, viewVec) < 0.0) normal = -normal;

	const float frameIdx   = (g_flags.z > 0.5) ? g_aoParams2.w : 0.0;
	const float noiseSlice = IgnNoise(float2(tid.xy), frameIdx);
	const float noiseStep  = IgnNoise(float2(tid.xy) + float2(17.0, 31.0), frameIdx + 1.0);

	const int numSlices    = (int)g_aoParams2.y;
	const int stepsPerSide = (int)g_aoParams2.z;

	const float falloffEnd   = aoRadius;
	const float falloffStart = aoRadius * 0.20;
	const float invFalloff   = 1.0 / max(falloffEnd - falloffStart, 1e-4);

	float visibility = 0.0;

	[loop]
	for (int s = 0; s < numSlices; ++s) {
		float phi = (kPi / (float)numSlices) * ((float)s + noiseSlice);
		float2 omega = float2(cos(phi), sin(phi)); // screen-space unit direction (+x right, +y down)
		float3 dirVec = float3(omega.x, -omega.y, 0.0); // view-space equivalent (+x right, +y up)

		float3 orthoDir = dirVec - dot(dirVec, viewVec) * viewVec;
		float3 axisVec  = normalize(cross(orthoDir, viewVec));
		float3 projNorm = normal - axisVec * dot(normal, axisVec);
		float projNormLen = length(projNorm);
		if (projNormLen < 1e-5) {
			visibility += 1.0;
			continue;
		}
		float cosNorm  = clamp(dot(projNorm, viewVec) / projNormLen, -1.0, 1.0);
		float signNorm = (dot(orthoDir, projNorm) >= 0.0) ? 1.0 : -1.0;
		float n = signNorm * FastAcos(cosNorm);

		// Low horizon baseline on the tangent plane
		float lowCos0 = cos(n - kHalfPi);
		float lowCos1 = cos(n + kHalfPi);
		float maxCosPos = lowCos1; // +omega side
		float maxCosNeg = lowCos0; // -omega side

		[loop]
		for (int step = 0; step < stepsPerSide; ++step) {
			// Quadratic-ish distribution concentrates samples right in tight contact crevices!
			float t = ((float)step + noiseStep) / (float)stepsPerSide;
			float stepPx = max(t * t * screenRadiusPx, 1.5);
			float2 uvOff = omega * stepPx * g_sizeInv.zw;
			int mipI = (int)clamp(floor(log2(max(stepPx, 1.0)) - 2.0), 0.0, 3.0);
			float mipScale = exp2((float)mipI);
			float2 mipDims = max(floor(g_sizeInv.xy / mipScale), float2(1.0, 1.0));
			float2 invMipDims = 1.0 / mipDims;
			float effBias = max(aoBias, 0.048) + (float)mipI * 0.022;

			// +omega direction: snap UV to the EXACT mip texel center where sZ is stored!
			// Reconstructing sPos at unsnapped sUV with point-sampled sZ caused diagonal self-occlusion stripes on every sloped wall/stairs!
			{
				float2 sUV = uv + uvOff;
				if (all(sUV >= 0.0) && all(sUV <= 1.0)) {
					float2 sUvSnap = (floor(sUV * mipDims) + 0.5) * invMipDims;
					float sZ = t_linDepth.SampleLevel(s_pointClamp, sUvSnap, (float)mipI);
					if (sZ < farZ * 0.92) {
					float3 sPos = ReconstructViewPos(sUvSnap, sZ);
					float3 delta = sPos - viewPos;
					float dist = length(delta);
					if (dist > 1e-4) {
						float hCos = dot(delta, viewVec) / dist - effBias;
						float w = saturate((dist - falloffStart) * invFalloff);
						float thickFade = saturate((dist - falloffEnd) / max(aoRadius * (0.25 + aoThickness * 1.25), 0.05));
						float atten = saturate(w * w * (0.75 + 0.25 * aoThickness) + thickFade);
						float blended = lerp(hCos, lowCos1, atten);
						maxCosPos = max(maxCosPos, blended);
					}
					}
				}
			}
			// -omega direction
			{
				float2 sUV = uv - uvOff;
				if (all(sUV >= 0.0) && all(sUV <= 1.0)) {
					float2 sUvSnap = (floor(sUV * mipDims) + 0.5) * invMipDims;
					float sZ = t_linDepth.SampleLevel(s_pointClamp, sUvSnap, (float)mipI);
					if (sZ < farZ * 0.92) {
					float3 sPos = ReconstructViewPos(sUvSnap, sZ);
					float3 delta = sPos - viewPos;
					float dist = length(delta);
					if (dist > 1e-4) {
						float hCos = dot(delta, viewVec) / dist - effBias;
						float w = saturate((dist - falloffStart) * invFalloff);
						float thickFade = saturate((dist - falloffEnd) / max(aoRadius * (0.25 + aoThickness * 1.25), 0.05));
						float atten = saturate(w * w * (0.75 + 0.25 * aoThickness) + thickFade);
						float blended = lerp(hCos, lowCos0, atten);
						maxCosNeg = max(maxCosNeg, blended);
					}
					}
				}
			}
		}

		float h1 = -FastAcos(clamp(maxCosNeg, -1.0, 1.0));
		float h2 =  FastAcos(clamp(maxCosPos, -1.0, 1.0));
		h1 = n + max(h1 - n, -kHalfPi);
		h2 = n + min(h2 - n,  kHalfPi);

		float sinN = sin(n);
		float arc0 = -cos(2.0 * h1 - n) + cosNorm + 2.0 * h1 * sinN;
		float arc1 = -cos(2.0 * h2 - n) + cosNorm + 2.0 * h2 * sinN;
		visibility += projNormLen * 0.25 * (arc0 + arc1);
	}

	visibility = saturate(visibility / (float)numSlices);

	// Distance fadeout (matches Trilogy BP_ExteriorPostProcess FadeDistance / FadeRadius)
	float distFade = smoothstep(fadeStart, fadeEnd, viewZ);
	visibility = lerp(visibility, 1.0, distFade);

	u_aoOut[tid.xy] = visibility;
}

// ============================================================================
// Pass 3: Edge-Aware Bilateral Spatial Denoise (and Half-Res -> Full-Res Upsample)
// ============================================================================

Texture2D<float>   t_aoSrc     : register(t0);
Texture2D<float>   t_fullDepth : register(t1);
RWTexture2D<float> u_aoDenoise : register(u0);

[numthreads(8, 8, 1)]
void cs_denoise(uint3 tid : SV_DispatchThreadID)
{
	const uint fullW = (uint)g_sizeInv.x;
	const uint fullH = (uint)g_sizeInv.y;
	if (tid.x >= fullW || tid.y >= fullH) return;

	const float centerZ = t_fullDepth.Load(int3(tid.xy, 0));
	if (centerZ >= g_depthParams.y * 0.85 || centerZ >= g_depthParams.w) {
		u_aoDenoise[tid.xy] = 1.0;
		return;
	}

	const float2 centerUV = (float2(tid.xy) + 0.5) * g_sizeInv.zw;
	const float2 dir = g_passDir.xy; // (1,0) for H pass, (0,1) for V pass
	const float  stepScale = (g_passDir.z > 0.5) ? 2.0 : 1.0; // wider stride when upsampling from half-res
	// Smooth slope-tolerant depth sigma dissolves IGN stipple on curved close-up peds while keeping hard silhouettes razor-sharp!
	const float  invDepthSigma = 1.0 / max(centerZ * 0.055, 0.075);

	static const float kGauss7[7] = { 0.06136, 0.11900, 0.19300, 0.25328, 0.19300, 0.11900, 0.06136 };

	float sumAO = 0.0;
	float sumW  = 0.0;

	[unroll]
	for (int i = -3; i <= 3; ++i) {
		float2 offPx = dir * ((float)i * stepScale);
		int2 sPix = clamp(int2(tid.xy) + int2(offPx), int2(0, 0), int2((int)fullW - 1, (int)fullH - 1));
		float sZ = t_fullDepth.Load(int3(sPix, 0));
		float2 sUV = centerUV + offPx * g_sizeInv.zw;
		float sAO = (g_passDir.z > 0.5)
			? t_aoSrc.SampleLevel(s_pointClamp, saturate(sUV), 0)
			: t_aoSrc.SampleLevel(s_linearClamp, saturate(sUV), 0);

		float depthDiff = abs(sZ - centerZ);
		float w = kGauss7[i + 3] * exp(-depthDiff * invDepthSigma);
		sumAO += sAO * w;
		sumW  += w;
	}

	u_aoDenoise[tid.xy] = (sumW > 1e-5) ? saturate(sumAO / sumW) : 1.0;
}

// ============================================================================
// Pass 4: Temporal Reprojection Filter (Zero-Ghosting Neighborhood Clamped)
// ============================================================================

Texture2D<float>   t_curAO       : register(t0);
Texture2D<float>   t_prevAO      : register(t1);
Texture2D<float>   t_curHwDepth  : register(t2);
Texture2D<float>   t_curLinDepth : register(t3);
Texture2D<float>   t_prevLinDepth: register(t4);
RWTexture2D<float> u_tempOut     : register(u0);

[numthreads(8, 8, 1)]
void cs_temporal(uint3 tid : SV_DispatchThreadID)
{
	const uint fullW = (uint)g_sizeInv.x;
	const uint fullH = (uint)g_sizeInv.y;
	if (tid.x >= fullW || tid.y >= fullH) return;

	const float curAO = t_curAO.Load(int3(tid.xy, 0));
	if (g_passDir.w < 0.5) {
		u_tempOut[tid.xy] = curAO;
		return;
	}

	const float curZ = t_curLinDepth.Load(int3(tid.xy, 0));
	if (curZ >= g_depthParams.y * 0.85 || curZ >= g_depthParams.w) {
		u_tempOut[tid.xy] = 1.0;
		return;
	}

	const float2 uv = (float2(tid.xy) + 0.5) * g_sizeInv.zw;
	const float hwD = t_curHwDepth.Load(int3(tid.xy, 0));
	float4 curClip = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, hwD, 1.0);
	float4 prevClip = mul(curClip, g_reprojMat);
	if (prevClip.w <= 1e-5) {
		u_tempOut[tid.xy] = curAO;
		return;
	}
	float2 prevNdc = prevClip.xy / prevClip.w;
	float2 prevUV  = float2(prevNdc.x * 0.5 + 0.5, 0.5 - prevNdc.y * 0.5);

	if (any(prevUV < 0.0) || any(prevUV > 1.0)) {
		u_tempOut[tid.xy] = curAO;
		return;
	}

	// Disocclusion test via REPROJECTED previous-frame linear depth (accurate even while driving fast!)
	float prevExpectedZ = LinearizeDepth(prevClip.z / prevClip.w);
	float prevZ = t_prevLinDepth.SampleLevel(s_pointClamp, prevUV, 0);
	float relDiff = abs(prevZ - prevExpectedZ) / max(prevExpectedZ, 0.25);
	if (relDiff > 0.04) {
		u_tempOut[tid.xy] = curAO;
		return;
	}

	// 3x3 neighborhood AABB clamp kills 100% of moving ped/vehicle ghosting
	int2 maxP = int2((int)fullW - 1, (int)fullH - 1);
	float minAO = curAO, maxAO = curAO;
	[unroll]
	for (int dy = -1; dy <= 1; ++dy) {
		[unroll]
		for (int dx = -1; dx <= 1; ++dx) {
			if (dx == 0 && dy == 0) continue;
			int2 np = clamp(int2(tid.xy) + int2(dx, dy), int2(0, 0), maxP);
			float nZ = t_curLinDepth.Load(int3(np, 0));
			if (abs(nZ - curZ) < max(curZ * 0.05, 0.05)) {
				float nAO = t_curAO.Load(int3(np, 0));
				minAO = min(minAO, nAO);
				maxAO = max(maxAO, nAO);
			}
		}
	}

	float histAO = t_prevAO.SampleLevel(s_linearClamp, prevUV, 0);
	float clampedHist = clamp(histAO, minAO, maxAO);
	float motionPx = length((prevUV - uv) * g_sizeInv.xy);
	float blendW = lerp(0.80, 0.45, saturate(motionPx * 0.06)) * (1.0 - saturate(relDiff * 20.0));
	u_tempOut[tid.xy] = lerp(curAO, clampedHist, blendW);
}

// ============================================================================
// Pass 5: Composite onto 3D Color Buffer (Linear-Space Multi-Bounce + Debug)
// ============================================================================

Texture2D<float4> t_sceneColor : register(t0);
Texture2D<float>  t_finalAO    : register(t1);

struct VsOut {
	float4 pos : SV_Position;
	float2 uv  : TEXCOORD0;
};

float4 ps_apply_ao(VsOut input) : SV_Target
{
	int3 p = int3(int2(input.pos.xy), 0);
	float4 src = t_sceneColor.Load(p);
	float rawAO = t_finalAO.Load(p);

	const float aoPower    = g_aoParams.w;
	const float aoStrength = g_aoParams2.x;

	// UE4 AO Power + Strength curve
	float ao = pow(saturate(rawAO), aoPower);
	ao = saturate(1.0 - (1.0 - ao) * aoStrength);

	// Debug mode: inspect clean grayscale AO buffer live
	if (g_flags.w > 0.5) {
		return float4(ao, ao, ao, src.a);
	}

	float3 linCol = SrgbToLinear(saturate(src.rgb));

	// Protect bright self-lit emissives / headlights / coronas / fire from darkening
	float peak = max(src.r, max(src.g, src.b));
	float emissiveKeep = smoothstep(0.82, 0.99, peak);
	float effAO = lerp(ao, 1.0, emissiveKeep * 0.65);

	float3 aoTerm = (g_flags.y > 0.5) ? GTAOMultiBounce(effAO, saturate(linCol)) : effAO.xxx;
	float3 outRgb = LinearToSrgb(linCol * aoTerm);
	return float4(saturate(outRgb), src.a);
}
