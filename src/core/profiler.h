// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
#pragma once

#include <windows.h>
#include <stdint.h>

enum ProfSyncReason : uint32_t {
	kProfSyncArena        = 1u << 0,
	kProfSyncReadbackSurf = 1u << 1,
	kProfSyncReadbackBuf  = 1u << 2,
	kProfSyncFrontBuf     = 1u << 3,
	kProfSyncOther        = 1u << 4,
};

struct FrameProfSample {
	uint64_t frameId = 0;

	// Main-thread timings (ms) & counters (written on GTA main thread while owning slot)
	float    gameMs       = 0.0f;
	float    preInputMs   = 0.0f; // previous Present exit -> MarkInputSampled (CGame::Process/Streaming/SA-MP)
	float    world3dMs    = 0.0f; // MarkInputSampled -> OnBefore2dStuff (ConstructRenderList/PreRender/RenderScene)
	float    ui2dMs       = 0.0f; // OnBefore2dStuff -> FinishPresent (Render2dStuff/HUD/nametags/3D text/CEF)
	float    betweenPresentsMs = -1.0f; // previous FinishPresent exit to this entry, including any pacing
	float    resCreateMs  = 0.0f;
	uint32_t resCreateCnt = 0;
	float    syncFlushMs  = 0.0f;
	uint32_t syncFlushCnt = 0;
	uint32_t syncReasons  = 0;
	float    paceMs       = 0.0f;
	float    reflexMs     = 0.0f;
	float    submitMs     = 0.0f;
	float    waitSlotMs   = 0.0f;
	float    presentMiscMs = 0.0f; // FinishPresent overhead outside Submit/WaitSlot

	// D3D9 API & GTA scene counters (main thread, populated only while ProfIsActive())
	uint32_t d9Draws3d    = 0;
	uint32_t d9Draws2d    = 0;
	uint32_t d9Prims3d    = 0;
	uint32_t d9Prims2d    = 0;
	uint32_t d9Dip        = 0;
	uint32_t d9Dp         = 0;
	uint32_t d9Dpup       = 0;
	uint32_t d9SetTex     = 0;
	uint32_t d9SetRs      = 0;
	uint32_t d9SetXform   = 0;
	uint32_t d9SetVsConst = 0;
	uint32_t d9SbApply    = 0;
	uint32_t d9LockBuf    = 0;
	uint32_t sceneVisEnt  = 0;
	uint32_t sceneVisLod  = 0;
	uint32_t sceneInvis   = 0;
	uint32_t scenePeds    = 0;
	uint32_t sceneVehs    = 0;
	uint32_t sceneObjs    = 0;

	// Render-thread timings (ms) & counters (written on D3D11 render thread while owning slot)
	float    execMs       = 0.0f;
	uint32_t draws        = 0;
	uint32_t upBuf        = 0;
	uint32_t upTex        = 0;
	uint32_t cbMaps       = 0;
	uint32_t psoCreates   = 0;
	uint32_t arenaKB      = 0;
	uint32_t cmdKB        = 0;
	float    postMs       = 0.0f;
	float    presMs       = 0.0f;
	float    gpuMs        = 0.0f;
	float    pcLatMs      = 0.0f;
	UINT     displayPresentCount = 0;
	UINT     displayRefreshCount = 0;
	float    dtMs         = 0.0f;
};

extern volatile LONG g_profActive;
extern volatile LONG g_profHasReport;

static inline bool ProfIsActive()
{
	// Plain aligned 32-bit read on x86 is atomic in hardware and avoids 14k+ LOCK CMPXCHG stalls/frame.
	return *static_cast<const volatile LONG *>(&g_profActive) != 0;
}

static inline int64_t ProfQpcNow()
{
	LARGE_INTEGER li = {};
	QueryPerformanceCounter(&li);
	return li.QuadPart;
}

float ProfTicksToMs(int64_t ticks);

// Lifecycle / control (called from /md prof)
void ProfStart(int durationSec);
void ProfStopAndFinalize();

// Per-slot scratchpad (slot 0 or 1, matches D3D11 ping-pong slots; zero lock contention)
FrameProfSample &ProfSlot(int slot);
void ProfResetSlotMain(int slot);
void ProfResetSlotRender(int slot);

// Called on Render Thread after SwapChain::Present() completes for `slot`
void ProfOnFrameComplete(int slot, uint64_t frameId, float dtMs);

// Polled from SampTick() on GTA main thread to print finished summary in chat
bool ProfPopChatReport(char *line1, size_t cap1, char *line2, size_t cap2);
