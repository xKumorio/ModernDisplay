// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
#pragma once

#include <windows.h>

enum class ReflexMode : int {
	Off   = 0,
	On    = 1,
	Boost = 2,
};

enum class ScalingMode : int {
	Stretch = 0,
	Aspect  = 1,
	Integer = 2,
};

enum class RenderBackend : int {
	D3D9  = 0,
	D3D11 = 1,
};

enum class GraphicsPreset : int {
	Standard = 0,
	Remaster = 1,
	Custom   = 2,
};

struct DisplayConfig {
	bool          english             = false; // [Language] 0 = Russian, 1 = English
	RenderBackend backend             = RenderBackend::D3D11; // d3d11 (default, fastest) or d3d9
	GraphicsPreset preset             = GraphicsPreset::Standard; // standard | remaster | custom
	ReflexMode    reflex              = ReflexMode::Boost;
	bool          asyncPresent        = true;
	bool          vsync               = false;
	bool          nativeResolution    = false;
	bool          directRenderTargets = false;
	bool          stateCache          = true;
	bool          smartManaged        = true;
	bool          compressedMipCache  = false;
	bool          hizCull             = false;
	bool          asyncScreenshot     = true;
	int           fpsLimit            = 0;    // 0 = off, -1 = auto (Hz - 3 for VRR), >0 = exact FPS cap
	int           bgFpsLimit          = 30;   // 0 = off, >0 = FPS cap when unfocused / minimized
	ScalingMode   scaling             = ScalingMode::Stretch;
	bool          overlay             = false;
	bool          forceWindowed       = false;
	bool          windowUiFix         = true;

	// [Graphics] Trilogy Graphics Pipeline (3D-only, live 250ms INI hot-reload, 0% HUD impact)
	bool          trilogyEnabled      = false; // master toggle (default OFF): 0 = pure vanilla + optimizations (/md off), 1 = Trilogy ON (/md on)
	bool          classicLighting     = true;  // 1 = VGD 2024 Classic Lighting (23 weathers x 24h)
	int           msaaSamples         = 4;     // 0/1 = off, 2 = 2x MSAA, 4 = 4x Hardware MSAA + A2C (razor-sharp, 0 blur!)
	int           anisoLevel          = 16;    // 1..16x Anisotropic Filtering on 3D textures (eliminates blurry roads!)
	int           taaQuality          = 0;     // 0 = off (use 4x MSAA for 0 blur!), 1 = optional UE4 TAA
	float         taaSharpen          = 0.30f; // 0.0..1.0 subtle crispness sharpen
	bool          tonemapEnabled      = true;  // UE4 ACES Filmic Tonemapper + 6250K White Balance
	float         exposure            = 1.00f; // 0.5..1.5 predictable fixed exposure (no overexposure)
	float         saturation          = 1.05f; // 0.5..1.5 color saturation
	float         bloomIntensity      = 0.75f; // 0.0..1.5 5-mip HDR Gaussian Bloom
	int           aoQuality           = 2;     // 0=off, 1=low (half-res), 2=med (full-res), 3=high (4-slice)
	float         aoStrength          = 1.00f; // 0.0..2.0
	float         aoRadius            = 0.85f; // meters (Trilogy 0.50m * RadiusScale 1.5)
	float         aoBias              = 0.04f; // horizon angle bias (0.0..0.30)
	float         aoThickness         = 0.45f; // UE4 r.GTAO.ThicknessBlend (0.0..1.0)
	float         aoPower             = 1.50f; // shadow contrast curve
	float         aoFadeDist          = 100.0f;// meters (Trilogy: 100m fade dist)
	bool          aoMultiBounce       = true;  // Jimenez multi-bounce colored AO
	bool          aoTemporal          = true;  // temporal reprojection filter
	bool          aoDebug             = false; // 1 = visualize raw AO buffer
	bool          skyClouds           = true;  // Trilogy sky, VGD 2-layer clouds, stars, sun/moon, rainbow
	float         lightShafts         = 0.85f; // 0.0..1.5 sun light shafts
	float         fogIntensity        = 1.00f; // 0.0..1.5 2-layer Exponential Height Fog + VGD MovingFog
	float         atmosphere          = 1.00f; // 0.0..1.5 Uplighting, SkyLight hemisphere & night CityGlow
	int           shadowsQuality      = 2;     // 0 = off, 1 = 1024, 2 = 2048, 3 = 4096, 4 = 8192 (3-cascade sun / 2-cascade moon)
	float         shadowStrength      = 0.825f;// 0.0..1.0 (Trilogy BP_Exterior_DL_Sun = 0.825)
	bool          contactShadows      = true;  // screen-space contact shadows
	bool          waterEnabled        = true;  // MI_Water_SA + horizon anti-sparkle + shore froth + underwater
	bool          wetRoads            = true;  // MI_WetRoads_Base puddles & wet asphalt darkening
	bool          rainRipples         = true;  // M_RainDLSS screen-space ground raindrop ripples + HDR rain
	bool          ssrEnabled          = true;  // temporal screen-space reflections (water, puddles, cars)
	bool          carPbr              = true;  // M_Vehicle_Paint 2-layer ClearCoat + sky/SSR reflections
	float         dynLights           = 1.00f; // 0.0..1.5 live CPointLights, IES headlights & analytical coronas
	bool          foliageSss          = true;  // foliage backlit transmission & ped skin SSS
	bool          weatherFx           = true;  // desert/LV heat haze & sandstorm / Hunter Quarry dust
	bool          envCubemap          = true;  // 1-face/frame 128x128 HDR 360 dynamic cubemap (cars, glass, metal, puddles)
	bool          autoNormals         = true;  // 1-time GPU auto-generated normal & roughness maps on texture load
	bool          ssgiEnabled         = true;  // half-res temporal SSGI indirect color bounce
	float         ssgiStrength        = 0.85f; // 0.0..1.5 SSGI color bounce strength
	bool          vehicleLights       = true;  // live CVehicle dual IES headlights, brake lights, sirens & weapon muzzle flashes

	// [World] Optional authoritative GTA:SA world & camera overrides (ALL OFF by default — 0% conflict!)
	bool          drawDistOverride    = false; // override CTimeCycle farClip + RwCamera far plane
	float         drawDist            = 1200.0f; // 100..3600 m
	bool          fogDistOverride     = false; // override CTimeCycle fogStart
	float         fogDist             = 150.0f; // 0..3600 m
	bool          lodDistOverride     = false; // override LOD distance multiplier
	float         lodDistMult         = 1.50f; // 0.50..5.00x
	bool          timeOverride        = false; // lock GTA clock (hours/minutes)
	int           timeHour            = 12;    // 0..23
	int           timeMinute          = 0;     // 0..59
	bool          weatherOverride     = false; // lock GTA weather ID
	int           weatherId           = 0;     // 0..45
	bool          aspectOverride      = false; // override 3D camera aspect ratio (screen stretch)
	float         aspectRatio         = 1.33f; // 0.75..2.50 (4:3 = 1.33, 5:4 = 1.25, 16:9 = 1.78)
	bool          fovOverride         = false; // override base camera FOV (preserves sniper zoom)
	float         fovValue            = 70.0f; // 50..115 deg

	// Runtime-only live renderer debug toggles (/md debug ...)
	bool          dbgOpaqueBatch      = true;
	bool          dbgBucketSort       = false;
	bool          dbgInstancing       = true;
	bool          dbg2dBatch          = true;
};

struct DisplayTelemetry {
	float       fps           = 0.0f;
	float       frameTimeMs   = 0.0f;
	float       pcLatMs       = 0.0f;
	float       gpuMs         = 0.0f;
	float       osQueueMs     = 0.0f;
	bool        reflexOn      = false;
	bool        gameSleep     = false;
	bool        iFlip         = false;
	bool        vrr           = false;
	bool        tearing       = false;
	bool        asyncOn       = false;
	bool        realBB        = false;
	const char *lowLatBackend = "OFF";
	UINT        gameW         = 0;
	UINT        gameH         = 0;
	UINT        swapW         = 0;
	UINT        swapH         = 0;
	UINT        refreshHz     = 60;
};

extern DisplayConfig g_cfg;
extern volatile LONG g_cfgSeq;

inline void UseNativeOutputSize(bool borderless, UINT outputW, UINT outputH, UINT &renderW, UINT &renderH)
{
	if (g_cfg.nativeResolution && borderless && outputW >= 320 && outputH >= 240) {
		renderW = outputW;
		renderH = outputH;
	}
}

inline const char *MdTr(const char *ru, const char *en) { return g_cfg.english ? en : ru; }

void ConfigLoad();
void ConfigSave();
void ConfigPollHotReload();
void ConfigNotifyChanged();

const char *ReflexModeName(ReflexMode m);
const char *ScalingModeName(ScalingMode m);
const char *RenderBackendName(RenderBackend b);
const char *GraphicsPresetName(GraphicsPreset p);
bool        HasAnyTrilogyEffectEnabled(const DisplayConfig &c);
void        SaveCustomGraphicsSnapshot();
void        ApplyGraphicsPreset(GraphicsPreset p);
void        ResetDisplayDefaults();
void        FormatFpsLimit(int v, char *buf, size_t cap);
