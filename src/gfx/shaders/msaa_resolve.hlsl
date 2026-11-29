// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Hardware MSAA -> 1x Depth + Material/Normal G-Buffer resolve pass.
// Uses lower-median coverage selection (2nd closest of 4x, 4th closest of 8x, closest of 2x) so
// solid geometry edges stay crisp while single 1/4-covered alpha-to-coverage fence/foliage subsamples
// never hijack pixel depth and cause XeGTAO/WorldLighting/TAA depth-flipping flicker.

Texture2DMS<float>  tMsaaDepth   : register(t0);
Texture2DMS<float4> tMsaaMatMask : register(t1);

cbuffer MsaaResolveCB : register(b0) {
	uint sampleCount;
	uint hasMatMask;
	uint pad0;
	uint pad1;
};

struct ResolveOut {
	float4 matMask : SV_Target0;
	float  depth   : SV_Depth;
};

ResolveOut ps_msaa_resolve(float4 pos : SV_Position)
{
	int2 px = int2(pos.xy);
	float depths[8];
	int   idxs[8];

	uint n = min(sampleCount, 8u);
	[unroll(8)]
	for (uint s = 0u; s < 8u; ++s) {
		depths[s] = (s < n) ? tMsaaDepth.Load(px, (int)s) : 2.0f;
		idxs[s]   = (int)s;
	}

	// Select target rank: 0 for 2x, 1 for 4x (>=50% coverage), 3 for 8x (>=50% coverage)
	uint targetRank = (n >= 8u) ? 3u : ((n >= 4u) ? 1u : 0u);

	// Partial selection sort up to targetRank (at most 4 iterations, tiny fixed register footprint)
	[unroll(4)]
	for (uint k = 0u; k < 4u; ++k) {
		if (k > targetRank) break;
		uint best = k;
		[unroll(8)]
		for (uint j = k + 1u; j < 8u; ++j) {
			if (j < n && depths[j] < depths[best]) {
				best = j;
			}
		}
		float td = depths[k]; depths[k] = depths[best]; depths[best] = td;
		int   ti = idxs[k];   idxs[k]   = idxs[best];   idxs[best]   = ti;
	}

	float chosenD = depths[targetRank];
	int   chosenS = idxs[targetRank];

	ResolveOut o;
	o.depth = chosenD;
	o.matMask = (hasMatMask != 0u) ? tMsaaMatMask.Load(px, chosenS) : float4(0.5f, 0.5f, 0.5f, 0.0f);
	return o;
}
