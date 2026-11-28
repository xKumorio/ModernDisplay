// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Single-Pass 5-Mip Prefiltered Linear Depth Pyramid Compute Shader (cs_5_0)
// Builds mips 0..4 in ONE Dispatch((W+15)/16, (H+15)/16, 1) via LDS (groupshared) memory,
// matching XeGTAO's exact depth linearization and 2x2 plane-aware depth filter with zero RTV switches.

cbuffer DepthPyrCSParams : register(b0)
{
	uint  srcW;
	uint  srcH;
	float nearZ;
	float farZ;
};

Texture2D<float>   rawDepthTex : register(t0);
RWTexture2D<float> mip0Out     : register(u0);
RWTexture2D<float> mip1Out     : register(u1);
RWTexture2D<float> mip2Out     : register(u2);
RWTexture2D<float> mip3Out     : register(u3);
RWTexture2D<float> mip4Out     : register(u4);

groupshared float gs_m0[16][16];
groupshared float gs_m1[8][8];
groupshared float gs_m2[4][4];
groupshared float gs_m3[2][2];

float LinearizeDepth(float z)
{
	if (z >= 0.9998f || z <= 0.0001f)
		return 1000000.0f;
	return (nearZ * farZ) / max(farZ - z * (farZ - nearZ), 0.0001f);
}

float FilterDepth2x2(float d0, float d1, float d2, float d3)
{
	float v0 = (d0 < 5000.0f) ? d0 : -1.0f;
	float v1 = (d1 < 5000.0f) ? d1 : -1.0f;
	float v2 = (d2 < 5000.0f) ? d2 : -1.0f;
	float v3 = (d3 < 5000.0f) ? d3 : -1.0f;
	float maxZ = max(max(v0, v1), max(v2, v3));
	if (maxZ < 0.0f)
		return 1000000.0f;
	float invRange = rcp(max(maxZ * 0.08f, 0.35f));
	float w0 = (v0 > 0.0f) ? saturate(1.0f - (maxZ - v0) * invRange) : 0.0f;
	float w1 = (v1 > 0.0f) ? saturate(1.0f - (maxZ - v1) * invRange) : 0.0f;
	float w2 = (v2 > 0.0f) ? saturate(1.0f - (maxZ - v2) * invRange) : 0.0f;
	float w3 = (v3 > 0.0f) ? saturate(1.0f - (maxZ - v3) * invRange) : 0.0f;
	w0 = max(w0 * w0, (v0 == maxZ) ? 1e-4f : 0.0f);
	w1 = max(w1 * w1, (v1 == maxZ) ? 1e-4f : 0.0f);
	w2 = max(w2 * w2, (v2 == maxZ) ? 1e-4f : 0.0f);
	w3 = max(w3 * w3, (v3 == maxZ) ? 1e-4f : 0.0f);
	float sumW = max(w0 + w1 + w2 + w3, 1e-5f);
	return (d0 * w0 + d1 * w1 + d2 * w2 + d3 * w3) / sumW;
}

[numthreads(16, 16, 1)]
void main(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID)
{
	// Mip 0: 16x16 linearize
	const uint2 p0 = gid.xy * 16u + gtid.xy;
	const uint2 r0 = min(p0, uint2(srcW - 1u, srcH - 1u));
	const float d0 = LinearizeDepth(rawDepthTex.Load(int3(r0, 0)));
	gs_m0[gtid.y][gtid.x] = d0;
	if (p0.x < srcW && p0.y < srcH)
		mip0Out[p0] = d0;

	GroupMemoryBarrierWithGroupSync();

	// Mip 1: 8x8
	if (gtid.x < 8u && gtid.y < 8u) {
		const uint tx = gtid.x * 2u;
		const uint ty = gtid.y * 2u;
		const float d1 = FilterDepth2x2(gs_m0[ty][tx], gs_m0[ty][tx + 1u],
		                                gs_m0[ty + 1u][tx], gs_m0[ty + 1u][tx + 1u]);
		gs_m1[gtid.y][gtid.x] = d1;
		const uint2 p1 = gid.xy * 8u + gtid.xy;
		if (p1.x < max(1u, srcW >> 1) && p1.y < max(1u, srcH >> 1))
			mip1Out[p1] = d1;
	}

	GroupMemoryBarrierWithGroupSync();

	// Mip 2: 4x4
	if (gtid.x < 4u && gtid.y < 4u) {
		const uint tx = gtid.x * 2u;
		const uint ty = gtid.y * 2u;
		const float d2 = FilterDepth2x2(gs_m1[ty][tx], gs_m1[ty][tx + 1u],
		                                gs_m1[ty + 1u][tx], gs_m1[ty + 1u][tx + 1u]);
		gs_m2[gtid.y][gtid.x] = d2;
		const uint2 p2 = gid.xy * 4u + gtid.xy;
		if (p2.x < max(1u, srcW >> 2) && p2.y < max(1u, srcH >> 2))
			mip2Out[p2] = d2;
	}

	GroupMemoryBarrierWithGroupSync();

	// Mip 3: 2x2
	if (gtid.x < 2u && gtid.y < 2u) {
		const uint tx = gtid.x * 2u;
		const uint ty = gtid.y * 2u;
		const float d3 = FilterDepth2x2(gs_m2[ty][tx], gs_m2[ty][tx + 1u],
		                                gs_m2[ty + 1u][tx], gs_m2[ty + 1u][tx + 1u]);
		gs_m3[gtid.y][gtid.x] = d3;
		const uint2 p3 = gid.xy * 2u + gtid.xy;
		if (p3.x < max(1u, srcW >> 3) && p3.y < max(1u, srcH >> 3))
			mip3Out[p3] = d3;
	}

	GroupMemoryBarrierWithGroupSync();

	// Mip 4: 1x1
	if (gtid.x == 0u && gtid.y == 0u) {
		const uint2 p4 = gid.xy;
		if (p4.x < max(1u, srcW >> 4) && p4.y < max(1u, srcH >> 4))
			mip4Out[p4] = FilterDepth2x2(gs_m3[0][0], gs_m3[0][1], gs_m3[1][0], gs_m3[1][1]);
	}
}
