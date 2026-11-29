cbuffer SsrParams : register(b0)
{
    row_major float4x4 invViewProj;
    row_major float4x4 viewProj;
    float3 cameraPosition;
    float nearZ;
    float2 invSize;
    float farZ;
    float wetness;
    float3 skyTop;
    uint quality;
    float3 skyBottom;
    float timeSeconds;
    float2 roadGridOrigin;
    float roadGridSpacing;
    float unknownMaterialOffset;
    float4 actorCrop;
    float4 actorGround;
    float4 planarParams; // x = planarGroundZ, y = hasPlanar, z = hasEnvProbe, w = hasSkyLayers
    float4 skyEnvParams; // x = cloudTurn, y = stormAmt, z = daylight, w = clockHours
    float4 sunDirSky;    // xyz = sunDirWorld, w = skyCloudStr
};

Texture2D<float4> worldColor : register(t0);
Texture2D<float> linearDepth : register(t1);
Texture2D<float> sceneDepth : register(t2);
Texture2D<float> roadHeights : register(t3);
Texture2D<float4> classicReflection : register(t4);
Texture2D<float4> actorReflection : register(t5);
Texture2D<float4> planarReflection : register(t6);
Texture2D<float4> envProbe : register(t7);
Texture2DArray<float2> skyLayers : register(t8);
SamplerState pointSampler : register(s0);
SamplerState linearSampler : register(s1);
SamplerState wrapUClampVSampler : register(s2);

static const float kPuddlePi = 3.14159265359;

float3 SampleReflectedSky(float3 ray)
{
    float elev = saturate(ray.z);
    float3 baseSky = lerp(skyBottom, skyTop, saturate(elev * 1.45));
    baseSky = max(baseSky, float3(0.018, 0.024, 0.038)) * lerp(1.04, 0.90, elev);
    if (planarParams.w < 0.5 || sunDirSky.w < 0.02)
        return baseSky;

    float daylight = skyEnvParams.z;
    float clockH   = skyEnvParams.w;
    float dusk = max(1.0 - smoothstep(0.2, 1.8, abs(clockH - 6.5)),
                     1.0 - smoothstep(0.2, 1.8, abs(clockH - 19.3)));
    float3 sun = normalize(sunDirSky.xyz + float3(0.0, 0.0, 1e-5));
    float towardsSun = saturate(dot(ray, sun));
    float horizon = exp2(-4.8 * elev);
    float storm = skyEnvParams.y;

    float u = frac(atan2(ray.y, ray.x + 1e-8) / (2.0 * kPuddlePi) + 0.75 + skyEnvParams.x);
    float v = acos(elev) * (2.0 / kPuddlePi);
    float2 clouds = skyLayers.SampleLevel(wrapUClampVSampler, float3(u, v, 0), 1.5);

    float3 zenith = lerp(float3(0.060, 0.082, 0.130), float3(0.19, 0.43, 0.69), daylight);
    float3 rim    = lerp(float3(0.115, 0.135, 0.180), float3(0.73, 0.82, 0.88), daylight);
    zenith = lerp(zenith, float3(0.19, 0.25, 0.43), dusk * 0.74);
    rim    = lerp(rim, lerp(float3(0.76, 0.56, 0.56), float3(0.98, 0.66, 0.40), towardsSun), dusk * 0.92);
    float3 clear = lerp(zenith, rim, horizon);
    clear += float3(0.15, 0.115, 0.075) * pow(towardsSun, 16.0) * daylight;

    float3 shade = lerp(float3(0.075, 0.095, 0.135), float3(0.55, 0.62, 0.72), daylight);
    float3 light = lerp(float3(0.185, 0.215, 0.275), float3(0.99, 0.985, 0.96), daylight);
    shade = lerp(shade, float3(0.42, 0.39, 0.51), dusk * 0.83);
    light = lerp(light, float3(1.0, 0.72, 0.53), dusk * 0.91);
    float3 bank = lerp(shade, light, clouds.y);
    float3 skyCol = lerp(clear, bank, clouds.x);

    if (storm > 0.002) {
        float density = skyLayers.SampleLevel(wrapUClampVSampler, float3(frac(u + 0.31), v, 1), 1.5).r;
        float3 overcast = lerp(float3(0.22, 0.27, 0.34), float3(0.74, 0.78, 0.80), density);
        overcast = lerp(overcast, float3(0.50, 0.55, 0.60), horizon * 0.45);
        overcast *= lerp(0.24, 1.0, daylight);
        skyCol = lerp(skyCol, overcast, smoothstep(0.07, 0.96, storm));
    }
    return lerp(baseSky, saturate(skyCol), saturate(sunDirSky.w));
}

float4 SampleEnvProbe(float3 ray)
{
    if (planarParams.z < 0.5) return 0;
    float u = atan2(ray.y, ray.x) * (1.0 / (2.0 * kPuddlePi)) + 0.5;
    float elev = asin(clamp(ray.z, -1.0, 1.0));
    float v = saturate((elev + 0.04) / 1.58);
    float2 uv0 = float2(u, v);
    float4 e0 = envProbe.SampleLevel(wrapUClampVSampler, uv0, 0);
    float4 e1 = envProbe.SampleLevel(wrapUClampVSampler, uv0 + float2( 0.0028,  0.0040), 0);
    float4 e2 = envProbe.SampleLevel(wrapUClampVSampler, uv0 + float2(-0.0028, -0.0040), 0);
    float4 sum = e0 * 0.54 + (e1 + e2) * 0.23;
    if (sum.a <= 0.01) return 0;
    return float4(sum.rgb * rcp(max(sum.a, 0.01)), saturate(sum.a));
}

float Linearize(float depth)
{
    return nearZ * farZ / max(farZ - depth * (farZ - nearZ), 1e-4);
}

float3 WorldPosition(float2 uv, float depth)
{
    float2 ndc = uv * float2(2, -2) + float2(-1, 1);
    float4 world = mul(float4(ndc, depth, 1), invViewProj);
    return world.xyz * rcp(max(world.w, 1e-6));
}

float2 Hash(float2 cell)
{
    float3 p = frac(cell.xyx * float3(0.1031, 0.1030, 0.0973));
    p += dot(p, p.yzx + 33.33);
    return frac((p.xx + p.yz) * p.zy);
}

// Vectorized 4-corner hash: exact same math as Hash().x for all 4 corners of a grid cell in parallel.
float4 Hash4X(float4 cx, float4 cy)
{
    float4 px = frac(cx * 0.1031);
    float4 py = frac(cy * 0.1030);
    float4 pz = frac(cx * 0.0973);
    float4 d = px * (py + 33.33) + py * (pz + 33.33) + pz * (px + 33.33);
    px += d; py += d; pz += d;
    return frac((px + py) * pz);
}

float BasinNoise(float2 p)
{
    float2 cell = floor(p);
    float2 f = frac(p);
    f *= f * (3.0 - 2.0 * f);
    float4 cx = cell.x + float4(0.0, 1.0, 0.0, 1.0);
    float4 cy = cell.y + float4(0.0, 0.0, 1.0, 1.0);
    float4 h = Hash4X(cx, cy);
    return lerp(lerp(h.x, h.y, f.x), lerp(h.z, h.w, f.x), f.y);
}

float BasinDepth(float2 xy)
{
    float2 p = float2(dot(xy, float2(0.22, 0.11)), dot(xy, float2(-0.16, 0.32)));
    float basin = 0.72 * BasinNoise(p) + 0.22 * BasinNoise(p * 2.67 + 13.7)
                + 0.06 * BasinNoise(xy * 2.35);
    return lerp(0.27, 0.49, wetness) - basin;
}

float3 Ripple(float2 worldXY)
{
    const float spacing = 0.46;
    const float invSpacing = 1.0 / 0.46;
    float2 grid = worldXY * invSpacing;
    float2 cell = floor(grid);
    float2 fg = frac(grid);
    float2 random = Hash(cell);
    float cycle = timeSeconds * (0.76 + random.y * 0.45) + random.x;
    float phase = frac(cycle);
    float2 center = Hash(cell + frac(floor(cycle) * 0.618034) * 27.1);
    float2 offset = (fg - (0.24 + 0.52 * center)) * spacing;
    float radius = length(offset);
    float wave = radius - phase * lerp(0.115, 0.22, center.y);
    float lifetime = smoothstep(0.04, 0.18, phase) * (1.0 - smoothstep(0.62, 1.0, phase));
    float envelope = saturate(1.0 - abs(wave) * 26.0) * lifetime * smoothstep(0.06, 0.68, center.x);
    float cellFade = saturate((0.5 - max(abs(fg.x - 0.5), abs(fg.y - 0.5))) * 10.0);
    float2 slope = offset * rcp(max(radius, 0.012)) * sin(wave * 148.0) * envelope * cellFade;
    float crest = dot(slope, float2(-0.48, 0.88));
    return float3(slope, crest);
}

// Returns road coverage and lazily samples asphalt color only when inside the valid road grid.
float RoadCoverage(float3 world, float2 uv, out float3 asphalt)
{
    asphalt = 0;
    float2 cell = world.xy * rcp(roadGridSpacing) - roadGridOrigin;
    if (any(cell < 0) || any(cell >= 47.0)) return 0;
    int2 first = int2(floor(cell));
    float2 blend = frac(cell);
    float4 heights = float4(roadHeights.Load(int3(first, 0)),
                            roadHeights.Load(int3(first + int2(1, 0), 0)),
                            roadHeights.Load(int3(first + int2(0, 1), 0)),
                            roadHeights.Load(int3(first + int2(1, 1), 0)));
    float4 unknown = step(unknownMaterialOffset * 0.5, heights);
    heights -= unknown * unknownMaterialOffset;
    float highest = max(max(heights.x, heights.y), max(heights.z, heights.w));
    float ground = 1.0 - smoothstep(0.055, 0.13, world.z - highest);
    if (ground < 0.02) return 0;

    float4 weights = float4((1.0 - blend.x) * (1.0 - blend.y), blend.x * (1.0 - blend.y),
                            (1.0 - blend.x) * blend.y, blend.x * blend.y);
    float4 nearSurface = 1.0 - smoothstep(0.12, 0.34, abs(heights - world.z));
    if (dot(nearSurface, weights) <= 0.25) return 0;

    asphalt = worldColor.SampleLevel(linearSampler, uv, 0).rgb;
    if (any(unknown > 0.5)) {
        float grass = smoothstep(0.012, 0.085, asphalt.g - max(asphalt.r, asphalt.b));
        nearSurface *= (1.0 - unknown * grass);
    }
    return ground * smoothstep(0.25, 0.75, dot(nearSurface, weights));
}

float2 ScreenUV(float4 clip)
{
    return clip.xy * rcp(clip.w) * float2(0.5, -0.5) + 0.5;
}

float2 MirroredActorUV(float3 pos)
{
    pos.z = 2 * actorGround.w - pos.z;
    float4 clip = mul(float4(pos, 1), viewProj);
    if (clip.w <= nearZ) return -1;
    return (ScreenUV(clip) - actorCrop.xy) / actorCrop.zw;
}

float4 PlayerSample(float3 surface, float3 ray)
{
    if (actorCrop.z <= 0 || abs(surface.z - actorGround.w) > 0.45) return 0;
    float t = dot(actorGround.xyz - surface, ray);
    if (t <= 0) return 0;
    float3 probe = surface + t * ray;
    float3 d = probe - actorGround.xyz;
    if (dot(d, d) > 4.84) return 0; // 2.2^2
    float2 uv = MirroredActorUV(probe);
    if (any(uv <= 0) || any(uv >= 1)) return 0;
    return actorReflection.SampleLevel(linearSampler, uv, 0);
}

float4 TraceReflection(float3 surface, float3 floorNormal, float3 direction)
{
    float3 origin = surface + 0.0025 * floorNormal;
    float4 start = mul(float4(origin, 1), viewProj);
    float4 along = mul(float4(direction, 0), viewProj);

    // Precompute projective UV numerator so each step needs only 1 rcp + 2 MADs instead of 4D clip + ScreenUV.
    float2 startUVw = start.xy * float2(0.5, -0.5) + 0.5 * start.w;
    float2 alongUVw = along.xy * float2(0.5, -0.5) + 0.5 * along.w;
    float2 prevUV = startUVw * rcp(max(start.w, 1e-5));

    uint width, height;
    sceneDepth.GetDimensions(width, height);
    float2 extent = float2(width, height);
    float2 invExtent = rcp(extent);

    float lastT = 0;
    float lastDelta = -0.0025;
    uint steps = (quality & 0xff) >= 2 ? 32 : 22;
    float invSteps = rcp(steps - 0.6);

    [loop]
    for (uint step = 1; step <= steps; ++step) {
        // Start within a shoe tread of the receiver. The first few samples
        // must cover the contact before the ray advances to a distant facade.
        float t = (step - 0.6) * invSteps;
        float dist = 0.005 + t * t * (4.5 + t * (54.0 + t * 58.0));
        float w = start.w + along.w * dist;
        if (w <= nearZ) break;
        float2 uv = (startUVw + alongUVw * dist) * rcp(w);

        bool outOfBounds = any(uv <= 0.001) || any(uv >= 0.999);
        if (outOfBounds) {
            float2 dUV = uv - prevUV;
            float f = 1.0;
            if (uv.x < 0.002 && dUV.x < -1e-6) f = min(f, (0.002 - prevUV.x) / dUV.x);
            if (uv.x > 0.998 && dUV.x >  1e-6) f = min(f, (0.998 - prevUV.x) / dUV.x);
            if (uv.y < 0.002 && dUV.y < -1e-6) f = min(f, (0.002 - prevUV.y) / dUV.y);
            if (uv.y > 0.998 && dUV.y >  1e-6) f = min(f, (0.998 - prevUV.y) / dUV.y);
            f = saturate(f);
            uv = clamp(prevUV + dUV * f, 0.003, 0.997);
            dist = lerp(lastT, dist, f);
            w = start.w + along.w * dist;
            if (w <= nearZ) break;
        }

        // Use coarser depth mips at range for better L1 texture cache locality; keep mip 0 for close contact & refinement.
        float sampleMip = dist > 22.0 ? 2.0 : (dist > 5.0 ? 1.0 : 0.0);
        float delta = w - linearDepth.SampleLevel(pointSampler, uv, sampleMip);
        if (dist < 1.0 && delta >= 0) {
            float2 center = (floor(uv * extent) + 0.5) * invExtent;
            float3 sampleWorld = WorldPosition(center, sceneDepth.SampleLevel(pointSampler, center, 0));
            // A nearest-depth tap can still belong to the receiver's texel.
            // Keep searching instead of accepting the pavement as a shoe.
            if (dot(sampleWorld - surface, floorNormal) <= 0.002) delta = -0.0025;
        }
        if (lastDelta < 0 && delta >= 0) {
            float front = lastT, back = dist;
            float frontDelta = lastDelta, backDelta = delta;
            // On a facade the signed depth gap is nearly linear in ray distance.
            float hitT = lerp(front, back, -frontDelta * rcp(max(backDelta - frontDelta, 1e-5)));
            float hitW = start.w + along.w * hitT;
            float2 hitUV = (startUVw + alongUVw * hitT) * rcp(hitW);
            float gap = hitW - linearDepth.SampleLevel(pointSampler, hitUV, 0);
            if (abs(gap) > 0.025) {
                if (gap >= 0) { back = hitT; backDelta = gap; }
                else { front = hitT; frontDelta = gap; }
                [unroll]
                for (int refine = 0; refine < 3; ++refine) {
                    float mid = (front + back) * 0.5;
                    float midW = start.w + along.w * mid;
                    float2 midUV = (startUVw + alongUVw * mid) * rcp(midW);
                    float midGap = midW - linearDepth.SampleLevel(pointSampler, midUV, 0);
                    if (midGap >= 0) { back = mid; backDelta = midGap; }
                    else { front = mid; frontDelta = midGap; }
                }
                hitT = lerp(front, back, -frontDelta * rcp(max(backDelta - frontDelta, 1e-5)));
                hitW = start.w + along.w * hitT;
                hitUV = (startUVw + alongUVw * hitT) * rcp(hitW);
                gap = hitW - linearDepth.SampleLevel(pointSampler, hitUV, 0);
            }
            // At a silhouette the secant may land on background. Use the
            // foreground endpoint only within a nearby object's thickness.
            float closeObject = (1.0 - smoothstep(3.0, 8.0, hitT)) * (1.0 - smoothstep(8.0, 14.0, hitW));
            float thickness = 0.08 + min(hitW * 0.009, 0.24) + 0.30 * closeObject;
            if (gap < -0.004 && backDelta < thickness * 1.6 && closeObject > 0.01) {
                hitT = back;
                hitW = start.w + along.w * hitT;
                hitUV = (startUVw + alongUVw * hitT) * rcp(hitW);
                gap = backDelta;
            }
            float error = abs(gap);
            float confidence = 1.0 - smoothstep(thickness, 2.0 * thickness, error);
            float edge = saturate(min(min(hitUV.x, 1.0 - hitUV.x), min(hitUV.y, 1.0 - hitUV.y)) * 10.0);
            float3 fromCamera = origin - cameraPosition + direction * hitT;
            float3 visibleOffset = (origin - surface) + direction * hitT - fromCamera * (gap * rcp(hitW));
            float heightAboveRoad = dot(visibleOffset, floorNormal);
            float influence = edge * smoothstep(0.002, 0.012, heightAboveRoad) * confidence;
            // The dedicated model pass owns the player silhouette. Reject old
            // screen-depth hits on the same body to avoid streaks beside it.
            float3 source = surface + visibleOffset;
            if (influence > 0.001 && actorCrop.z > 0 && abs(surface.z - actorGround.w) < 0.45 &&
                all(abs(source - actorGround.xyz) < float3(1, 1, 1.35))) {
                float2 actorUV = MirroredActorUV(source);
                if (all(actorUV > 0) && all(actorUV < 1) && actorReflection.SampleLevel(pointSampler, actorUV, 0).a > 0.5)
                    influence = 0;
            }
            if (influence > 0.001)
                return float4(worldColor.SampleLevel(linearSampler, hitUV, 0).rgb, influence);
        }
        if (outOfBounds) break;
        prevUV = uv;
        lastDelta = delta;
        lastT = dist;
    }
    return 0;
}

float4 main(float4 position : SV_POSITION, float2 uv : TEXCOORD0) : SV_TARGET
{
    float sceneZ = sceneDepth.SampleLevel(pointSampler, uv, 0);
    float3 world = WorldPosition(uv, sceneZ);
    float3 horizontal = ddx(world);
    float3 vertical = ddy(world);
    float3 surfaceNormal = cross(horizontal, vertical);
    float planar = abs(surfaceNormal.z) * rsqrt(max(dot(surfaceNormal, surfaceNormal), 1e-12));
    float distance = Linearize(sceneZ);
    if (sceneZ >= 0.9998 || distance > 102.0 || planar < 0.75)
        return classicReflection.SampleLevel(linearSampler, uv, 0);

    float3 asphalt;
    float roadCoverage = RoadCoverage(world, uv, asphalt);
    if (roadCoverage < 0.02)
        return classicReflection.SampleLevel(linearSampler, uv, 0);

    float4 classic = classicReflection.SampleLevel(linearSampler, uv, 0);
    float depth = BasinDepth(world.xy);
    float coverage = smoothstep(-0.012, 0.022, depth) * smoothstep(0.75, 0.96, planar);
    float shore = smoothstep(-0.055, 0.0, depth);
    float3 wetAsphalt = asphalt * (1.0 - wetness * (0.08 + 0.16 * shore));
    float3 result = lerp(wetAsphalt, classic.rgb, classic.a * 0.52);

    if (coverage > 0.02) {
        float3 ripple = (distance < 24.0)
            ? (Ripple(world.xy) * (wetness * (1.0 - smoothstep(8.0, 24.0, distance))))
            : float3(0, 0, 0);
        float windPhase = dot(world.xy, float2(2.24, 1.57)) + timeSeconds * 1.25;
        float2 slope = ripple.xy * 0.020 + float2(0.0018, 0.0014) * sin(windPhase)
                     + float2(-0.0014, 0.0018) * sin(dot(world.xy, float2(-3.9, 5.1)) - timeSeconds * 1.65);
        float3 normal = normalize(float3(slope, 1));
        float3 view = normalize(cameraPosition - world);
        float3 ray = reflect(-view, normal);
        float grazing = 1.0 - saturate(dot(view, normal));
        // Physical dielectric water Fresnel: transparent dark rainwater looking straight down,
        // vivid mirror reflections at grazing & mid camera angles.
        float fresnel = 0.04 + 0.96 * pow(grazing, 3.2);
        float3 floorNormal = normalize(surfaceNormal) * sign(surfaceNormal.z);
        float4 actor = (distance < 32.0) ? PlayerSample(world, ray) : float4(0, 0, 0, 0);
        float4 hit = 0;
        // Full raymarch within 52 m; beyond 52 m blend seamlessly to planar + 360 env probe + sky.
        float traceFade = 1.0 - smoothstep(42.0, 52.0, distance);
        if (actor.a < 0.995 && traceFade > 0.001) {
            hit = TraceReflection(world, floorNormal, ray);
            hit.a *= traceFade;
        }

        // True 3D GPU Planar World Reflection (renders mirrored 3D geometry above Z = groundZ):
        float4 planar = 0;
        if (planarParams.y > 0.5 && hit.a < 0.995 && actor.a < 0.995) {
            float heightMatch = 1.0 - smoothstep(0.50, 2.40, abs(world.z - planarParams.x));
            if (heightMatch > 0.001) {
                float2 distOff = slope * (0.35 + 0.85 * saturate(distance * 0.04));
                float2 pUV = clamp(uv + distOff, 0.002, 0.998);
                float4 p0 = planarReflection.SampleLevel(linearSampler, pUV, 0);
                float blurR = lerp(0.0007, 0.0018, saturate(distance * 0.035));
                float4 p1 = planarReflection.SampleLevel(linearSampler, clamp(pUV + float2( blurR,  blurR * 0.6), 0.002, 0.998), 0);
                float4 p2 = planarReflection.SampleLevel(linearSampler, clamp(pUV + float2(-blurR, -blurR * 0.6), 0.002, 0.998), 0);
                float4 pSum = p0 * 0.52 + (p1 + p2) * 0.24;
                if (pSum.a > 0.01) {
                    planar.rgb = pSum.rgb * rcp(pSum.a);
                    planar.a   = saturate(pSum.a) * heightMatch;
                }
            }
        }

        // 360-degree Temporal World Environment Probe: preserves buildings, windows, neon signs & streetlamps
        // even when camera pitches steep down (35..89 deg) and surrounding architecture leaves screen frustum!
        float4 env = (hit.a < 0.995 && planar.a < 0.995 && actor.a < 0.995) ? SampleEnvProbe(ray) : float4(0, 0, 0, 0);

        // Real volumetric BC5 cloud sky matching WorldLighting overhead
        float3 reflectedSky = SampleReflectedSky(ray);
        if (hit.a < 0.995 && planar.a < 0.995 && env.a < 0.995 && actor.a < 0.995) {
            float4 farClip = mul(float4(ray, 0), viewProj);
            if (farClip.w > 0.001) {
                float2 farUV = farClip.xy * rcp(farClip.w) * float2(0.5, -0.5) + 0.5;
                float border = saturate(min(min(farUV.x, farUV.y), min(1.0 - farUV.x, 1.0 - farUV.y)) * 18.0);
                if (border > 0.001) {
                    float skyWeightScr = border * smoothstep(farZ * 0.8, farZ * 0.98, linearDepth.SampleLevel(pointSampler, farUV, 1));
                    if (skyWeightScr > 0.001)
                        reflectedSky = lerp(reflectedSky, worldColor.SampleLevel(linearSampler, farUV, 0).rgb, skyWeightScr);
                }
            }
        }

        // Seamless 4-layer stack: Sky+Clouds -> 360 EnvProbe -> True 3D Planar -> Full-Res Lit SSR -> Player Mirror
        float3 baseRefl = (planarParams.y > 0.5 || planarParams.z > 0.5)
                        ? reflectedSky
                        : lerp(reflectedSky, classic.rgb, classic.a * 0.55);
        float3 envRefl   = lerp(baseRefl, env.rgb, env.a);
        float3 worldRefl = lerp(envRefl, planar.rgb, planar.a);
        float3 reflected = lerp(worldRefl, hit.rgb, hit.a);
        reflected = lerp(reflected, actor.rgb, actor.a);

        float waterDepth = smoothstep(0.0, 0.095, depth);
        float3 bed = lerp(wetAsphalt, asphalt * float3(0.52, 0.55, 0.60), waterDepth);
        float geomPresent = max(max(hit.a, planar.a), max(actor.a, env.a * 0.88));
        // Steep downward angles stay transparent over dark wet asphalt (no milky blue gouache!),
        // while real buildings, lights, cars and player remain vivid from any camera angle.
        float skyWeight  = lerp(0.10 + 0.09 * waterDepth, 0.90, fresnel);
        float geomWeight = lerp(0.44 + 0.26 * waterDepth, 0.96, fresnel);
        float reflectionWeight = lerp(skyWeight, max(skyWeight, geomWeight), geomPresent);
        reflectionWeight = lerp(reflectionWeight, max(reflectionWeight, 0.84), actor.a * waterDepth);
        float3 puddle = sqrt(lerp(bed * bed, reflected * reflected, reflectionWeight));
        puddle += max(reflectedSky, float3(0.08, 0.10, 0.13)) * ripple.z * (0.09 + 0.11 * fresnel);
        result = lerp(result, puddle, coverage);
    }

    float opacity = wetness * roadCoverage * (1.0 - smoothstep(82.0, 102.0, distance)) * lerp(0.55, 1.0, coverage);
    float4 road = float4(result, opacity);
    float blend = smoothstep(0.03, 0.22, opacity);
    float alpha = lerp(classic.a, road.a, blend);
    float3 premultiplied = lerp(classic.rgb * classic.a, road.rgb * road.a, blend);
    return float4(premultiplied * rcp(max(alpha, 0.001)), alpha);
}
