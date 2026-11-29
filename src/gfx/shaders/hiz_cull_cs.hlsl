// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Conservative 128x72 Max-Z Depth Downsample Compute Shader (cs_5_0) for GPU->CPU Hi-Z Occlusion Culling.
// Every output texel stores the strict maximum raw NDC depth [0..1] across its entire source tile
// (treating 0.0 / cleared-empty samples as 1.0), so fences, foliage gaps, wires, and transparent
// surfaces can NEVER falsely occlude geometry behind them.

cbuffer HiZCullParams : register(b0)
{
	uint srcW;
	uint srcH;
	uint outW;
	uint outH;
};

Texture2D<float>   rawDepthTex : register(t0);
RWTexture2D<float> hizOut      : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 dtid : SV_DispatchThreadID)
{
	if (dtid.x >= outW || dtid.y >= outH)
		return;

	uint x0 = (dtid.x * srcW) / outW;
	uint y0 = (dtid.y * srcH) / outH;
	uint x1 = ((dtid.x + 1u) * srcW + outW - 1u) / outW;
	uint y1 = ((dtid.y + 1u) * srcH + outH - 1u) / outH;
	x1 = min(max(x1, x0 + 1u), srcW);
	y1 = min(max(y1, y0 + 1u), srcH);

	float maxZ = 0.0f;
	for (uint y = y0; y < y1; ++y) {
		for (uint x = x0; x < x1; ++x) {
			float z = rawDepthTex.Load(int3(x, y, 0));
			if (z <= 1e-6f) z = 1.0f;
			maxZ = max(maxZ, z);
		}
	}
	hizOut[dtid.xy] = maxZ;
}
