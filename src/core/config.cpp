// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
#include "config.h"
#include "log.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

DisplayConfig g_cfg;
volatile LONG g_cfgSeq = 1;

static void TrimStr(char *s)
{
	char *p = s;
	while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
	if (p != s) memmove(s, p, strlen(p) + 1);
	size_t n = strlen(s);
	while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n'))
		s[--n] = 0;
}

const char *ReflexModeName(ReflexMode m)
{
	switch (m) {
	case ReflexMode::Off:   return "off";
	case ReflexMode::On:    return "on";
	case ReflexMode::Boost: return "boost";
	}
	return "boost";
}

const char *ScalingModeName(ScalingMode m)
{
	switch (m) {
	case ScalingMode::Stretch: return "stretch";
	case ScalingMode::Aspect:  return "aspect";
	case ScalingMode::Integer: return "integer";
	}
	return "stretch";
}

const char *RenderBackendName(RenderBackend b)
{
	return (b == RenderBackend::D3D11) ? "d3d11" : "d3d9";
}

struct CustomGraphicsSnapshot {
	bool  classicLighting = false;
	int   msaaSamples     = 0;
	int   anisoLevel      = 1;
	int   taaQuality      = 0;
	float taaSharpen      = 0.0f;
	bool  tonemapEnabled  = false;
	float exposure        = 1.00f;
	float saturation      = 1.00f;
	float bloomIntensity  = 0.00f;
	int   aoQuality       = 0;
	float aoStrength      = 0.00f;
	float aoRadius        = 0.85f;
	float aoBias          = 0.04f;
	float aoThickness     = 0.45f;
	float aoPower         = 1.50f;
	float aoFadeDist      = 100.0f;
	bool  aoMultiBounce   = true;
	bool  aoTemporal      = true;
	bool  aoDebug         = false;
	bool  skyClouds       = false;
	float lightShafts     = 0.00f;
	float fogIntensity    = 0.00f;
	float atmosphere      = 0.00f;
	int   shadowsQuality  = 0;
	float shadowStrength  = 0.00f;
	bool  contactShadows  = false;
	bool  waterEnabled    = false;
	bool  wetRoads        = false;
	bool  rainRipples     = false;
	bool  ssrEnabled      = false;
	bool  carPbr          = false;
	float dynLights       = 0.00f;
	bool  foliageSss      = false;
	bool  weatherFx       = false;
	bool  envCubemap      = false;
	bool  autoNormals     = false;
	bool  ssgiEnabled     = false;
	float ssgiStrength    = 0.00f;
	bool  vehicleLights   = false;
};

static CustomGraphicsSnapshot g_customSnap = {};
static bool                   g_hasCustomSnap = false;

static void CopyCfgToSnapshot(const DisplayConfig &src, CustomGraphicsSnapshot &dst)
{
	dst.classicLighting = src.classicLighting;
	dst.msaaSamples     = src.msaaSamples;
	dst.anisoLevel      = src.anisoLevel;
	dst.taaQuality      = src.taaQuality;
	dst.taaSharpen      = src.taaSharpen;
	dst.tonemapEnabled  = src.tonemapEnabled;
	dst.exposure        = src.exposure;
	dst.saturation      = src.saturation;
	dst.bloomIntensity  = src.bloomIntensity;
	dst.aoQuality       = src.aoQuality;
	dst.aoStrength      = src.aoStrength;
	dst.aoRadius        = src.aoRadius;
	dst.aoBias          = src.aoBias;
	dst.aoThickness     = src.aoThickness;
	dst.aoPower         = src.aoPower;
	dst.aoFadeDist      = src.aoFadeDist;
	dst.aoMultiBounce   = src.aoMultiBounce;
	dst.aoTemporal      = src.aoTemporal;
	dst.aoDebug         = src.aoDebug;
	dst.skyClouds       = src.skyClouds;
	dst.lightShafts     = src.lightShafts;
	dst.fogIntensity    = src.fogIntensity;
	dst.atmosphere      = src.atmosphere;
	dst.shadowsQuality  = src.shadowsQuality;
	dst.shadowStrength  = src.shadowStrength;
	dst.contactShadows  = src.contactShadows;
	dst.waterEnabled    = src.waterEnabled;
	dst.wetRoads        = src.wetRoads;
	dst.rainRipples     = src.rainRipples;
	dst.ssrEnabled      = src.ssrEnabled;
	dst.carPbr          = src.carPbr;
	dst.dynLights       = src.dynLights;
	dst.foliageSss      = src.foliageSss;
	dst.weatherFx       = src.weatherFx;
	dst.envCubemap      = src.envCubemap;
	dst.autoNormals     = src.autoNormals;
	dst.ssgiEnabled     = src.ssgiEnabled;
	dst.ssgiStrength    = src.ssgiStrength;
	dst.vehicleLights   = src.vehicleLights;
}

static void CopySnapshotToCfg(const CustomGraphicsSnapshot &src, DisplayConfig &dst)
{
	dst.classicLighting = src.classicLighting;
	dst.msaaSamples     = src.msaaSamples;
	dst.anisoLevel      = src.anisoLevel;
	dst.taaQuality      = src.taaQuality;
	dst.taaSharpen      = src.taaSharpen;
	dst.tonemapEnabled  = src.tonemapEnabled;
	dst.exposure        = src.exposure;
	dst.saturation      = src.saturation;
	dst.bloomIntensity  = src.bloomIntensity;
	dst.aoQuality       = src.aoQuality;
	dst.aoStrength      = src.aoStrength;
	dst.aoRadius        = src.aoRadius;
	dst.aoBias          = src.aoBias;
	dst.aoThickness     = src.aoThickness;
	dst.aoPower         = src.aoPower;
	dst.aoFadeDist      = src.aoFadeDist;
	dst.aoMultiBounce   = src.aoMultiBounce;
	dst.aoTemporal      = src.aoTemporal;
	dst.aoDebug         = src.aoDebug;
	dst.skyClouds       = src.skyClouds;
	dst.lightShafts     = src.lightShafts;
	dst.fogIntensity    = src.fogIntensity;
	dst.atmosphere      = src.atmosphere;
	dst.shadowsQuality  = src.shadowsQuality;
	dst.shadowStrength  = src.shadowStrength;
	dst.contactShadows  = src.contactShadows;
	dst.waterEnabled    = src.waterEnabled;
	dst.wetRoads        = src.wetRoads;
	dst.rainRipples     = src.rainRipples;
	dst.ssrEnabled      = src.ssrEnabled;
	dst.carPbr          = src.carPbr;
	dst.dynLights       = src.dynLights;
	dst.foliageSss      = src.foliageSss;
	dst.weatherFx       = src.weatherFx;
	dst.envCubemap      = src.envCubemap;
	dst.autoNormals     = src.autoNormals;
	dst.ssgiEnabled     = src.ssgiEnabled;
	dst.ssgiStrength    = src.ssgiStrength;
	dst.vehicleLights   = src.vehicleLights;
}

bool HasAnyTrilogyEffectEnabled(const DisplayConfig &c)
{
	return c.classicLighting ||
	       c.msaaSamples > 1 ||
	       c.anisoLevel > 1 ||
	       c.taaQuality > 0 ||
	       c.taaSharpen > 0.005f ||
	       c.tonemapEnabled ||
	       fabsf(c.exposure - 1.0f) > 0.005f ||
	       fabsf(c.saturation - 1.0f) > 0.005f ||
	       c.bloomIntensity > 0.005f ||
	       c.aoQuality > 0 ||
	       c.aoDebug ||
	       c.skyClouds ||
	       c.lightShafts > 0.005f ||
	       c.fogIntensity > 0.005f ||
	       c.atmosphere > 0.005f ||
	       c.shadowsQuality > 0 ||
	       c.contactShadows ||
	       c.waterEnabled ||
	       c.wetRoads ||
	       c.rainRipples ||
	       c.ssrEnabled ||
	       c.carPbr ||
	       c.dynLights > 0.005f ||
	       c.foliageSss ||
	       c.weatherFx ||
	       c.envCubemap ||
	       c.autoNormals ||
	       c.ssgiEnabled ||
	       c.vehicleLights;
}

void SaveCustomGraphicsSnapshot()
{
	CopyCfgToSnapshot(g_cfg, g_customSnap);
	g_hasCustomSnap = true;
}

const char *GraphicsPresetName(GraphicsPreset p)
{
	switch (p) {
	case GraphicsPreset::Standard: return "standard";
	case GraphicsPreset::Remaster: return "remaster";
	case GraphicsPreset::Custom:   return "custom";
	}
	return "standard";
}

void ApplyGraphicsPreset(GraphicsPreset p)
{
	// Preserve user's Custom preset before switching away to Standard or Remaster
	if (g_cfg.preset == GraphicsPreset::Custom && p != GraphicsPreset::Custom) {
		SaveCustomGraphicsSnapshot();
	}

	g_cfg.preset = p;
	if (p == GraphicsPreset::Standard) {
		// Original vanilla GTA:SA visuals: ALL individual Trilogy graphics effects OFF/neutral,
		// so enabling a single feature later turns on ONLY that feature!
		g_cfg.trilogyEnabled  = false;
		g_cfg.classicLighting = false;
		g_cfg.msaaSamples     = 0;
		g_cfg.anisoLevel      = 1;
		g_cfg.taaQuality      = 0;
		g_cfg.taaSharpen      = 0.0f;
		g_cfg.tonemapEnabled  = false;
		g_cfg.exposure        = 1.00f;
		g_cfg.saturation      = 1.00f;
		g_cfg.bloomIntensity  = 0.00f;
		g_cfg.aoQuality       = 0;
		g_cfg.aoStrength      = 0.00f;
		g_cfg.aoDebug         = false;
		g_cfg.skyClouds       = false;
		g_cfg.lightShafts     = 0.00f;
		g_cfg.fogIntensity    = 0.00f;
		g_cfg.atmosphere      = 0.00f;
		g_cfg.shadowsQuality  = 0;
		g_cfg.shadowStrength  = 0.00f;
		g_cfg.contactShadows  = false;
		g_cfg.waterEnabled    = false;
		g_cfg.wetRoads        = false;
		g_cfg.rainRipples     = false;
		g_cfg.ssrEnabled      = false;
		g_cfg.carPbr          = false;
		g_cfg.dynLights       = 0.00f;
		g_cfg.foliageSss      = false;
		g_cfg.weatherFx       = false;
		g_cfg.envCubemap      = false;
		g_cfg.autoNormals     = false;
		g_cfg.ssgiEnabled     = false;
		g_cfg.ssgiStrength    = 0.00f;
		g_cfg.vehicleLights   = false;

		// All D3D11 / low-latency / FPS optimizations ON
		g_cfg.reflex          = ReflexMode::Boost;
		g_cfg.hizCull         = true;
		g_cfg.vsync           = false;
		g_cfg.asyncPresent    = true;
		g_cfg.stateCache      = true;
		g_cfg.smartManaged    = true;
		g_cfg.asyncScreenshot = true;
		g_cfg.forceWindowed   = false;
	} else if (p == GraphicsPreset::Remaster) {
		// Balanced Trilogy Remaster preset
		const DisplayConfig def;
		g_cfg.trilogyEnabled  = true;
		g_cfg.classicLighting = def.classicLighting;
		g_cfg.msaaSamples     = def.msaaSamples;
		g_cfg.anisoLevel      = def.anisoLevel;
		g_cfg.taaQuality      = def.taaQuality;
		g_cfg.taaSharpen      = def.taaSharpen;
		g_cfg.tonemapEnabled  = def.tonemapEnabled;
		g_cfg.exposure        = def.exposure;
		g_cfg.saturation      = def.saturation;
		g_cfg.bloomIntensity  = def.bloomIntensity;
		g_cfg.aoQuality       = def.aoQuality;
		g_cfg.aoStrength      = def.aoStrength;
		g_cfg.aoRadius        = def.aoRadius;
		g_cfg.aoBias          = def.aoBias;
		g_cfg.aoThickness     = def.aoThickness;
		g_cfg.aoPower         = def.aoPower;
		g_cfg.aoFadeDist      = def.aoFadeDist;
		g_cfg.aoMultiBounce   = def.aoMultiBounce;
		g_cfg.aoTemporal      = def.aoTemporal;
		g_cfg.aoDebug         = false;
		g_cfg.skyClouds       = def.skyClouds;
		g_cfg.lightShafts     = def.lightShafts;
		g_cfg.fogIntensity    = def.fogIntensity;
		g_cfg.atmosphere      = def.atmosphere;
		g_cfg.shadowsQuality  = def.shadowsQuality;
		g_cfg.shadowStrength  = def.shadowStrength;
		g_cfg.contactShadows  = def.contactShadows;
		g_cfg.waterEnabled    = def.waterEnabled;
		g_cfg.wetRoads        = def.wetRoads;
		g_cfg.rainRipples     = def.rainRipples;
		g_cfg.ssrEnabled      = def.ssrEnabled;
		g_cfg.carPbr          = def.carPbr;
		g_cfg.dynLights       = def.dynLights;
		g_cfg.foliageSss      = def.foliageSss;
		g_cfg.weatherFx       = def.weatherFx;
		g_cfg.envCubemap      = def.envCubemap;
		g_cfg.autoNormals     = def.autoNormals;
		g_cfg.ssgiEnabled     = def.ssgiEnabled;
		g_cfg.ssgiStrength    = def.ssgiStrength;
		g_cfg.vehicleLights   = def.vehicleLights;
	} else {
		// Restore user's saved Custom preset if available; otherwise capture current state
		if (g_hasCustomSnap) {
			CopySnapshotToCfg(g_customSnap, g_cfg);
		} else {
			SaveCustomGraphicsSnapshot();
		}
		g_cfg.trilogyEnabled = HasAnyTrilogyEffectEnabled(g_cfg);
	}
	ConfigNotifyChanged();
}

void ResetDisplayDefaults()
{
	const bool keepEnglish = g_cfg.english;
	const RenderBackend keepBackend = g_cfg.backend;
	g_cfg = DisplayConfig{};
	g_cfg.english = keepEnglish;
	g_cfg.backend = keepBackend;
	ApplyGraphicsPreset(GraphicsPreset::Standard);
}

void FormatFpsLimit(int v, char *buf, size_t cap)
{
	if (v < 0)       snprintf(buf, cap, "auto");
	else if (v == 0) snprintf(buf, cap, "0");
	else             snprintf(buf, cap, "%d", v);
}

void ConfigNotifyChanged()
{
	InterlockedIncrement(&g_cfgSeq);
}

static void BuildIniPath(char *out, size_t cap)
{
	snprintf(out, cap, "%s\\%s.ini", g_dir, MD_NAME);
}

static FILETIME g_lastIniWriteTime = {};
static bool     g_hasIniWriteTime = false;

static void RecordIniWriteTime()
{
	char path[MAX_PATH];
	BuildIniPath(path, sizeof(path));
	WIN32_FILE_ATTRIBUTE_DATA fad = {};
	if (GetFileAttributesExA(path, GetFileExInfoStandard, &fad)) {
		g_lastIniWriteTime = fad.ftLastWriteTime;
		g_hasIniWriteTime = true;
	}
}

void ConfigPollHotReload()
{
	static DWORD s_lastPoll = 0;
	DWORD now = GetTickCount();
	if (now - s_lastPoll < 250) return;
	s_lastPoll = now;

	char path[MAX_PATH];
	BuildIniPath(path, sizeof(path));
	WIN32_FILE_ATTRIBUTE_DATA fad = {};
	if (!GetFileAttributesExA(path, GetFileExInfoStandard, &fad)) return;
	if (!g_hasIniWriteTime) {
		g_lastIniWriteTime = fad.ftLastWriteTime;
		g_hasIniWriteTime = true;
		return;
	}
	if (fad.ftLastWriteTime.dwLowDateTime != g_lastIniWriteTime.dwLowDateTime ||
	    fad.ftLastWriteTime.dwHighDateTime != g_lastIniWriteTime.dwHighDateTime) {
		// Only advance timestamp once file is actually readable (editors briefly hold sharing locks on save)
		FILE *probe = nullptr;
		if (fopen_s(&probe, path, "r") == 0 && probe) {
			fclose(probe);
			g_lastIniWriteTime = fad.ftLastWriteTime;
			ConfigLoad();
		}
	}
}

void ConfigSave()
{
	char path[MAX_PATH];
	BuildIniPath(path, sizeof(path));
	char temp[MAX_PATH];
	const int tempLength = snprintf(temp, sizeof(temp), "%s.%lu.tmp", path, GetCurrentProcessId());
	if (tempLength < 0 || tempLength >= (int)sizeof(temp)) return;

	FILE *f = nullptr;
	if (fopen_s(&f, temp, "w") != 0 || !f) return;
	const auto finishWrite = [&]() {
		const bool complete = !ferror(f);
		const bool closed = fclose(f) == 0;
		if (!complete || !closed || !MoveFileExA(temp, path, MOVEFILE_REPLACE_EXISTING)) {
			Log("Config: could not save ModernDisplay.ini");
			DeleteFileA(temp);
			return;
		}
		RecordIniWriteTime();
	};

	char fpsStr[16];
	FormatFpsLimit(g_cfg.fpsLimit, fpsStr, sizeof(fpsStr));

	static const unsigned char kBom[3] = { 0xEF, 0xBB, 0xBF };
	fwrite(kBom, 1, 3, f);

	if (g_cfg.english) {
		fprintf(f,
			"; ============================================================================\n"
			"; " MD_NAME " v" MD_VERSION " (Trilogy Clean Core) - (c) 2026 " MD_AUTHOR "\n"
			"; Native D3D11 / DXGI Flip Model + Low-Latency Suite + Frame Pacer\n"
			";\n"
			"; Follow the author (updates & news):\n"
			";   Telegram : " MD_TG_URL "\n"
			";   TikTok   : " MD_TIKTOK_URL "\n"
			";   YouTube  : " MD_YOUTUBE_URL "\n"
			"; Bug reports & discussion:\n"
			";   Discord  : " MD_DISCORD_URL "\n"
			";\n"
			"; In-game SA-MP command: /md\n"
			"; Hotkeys: F11 (graphics settings menu), Alt+Enter (window/borderless), Alt+F10 (telemetry HUD)\n"
			"; ============================================================================\n\n"
			"[Graphics]\n"
			"; Active preset: standard | remaster | custom\n"
			"preset=%s\n"
			"; Master toggle for custom Trilogy Remaster graphics (0 = OFF [default, optimizations stay ON], 1 = ON)\n"
			"; In-game SA-MP commands: /md on | /md off (live hot-reload on INI save)\n"
			"trilogy=%d\n"
			"; VGD 2024 Classic Lighting (23 weathers x 24h): 0 = off, 1 = on\n"
			"classic_lighting=%d\n"
			"; Hardware 3D MSAA + Alpha-to-Coverage (0/1 = off, 2 = 2x, 4 = 4x; razor-sharp, 0%% blur!)\n"
			"msaa=%d\n"
			"; Anisotropic Filtering on 3D textures (1..16; eliminates blurry roads)\n"
			"aniso=%d\n"
			"; Optional UE4 TAA (0 = off [recommended with 4x MSAA], 1 = on)\n"
			"taa=%d\n"
			"; Subtle crispness sharpen (0.00..1.00)\n"
			"taa_sharpen=%.2f\n"
			"; Analytical UE4 ACES Filmic Tonemapper + 6250K White Balance: 0 = off, 1 = on\n"
			"tonemap=%d\n"
			"; Exposure multiplier (0.50..1.50; fixed predictable exposure, zero overexposure)\n"
			"exposure=%.2f\n"
			"; Color saturation (0.50..1.50)\n"
			"saturation=%.2f\n"
			"; 5-mip UE4 HDR Gaussian Bloom (0.00..1.50; headlights/lamps/sun/coronas only)\n"
			"bloom=%.2f\n"
			"; Trilogy UE4 GTAO Ambient Occlusion: 0 = off, 1 = Low, 2 = Med, 3 = High\n"
			"ao=%d\n"
			"ao_strength=%.2f\n"
			"ao_radius=%.2f\n"
			"ao_bias=%.3f\n"
			"ao_thickness=%.2f\n"
			"ao_power=%.2f\n"
			"ao_fade_dist=%.1f\n"
			"ao_multibounce=%d\n"
			"ao_temporal=%d\n"
			"ao_debug=%d\n"
			"; Sky, VGD 2-layer clouds, stars, sun/moon, rainbow & sun light shafts\n"
			"sky_clouds=%d\n"
			"light_shafts=%.2f\n"
			"; 2-layer Exponential Height Fog + VGD Moving Fog (0.00..1.50)\n"
			"fog=%.2f\n"
			"; Ground-bounce uplighting, SkyLight hemisphere & night City Glow (0.00..1.50)\n"
			"atmosphere=%.2f\n"
			"; 3-Cascade UE4 CSM Shadows (sun & moon): 0 = off, 1 = 1024, 2 = 2048, 3 = 4096, 4 = 8192\n"
			"shadows=%d\n"
			"shadow_strength=%.3f\n"
			"contact_shadows=%d\n"
			"; Trilogy Water (MI_Water_SA, anti-sparkle horizon, shore froth, underwater)\n"
			"water=%d\n"
			"; Wet asphalt puddles & screen-space ground raindrop ripples (M_WetRoads + M_RainDLSS)\n"
			"wet_roads=%d\n"
			"rain_ripples=%d\n"
			"; Temporal Screen-Space Reflections (water, puddles, car clearcoat)\n"
			"ssr=%d\n"
			"; Vehicle ClearCoat PBR, dynamic lights/IES/coronas, foliage/skin SSS & weather FX\n"
			"car_pbr=%d\n"
			"dyn_lights=%.2f\n"
			"foliage_sss=%d\n"
			"weather_fx=%d\n"
			"env_cubemap=%d\n"
			"auto_normals=%d\n"
			"ssgi=%d\n"
			"ssgi_strength=%.2f\n"
			"vehicle_lights=%d\n\n"
			"[Performance]\n"
			"; Graphics backend (takes effect on next game restart): d3d11 or d3d9\n"
			"backend=%s\n"
			"; Low-Latency mode: off | on | boost (/md reflex)\n"
			"reflex=%s\n"
			"; Async D3D11 present thread: 1 = on, 0 = off (/md async)\n"
			"async_present=%d\n"
			"; VSync: 0 = off, 1 = on (/md vsync)\n"
			"vsync=%d\n"
			"; Render at output resolution in borderless mode (/md native)\n"
			"native_resolution=%d\n"
			"; Direct render targets when async_present=1\n"
			"direct_render_targets=%d\n"
			"; SSE2 D3D9 state cache (/md cache)\n"
			"state_cache=%d\n"
			"; Smart D3DPOOL_MANAGED dirty-rect updates (/md managed)\n"
			"smart_managed=%d\n"
			"; Compressed DXT mip cache (next restart)\n"
			"compressed_mip_cache=%d\n"
			"; Autonomous GPU->CPU Hi-Z occlusion culling (/md hiz)\n"
			"hiz_cull=%d\n"
			"; Instant async F8 screenshots (/md shot)\n"
			"async_screenshot=%d\n"
			"; Precision FPS cap: 0 = off, auto = Hz-3, or 20..1000 (/md fps)\n"
			"fps_limit=%s\n"
			"; Background FPS cap when unfocused: 0 = off or 10..240 (/md bgfps)\n"
			"bg_fps_limit=%d\n\n"
			"[Display]\n"
			"; Scaling mode: stretch | aspect | integer (/md scale)\n"
			"scaling=%s\n"
			"; Minimalist telemetry HUD: 0 = off, 1 = on (/md hud or Alt+F10)\n"
			"overlay=%d\n"
			"; Force windowed mode on launch (/md windowed or Alt+Enter)\n"
			"windowed=%d\n"
			"; Virtual UI/mouse projection for windowed and 4:3 modes (/md uifix)\n"
			"window_ui_fix=%d\n\n"
			"[World]\n"
			"; Optional GTA:SA world & camera overrides (all OFF by default — 0%% conflict with other mods)\n"
			"draw_dist_override=%d\n"
			"draw_dist=%.1f\n"
			"fog_dist_override=%d\n"
			"fog_dist=%.1f\n"
			"lod_dist_override=%d\n"
			"lod_dist_mult=%.2f\n"
			"time_override=%d\n"
			"time_hour=%d\n"
			"time_minute=%d\n"
			"weather_override=%d\n"
			"weather_id=%d\n"
			"aspect_override=%d\n"
			"aspect_ratio=%.2f\n"
			"fov_override=%d\n"
			"fov=%.1f\n\n"
			"[Language]\n"
			"; 0 = Russian, 1 = English (/md lang <ru|en>)\n"
			"english=1\n",
			GraphicsPresetName(g_cfg.preset),
			g_cfg.trilogyEnabled ? 1 : 0,
			g_cfg.classicLighting ? 1 : 0,
			g_cfg.msaaSamples,
			g_cfg.anisoLevel,
			g_cfg.taaQuality,
			g_cfg.taaSharpen,
			g_cfg.tonemapEnabled ? 1 : 0,
			g_cfg.exposure,
			g_cfg.saturation,
			g_cfg.bloomIntensity,
			g_cfg.aoQuality,
			g_cfg.aoStrength,
			g_cfg.aoRadius,
			g_cfg.aoBias,
			g_cfg.aoThickness,
			g_cfg.aoPower,
			g_cfg.aoFadeDist,
			g_cfg.aoMultiBounce ? 1 : 0,
			g_cfg.aoTemporal ? 1 : 0,
			g_cfg.aoDebug ? 1 : 0,
			g_cfg.skyClouds ? 1 : 0,
			g_cfg.lightShafts,
			g_cfg.fogIntensity,
			g_cfg.atmosphere,
			g_cfg.shadowsQuality,
			g_cfg.shadowStrength,
			g_cfg.contactShadows ? 1 : 0,
			g_cfg.waterEnabled ? 1 : 0,
			g_cfg.wetRoads ? 1 : 0,
			g_cfg.rainRipples ? 1 : 0,
			g_cfg.ssrEnabled ? 1 : 0,
			g_cfg.carPbr ? 1 : 0,
			g_cfg.dynLights,
			g_cfg.foliageSss ? 1 : 0,
			g_cfg.weatherFx ? 1 : 0,
			g_cfg.envCubemap ? 1 : 0,
			g_cfg.autoNormals ? 1 : 0,
			g_cfg.ssgiEnabled ? 1 : 0,
			g_cfg.ssgiStrength,
			g_cfg.vehicleLights ? 1 : 0,
			RenderBackendName(g_cfg.backend),
			ReflexModeName(g_cfg.reflex),
			g_cfg.asyncPresent ? 1 : 0,
			g_cfg.vsync ? 1 : 0,
			g_cfg.nativeResolution ? 1 : 0,
			g_cfg.directRenderTargets ? 1 : 0,
			g_cfg.stateCache ? 1 : 0,
			g_cfg.smartManaged ? 1 : 0,
			g_cfg.compressedMipCache ? 1 : 0,
			g_cfg.hizCull ? 1 : 0,
			g_cfg.asyncScreenshot ? 1 : 0,
			fpsStr,
			g_cfg.bgFpsLimit,
			ScalingModeName(g_cfg.scaling),
			g_cfg.overlay ? 1 : 0,
			g_cfg.forceWindowed ? 1 : 0,
			g_cfg.windowUiFix ? 1 : 0,
			g_cfg.drawDistOverride ? 1 : 0,
			g_cfg.drawDist,
			g_cfg.fogDistOverride ? 1 : 0,
			g_cfg.fogDist,
			g_cfg.lodDistOverride ? 1 : 0,
			g_cfg.lodDistMult,
			g_cfg.timeOverride ? 1 : 0,
			g_cfg.timeHour,
			g_cfg.timeMinute,
			g_cfg.weatherOverride ? 1 : 0,
			g_cfg.weatherId,
			g_cfg.aspectOverride ? 1 : 0,
			g_cfg.aspectRatio,
			g_cfg.fovOverride ? 1 : 0,
			g_cfg.fovValue);
	} else {
		fprintf(f,
			"; ============================================================================\n"
			"; " MD_NAME " v" MD_VERSION " (Trilogy Remaster) - (c) 2026 " MD_AUTHOR "\n"
			"; Нативный D3D11 / DXGI Flip Model + Low-Latency Suite + Графика Trilogy\n"
			";\n"
			"; Подписывайся на автора (новости и обновления):\n"
			";   Telegram : " MD_TG_URL "\n"
			";   TikTok   : " MD_TIKTOK_URL "\n"
			";   YouTube  : " MD_YOUTUBE_URL "\n"
			"; Нашли баг, ошибку или хотите обсудить:\n"
			";   Discord  : " MD_DISCORD_URL "\n"
			";\n"
			"; Команды в SA-MP: /md on (вкл графику), /md off (выкл графику, оптимизации остаются)\n"
			"; Хоткеи: F11 (меню настроек), Alt+Enter (окно / borderless), Alt+F10 (HUD FPS и задержки)\n"
			"; ============================================================================\n\n"
			"[Graphics]\n"
			"; Активный пресет: standard | remaster | custom\n"
			"preset=%s\n"
			"; Главный тумблер всей кастомной графики (0 = выкл по дефолту [только оптимизации], 1 = вкл)\n"
			"; Переключение прямо в игре: /md on | /md off (или сохрани INI — применится за 0.25 сек)\n"
			"trilogy=%d\n"
			"; VGD 2024 Classic Lighting (все 23 погоды x 24ч): 0 = выкл, 1 = вкл\n"
			"classic_lighting=%d\n"
			"; Аппаратное 3D-сглаживание MSAA + A2C (0 = выкл, 2 = 2x, 4 = 4x; бритвенная чёткость, 0%% мыла!)\n"
			"msaa=%d\n"
			"; Анизотропная фильтрация 3D-текстур (1..16; убирает мыло на дорогах и стенах!)\n"
			"aniso=%d\n"
			"; Опциональный UE4 TAA (0 = выкл [рекомендуется с 4x MSAA], 1 = вкл)\n"
			"taa=%d\n"
			"; Лёгкая контрастная резкость (0.00..1.00)\n"
			"taa_sharpen=%.2f\n"
			"; Аналитический UE4 ACES Filmic Tonemapper + баланс белого 6250K: 0 = выкл, 1 = вкл\n"
			"tonemap=%d\n"
			"; Экспозиция (0.50..1.50; фиксированная предсказуемая экспозиция, 0 пересветов)\n"
			"exposure=%.2f\n"
			"; Насыщенность цвета (0.50..1.50)\n"
			"saturation=%.2f\n"
			"; 5-уровневый UE4 HDR Gaussian Bloom (0.00..1.50; только фары/фонари/солнце/короны)\n"
			"bloom=%.2f\n"
			"; Ambient Occlusion из Трилогии (UE4 GTAO): 0 = выкл, 1 = Low, 2 = Med, 3 = High\n"
			"ao=%d\n"
			"ao_strength=%.2f\n"
			"ao_radius=%.2f\n"
			"ao_bias=%.3f\n"
			"ao_thickness=%.2f\n"
			"ao_power=%.2f\n"
			"ao_fade_dist=%.1f\n"
			"ao_multibounce=%d\n"
			"ao_temporal=%d\n"
			"ao_debug=%d\n"
			"; Небо Трилогии, 2-слойные облака VGD, звёзды, солнце/луна, радуга и лучи солнца\n"
			"sky_clouds=%d\n"
			"light_shafts=%.2f\n"
			"; Двухслойный высотный туман Exponential Height Fog + VGD Moving Fog (0.00..1.50)\n"
			"fog=%.2f\n"
			"; Отражённый свет снизу (Uplighting), полусфера SkyLight и ночное зарево CityGlow (0.00..1.50)\n"
			"atmosphere=%.2f\n"
			"; 3-каскадные мягкие тени CSM (солнце и луна): 0 = выкл, 1 = 1024, 2 = 2048, 3 = 4096, 4 = 8192\n"
			"shadows=%d\n"
			"shadow_strength=%.3f\n"
			"contact_shadows=%d\n"
			"; Вода Трилогии (MI_Water_SA, анти-рябь горизонта, пена, подводный эффект)\n"
			"water=%d\n"
			"; Мокрый асфальт с лужами и круги от капель дождя на земле (M_WetRoads + M_RainDLSS)\n"
			"wet_roads=%d\n"
			"rain_ripples=%d\n"
			"; Темпоральные отражения SSR (вода, лужи, лак автомобилей)\n"
			"ssr=%d\n"
			"; ClearCoat на авто, динамический свет/IES-фары/короны, просвет листвы/кожи и погодные FX\n"
			"car_pbr=%d\n"
			"dyn_lights=%.2f\n"
			"foliage_sss=%d\n"
			"weather_fx=%d\n"
			"env_cubemap=%d\n"
			"auto_normals=%d\n"
			"ssgi=%d\n"
			"ssgi_strength=%.2f\n"
			"vehicle_lights=%d\n\n"
			"[Performance]\n"
			"; Графический бэкенд (при следующем запуске): d3d11 (быстрее) или d3d9\n"
			"backend=%s\n"
			"; Снижение задержки ввода (NVIDIA Reflex / ULL-DX11): off | on | boost (/md reflex)\n"
			"reflex=%s\n"
			"; Асинхронный поток вывода D3D11: 1 = вкл, 0 = выкл (/md async)\n"
			"async_present=%d\n"
			"; Вертикальная синхронизация: 0 = выкл, 1 = вкл (/md vsync)\n"
			"vsync=%d\n"
			"; Рендер в родном разрешении вывода в borderless (/md native)\n"
			"native_resolution=%d\n"
			"; Общие render targets при async_present=1\n"
			"direct_render_targets=%d\n"
			"; SSE2-кэш состояний D3D9 (/md cache)\n"
			"state_cache=%d\n"
			"; Умное обновление D3DPOOL_MANAGED текстур (/md managed)\n"
			"smart_managed=%d\n"
			"; Кэш сжатых DXT mip-уровней (при следующем запуске)\n"
			"compressed_mip_cache=%d\n"
			"; Автономный GPU->CPU Hi-Z Occlusion Culling (/md hiz)\n"
			"hiz_cull=%d\n"
			"; Мгновенные F8-скриншоты без фриза (/md shot)\n"
			"async_screenshot=%d\n"
			"; Точный лимит FPS: 0 = выкл, auto = Hz-3, или 20..1000 (/md fps)\n"
			"fps_limit=%s\n"
			"; Лимит FPS в фоне: 0 = выкл или 10..240 (/md bgfps)\n"
			"bg_fps_limit=%d\n\n"
			"[Display]\n"
			"; Масштабирование: stretch | aspect | integer (/md scale)\n"
			"scaling=%s\n"
			"; Минималистичный HUD телеметрии: 0 = выкл, 1 = вкл (/md hud или Alt+F10)\n"
			"overlay=%d\n"
			"; Принудительный оконный режим при старте (/md windowed или Alt+Enter)\n"
			"windowed=%d\n"
			"; Виртуальная проекция UI и мыши в окне и 4:3 (/md uifix)\n"
			"window_ui_fix=%d\n\n"
			"[World]\n"
			"; Прорисовка, туман, время, погода, растяг экрана и FOV (по умолчанию всё выкл — 0%% конфликтов)\n"
			"draw_dist_override=%d\n"
			"draw_dist=%.1f\n"
			"fog_dist_override=%d\n"
			"fog_dist=%.1f\n"
			"lod_dist_override=%d\n"
			"lod_dist_mult=%.2f\n"
			"time_override=%d\n"
			"time_hour=%d\n"
			"time_minute=%d\n"
			"weather_override=%d\n"
			"weather_id=%d\n"
			"aspect_override=%d\n"
			"aspect_ratio=%.2f\n"
			"fov_override=%d\n"
			"fov=%.1f\n\n"
			"[Language]\n"
			"; 0 = Русский, 1 = English (/md lang <ru|en>)\n"
			"english=0\n",
			GraphicsPresetName(g_cfg.preset),
			g_cfg.trilogyEnabled ? 1 : 0,
			g_cfg.classicLighting ? 1 : 0,
			g_cfg.msaaSamples,
			g_cfg.anisoLevel,
			g_cfg.taaQuality,
			g_cfg.taaSharpen,
			g_cfg.tonemapEnabled ? 1 : 0,
			g_cfg.exposure,
			g_cfg.saturation,
			g_cfg.bloomIntensity,
			g_cfg.aoQuality,
			g_cfg.aoStrength,
			g_cfg.aoRadius,
			g_cfg.aoBias,
			g_cfg.aoThickness,
			g_cfg.aoPower,
			g_cfg.aoFadeDist,
			g_cfg.aoMultiBounce ? 1 : 0,
			g_cfg.aoTemporal ? 1 : 0,
			g_cfg.aoDebug ? 1 : 0,
			g_cfg.skyClouds ? 1 : 0,
			g_cfg.lightShafts,
			g_cfg.fogIntensity,
			g_cfg.atmosphere,
			g_cfg.shadowsQuality,
			g_cfg.shadowStrength,
			g_cfg.contactShadows ? 1 : 0,
			g_cfg.waterEnabled ? 1 : 0,
			g_cfg.wetRoads ? 1 : 0,
			g_cfg.rainRipples ? 1 : 0,
			g_cfg.ssrEnabled ? 1 : 0,
			g_cfg.carPbr ? 1 : 0,
			g_cfg.dynLights,
			g_cfg.foliageSss ? 1 : 0,
			g_cfg.weatherFx ? 1 : 0,
			g_cfg.envCubemap ? 1 : 0,
			g_cfg.autoNormals ? 1 : 0,
			g_cfg.ssgiEnabled ? 1 : 0,
			g_cfg.ssgiStrength,
			g_cfg.vehicleLights ? 1 : 0,
			RenderBackendName(g_cfg.backend),
			ReflexModeName(g_cfg.reflex),
			g_cfg.asyncPresent ? 1 : 0,
			g_cfg.vsync ? 1 : 0,
			g_cfg.nativeResolution ? 1 : 0,
			g_cfg.directRenderTargets ? 1 : 0,
			g_cfg.stateCache ? 1 : 0,
			g_cfg.smartManaged ? 1 : 0,
			g_cfg.compressedMipCache ? 1 : 0,
			g_cfg.hizCull ? 1 : 0,
			g_cfg.asyncScreenshot ? 1 : 0,
			fpsStr,
			g_cfg.bgFpsLimit,
			ScalingModeName(g_cfg.scaling),
			g_cfg.overlay ? 1 : 0,
			g_cfg.forceWindowed ? 1 : 0,
			g_cfg.windowUiFix ? 1 : 0,
			g_cfg.drawDistOverride ? 1 : 0,
			g_cfg.drawDist,
			g_cfg.fogDistOverride ? 1 : 0,
			g_cfg.fogDist,
			g_cfg.lodDistOverride ? 1 : 0,
			g_cfg.lodDistMult,
			g_cfg.timeOverride ? 1 : 0,
			g_cfg.timeHour,
			g_cfg.timeMinute,
			g_cfg.weatherOverride ? 1 : 0,
			g_cfg.weatherId,
			g_cfg.aspectOverride ? 1 : 0,
			g_cfg.aspectRatio,
			g_cfg.fovOverride ? 1 : 0,
			g_cfg.fovValue);
	}
	if (g_cfg.preset == GraphicsPreset::Custom) {
		SaveCustomGraphicsSnapshot();
	}
	if (g_hasCustomSnap) {
		fprintf(f,
			"\n[CustomPreset]\n"
			"classic_lighting=%d\n"
			"msaa=%d\n"
			"aniso=%d\n"
			"taa=%d\n"
			"taa_sharpen=%.2f\n"
			"tonemap=%d\n"
			"exposure=%.2f\n"
			"saturation=%.2f\n"
			"bloom=%.2f\n"
			"ao=%d\n"
			"ao_strength=%.2f\n"
			"ao_radius=%.2f\n"
			"ao_bias=%.3f\n"
			"ao_thickness=%.2f\n"
			"ao_power=%.2f\n"
			"ao_fade_dist=%.1f\n"
			"ao_multibounce=%d\n"
			"ao_temporal=%d\n"
			"ao_debug=%d\n"
			"sky_clouds=%d\n"
			"light_shafts=%.2f\n"
			"fog=%.2f\n"
			"atmosphere=%.2f\n"
			"shadows=%d\n"
			"shadow_strength=%.3f\n"
			"contact_shadows=%d\n"
			"water=%d\n"
			"wet_roads=%d\n"
			"rain_ripples=%d\n"
			"ssr=%d\n"
			"car_pbr=%d\n"
			"dyn_lights=%.2f\n"
			"foliage_sss=%d\n"
			"weather_fx=%d\n"
			"env_cubemap=%d\n"
			"auto_normals=%d\n"
			"ssgi=%d\n"
			"ssgi_strength=%.2f\n"
			"vehicle_lights=%d\n",
			g_customSnap.classicLighting ? 1 : 0,
			g_customSnap.msaaSamples,
			g_customSnap.anisoLevel,
			g_customSnap.taaQuality,
			g_customSnap.taaSharpen,
			g_customSnap.tonemapEnabled ? 1 : 0,
			g_customSnap.exposure,
			g_customSnap.saturation,
			g_customSnap.bloomIntensity,
			g_customSnap.aoQuality,
			g_customSnap.aoStrength,
			g_customSnap.aoRadius,
			g_customSnap.aoBias,
			g_customSnap.aoThickness,
			g_customSnap.aoPower,
			g_customSnap.aoFadeDist,
			g_customSnap.aoMultiBounce ? 1 : 0,
			g_customSnap.aoTemporal ? 1 : 0,
			g_customSnap.aoDebug ? 1 : 0,
			g_customSnap.skyClouds ? 1 : 0,
			g_customSnap.lightShafts,
			g_customSnap.fogIntensity,
			g_customSnap.atmosphere,
			g_customSnap.shadowsQuality,
			g_customSnap.shadowStrength,
			g_customSnap.contactShadows ? 1 : 0,
			g_customSnap.waterEnabled ? 1 : 0,
			g_customSnap.wetRoads ? 1 : 0,
			g_customSnap.rainRipples ? 1 : 0,
			g_customSnap.ssrEnabled ? 1 : 0,
			g_customSnap.carPbr ? 1 : 0,
			g_customSnap.dynLights,
			g_customSnap.foliageSss ? 1 : 0,
			g_customSnap.weatherFx ? 1 : 0,
			g_customSnap.envCubemap ? 1 : 0,
			g_customSnap.autoNormals ? 1 : 0,
			g_customSnap.ssgiEnabled ? 1 : 0,
			g_customSnap.ssgiStrength,
			g_customSnap.vehicleLights ? 1 : 0);
	}
	finishWrite();
}

void ConfigLoad()
{
	char path[MAX_PATH];
	BuildIniPath(path, sizeof(path));

	FILE *f = nullptr;
	if (fopen_s(&f, path, "r") != 0 || !f) {
		// Never clobber an existing INI if it's transiently locked by another process/editor
		if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES)
			return;
		Log("Config: creating default '%s'", path);
		ConfigSave();
		ConfigNotifyChanged();
		return;
	}

	auto parseBool = [](const char *v) -> bool {
		return _stricmp(v, "1") == 0 || _stricmp(v, "true") == 0 ||
		       _stricmp(v, "on") == 0 || _stricmp(v, "yes") == 0;
	};
	auto clampF = [](float v, float lo, float hi) -> float {
		return (v < lo) ? lo : ((v > hi) ? hi : v);
	};

	bool hasPresetKey = false;
	bool inCustomSection = false;
	char line[512];
	while (fgets(line, sizeof(line), f)) {
		char *p = line;
		if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF)
			p += 3;
		TrimStr(p);
		if (!p[0] || p[0] == ';' || p[0] == '#') continue;
		if (p[0] == '[') {
			inCustomSection = (_stricmp(p, "[CustomPreset]") == 0);
			continue;
		}
		char *eq = strchr(p, '=');
		if (!eq) continue;
		*eq = 0;
		char *key = p;
		char *val = eq + 1;
		TrimStr(key);
		TrimStr(val);

		if (inCustomSection) {
			g_hasCustomSnap = true;
			if (_stricmp(key, "classic_lighting") == 0) g_customSnap.classicLighting = parseBool(val);
			else if (_stricmp(key, "msaa") == 0) { int n = atoi(val); g_customSnap.msaaSamples = (n >= 4) ? 4 : ((n >= 2) ? 2 : 0); }
			else if (_stricmp(key, "aniso") == 0) { int n = atoi(val); g_customSnap.anisoLevel = (n <= 1) ? 1 : (n > 16 ? 16 : n); }
			else if (_stricmp(key, "taa") == 0) g_customSnap.taaQuality = parseBool(val) ? 1 : 0;
			else if (_stricmp(key, "taa_sharpen") == 0) g_customSnap.taaSharpen = clampF((float)atof(val), 0.0f, 1.0f);
			else if (_stricmp(key, "tonemap") == 0) g_customSnap.tonemapEnabled = parseBool(val);
			else if (_stricmp(key, "exposure") == 0) g_customSnap.exposure = clampF((float)atof(val), 0.5f, 1.5f);
			else if (_stricmp(key, "saturation") == 0) g_customSnap.saturation = clampF((float)atof(val), 0.5f, 1.5f);
			else if (_stricmp(key, "bloom") == 0) g_customSnap.bloomIntensity = clampF((float)atof(val), 0.0f, 1.5f);
			else if (_stricmp(key, "ao") == 0) { int n = atoi(val); g_customSnap.aoQuality = (n < 0) ? 0 : (n > 3 ? 3 : n); }
			else if (_stricmp(key, "ao_strength") == 0) g_customSnap.aoStrength = clampF((float)atof(val), 0.0f, 2.0f);
			else if (_stricmp(key, "ao_radius") == 0) g_customSnap.aoRadius = clampF((float)atof(val), 0.15f, 3.0f);
			else if (_stricmp(key, "ao_bias") == 0) g_customSnap.aoBias = clampF((float)atof(val), 0.0f, 0.30f);
			else if (_stricmp(key, "ao_thickness") == 0) g_customSnap.aoThickness = clampF((float)atof(val), 0.0f, 1.0f);
			else if (_stricmp(key, "ao_power") == 0) g_customSnap.aoPower = clampF((float)atof(val), 0.5f, 3.0f);
			else if (_stricmp(key, "ao_fade_dist") == 0) g_customSnap.aoFadeDist = clampF((float)atof(val), 20.0f, 250.0f);
			else if (_stricmp(key, "ao_multibounce") == 0) g_customSnap.aoMultiBounce = parseBool(val);
			else if (_stricmp(key, "ao_temporal") == 0) g_customSnap.aoTemporal = parseBool(val);
			else if (_stricmp(key, "ao_debug") == 0) g_customSnap.aoDebug = parseBool(val);
			else if (_stricmp(key, "sky_clouds") == 0) g_customSnap.skyClouds = parseBool(val);
			else if (_stricmp(key, "light_shafts") == 0) g_customSnap.lightShafts = clampF((float)atof(val), 0.0f, 1.5f);
			else if (_stricmp(key, "fog") == 0) g_customSnap.fogIntensity = clampF((float)atof(val), 0.0f, 1.5f);
			else if (_stricmp(key, "atmosphere") == 0) g_customSnap.atmosphere = clampF((float)atof(val), 0.0f, 1.5f);
			else if (_stricmp(key, "shadows") == 0) { int n = atoi(val); g_customSnap.shadowsQuality = (n < 0) ? 0 : (n > 4 ? 4 : n); }
			else if (_stricmp(key, "shadow_strength") == 0) g_customSnap.shadowStrength = clampF((float)atof(val), 0.0f, 1.0f);
			else if (_stricmp(key, "contact_shadows") == 0) g_customSnap.contactShadows = parseBool(val);
			else if (_stricmp(key, "water") == 0) g_customSnap.waterEnabled = parseBool(val);
			else if (_stricmp(key, "wet_roads") == 0) g_customSnap.wetRoads = parseBool(val);
			else if (_stricmp(key, "rain_ripples") == 0) g_customSnap.rainRipples = parseBool(val);
			else if (_stricmp(key, "ssr") == 0) g_customSnap.ssrEnabled = parseBool(val);
			else if (_stricmp(key, "car_pbr") == 0) g_customSnap.carPbr = parseBool(val);
			else if (_stricmp(key, "dyn_lights") == 0) g_customSnap.dynLights = clampF((float)atof(val), 0.0f, 1.5f);
			else if (_stricmp(key, "foliage_sss") == 0) g_customSnap.foliageSss = parseBool(val);
			else if (_stricmp(key, "weather_fx") == 0) g_customSnap.weatherFx = parseBool(val);
			else if (_stricmp(key, "env_cubemap") == 0) g_customSnap.envCubemap = parseBool(val);
			else if (_stricmp(key, "auto_normals") == 0) g_customSnap.autoNormals = parseBool(val);
			else if (_stricmp(key, "ssgi") == 0) g_customSnap.ssgiEnabled = parseBool(val);
			else if (_stricmp(key, "ssgi_strength") == 0) g_customSnap.ssgiStrength = clampF((float)atof(val), 0.0f, 1.5f);
			else if (_stricmp(key, "vehicle_lights") == 0) g_customSnap.vehicleLights = parseBool(val);
			continue;
		}

		if (_stricmp(key, "english") == 0) {
			g_cfg.english = parseBool(val);
		} else if (_stricmp(key, "backend") == 0) {
			if (_stricmp(val, "d3d9") == 0 || _stricmp(val, "dx9") == 0 || strcmp(val, "0") == 0)
				g_cfg.backend = RenderBackend::D3D9;
			else
				g_cfg.backend = RenderBackend::D3D11;
		} else if (_stricmp(key, "reflex") == 0) {
			if (_stricmp(val, "off") == 0 || strcmp(val, "0") == 0) g_cfg.reflex = ReflexMode::Off;
			else if (_stricmp(val, "on") == 0 || strcmp(val, "1") == 0) g_cfg.reflex = ReflexMode::On;
			else g_cfg.reflex = ReflexMode::Boost;
		} else if (_stricmp(key, "async_present") == 0) {
			g_cfg.asyncPresent = parseBool(val);
		} else if (_stricmp(key, "vsync") == 0) {
			g_cfg.vsync = parseBool(val);
		} else if (_stricmp(key, "native_resolution") == 0) {
			g_cfg.nativeResolution = parseBool(val);
		} else if (_stricmp(key, "direct_render_targets") == 0) {
			g_cfg.directRenderTargets = parseBool(val);
		} else if (_stricmp(key, "state_cache") == 0) {
			g_cfg.stateCache = parseBool(val);
		} else if (_stricmp(key, "smart_managed") == 0) {
			g_cfg.smartManaged = parseBool(val);
		} else if (_stricmp(key, "compressed_mip_cache") == 0) {
			g_cfg.compressedMipCache = parseBool(val);
		} else if (_stricmp(key, "hiz_cull") == 0) {
			g_cfg.hizCull = parseBool(val);
		} else if (_stricmp(key, "async_screenshot") == 0) {
			g_cfg.asyncScreenshot = parseBool(val);
		} else if (_stricmp(key, "fps_limit") == 0) {
			if (_stricmp(val, "auto") == 0 || _stricmp(val, "vrr") == 0) g_cfg.fpsLimit = -1;
			else if (_stricmp(val, "off") == 0) g_cfg.fpsLimit = 0;
			else {
				int n = atoi(val);
				g_cfg.fpsLimit = (n <= 0) ? 0 : (n < 20 ? 20 : (n > 1000 ? 1000 : n));
			}
		} else if (_stricmp(key, "bg_fps_limit") == 0) {
			int n = atoi(val);
			g_cfg.bgFpsLimit = (n <= 0) ? 0 : (n < 10 ? 10 : (n > 240 ? 240 : n));
		} else if (_stricmp(key, "scaling") == 0) {
			if (_stricmp(val, "aspect") == 0) g_cfg.scaling = ScalingMode::Aspect;
			else if (_stricmp(val, "integer") == 0) g_cfg.scaling = ScalingMode::Integer;
			else g_cfg.scaling = ScalingMode::Stretch;
		} else if (_stricmp(key, "overlay") == 0) {
			g_cfg.overlay = parseBool(val);
		} else if (_stricmp(key, "windowed") == 0) {
			g_cfg.forceWindowed = parseBool(val);
		} else if (_stricmp(key, "window_ui_fix") == 0) {
			g_cfg.windowUiFix = parseBool(val);
		} else if (_stricmp(key, "preset") == 0) {
			hasPresetKey = true;
			if (_stricmp(val, "remaster") == 0 || strcmp(val, "1") == 0) g_cfg.preset = GraphicsPreset::Remaster;
			else if (_stricmp(val, "custom") == 0 || strcmp(val, "2") == 0) g_cfg.preset = GraphicsPreset::Custom;
			else g_cfg.preset = GraphicsPreset::Standard;
		} else if (_stricmp(key, "trilogy") == 0) {
			g_cfg.trilogyEnabled = parseBool(val);
		} else if (_stricmp(key, "classic_lighting") == 0) {
			g_cfg.classicLighting = parseBool(val);
		} else if (_stricmp(key, "msaa") == 0) {
			int n = atoi(val);
			if (n >= 4) g_cfg.msaaSamples = 4;
			else if (n >= 2) g_cfg.msaaSamples = 2;
			else g_cfg.msaaSamples = 0;
		} else if (_stricmp(key, "aniso") == 0) {
			int n = atoi(val);
			g_cfg.anisoLevel = (n <= 1) ? 1 : (n > 16 ? 16 : n);
		} else if (_stricmp(key, "taa") == 0) {
			g_cfg.taaQuality = parseBool(val) ? 1 : 0;
		} else if (_stricmp(key, "taa_sharpen") == 0) {
			g_cfg.taaSharpen = clampF((float)atof(val), 0.0f, 1.0f);
		} else if (_stricmp(key, "tonemap") == 0) {
			g_cfg.tonemapEnabled = parseBool(val);
		} else if (_stricmp(key, "exposure") == 0) {
			g_cfg.exposure = clampF((float)atof(val), 0.5f, 1.5f);
		} else if (_stricmp(key, "saturation") == 0) {
			g_cfg.saturation = clampF((float)atof(val), 0.5f, 1.5f);
		} else if (_stricmp(key, "bloom") == 0) {
			g_cfg.bloomIntensity = clampF((float)atof(val), 0.0f, 1.5f);
		} else if (_stricmp(key, "ao") == 0) {
			if (_stricmp(val, "off") == 0) g_cfg.aoQuality = 0;
			else if (_stricmp(val, "low") == 0) g_cfg.aoQuality = 1;
			else if (_stricmp(val, "med") == 0 || _stricmp(val, "medium") == 0) g_cfg.aoQuality = 2;
			else if (_stricmp(val, "high") == 0 || _stricmp(val, "ultra") == 0) g_cfg.aoQuality = 3;
			else {
				int n = atoi(val);
				g_cfg.aoQuality = (n < 0) ? 0 : (n > 3 ? 3 : n);
			}
		} else if (_stricmp(key, "ao_strength") == 0) {
			g_cfg.aoStrength = clampF((float)atof(val), 0.0f, 2.0f);
		} else if (_stricmp(key, "ao_radius") == 0) {
			g_cfg.aoRadius = clampF((float)atof(val), 0.15f, 3.0f);
		} else if (_stricmp(key, "ao_bias") == 0) {
			g_cfg.aoBias = clampF((float)atof(val), 0.0f, 0.30f);
		} else if (_stricmp(key, "ao_thickness") == 0) {
			g_cfg.aoThickness = clampF((float)atof(val), 0.0f, 1.0f);
		} else if (_stricmp(key, "ao_power") == 0) {
			g_cfg.aoPower = clampF((float)atof(val), 0.5f, 3.0f);
		} else if (_stricmp(key, "ao_fade_dist") == 0) {
			g_cfg.aoFadeDist = clampF((float)atof(val), 20.0f, 250.0f);
		} else if (_stricmp(key, "ao_multibounce") == 0) {
			g_cfg.aoMultiBounce = parseBool(val);
		} else if (_stricmp(key, "ao_temporal") == 0) {
			g_cfg.aoTemporal = parseBool(val);
		} else if (_stricmp(key, "ao_debug") == 0) {
			g_cfg.aoDebug = parseBool(val);
		} else if (_stricmp(key, "sky_clouds") == 0) {
			g_cfg.skyClouds = parseBool(val);
		} else if (_stricmp(key, "light_shafts") == 0) {
			g_cfg.lightShafts = clampF((float)atof(val), 0.0f, 1.5f);
		} else if (_stricmp(key, "fog") == 0) {
			g_cfg.fogIntensity = clampF((float)atof(val), 0.0f, 1.5f);
		} else if (_stricmp(key, "atmosphere") == 0) {
			g_cfg.atmosphere = clampF((float)atof(val), 0.0f, 1.5f);
		} else if (_stricmp(key, "shadows") == 0) {
			int n = atoi(val);
			g_cfg.shadowsQuality = (n < 0) ? 0 : (n > 4 ? 4 : n);
		} else if (_stricmp(key, "shadow_strength") == 0) {
			g_cfg.shadowStrength = clampF((float)atof(val), 0.0f, 1.0f);
		} else if (_stricmp(key, "contact_shadows") == 0) {
			g_cfg.contactShadows = parseBool(val);
		} else if (_stricmp(key, "water") == 0) {
			g_cfg.waterEnabled = parseBool(val);
		} else if (_stricmp(key, "wet_roads") == 0) {
			g_cfg.wetRoads = parseBool(val);
		} else if (_stricmp(key, "rain_ripples") == 0) {
			g_cfg.rainRipples = parseBool(val);
		} else if (_stricmp(key, "ssr") == 0) {
			g_cfg.ssrEnabled = parseBool(val);
		} else if (_stricmp(key, "car_pbr") == 0) {
			g_cfg.carPbr = parseBool(val);
		} else if (_stricmp(key, "dyn_lights") == 0) {
			g_cfg.dynLights = clampF((float)atof(val), 0.0f, 1.5f);
		} else if (_stricmp(key, "foliage_sss") == 0) {
			g_cfg.foliageSss = parseBool(val);
		} else if (_stricmp(key, "weather_fx") == 0) {
			g_cfg.weatherFx = parseBool(val);
		} else if (_stricmp(key, "env_cubemap") == 0) {
			g_cfg.envCubemap = parseBool(val);
		} else if (_stricmp(key, "auto_normals") == 0) {
			g_cfg.autoNormals = parseBool(val);
		} else if (_stricmp(key, "ssgi") == 0) {
			g_cfg.ssgiEnabled = parseBool(val);
		} else if (_stricmp(key, "ssgi_strength") == 0) {
			g_cfg.ssgiStrength = clampF((float)atof(val), 0.0f, 1.5f);
		} else if (_stricmp(key, "vehicle_lights") == 0) {
			g_cfg.vehicleLights = parseBool(val);
		} else if (_stricmp(key, "draw_dist_override") == 0) {
			g_cfg.drawDistOverride = parseBool(val);
		} else if (_stricmp(key, "draw_dist") == 0) {
			g_cfg.drawDist = clampF((float)atof(val), 100.0f, 3600.0f);
		} else if (_stricmp(key, "fog_dist_override") == 0) {
			g_cfg.fogDistOverride = parseBool(val);
		} else if (_stricmp(key, "fog_dist") == 0) {
			g_cfg.fogDist = clampF((float)atof(val), 0.0f, 3600.0f);
		} else if (_stricmp(key, "lod_dist_override") == 0) {
			g_cfg.lodDistOverride = parseBool(val);
		} else if (_stricmp(key, "lod_dist_mult") == 0) {
			g_cfg.lodDistMult = clampF((float)atof(val), 0.50f, 5.00f);
		} else if (_stricmp(key, "time_override") == 0) {
			g_cfg.timeOverride = parseBool(val);
		} else if (_stricmp(key, "time_hour") == 0) {
			int n = atoi(val);
			g_cfg.timeHour = (n < 0) ? 0 : (n > 23 ? 23 : n);
		} else if (_stricmp(key, "time_minute") == 0) {
			int n = atoi(val);
			g_cfg.timeMinute = (n < 0) ? 0 : (n > 59 ? 59 : n);
		} else if (_stricmp(key, "weather_override") == 0) {
			g_cfg.weatherOverride = parseBool(val);
		} else if (_stricmp(key, "weather_id") == 0) {
			int n = atoi(val);
			g_cfg.weatherId = (n < 0) ? 0 : (n > 45 ? 45 : n);
		} else if (_stricmp(key, "aspect_override") == 0) {
			g_cfg.aspectOverride = parseBool(val);
		} else if (_stricmp(key, "aspect_ratio") == 0) {
			g_cfg.aspectRatio = clampF((float)atof(val), 0.75f, 2.50f);
		} else if (_stricmp(key, "fov_override") == 0) {
			g_cfg.fovOverride = parseBool(val);
		} else if (_stricmp(key, "fov") == 0) {
			g_cfg.fovValue = clampF((float)atof(val), 50.0f, 115.0f);
		}
	}
	fclose(f);
	if (!hasPresetKey) {
		g_cfg.preset = g_cfg.trilogyEnabled ? GraphicsPreset::Remaster : GraphicsPreset::Standard;
	}
	if (g_cfg.preset == GraphicsPreset::Custom) {
		if (!g_hasCustomSnap) {
			SaveCustomGraphicsSnapshot();
		}
		g_cfg.trilogyEnabled = HasAnyTrilogyEffectEnabled(g_cfg);
	}
	if (g_cfg.preset == GraphicsPreset::Standard && !g_cfg.trilogyEnabled) {
		// Ensure individual graphics flags are cleanly zeroed in Standard so toggling 1 feature turns on ONLY that feature
		g_cfg.classicLighting = false;
		g_cfg.msaaSamples     = 0;
		g_cfg.anisoLevel      = 1;
		g_cfg.taaQuality      = 0;
		g_cfg.taaSharpen      = 0.0f;
		g_cfg.tonemapEnabled  = false;
		g_cfg.exposure        = 1.00f;
		g_cfg.saturation      = 1.00f;
		g_cfg.bloomIntensity  = 0.00f;
		g_cfg.aoQuality       = 0;
		g_cfg.aoStrength      = 0.00f;
		g_cfg.aoDebug         = false;
		g_cfg.skyClouds       = false;
		g_cfg.lightShafts     = 0.00f;
		g_cfg.fogIntensity    = 0.00f;
		g_cfg.atmosphere      = 0.00f;
		g_cfg.shadowsQuality  = 0;
		g_cfg.shadowStrength  = 0.00f;
		g_cfg.contactShadows  = false;
		g_cfg.waterEnabled    = false;
		g_cfg.wetRoads        = false;
		g_cfg.rainRipples     = false;
		g_cfg.ssrEnabled      = false;
		g_cfg.carPbr          = false;
		g_cfg.dynLights       = 0.00f;
		g_cfg.foliageSss      = false;
		g_cfg.weatherFx       = false;
		g_cfg.envCubemap      = false;
		g_cfg.autoNormals     = false;
		g_cfg.ssgiEnabled     = false;
		g_cfg.ssgiStrength    = 0.00f;
		g_cfg.vehicleLights   = false;
	}
	RecordIniWriteTime();

	char fpsStr[16];
	FormatFpsLimit(g_cfg.fpsLimit, fpsStr, sizeof(fpsStr));
	Log("Config: path='%s'", path);
	Log("Config: backend=%s, reflex=%s, async=%d, vsync=%d, cache=%d, managed=%d, hiz=%d, shot=%d, fps=%s, bgfps=%d, scale=%s, hud=%d, win=%d | ao=%d (str=%.2f, rad=%.2fm, bias=%.3f, thick=%.2f, pow=%.2f, fade=%.0fm, mb=%d, temp=%d, dbg=%d)",
	    RenderBackendName(g_cfg.backend), ReflexModeName(g_cfg.reflex),
	    g_cfg.asyncPresent ? 1 : 0, g_cfg.vsync ? 1 : 0, g_cfg.stateCache ? 1 : 0,
	    g_cfg.smartManaged ? 1 : 0, g_cfg.hizCull ? 1 : 0, g_cfg.asyncScreenshot ? 1 : 0,
	    fpsStr, g_cfg.bgFpsLimit, ScalingModeName(g_cfg.scaling),
	    g_cfg.overlay ? 1 : 0, g_cfg.forceWindowed ? 1 : 0,
	    g_cfg.aoQuality, g_cfg.aoStrength, g_cfg.aoRadius, g_cfg.aoBias,
	    g_cfg.aoThickness, g_cfg.aoPower, g_cfg.aoFadeDist,
	    g_cfg.aoMultiBounce ? 1 : 0, g_cfg.aoTemporal ? 1 : 0, g_cfg.aoDebug ? 1 : 0);
	ConfigNotifyChanged();
}
