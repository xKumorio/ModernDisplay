// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Autonomous GPU->CPU Hi-Z Occlusion Culling for GTA:SA 1.0 US (zero dependencies on external mods,
// 100% FLA / Arizona RP / SA-MP compatible via CEntity::GetColModel + RpAtomic visual sphere union).
#pragma once

#include <windows.h>
#include <stdint.h>

constexpr UINT kHiZBaseW  = 128;
constexpr UINT kHiZBaseH  = 72;
constexpr int  kHiZLevels = 7; // 128x72, 64x36, 32x18, 16x9, 8x5, 4x3, 2x2

struct HiZFrameMeta {
	uint64_t frameId = 0;
	float    viewProj[16] = {};
	float    camPos[3] = {};
	float    camFwd[3] = {};
	float    camRight[3] = {};
	float    nearZ = 0.3f;
	float    farZ  = 1000.0f;
	float    projScaleX = 0.0f;
	float    projScaleY = 0.0f;
	bool     inInterior = false;
	bool     valid = false;
};

struct HiZStats {
	uint64_t testedTotal     = 0;
	uint64_t culledTotal     = 0;
	uint64_t testedByType[5] = {}; // 1=Building, 2=Vehicle, 3=Ped, 4=Object
	uint64_t culledByType[5] = {};
	uint64_t testedAtomic    = 0;  // Direct AtomicDefaultRenderCallBack (SA-MP SetObjectMaterial / alpha / props)
	uint64_t culledAtomic    = 0;
	uint64_t testedFx        = 0;  // Particle systems (FxSystem_c::IsVisible -> FxFrustumInfo_c::IsCollision)
	uint64_t culledFx        = 0;
	uint64_t skipMinDist     = 0;
	uint64_t skipUninst      = 0;
	uint64_t skipNearPlane   = 0;
	uint64_t skipNearEdge    = 0;
	uint32_t testedLast      = 0;
	uint32_t culledLast      = 0;
	uint32_t activeFrames    = 0;
	uint32_t skipMotion      = 0;
	bool     hookInstalled   = false;
	bool     atomicHooked    = false;
	bool     fxHooked        = false;
	bool     activeNow       = false;
};

// Called once on the game thread when D3D11 backend initializes (safe to call repeatedly).
void HiZInstallHook();

// Called on the D3D11 render thread when an async staging Hi-Z buffer becomes ready (MAP_DO_NOT_WAIT).
void HiZPublishBase(const float *srcRows, UINT rowPitchBytes, const HiZFrameMeta &meta);

// Called on the render thread when Hi-Z should pause (interior, menu, Reset, disabled).
void HiZInvalidate();

// Called on the game thread once per frame once the current scene view+proj matrices are known (before RenderScene).
void HiZBeginFrame(uint64_t curFrameId, const float curViewMat[16], const float curProjMat[16],
                   bool inInterior, bool frontEnd);

// Temporarily pauses/resumes culling on the game thread (e.g. while rendering off-screen water/env RTs).
void HiZSetPaused(bool paused);

// Tracks D3DRS_ZENABLE and main scene camera match for safe direct RpAtomic culling.
void HiZSetZTestEnabled(bool enabled);
void HiZSetMainCameraActive(bool active);

// Called on the game thread at Present to snapshot per-frame counters.
void HiZEndFrame();

// Returns current stats snapshot; if resetTotals is true, resets profiler-window totals.
HiZStats HiZGetStats(bool resetTotals = false);
