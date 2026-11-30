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

struct DisplayConfig {
	bool          english             = false; // [Language] 0 = Russian, 1 = English
	RenderBackend backend             = RenderBackend::D3D11; // d3d11 (default, fastest) or d3d9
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

	// [Graphics] Trilogy UE4 GTAO (3D-only, live INI hot-reload)
	int           aoQuality           = 2;     // 0=off, 1=low (half-res), 2=med (full-res), 3=high (4-slice full-res)
	float         aoStrength          = 1.00f; // 0.0..2.0
	float         aoRadius            = 0.85f; // meters (Trilogy 0.50m * RadiusScale 1.5)
	float         aoBias              = 0.04f; // horizon angle bias (0.0..0.30)
	float         aoThickness         = 0.45f; // UE4 r.GTAO.ThicknessBlend (0.0..1.0)
	float         aoPower             = 1.50f; // shadow contrast curve (Trilogy BP_InteriorPostProcess=1.5)
	float         aoFadeDist          = 100.0f;// meters (Trilogy: 100m fade dist)
	bool          aoMultiBounce       = true;  // Jimenez multi-bounce colored AO
	bool          aoTemporal          = true;  // temporal reprojection filter
	bool          aoDebug             = false; // 1 = visualize raw AO buffer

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
void        FormatFpsLimit(int v, char *buf, size_t cap);
