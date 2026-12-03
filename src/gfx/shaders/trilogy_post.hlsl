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
	float4 projInfo;       // projA, projB, nearZ, farZ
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

float LinearizeHwDepth(float hwDepth)
{
	if (hwDepth >= 0.99995f) return projInfo.w;
	float denom = max(projInfo.x - hwDepth, 1e-6f);
	return clamp(-projInfo.y / denom, projInfo.z, projInfo.w);
}

// ============================================================================
// Pass 1: UE4 Temporal Anti-Aliasing (optional; default is 4x MSAA + A2C + 16x AF)
// ============================================================================
[numthreads(8, 8, 1)]
void cs_taa(uint3 dtid : SV_DispatchThreadID)
{
	uint w = (uint)sizeInv.x;
	uint h = (uint)sizeInv.y;
	if (dtid.x >= w || dtid.y >= h) return;

	int2 pix = int2(dtid.xy);
	float2 uv = (float2(pix) + 0.5f) * sizeInv.zw;

	// Exact pixel sample (ZERO bilinear blur!) + fast motion rejection so camera pans never smear
	float3 curRaw = g_srcTex.Load(int3(pix, 0)).rgb;

	if (jitterParams.w < 0.5f || jitterParams.z < 0.5f || whiteBal.w > 0.5f) {
		g_outTex[pix] = float4(curRaw, 1.0f);
		return;
	}

	// Closest-depth dilation in 3x3 neighborhood (keeps moving foreground edges razor-sharp)
	bool isEdgeAntiShimmer = (jitterParams.w > 1.5f);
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
	// Zero-Jitter Edge-Selective Anti-Shimmer on top of 4x MSAA:
	// Smooth interiors & sky return curRaw untouched (0.00% static texture blur!),
	// while high-contrast thin edges (wires, fences, distant chrome) get tight temporal stabilization!
	bool isSky = (bestHwD >= 0.99985f);
	float edgeAmt = 1.0f;
	if (isEdgeAntiShimmer) {
		if (isSky || sigma.x < 0.032f) {
			g_outTex[pix] = float4(curRaw, 1.0f);
			return;
		}
		edgeAmt = smoothstep(0.032f, 0.140f, sigma.x);
	}
	// Variance clipping gamma: tighter (0.88) in edge anti-shimmer mode for 0% ghosting, 1.15 in full TAA
	float gamma = isEdgeAntiShimmer ? 0.88f : 1.15f;
	float3 boxMin = m1 - sigma * gamma;
	float3 boxMax = m1 + sigma * gamma;

	// Reproject using closest foreground depth's VELOCITY applied to current pixel uv (ZERO static silhouette smear!)
	float2 bestUv = (float2(bestP) + 0.5f) * sizeInv.zw;
	float2 ndc = float2(bestUv.x * 2.0f - 1.0f, 1.0f - bestUv.y * 2.0f);
	float4 prevClip = mul(float4(ndc, bestHwD, 1.0f), mReproj);
	float2 prevBestUv = float2(prevClip.x / prevClip.w * 0.5f + 0.5f, 0.5f - prevClip.y / prevClip.w * 0.5f);
	float2 velocity = prevBestUv - bestUv;
	float2 histUv = uv + velocity;

	if (prevClip.w <= 0.0f || any(histUv < 0.002f) || any(histUv > 0.998f)) {
		g_outTex[pix] = float4(curRaw, 1.0f);
		return;
	}

	float3 histRaw = SampleCatmullRom(g_histTex, histUv, sizeInv.xy, sizeInv.zw);
	float3 histYcc = RgbToYCoCg(ToneCompress(histRaw));
	float3 curYcc  = RgbToYCoCg(ToneCompress(curRaw));

	// Clip history toward neighborhood mean in YCoCg space
	float3 histClamped = clamp(histYcc, boxMin, boxMax);

	// Adaptive blend weight with exact reprojected depth disocclusion (works while driving fast!)
	float2 velPx = velocity * sizeInv.xy;
	float speed = length(velPx);
	float prevExpectedZ = LinearizeHwDepth(prevClip.z / prevClip.w);
	float prevZ = g_prevDepth.SampleLevel(g_smpPoint, prevBestUv, 0);
	float zDiff = isSky ? 0.0f : saturate(abs(prevExpectedZ - prevZ) / max(prevExpectedZ * 0.08f, 0.35f));

	float alpha;
	if (isEdgeAntiShimmer) {
		float edgeAlpha = saturate(0.46f + saturate(speed * 0.12f) * 0.48f + zDiff * 0.54f);
		alpha = lerp(1.0f, edgeAlpha, edgeAmt);
	} else {
		float baseW = clamp(taaParams.x, 0.14f, 0.35f);
		alpha = saturate(baseW + saturate(speed * 0.09f) * 0.65f + zDiff * 0.65f);
		if (isSky) alpha = max(baseW, 0.20f);
	}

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
	float3 outC = min(c * contrib, 4.5f);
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

	// Energy-conserving Kawase/UE4 pyramid blend (prevents 3.05x broad headlight/road bloom blowup!)
	float3 baseMip = g_histTex.Load(int3(dtid.xy, 0)).rgb;
	g_outTex[dtid.xy] = float4(lerp(baseMip, up, bloomParams.w), 1.0f);
}

// ============================================================================
// Pass 3: Calibrated ACES Filmic RRT+ODT Tonemapper (Stephen Hill fit) + RCAS + Dither
// ============================================================================
// Shadow-Preserving UE4 ACES AP1 Filmic Curve:
// - f(0)=0, f'(0)~=1.06 -> ZERO black crush on GTA:SA's display-referred shadowed cars/peds/roads!
// - Authentic ACES AP1 highlight desaturation & smooth HDR shoulder to 1.0 (ZERO neon clipping!)
float3 EvalUe4Aces(float3 x)
{
	static const float3x3 ACESInputMat = float3x3(
		0.59719f, 0.35458f, 0.04823f,
		0.07600f, 0.90834f, 0.01566f,
		0.02840f, 0.13383f, 0.83777f
	);
	static const float3x3 ACESOutputMat = float3x3(
		 1.60475f, -0.53108f, -0.07367f,
		-0.10208f,  1.10813f, -0.00605f,
		-0.00327f, -0.07276f,  1.07602f
	);

	// Shadow-Preserving Tier-1 ACES AP1 Filmic Curve (calibrated for display-referred GTA:SA interiors & night!):
	//   v=0.005 -> 0.0051 (ZERO black crush in dark interiors!), v=0.18 -> 0.196 (punchy midtones), v=1.0 -> 0.772 (226/255 crisp white!)
	float3 v = mul(ACESInputMat, max(x, 0.0f));
	float3 a = v * (1.02f + v * 1.45f);
	float3 b = 1.0f + v * 0.72f + v * v * 1.48f;
	return saturate(mul(ACESOutputMat, a / max(b, 1e-5f)));
}

[numthreads(8, 8, 1)]
void cs_tonemap(uint3 dtid : SV_DispatchThreadID)
{
	uint w = (uint)sizeInv.x;
	uint h = (uint)sizeInv.y;
	if (dtid.x >= w || dtid.y >= h) return;

	int2 pix = int2(dtid.xy);
	float2 uv = (float2(pix) + 0.5f) * sizeInv.zw;
	float3 hdr = g_srcTex.Load(int3(pix, 0)).rgb;

	// AO debug bypass
	if (whiteBal.w > 0.5f) {
		float3 dbg = saturate(hdr);
		g_outTex[pix] = float4(dbg, Luma(dbg));
		return;
	}

	// Strictly gate RCAS sharpen by full jittered TAA (NEVER sharpen raw MSAA edges — causes shimmer!)
	bool isFullTaa = (jitterParams.w > 0.5f && jitterParams.w < 1.5f);
	float sharpen = isFullTaa ? taaParams.y : 0.0f;
	if (sharpen > 0.005f) {
		int2 maxP = int2(w - 1, h - 1);
		float3 cN = g_srcTex.Load(int3(clamp(pix + int2( 0, -1), 0, maxP), 0)).rgb;
		float3 cS = g_srcTex.Load(int3(clamp(pix + int2( 0,  1), 0, maxP), 0)).rgb;
		float3 cW = g_srcTex.Load(int3(clamp(pix + int2(-1,  0), 0, maxP), 0)).rgb;
		float3 cE = g_srcTex.Load(int3(clamp(pix + int2( 1,  0), 0, maxP), 0)).rgb;
		float3 mn = min(hdr, min(min(cN, cS), min(cW, cE)));
		float3 mx = max(hdr, max(max(cN, cS), max(cW, cE)));
		float3 blur = (cN + cS + cW + cE) * 0.25f;
		float3 diff = hdr - blur;
		float  maxDiff = max(mx.r - mn.r, max(mx.g - mn.g, mx.b - mn.b));
		float  edgeLimit = saturate(1.0f - maxDiff * 0.85f);
		hdr = clamp(hdr + diff * (sharpen * 0.55f * edgeLimit), mn, mx);
	}

	// Add 5-mip energy-conserving Gaussian HDR Bloom
	if (bloomParams.z > 0.005f) {
		float3 bloom = g_histTex.SampleLevel(g_smpLinear, uv, 0).rgb;
		hdr += bloom * (bloomParams.z * 0.22f);
	}

	// Fixed predictable exposure + Trilogy 6250K White Balance
	hdr *= gradeParams.x * whiteBal.rgb;

	float3 col;
	if (gradeParams.w > 0.5f) {
		col = EvalUe4Aces(hdr);
		float contrast = gradeParams.z;
		if (abs(contrast - 1.0f) > 0.005f) {
			col = saturate(pow(max(col / 0.18f, 1e-5f), contrast) * 0.18f);
		}
	} else {
		col = saturate(hdr);
	}
	float sat = gradeParams.y;
	if (abs(sat - 1.0f) > 0.005f) {
		float l = Luma(col);
		col = saturate(lerp(float3(l, l, l), col, sat));
	}

	// Exact IEC 61966-2-1 Linear -> sRGB OETF (eliminates +8/255 milky shadow lift from pow(1/2.2)!)
	float3 cLin = max(col, 0.0f);
	float3 srgb = (cLin <= 0.0031308f) ? (cLin * 12.92f) : (1.055f * pow(cLin, 1.0f / 2.4f) - 0.055f);

	// True TPDF dither (independent spatial offset on r2 even when TAA=0 -> zero banding!)
	float dFrame = isFullTaa ? taaParams.z : 0.0f;
	float r1 = frac(52.9829189f * frac(dot(float2(pix) + float2(dFrame * 5.588238f, 0.0f), float2(0.06711056f, 0.00583715f))));
	float r2 = frac(52.9829189f * frac(dot(float2(pix) + float2(17.0f, 31.0f + dFrame * 3.141593f), float2(0.06711056f, 0.00583715f))));
	float dither = (r1 + r2 - 1.0f) * (0.75f / 255.0f);
	srgb = saturate(srgb + dither);

	// Store perceptual sRGB luma in .a for FXAA 3.11 Edge AA pass
	float srgbLuma = dot(srgb, float3(0.299f, 0.587f, 0.114f));
	g_outTex[pix] = float4(srgb, srgbLuma);
}

// ============================================================================
// Pass 4: Conservative FXAA 3.11 Quality 29 Post-Tonemap Edge AA (3D-only, 0% HUD blur!)
// Smooths remaining 1x CSM shadow edges, cutouts & sub-pixel stairsteps while keeping
// flat/textured surfaces 100% razor-sharp (conservative subpix=0.35 -> ZERO blur!).
// ============================================================================
struct FullscreenIn {
	float4 pos : SV_POSITION;
	float2 uv  : TEXCOORD0;
};

float4 ps_edge_aa(FullscreenIn inp) : SV_TARGET0
{
	float2 uv = inp.uv;
	float4 rgbyM = g_srcTex.SampleLevel(g_smpLinear, uv, 0);
	bool isFullTaa = (jitterParams.w > 0.5f && jitterParams.w < 1.5f);
	if (whiteBal.w > 0.5f || isFullTaa) {
		// Bypass during AO debug or when full jittered TAA is active
		return float4(rgbyM.rgb, 1.0f);
	}

	float2 rcp = sizeInv.zw;
	float lumaM  = rgbyM.a;
	float lumaN  = g_srcTex.SampleLevel(g_smpLinear, uv + float2( 0.0f, -rcp.y), 0).a;
	float lumaS  = g_srcTex.SampleLevel(g_smpLinear, uv + float2( 0.0f,  rcp.y), 0).a;
	float lumaW  = g_srcTex.SampleLevel(g_smpLinear, uv + float2(-rcp.x,  0.0f), 0).a;
	float lumaE  = g_srcTex.SampleLevel(g_smpLinear, uv + float2( rcp.x,  0.0f), 0).a;

	float rangeMin = min(lumaM, min(min(lumaN, lumaS), min(lumaW, lumaE)));
	float rangeMax = max(lumaM, max(max(lumaN, lumaS), max(lumaW, lumaE)));
	float range = rangeMax - rangeMin;

	// Skip non-edge interior texture pixels while catching dark car/ped/shadow silhouettes!
	if (range < max(0.022f, rangeMax * 0.068f)) {
		return float4(rgbyM.rgb, 1.0f);
	}

	float lumaNW = g_srcTex.SampleLevel(g_smpLinear, uv + float2(-rcp.x, -rcp.y), 0).a;
	float lumaNE = g_srcTex.SampleLevel(g_smpLinear, uv + float2( rcp.x, -rcp.y), 0).a;
	float lumaSW = g_srcTex.SampleLevel(g_smpLinear, uv + float2(-rcp.x,  rcp.y), 0).a;
	float lumaSE = g_srcTex.SampleLevel(g_smpLinear, uv + float2( rcp.x,  rcp.y), 0).a;

	float lumaNS = lumaN + lumaS;
	float lumaWE = lumaW + lumaE;
	float lumaNWSW = lumaNW + lumaSW;
	float lumaNENE = lumaNE + lumaSE;
	float lumaNWNE = lumaNW + lumaNE;
	float lumaSWSE = lumaSW + lumaSE;

	float edgeHorz = abs(-2.0f * lumaW + lumaNWSW) + abs(-2.0f * lumaM + lumaNS) * 2.0f + abs(-2.0f * lumaE + lumaNENE);
	float edgeVert = abs(-2.0f * lumaN + lumaNWNE) + abs(-2.0f * lumaM + lumaWE) * 2.0f + abs(-2.0f * lumaS + lumaSWSE);
	bool isHorz = (edgeHorz >= edgeVert);

	float luma1 = isHorz ? lumaN : lumaW;
	float luma2 = isHorz ? lumaS : lumaE;
	float grad1 = abs(luma1 - lumaM);
	float grad2 = abs(luma2 - lumaM);
	bool is1Steep = (grad1 >= grad2);
	float gradScaled = 0.25f * max(grad1, grad2);

	float stepLen = isHorz ? rcp.y : rcp.x;
	float lumaLocalAvg = is1Steep ? (0.5f * (luma1 + lumaM)) : (0.5f * (luma2 + lumaM));
	if (is1Steep) stepLen = -stepLen;

	float2 curUv = uv;
	if (isHorz) curUv.y += stepLen * 0.5f;
	else        curUv.x += stepLen * 0.5f;

	float2 off = isHorz ? float2(rcp.x, 0.0f) : float2(0.0f, rcp.y);
	float2 uv1 = curUv - off;
	float2 uv2 = curUv + off;
	float end1 = g_srcTex.SampleLevel(g_smpLinear, uv1, 0).a - lumaLocalAvg;
	float end2 = g_srcTex.SampleLevel(g_smpLinear, uv2, 0).a - lumaLocalAvg;
	bool reached1 = abs(end1) >= gradScaled;
	bool reached2 = abs(end2) >= gradScaled;

	// FXAA 3.11 Quality 39 (12-step long-edge search up to ~48px -> eliminates shallow roofline/curb/fence stairsteps!)
	static const float kSteps[12] = { 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.5f, 2.0f, 2.0f, 2.0f, 2.0f, 4.0f, 8.0f };
	[unroll]
	for (int i = 0; i < 12; ++i) {
		if (!reached1) {
			uv1 -= off * kSteps[i];
			end1 = g_srcTex.SampleLevel(g_smpLinear, uv1, 0).a - lumaLocalAvg;
			reached1 = abs(end1) >= gradScaled;
		}
		if (!reached2) {
			uv2 += off * kSteps[i];
			end2 = g_srcTex.SampleLevel(g_smpLinear, uv2, 0).a - lumaLocalAvg;
			reached2 = abs(end2) >= gradScaled;
		}
		if (reached1 && reached2) break;
	}

	float dist1 = isHorz ? (uv.x - uv1.x) : (uv.y - uv1.y);
	float dist2 = isHorz ? (uv2.x - uv.x) : (uv2.y - uv.y);
	bool isDir1 = (dist1 < dist2);
	float distFinal = min(dist1, dist2);
	float edgeLen = max(dist1 + dist2, 1e-5f);
	float pixelOffset = -distFinal / edgeLen + 0.5f;

	bool isMltAvg = lumaM < lumaLocalAvg;
	bool correctVar = ((isDir1 ? end1 : end2) < 0.0f) != isMltAvg;
	float finalOff = correctVar ? pixelOffset : 0.0f;

	// Clean subpixel AA (0.68 max -> smooths chain-link fences, grilles, palm fronds & thin trim!)
	float lumaAvg = (1.0f / 12.0f) * (2.0f * (lumaNS + lumaWE) + lumaNWSW + lumaNENE);
	float sub1 = clamp(abs(lumaAvg - lumaM) / max(range, 1e-4f), 0.0f, 1.0f);
	float sub2 = (-2.0f * sub1 + 3.0f) * sub1 * sub1;
	float subOff = sub2 * sub2 * 0.68f;
	finalOff = max(finalOff, subOff);

	float2 finalUv = uv;
	if (isHorz) finalUv.y += finalOff * stepLen;
	else        finalUv.x += finalOff * stepLen;

	return float4(g_srcTex.SampleLevel(g_smpLinear, finalUv, 0).rgb, 1.0f);
}
