Texture2D<float4> gameColor : register(t0);
Texture2D<float4> worldColor : register(t1);
Texture2D<float> worldWeight : register(t2);
SamplerState outputSampler : register(s0);
cbuffer HudFrame : register(b0)
{
	float2 invSourceSize : packoffset(c0.x);
	float4 radarBounds : packoffset(c9);
};

float MaxChannel(float3 value)
{
	return max(value.r, max(value.g, value.b));
}

float RadarCorner(float2 uv, float3 center, out float2 otherSide)
{
	otherSide = 0.0f;
	if (any(uv < radarBounds.xy) || any(uv >= radarBounds.zw)) return 0.0f;

	const float2 dx = float2(invSourceSize.x, 0.0f);
	const float2 dy = float2(0.0f, invSourceSize.y);
	const float3 west = gameColor.SampleLevel(outputSampler, uv - dx, 0).rgb;
	const float3 east = gameColor.SampleLevel(outputSampler, uv + dx, 0).rgb;
	const float3 north = gameColor.SampleLevel(outputSampler, uv - dy, 0).rgb;
	const float3 south = gameColor.SampleLevel(outputSampler, uv + dy, 0).rgb;
	const float dw = MaxChannel(abs(west - center));
	const float de = MaxChannel(abs(east - center));
	const float dn = MaxChannel(abs(north - center));
	const float ds = MaxChannel(abs(south - center));
	const float contrast = min(max(dw, de), max(dn, ds));
	if (contrast < 0.055f) return 0.0f;

	const float3 acrossX = dw > de ? west : east;
	const float3 acrossY = dn > ds ? north : south;
	const float mismatch = MaxChannel(abs(acrossX - acrossY));
	if (mismatch > contrast * 0.58f) return 0.0f;
	// Two similar neighbors identify the other side of a stair step, including hue-only borders.
	otherSide = float2(dw > de ? -dx.x : dx.x, dn > ds ? -dy.y : dy.y);
	return 0.36f - 0.12f * saturate(mismatch / contrast);
}

float4 ps_main(float4 position : SV_POSITION, float2 uv : TEXCOORD0) : SV_Target
{
	uint width, height;
	gameColor.GetDimensions(width, height);
	const uint2 pixel = min(uint2(saturate(uv) * float2(width, height)), uint2(width - 1, height - 1));
	const float3 game = gameColor.Load(int3(pixel, 0)).rgb;
	const float3 world = worldColor.Load(int3(pixel, 0)).rgb;
	if (all(game == world)) discard;
	float4 color = gameColor.SampleLevel(outputSampler, uv, 0);
	float2 otherSide;
	const float coverage = RadarCorner(uv, color.rgb, otherSide);
	if (coverage > 0) {
		const float4 x = gameColor.SampleLevel(outputSampler, uv + float2(otherSide.x, 0), 0);
		const float4 y = gameColor.SampleLevel(outputSampler, uv + float2(0, otherSide.y), 0);
		color = lerp(color, (x + y) * 0.5f, coverage);
	}
	return color;
}

float4 HudContribution(float2 uv)
{
	const float3 game = gameColor.SampleLevel(outputSampler, uv, 0).rgb;
	const float3 world = worldColor.SampleLevel(outputSampler, uv, 0).rgb;
	const float weight = worldWeight.SampleLevel(outputSampler, uv, 0);
	return float4(max(0.0f, game - world * weight), weight);
}

float4 ps_coverage(float4 position : SV_POSITION, float2 uv : TEXCOORD0) : SV_Target
{
	const float3 game = gameColor.SampleLevel(outputSampler, uv, 0).rgb;
	const float3 world = worldColor.SampleLevel(outputSampler, uv, 0).rgb;
	const float weight = worldWeight.SampleLevel(outputSampler, uv, 0);
	if (weight == 1.0f && all(game == world)) discard;
	// The output merger applies the same background weight to the processed world.
	float4 hud = float4(max(0.0f, game - world * weight), weight);
	float2 otherSide;
	const float coverage = RadarCorner(uv, game, otherSide);
	if (coverage > 0) {
		const float4 x = HudContribution(uv + float2(otherSide.x, 0));
		const float4 y = HudContribution(uv + float2(0, otherSide.y));
		hud = lerp(hud, (x + y) * 0.5f, coverage);
	}
	return hud;
}
