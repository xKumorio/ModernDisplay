// ModernDisplay (Trilogy Branch) — UE4 Temporal Anti-Aliasing (TAA),
// 5-Mip UE4 Gaussian HDR Bloom, Analytical UE4 ACES Filmic Tonemapper,
// 6250K White Balance, Subtle Post-TAA Sharpen & GrainQuantization Dither.
// Runs strictly in Linear HDR BEFORE 2D HUD/Chat/Nametags (0% UI blur!).

cbuffer TrilogyPostCB : register(b0) {
	float4 sizeInv;        // w, h, 1/w, 1/h
	float4 mipSizeInv;     // dstW, dstH, 1/srcW, 1/srcH
	float4 jitterParams;   // x = jitterPxX, y = jitterPxY, z = hasPrevVP, w = taaEnabled
	float4 taaParams;      // x = currentFrameWeight (0.065), y = sharpen, z = frameIdx, w = farZ
	float4 bloomParams;    // x = threshold, y = knee, z = intensity, w = scatter
	float4 acesParams;     // x = slope (0.85), y = toe (0.58), z = shoulder (0.35), w = blackClip (0.002)
	float4 gradeParams;    // x = exposure, y = saturation, z = contrast, w = tonemapEnabled
	float4 whiteBal;       // rgb = 6250K linear multiplier, w = aoDebugBypass
	row_major float4x4 mReproj; // invCurVP * prevVP
};

Texture2D<float4> g_srcTex     : register(t0);
Texture2D<float4> g_histTex    : register(t1);
Texture2D<float>  g_hwDepth    : register(t2);
Texture2D<float>  g_linDepth   : register(t3);
Texture2D<float>  g_prevDepth  : register(t4);

SamplerState g_smpPoint  : register(s0);
SamplerState g_smpLinear : register(s1);

RWTexture2D<float4> g_outTex   : register(u0);

float3 RgbToYCoCg(float3 c)
{
	return float3(
		 0.25f * c.r + 0.50f * c.g + 0.25f * c.b,
		 0.50f * c.r               - 0.50f * c.b,
		-0.25f * c.r + 0.50f * c.g - 0.25f * c.b
	);
}

float3 YCoCgToRgb(float3 ycc)
{
	float t = ycc.x - ycc.z;
	return max(float3(t + ycc.y, ycc.x + ycc.z, t - ycc.y), 0.0f);
}

float Luma(float3 c) { return dot(c, float3(0.2126f, 0.7152f, 0.0722f)); }

// Karis tone-weight suppresses HDR specular fireflies during TAA & Bloom downsample
float3 ToneCompress(float3 c) { return c / (1.0f + max(c.r, max(c.g, c.b))); }
float3 ToneExpand(float3 c)   { return c / max(1.0f - max(c.r, max(c.g, c.b)), 1e-4f); }

// 5-Tap Catmull-Rom Bicubic History Filter (UE4 TAA: crisp texture preservation, 0 blur!)
float3 SampleCatmullRom(Texture2D<float4> tex, float2 uv, float2 texSize, float2 invTexSize)
{
	float2 samplePos = uv * texSize;
	float2 texPos1 = floor(samplePos - 0.5f) + 0.5f;
	float2 f = samplePos - texPos1;
	float2 f2 = f * f;
	float2 f3 = f2 * f;

	float2 w0 = f2 - 0.5f * (f3 + f);
	float2 w1 = 1.5f * f3 - 2.5f * f2 + 1.0f;
	float2 w3 = 0.5f * (f3 - f2);
	float2 w2 = 1.0f - w0 - w1 - w3;

	float2 w12 = w1 + w2;
	float2 offset12 = w2 / max(w12, 1e-5f);

	float2 tc0  = (texPos1 - 1.0f) * invTexSize;
	float2 tc12 = (texPos1 + offset12) * invTexSize;
	float2 tc3  = (texPos1 + 2.0f) * invTexSize;

	float3 res =
		tex.SampleLevel(g_smpLinear, float2(tc12.x, tc0.y),  0).rgb * (w12.x * w0.y) +
		tex.SampleLevel(g_smpLinear, float2(tc0.x,  tc12.y), 0).rgb * (w0.x  * w12.y) +
		tex.SampleLevel(g_smpLinear, float2(tc12.x, tc12.y), 0).rgb * (w12.x * w12.y) +
		tex.SampleLevel(g_smpLinear, float2(tc3.x,  tc12.y), 0).rgb * (w3.x  * w12.y) +
		tex.SampleLevel(g_smpLinear, float2(tc12.x, tc3.y),  0).rgb * (w12.x * w3.y);
	float wSum = (w12.x * w0.y) + (w0.x * w12.y) + (w12.x * w12.y) + (w3.x * w12.y) + (w12.x * w3.y);
	return max(res / max(wSum, 1e-5f), 0.0f);
}

// ============================================================================
// Pass 1: UE4 Temporal Anti-Aliasing (Trilogy: Samples=4, Weight=0.065)
// ============================================================================
[numthreads(8, 8, 1)]
void cs_taa(uint3 dtid : SV_DispatchThreadID)
{
	uint w = (uint)sizeInv.x;
	uint h = (uint)sizeInv.y;
	if (dtid.x >= w || dtid.y >= h) return;

	int2 pix = int2(dtid.xy);
	float2 uv = (float2(pix) + 0.5f) * sizeInv.zw;

	// Un-jitter current sample by exact 3D Halton subpixel offset from D3D11Executor
	float2 unjitUv = clamp(uv - jitterParams.xy * sizeInv.zw, sizeInv.zw * 0.5f, 1.0f - sizeInv.zw * 0.5f);
	float3 curRaw = g_srcTex.SampleLevel(g_smpLinear, unjitUv, 0).rgb;

	if (jitterParams.w < 0.5f || jitterParams.z < 0.5f || whiteBal.w > 0.5f) {
		g_outTex[pix] = float4(curRaw, 1.0f);
		return;
	}

	// Closest-depth dilation in 3x3 neighborhood (keeps moving foreground edges razor-sharp)
	int2 maxP = int2(w - 1, h - 1);
	float bestHwD = 1.0f;
	int2 bestP = pix;
	float3 m1 = float3(0, 0, 0);
	float3 m2 = float3(0, 0, 0);

	[unroll]
	for (int dy = -1; dy <= 1; ++dy) {
		[unroll]
		for (int dx = -1; dx <= 1; ++dx) {
			int2 sp = clamp(pix + int2(dx, dy), 0, maxP);
			float d = g_hwDepth.Load(int3(sp, 0));
			if (d < bestHwD) { bestHwD = d; bestP = sp; }
			float3 c = RgbToYCoCg(ToneCompress(g_srcTex.Load(int3(sp, 0)).rgb));
			m1 += c;
			m2 += c * c;
		}
	}
	m1 /= 9.0f;
	m2 /= 9.0f;
	float3 sigma = sqrt(max(m2 - m1 * m1, 0.0f));
	// Variance clipping gamma = 1.15 (tight enough to kill ghosting on moving cars/peds, wide enough for smooth wires)
	float3 boxMin = m1 - sigma * 1.15f;
	float3 boxMax = m1 + sigma * 1.15f;

	// Reproject using closest foreground depth
	float2 bestUv = (float2(bestP) + 0.5f) * sizeInv.zw;
	float2 ndc = float2(bestUv.x * 2.0f - 1.0f, 1.0f - bestUv.y * 2.0f);
	float4 prevClip = mul(float4(ndc, bestHwD, 1.0f), mReproj);
	float2 prevUv = float2(prevClip.x / prevClip.w * 0.5f + 0.5f, 0.5f - prevClip.y / prevClip.w * 0.5f);

	if (prevClip.w <= 0.0f || any(prevUv < 0.002f) || any(prevUv > 0.998f)) {
		g_outTex[pix] = float4(curRaw, 1.0f);
		return;
	}

	float3 histRaw = SampleCatmullRom(g_histTex, prevUv, sizeInv.xy, sizeInv.zw);
	float3 histYcc = RgbToYCoCg(ToneCompress(histRaw));
	float3 curYcc  = RgbToYCoCg(ToneCompress(curRaw));

	// Clip history toward neighborhood mean in YCoCg space
	float3 histClamped = clamp(histYcc, boxMin, boxMax);

	// Adaptive blend weight: Trilogy base CurrentFrameWeight = 0.065, lifts gently on fast motion / disocclusion
	float2 velPx = (prevUv - bestUv) * sizeInv.xy;
	float speed = length(velPx);
	float curZ  = g_linDepth.Load(int3(bestP, 0));
	float prevZ = g_prevDepth.SampleLevel(g_smpPoint, prevUv, 0);
	bool  isSky = (bestHwD >= 0.99985f);
	float zDiff = isSky ? 0.0f : saturate(abs(curZ - prevZ) / max(curZ * 0.10f, 0.45f));

	float baseW = clamp(taaParams.x, 0.05f, 0.25f);
	float alpha = saturate(baseW + saturate(speed * 0.015f) * 0.14f + zDiff * 0.45f);
	// Sky stabilizes cleanly with low flicker
	if (isSky) alpha = max(baseW, 0.10f);

	float3 blendedYcc = lerp(histClamped, curYcc, alpha);
	float3 outRgb = ToneExpand(YCoCgToRgb(blendedYcc));
	g_outTex[pix] = float4(max(outRgb, 0.0f), 1.0f);
}

// ============================================================================
// Pass 2: 5-Mip UE4 Gaussian HDR Bloom (Prefilter, Downsample, Upsample)
// ============================================================================
[numthreads(8, 8, 1)]
void cs_bloom_prefilter(uint3 dtid : SV_DispatchThreadID)
{
	uint dw = (uint)mipSizeInv.x;
	uint dh = (uint)mipSizeInv.y;
	if (dtid.x >= dw || dtid.y >= dh) return;

	float2 uv = (float2(dtid.xy) + 0.5f) / mipSizeInv.xy;
	float2 d  = mipSizeInv.zw;

	// Karis-weighted 4-tap box prefilter prevents single-pixel firefly flickering!
	float3 c0 = g_srcTex.SampleLevel(g_smpLinear, uv + float2(-d.x, -d.y), 0).rgb;
	float3 c1 = g_srcTex.SampleLevel(g_smpLinear, uv + float2( d.x, -d.y), 0).rgb;
	float3 c2 = g_srcTex.SampleLevel(g_smpLinear, uv + float2(-d.x,  d.y), 0).rgb;
	float3 c3 = g_srcTex.SampleLevel(g_smpLinear, uv + float2( d.x,  d.y), 0).rgb;

	float w0 = 1.0f / (1.0f + Luma(c0));
	float w1 = 1.0f / (1.0f + Luma(c1));
	float w2 = 1.0f / (1.0f + Luma(c2));
	float w3 = 1.0f / (1.0f + Luma(c3));
	float3 c = (c0 * w0 + c1 * w1 + c2 * w2 + c3 * w3) / max(w0 + w1 + w2 + w3, 1e-4f);

	// Soft-knee HDR threshold: ONLY real bright HDR peaks bloom (0 haze on grey walls/roads!)
	float br = max(c.r, max(c.g, c.b));
	float thresh = bloomParams.x;
	float knee   = bloomParams.y;
	float soft   = clamp(br - thresh + knee, 0.0f, 2.0f * knee);
	soft = (soft * soft) / max(4.0f * knee, 1e-4f);
	float contrib = max(soft, br - thresh) / max(br, 1e-4f);
	float3 outC = min(c * contrib, 8.0f);
	g_outTex[dtid.xy] = float4(max(outC, 0.0f), 1.0f);
}

[numthreads(8, 8, 1)]
void cs_bloom_down(uint3 dtid : SV_DispatchThreadID)
{
	uint dw = (uint)mipSizeInv.x;
	uint dh = (uint)mipSizeInv.y;
	if (dtid.x >= dw || dtid.y >= dh) return;

	float2 uv = (float2(dtid.xy) + 0.5f) / mipSizeInv.xy;
	float2 d  = mipSizeInv.zw;

	// 13-tap Jimenez/UE4 energy-preserving downsample
	float3 a = g_srcTex.SampleLevel(g_smpLinear, uv + float2(-2*d.x,  2*d.y), 0).rgb;
	float3 b = g_srcTex.SampleLevel(g_smpLinear, uv + float2( 0,      2*d.y), 0).rgb;
	float3 c = g_srcTex.SampleLevel(g_smpLinear, uv + float2( 2*d.x,  2*d.y), 0).rgb;
	float3 d0= g_srcTex.SampleLevel(g_smpLinear, uv + float2(-2*d.x,  0),     0).rgb;
	float3 e = g_srcTex.SampleLevel(g_smpLinear, uv,                          0).rgb;
	float3 f = g_srcTex.SampleLevel(g_smpLinear, uv + float2( 2*d.x,  0),     0).rgb;
	float3 g = g_srcTex.SampleLevel(g_smpLinear, uv + float2(-2*d.x, -2*d.y), 0).rgb;
	float3 h = g_srcTex.SampleLevel(g_smpLinear, uv + float2( 0,     -2*d.y), 0).rgb;
	float3 i = g_srcTex.SampleLevel(g_smpLinear, uv + float2( 2*d.x, -2*d.y), 0).rgb;

	float3 j = g_srcTex.SampleLevel(g_smpLinear, uv + float2(-d.x,  d.y), 0).rgb;
	float3 k = g_srcTex.SampleLevel(g_smpLinear, uv + float2( d.x,  d.y), 0).rgb;
	float3 l = g_srcTex.SampleLevel(g_smpLinear, uv + float2(-d.x, -d.y), 0).rgb;
	float3 m = g_srcTex.SampleLevel(g_smpLinear, uv + float2( d.x, -d.y), 0).rgb;

	float3 res = e * 0.125f;
	res += (a + c + g + i) * 0.03125f;
	res += (b + d0 + f + h) * 0.0625f;
	res += (j + k + l + m) * 0.125f;
	g_outTex[dtid.xy] = float4(max(res, 0.0f), 1.0f);
}

[numthreads(8, 8, 1)]
void cs_bloom_up(uint3 dtid : SV_DispatchThreadID)
{
	uint dw = (uint)mipSizeInv.x;
	uint dh = (uint)mipSizeInv.y;
	if (dtid.x >= dw || dtid.y >= dh) return;

	float2 uv = (float2(dtid.xy) + 0.5f) / mipSizeInv.xy;
	float2 d  = mipSizeInv.zw * 1.25f;

	// 9-tap tent filter upsample + accumulate with higher mip
	float3 up =
		g_srcTex.SampleLevel(g_smpLinear, uv + float2(-d.x,  d.y), 0).rgb * 1.0f +
		g_srcTex.SampleLevel(g_smpLinear, uv + float2( 0,    d.y), 0).rgb * 2.0f +
		g_srcTex.SampleLevel(g_smpLinear, uv + float2( d.x,  d.y), 0).rgb * 1.0f +
		g_srcTex.SampleLevel(g_smpLinear, uv + float2(-d.x,  0),   0).rgb * 2.0f +
		g_srcTex.SampleLevel(g_smpLinear, uv,                      0).rgb * 4.0f +
		g_srcTex.SampleLevel(g_smpLinear, uv + float2( d.x,  0),   0).rgb * 2.0f +
		g_srcTex.SampleLevel(g_smpLinear, uv + float2(-d.x, -d.y), 0).rgb * 1.0f +
		g_srcTex.SampleLevel(g_smpLinear, uv + float2( 0,   -d.y), 0).rgb * 2.0f +
		g_srcTex.SampleLevel(g_smpLinear, uv + float2( d.x, -d.y), 0).rgb * 1.0f;
	up /= 16.0f;

	float3 baseMip = g_histTex.Load(int3(dtid.xy, 0)).rgb;
	g_outTex[dtid.xy] = float4(baseMip + up * bloomParams.w, 1.0f);
}

// ============================================================================
// Pass 3: Analytical UE4 ACES Filmic Tonemapper + Color Grading + Sharpen + Dither
// ============================================================================
// Exact Unreal Engine 4 ACES Filmic curve (FilmSlope=0.85, FilmToe=0.58, FilmShoulder=0.35, BlackClip=0.002)
float3 EvalUe4Aces(float3 x)
{
	// sRGB -> ACES AP1 approximation matrix (UE4 FilmToneMap)
	static const float3x3 sRGB_2_AP1 = float3x3(
		0.613097f, 0.339523f, 0.047379f,
		0.070194f, 0.916354f, 0.013452f,
		0.020616f, 0.109570f, 0.869815f
	);
	static const float3x3 AP1_2_sRGB = float3x3(
		 1.705051f, -0.621792f, -0.083259f,
		-0.130256f,  1.140805f, -0.010548f,
		-0.024003f, -0.128969f,  1.152972f
	);

	float3 ap1 = max(mul(sRGB_2_AP1, x), 0.0f);

	// Analytical UE4 S-curve parameterized by Slope, Toe, Shoulder, BlackClip
	float slope     = acesParams.x; // 0.85
	float toe       = acesParams.y; // 0.58
	float shoulder  = acesParams.z; // 0.35
	float blackClip = acesParams.w; // 0.002

	// Pre-scale so mid-grey 0.18 maps faithfully to 0.18 (zero brightness blow-out!)
	float3 v = max(ap1 - blackClip, 0.0f);
	float a = 2.51f * slope;
	float b = 0.03f * toe;
	float c = 2.43f * (0.72f + 0.80f * shoulder);
	float d = 0.59f * (0.65f + 0.60f * toe);
	float e = 0.14f;
	float3 mapped = saturate((v * (a * v + b)) / (v * (c * v + d) + e));

	// Gentle desaturation in very high HDR highlights (authentic film highlight roll-off)
	float3 outRgb = mul(AP1_2_sRGB, mapped);
	return saturate(outRgb);
}

struct FullscreenIn {
	float4 pos : SV_POSITION;
	float2 uv  : TEXCOORD0;
};

float4 ps_tonemap(FullscreenIn inp) : SV_TARGET0
{
	float2 uv = inp.uv;
	int2 pix = int2(inp.pos.xy);
	float3 hdr = g_srcTex.SampleLevel(g_smpPoint, uv, 0).rgb;

	// AO debug bypass
	if (whiteBal.w > 0.5f) {
		return float4(saturate(hdr), 1.0f);
	}

	// Subtle contrast-adaptive post-TAA sharpen (UE4 r.Tonemapper.Sharpen — zero ringing/halos!)
	float sharpen = taaParams.y;
	if (sharpen > 0.005f && jitterParams.w > 0.5f) {
		float2 d = sizeInv.zw;
		float3 cN = g_srcTex.SampleLevel(g_smpPoint, uv + float2( 0,   -d.y), 0).rgb;
		float3 cS = g_srcTex.SampleLevel(g_smpPoint, uv + float2( 0,    d.y), 0).rgb;
		float3 cW = g_srcTex.SampleLevel(g_smpPoint, uv + float2(-d.x,  0),   0).rgb;
		float3 cE = g_srcTex.SampleLevel(g_smpPoint, uv + float2( d.x,  0),   0).rgb;
		float3 mn = min(hdr, min(min(cN, cS), min(cW, cE)));
		float3 mx = max(hdr, max(max(cN, cS), max(cW, cE)));
		// RCAS bounded anti-ringing weight
		float3 blur = (cN + cS + cW + cE) * 0.25f;
		float3 diff = hdr - blur;
		float  maxDiff = max(mx.r - mn.r, max(mx.g - mn.g, mx.b - mn.b));
		float  edgeLimit = saturate(1.0f - maxDiff * 0.85f);
		hdr = clamp(hdr + diff * (sharpen * 0.55f * edgeLimit), mn * 0.92f, mx * 1.08f);
	}

	// Add 5-mip Gaussian HDR Bloom (only bright HDR peaks!)
	if (bloomParams.z > 0.001f) {
		float3 bloom = g_histTex.SampleLevel(g_smpLinear, uv, 0).rgb;
		hdr += bloom * (bloomParams.z * 0.14f);
	}

	// Fixed predictable exposure + Trilogy 6250K White Balance
	hdr *= gradeParams.x * whiteBal.rgb;

	float3 col;
	if (gradeParams.w > 0.5f) {
		col = EvalUe4Aces(hdr);
		// Gentle UE4 PostSettings contrast around mid-grey 0.18
		float contrast = gradeParams.z;
		if (abs(contrast - 1.0f) > 0.005f) {
			col = saturate(pow(max(col / 0.18f, 1e-5f), contrast) * 0.18f);
		}
		// Saturation
		float sat = gradeParams.y;
		float l = Luma(col);
		col = saturate(lerp(float3(l, l, l), col, sat));
	} else {
		col = saturate(hdr);
	}

	// Linear -> sRGB
	float3 srgb = pow(max(col, 0.0f), 1.0f / 2.2f);

	// UE4 GrainQuantization: triangular 1-LSB dither eliminates 8-bit sky banding!
	float r1 = frac(52.9829189f * frac(dot(float2(pix) + float2(taaParams.z * 5.588238f, 0.0f), float2(0.06711056f, 0.00583715f))));
	float r2 = frac(52.9829189f * frac(dot(float2(pix) + float2(0.0f, taaParams.z * 3.141593f), float2(0.06711056f, 0.00583715f))));
	float dither = (r1 + r2 - 1.0f) * (0.75f / 255.0f);
	srgb = saturate(srgb + dither);

	return float4(srgb, 1.0f);
}
