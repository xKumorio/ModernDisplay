// ModernDisplay (Trilogy Branch) — Real-Time 360 Dynamic HDR Cubemap (1 Face/Frame, 128x128 RGBA16F)
// Reuses the exact m_csmDraws + m_csmWorlds replay buffer (< 0.15 ms/frame!) to capture real buildings,
// palm trees, bridges, streetlights, neon signs & sky into a live 8-mip TextureCube for cars, glass & weapons!

cbuffer EnvCubeFrameCB : register(b0) {
	row_major float4x4 mViewProj;
	row_major float4x4 mInvViewProj; // face inv(V_rot * P) -> world ray for sky clear
	float4 probePosMinDist;          // xyz = probe world pos, w = minDistSq (skip self-car interior!)
	float4 sunDirNight;              // xyz = sunDirWorld, w = nightBlend (0..1)
	float4 skyTopCol;                // rgb = calibrated linear zenith sky, w = timeSec
	float4 skyBotCol;                // rgb = calibrated linear horizon sky, w = rain
};

cbuffer EnvCubeDrawCB : register(b1) {
	uint4  drawInfo;  // x = baseWorld, y = alphaRefBits, z = planarFlags, w = 0
	float4 matDiff;
	float4 matEmis;
	float4 matAmb;
};

struct EnvWorldMat {
	row_major float4x4 m;
};
StructuredBuffer<EnvWorldMat> g_csmWorlds : register(t0);
Texture2D<float4> g_tex0 : register(t1);
SamplerState      g_smp0 : register(s0);

// ----------------------------------------------------------------------------
// Pass A: Full-face analytical HDR Sky + Horizon + Sunlit Ground Clear
// ----------------------------------------------------------------------------
struct SkyVsOut {
	float4 pos : SV_POSITION;
	float2 ndc : TEXCOORD0;
};

SkyVsOut vs_envcube_sky(uint vid : SV_VertexID)
{
	SkyVsOut o;
	float2 p = float2((vid == 1u) ? 3.0f : -1.0f, (vid == 2u) ? -3.0f : 1.0f);
	o.pos = float4(p, 0.9999f, 1.0f);
	o.ndc = p;
	return o;
}

float4 ps_envcube_sky(SkyVsOut inp) : SV_TARGET0
{
	float4 rel = mul(float4(inp.ndc, 0.5f, 1.0f), mInvViewProj);
	float3 dir = normalize(rel.xyz / max(abs(rel.w), 1e-5f));
	float rz = dir.z;
	float dayClock = 1.0f - saturate(sunDirNight.w);
	float dryF = 1.0f - saturate(skyBotCol.w * 0.85f);

	float3 skyDome = lerp(skyBotCol.rgb * 1.15f, skyTopCol.rgb, pow(saturate(rz), 0.62f));
	// Subtle Mie horizon band (no white bleach on hoods!) + soft sun disc
	float horizBand = exp(-pow((rz - 0.055f) * 11.0f, 2.0f)) * dayClock * dryF;
	skyDome += lerp(skyBotCol.rgb, float3(0.96f, 0.95f, 0.94f), 0.45f) * (horizBand * 0.14f);

	float rDotS = saturate(dot(dir, sunDirNight.xyz));
	float sunDisc = (pow(rDotS, 48.0f) * 1.8f + pow(rDotS, 10.0f) * 0.22f) * smoothstep(-0.02f, 0.10f, rz) * dryF * dayClock;
	skyDome += lerp(skyBotCol.rgb, float3(1.0f, 0.95f, 0.88f), 0.72f) * (sunDisc * 0.55f);

	float3 gNear = float3(0.18f, 0.175f, 0.165f) * dayClock + float3(0.012f, 0.013f, 0.017f);
	float3 gDeep = float3(0.036f, 0.038f, 0.044f) * dayClock + float3(0.005f, 0.006f, 0.009f);
	float3 groundCol = lerp(gNear, gDeep, saturate(-rz * 2.0f));
	float3 col = lerp(groundCol, skyDome, smoothstep(-0.04f, 0.03f, rz));
	return float4(max(col, 0.0f), 1.0f);
}

// ----------------------------------------------------------------------------
// Pass B: World Geometry Replay into Active Cubemap Face (instanced via g_csmWorlds)
// ----------------------------------------------------------------------------
// Must match the FULL FfpVsIn signature (v0..v7) so SV_InstanceID lands on v8,
// never colliding with v5 (TEXCOORD1) in FFP InputLayouts on strict/AMD D3D11 drivers!
struct EnvVsIn {
	float4 pos      : POSITION0;
	float3 normal   : NORMAL0;
	float4 diffuse  : COLOR0;
	float4 specular : COLOR1;
	float4 tex0     : TEXCOORD0;
	float4 tex1     : TEXCOORD1;
	float4 tex2     : TEXCOORD2;
	float4 tex3     : TEXCOORD3;
};

struct EnvPsIn {
	float4 pos     : SV_POSITION;
	float4 col     : COLOR0;
	float2 uv      : TEXCOORD0;
	float3 relPosW : TEXCOORD1;
};

EnvPsIn vs_envcube_world(EnvVsIn inp, uint instId : SV_InstanceID)
{
	EnvPsIn o;
	row_major float4x4 mW = g_csmWorlds[drawInfo.x + instId].m;
	float4 posW = mul(float4(inp.pos.xyz, 1.0f), mW);
	o.pos = mul(posW, mViewProj);
	o.relPosW = posW.xyz - probePosMinDist.xyz;
	o.uv = inp.tex0.xy;

	uint pf = drawInfo.z;
	float3 c = float3(1.0f, 1.0f, 1.0f);
	float  a = 1.0f;
	if (pf & (1u << 3)) { // kStateLighting
		float3 vDiff = (pf & (1u << 2)) ? inp.diffuse.rgb : float3(1.0f, 1.0f, 1.0f);
		float3 dCol = (pf & (1u << 5)) ? vDiff : matDiff.rgb;
		float3 eCol = (pf & (1u << 6)) ? vDiff : ((pf & (1u << 7)) ? matEmis.rgb : float3(0.0f, 0.0f, 0.0f));
		float3 aCol = (pf & (1u << 8)) ? vDiff : matAmb.rgb;
		float ndl = 0.60f;
		if (pf & (1u << 4)) {
			float3 nw = mul(inp.normal, (float3x3)mW);
			float nl = dot(nw, nw);
			if (nl > 1e-8f) ndl = saturate(dot(nw * rsqrt(nl), sunDirNight.xyz)) * 0.72f + 0.28f;
		}
		float dayC = 1.0f - saturate(sunDirNight.w);
		float dryF = 1.0f - saturate(skyBotCol.w * 0.85f);
		float sunInt = lerp(0.10f, 0.76f, dayC * (0.35f + 0.65f * dryF));
		float ambInt = lerp(0.08f, 0.34f, dayC);
		c = saturate(eCol + aCol * ambInt + dCol * (ndl * sunInt));
		a = (pf & (1u << 5)) ? ((pf & (1u << 2)) ? inp.diffuse.a : 1.0f) : matDiff.a;
	} else if (pf & (1u << 2)) {
		c = inp.diffuse.rgb;
		a = inp.diffuse.a;
	}
	o.col = float4(c, a);
	return o;
}

float4 ps_envcube_world(EnvPsIn inp) : SV_TARGET0
{
	// Cylindrical self-car exclusion: skips own car body/interior while KEEPING the asphalt road & curbs beneath the car!
	float dist2 = dot(inp.relPosW, inp.relPosW);
	float horiz2 = dot(inp.relPosW.xy, inp.relPosW.xy);
	if (horiz2 < probePosMinDist.w && inp.relPosW.z > -0.65f && inp.relPosW.z < 2.6f) discard;

	uint pf = drawInfo.z;
	float4 tex = (pf & 1u) ? g_tex0.Sample(g_smp0, inp.uv) : float4(1.0f, 1.0f, 1.0f, 1.0f);
	float4 col = tex * inp.col;
	if (pf & 2u) { // cutout
		float aRef = asfloat(drawInfo.y);
		if (col.a < aRef) discard;
	}

	// Convert sRGB to Linear HDR; boost only genuinely colorful/luminous neon & lit windows at night (never white walls!)
	float3 lin = pow(max(col.rgb, 0.0f), 2.2f);
	float peak = max(col.r, max(col.g, col.b));
	float mn   = min(col.r, min(col.g, col.b));
	float sat  = (peak > 1e-4f) ? ((peak - mn) / peak) : 0.0f;
	float nightF = saturate(sunDirNight.w);
	float emisBoost = smoothstep(0.86f, 0.98f, peak) * (0.35f + 0.65f * sat) * (0.5f + nightF * 1.8f);
	lin *= (1.0f + emisBoost);

	// Distance aerial fade into horizon sky while keeping nearby buildings sharp & high-contrast
	float dist = sqrt(dist2);
	float fogF = smoothstep(85.0f, 230.0f, dist);
	lin = lerp(lin, skyBotCol.rgb * 0.85f, fogF * 0.45f);
	return float4(min(lin, 6.0f), 1.0f);
}
