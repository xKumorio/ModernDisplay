// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Subpixel-Jittered Temporal Anti-Aliasing (8-phase Halton(2,3) + 5-tap Catmull-Rom History +
// 3x3 Closest-Depth Velocity Dilation + Karis-Weighted YCoCg Variance AABB Clipping + Disocclusion).

Texture2D<float4> tCurrColor  : register(t0);
Texture2D<float4> tHistColor  : register(t1);
Texture2D<float4> tSmaaWeight : register(t2);
Texture2D<float>  tCurrDepth  : register(t3);
Texture2D<float>  tCurrLinZ   : register(t4);
Texture2D<float>  tPrevLinZ   : register(t5);

SamplerState sPt  : register(s0);
SamplerState sLin : register(s1);

cbuffer TaaParams : register(b0) {
	row_major float4x4 currToPrevClip;
	float invW;
	float invH;
	float prevNearZ;
	float prevFarZ;
	uint  hasHistory;
	uint  hasSmaa;
	float baseBlend;
	float jitterX;
	float jitterY;
	float pad0;
	float pad1;
	float pad2;
};

struct VsOut {
	float4 pos : SV_Position;
	float2 uv  : TEXCOORD0;
};

static float Luma(float3 c)
{
	return dot(c, float3(0.2126f, 0.7152f, 0.0722f));
}

static float3 KarisFwd(float3 c)
{
	return c * rcp(1.0f + Luma(c));
}

static float3 KarisInv(float3 c)
{
	return c * rcp(max(1.0f - Luma(c), 1e-4f));
}

static float3 RgbToYCoCg(float3 c)
{
	float Y  =  0.25f * c.r + 0.50f * c.g + 0.25f * c.b;
	float Co =  0.50f * c.r               - 0.50f * c.b;
	float Cg = -0.25f * c.r + 0.50f * c.g - 0.25f * c.b;
	return float3(Y, Co, Cg);
}

static float3 YCoCgToRgb(float3 ycc)
{
	float tmp = ycc.x - ycc.z;
	return saturate(float3(tmp + ycc.y, ycc.x + ycc.z, tmp - ycc.y));
}

// Fast 5-tap Jimenez/UE4 Catmull-Rom bicubic history fetch (preserves crisp texture detail during camera motion)
static float3 SampleHistoryCatmullRom(float2 uv)
{
	float2 texSize = float2(rcp(invW), rcp(invH));
	float2 samplePos = uv * texSize;
	float2 texPos1 = floor(samplePos - 0.5f) + 0.5f;
	float2 f = samplePos - texPos1;

	float2 w0 = f * (-0.5f + f * (1.0f - 0.5f * f));
	float2 w1 = 1.0f + f * f * (-2.5f + 1.5f * f);
	float2 w2 = f * (0.5f + f * (2.0f - 1.5f * f));
	float2 w3 = f * f * (-0.5f + 0.5f * f);

	float2 w12 = w1 + w2;
	float2 offset12 = w2 / max(w12, 1e-5f);

	float2 texPos0  = (texPos1 - 1.0f) * float2(invW, invH);
	float2 texPos3  = (texPos1 + 2.0f) * float2(invW, invH);
	float2 texPos12 = (texPos1 + offset12) * float2(invW, invH);

	float3 result = 0.0f;
	result += tHistColor.SampleLevel(sLin, float2(texPos12.x, texPos0.y),  0).rgb * (w12.x * w0.y);
	result += tHistColor.SampleLevel(sLin, float2(texPos0.x,  texPos12.y), 0).rgb * (w0.x  * w12.y);
	result += tHistColor.SampleLevel(sLin, float2(texPos12.x, texPos12.y), 0).rgb * (w12.x * w12.y);
	result += tHistColor.SampleLevel(sLin, float2(texPos3.x,  texPos12.y), 0).rgb * (w3.x  * w12.y);
	result += tHistColor.SampleLevel(sLin, float2(texPos12.x, texPos3.y),  0).rgb * (w12.x * w3.y);

	float wSum = (w12.x * w0.y) + (w0.x * w12.y) + (w12.x * w12.y) + (w3.x * w12.y) + (w12.x * w3.y);
	return max(result * rcp(max(wSum, 1e-5f)), 0.0f);
}

// Optional single-pass SMAA blend when SMAA ran ahead of TAA (first-frame & disoccluded edge quality)
static float3 SampleCurrSmaa(float2 uv)
{
	float3 c = tCurrColor.SampleLevel(sLin, uv, 0).rgb;
	if (hasSmaa == 0u) return c;
	float4 w = tSmaaWeight.SampleLevel(sPt, uv, 0);
	float4 a = float4(
		tSmaaWeight.SampleLevel(sPt, uv + float2(invW, 0.0f), 0).w,
		tSmaaWeight.SampleLevel(sPt, uv + float2(0.0f, invH), 0).y,
		w.z, w.x);
	float sum = dot(a, 1.0f);
	if (sum < 1e-4f) return c;
	bool horiz = max(a.x, a.z) > max(a.y, a.w);
	float4 o = horiz ? float4(a.x, 0.0f, a.z, 0.0f) : float4(0.0f, a.y, 0.0f, a.w);
	float2 bl = horiz ? a.xz : a.yw;
	float bSum = bl.x + bl.y;
	if (bSum < 1e-4f) return c;
	bl /= bSum;
	float2 uv1 = uv + float2(o.x * invW, o.y * invH);
	float2 uv2 = uv - float2(o.z * invW, o.w * invH);
	return tCurrColor.SampleLevel(sLin, uv1, 0).rgb * bl.x +
	       tCurrColor.SampleLevel(sLin, uv2, 0).rgb * bl.y;
}

// Salvi 2016 exact AABB ray-clip toward center (eliminates color-clipping halo artifacts)
static float3 ClipAabb(float3 aabbMin, float3 aabbMax, float3 center, float3 hist)
{
	float3 extents = 0.5f * (aabbMax - aabbMin) + 1e-5f;
	float3 vClip = hist - center;
	float3 vUnit = abs(vClip / extents);
	float maxUnit = max(vUnit.x, max(vUnit.y, vUnit.z));
	return (maxUnit > 1.0f) ? (center + vClip / maxUnit) : hist;
}

float4 ps_taa(VsOut inp) : SV_Target
{
	float2 uv = inp.uv;
	float3 curr = SampleCurrSmaa(uv);
	if (hasHistory == 0u)
		return float4(curr, 1.0f);

	// 1. 3x3 neighborhood stats (Karis-weighted YCoCg) + closest-depth velocity dilation
	float3 m1 = 0.0f;
	float3 m2 = 0.0f;
	float3 cMin = 1e9f;
	float3 cMax = -1e9f;
	float  bestD = 1.0f;
	float2 bestOff = 0.0f;

	[unroll]
	for (int dy = -1; dy <= 1; ++dy) {
		[unroll]
		for (int dx = -1; dx <= 1; ++dx) {
			float2 off = float2((float)dx * invW, (float)dy * invH);
			float2 suv = uv + off;
			float d = tCurrDepth.SampleLevel(sPt, suv, 0).r;
			if (d < bestD) {
				bestD = d;
				bestOff = off;
			}
			float3 sCol = (dx == 0 && dy == 0) ? curr : tCurrColor.SampleLevel(sPt, suv, 0).rgb;
			float3 ycc = RgbToYCoCg(KarisFwd(sCol));
			m1 += ycc;
			m2 += ycc * ycc;
			cMin = min(cMin, ycc);
			cMax = max(cMax, ycc);
		}
	}

	m1 *= (1.0f / 9.0f);
	float3 sigma = sqrt(max(m2 * (1.0f / 9.0f) - m1 * m1, 0.0f));

	// 2. Reproject closest-depth sample from unjittered current clip space -> previous clip space
	float2 dUv = uv + bestOff;
	float2 dUvUnjit = dUv - float2(jitterX * invW, jitterY * invH);
	float4 currClip = float4(dUvUnjit.x * 2.0f - 1.0f, 1.0f - dUvUnjit.y * 2.0f, bestD, 1.0f);
	float4 prevClip = mul(currClip, currToPrevClip);
	if (prevClip.w <= 1e-5f)
		return float4(curr, 1.0f);

	float3 prevNdc = prevClip.xyz / prevClip.w;
	float2 prevDuv = float2(prevNdc.x * 0.5f + 0.5f, 0.5f - prevNdc.y * 0.5f);
	float2 velUv = prevDuv - dUvUnjit;
	float2 histUv = uv + velUv;

	if (any(histUv < float2(0.0f, 0.0f)) || any(histUv > float2(1.0f, 1.0f)))
		return float4(curr, 1.0f);

	// 3. Catmull-Rom bicubic history fetch
	float3 histRgb = SampleHistoryCatmullRom(histUv);
	float3 histYcc = RgbToYCoCg(KarisFwd(histRgb));

	// 4. Adaptive variance AABB clipping (tight during camera motion -> razor-sharp, zero blur/ghosting;
	//    calmer when still/slow -> stable fence/wire/specular shimmer suppression)
	float2 velPxVec = velUv * float2(rcp(invW), rcp(invH));
	float velPx = length(velPxVec);
	float gamma = lerp(1.35f, 0.72f, saturate(velPx * 0.16f));
	float3 boxMin = max(cMin, m1 - gamma * sigma);
	float3 boxMax = min(cMax, m1 + gamma * sigma);
	float3 currYcc = RgbToYCoCg(KarisFwd(curr));
	float3 clippedYcc = ClipAabb(boxMin, boxMax, m1, histYcc);

	// 5. Depth disocclusion check (sky pixels z >= 0.9995 skip linear-Z disocclusion)
	float blend = baseBlend;
	if (bestD < 0.9995f) {
		float prevLinZ = tPrevLinZ.SampleLevel(sPt, histUv, 0).r;
		float currLinZ = tCurrLinZ.SampleLevel(sPt, dUv, 0).r;
		// Reconstruct expected linear Z in previous frame from prevNdc.z
		float denom = max(prevFarZ - prevNdc.z * (prevFarZ - prevNearZ), 1e-4f);
		float reprojLinZ = (prevNearZ * prevFarZ) / denom;
		float zRef = max(min(reprojLinZ, prevLinZ), 1.0f);
		float relErr = abs(reprojLinZ - prevLinZ) / zRef;
		if (relErr > 0.08f && currLinZ > 0.1f) {
			blend *= saturate(1.0f - (relErr - 0.08f) * 6.0f);
			blend = max(blend, 0.12f);
		}
	}

	// Drop history weight during fast camera pans so moving scenes stay crisp like native MSAA
	blend *= lerp(1.0f, 0.60f, saturate(velPx * 0.10f));

	// When history had to be heavily clipped (e.g. moving car/ped without per-object MV), trust current frame more
	float clipDist = length(histYcc - clippedYcc);
	blend *= lerp(1.0f, 0.62f, saturate(clipDist * 4.0f));

	float3 outYcc = lerp(currYcc, clippedYcc, blend);
	float3 outRgb = KarisInv(YCoCgToRgb(outYcc));
	return float4(saturate(outRgb), 1.0f);
}
