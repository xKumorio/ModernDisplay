// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
#include "profiler.h"
#include "profiler_stack.h"
#include "config.h"
#include "log.h"
#include "../gfx/hiz_culler.h"

#include <algorithm>
#include <stdio.h>
#include <string.h>
#include <vector>

volatile LONG g_profActive = 0;
volatile LONG g_profHasReport = 0;

namespace {

CRITICAL_SECTION             g_profCs = {};
bool                         g_profCsInit = false;
double                       g_invFreqMs = 0.0;
FrameProfSample              g_slots[2] = {};
std::vector<FrameProfSample> g_samples;
DWORD                        g_startTick = 0;
DWORD                        g_durationMs = 10000;
char                         g_chatLine1[220] = {};
char                         g_chatLine2[220] = {};

void EnsureInit()
{
	if (!g_profCsInit) {
		InitializeCriticalSection(&g_profCs);
		g_profCsInit = true;
	}
	if (g_invFreqMs <= 0.0) {
		LARGE_INTEGER f = {};
		QueryPerformanceFrequency(&f);
		g_invFreqMs = (f.QuadPart > 0) ? (1000.0 / (double)f.QuadPart) : 0.0;
	}
}

void FormatReasons(uint32_t mask, char *buf, size_t cap)
{
	buf[0] = 0;
	if (!mask) { strncpy_s(buf, cap, "-", _TRUNCATE); return; }
	auto append = [&](const char *s) {
		if (buf[0]) strncat_s(buf, cap, "+", _TRUNCATE);
		strncat_s(buf, cap, s, _TRUNCATE);
	};
	if (mask & kProfSyncArena)        append("arena");
	if (mask & kProfSyncReadbackSurf) append("rbSurf");
	if (mask & kProfSyncReadbackBuf)  append("rbBuf");
	if (mask & kProfSyncFrontBuf)     append("front");
	if (mask & kProfSyncOther)        append("other");
}

void FinalizeLocked()
{
	InterlockedExchange(&g_profActive, 0);
	const size_t n = g_samples.size();
	if (n < 5) {
		ProfStackReport(nullptr, 0);
		snprintf(g_chatLine1, sizeof(g_chatLine1), "Prof: too few frames (%u)", (unsigned)n);
		g_chatLine2[0] = 0;
		InterlockedExchange(&g_profHasReport, 1);
		Log("Prof: stopped (%u frames, too few for report)", (unsigned)n);
		return;
	}

	// Sort indices by dtMs descending (worst frames first)
	std::vector<size_t> order(n);
	for (size_t i = 0; i < n; ++i) order[i] = i;
	std::sort(order.begin(), order.end(), [](size_t a, size_t b) {
		return g_samples[a].dtMs > g_samples[b].dtMs;
	});

	const size_t k1Pct  = (n + 99u) / 100u;
	const size_t k01Pct = std::max<size_t>(1u, (n + 999u) / 1000u);

	double sumDt = 0, sumGame = 0, sumPreIn = 0, sumW3d = 0, sumUi2d = 0;
	double sumRes = 0, sumSync = 0, sumPace = 0, sumReflex = 0;
	double sumSubmit = 0, sumWait = 0, sumMisc = 0, sumExec = 0, sumPost = 0, sumPres = 0;
	double sumGpu = 0, sumPcLat = 0;
	size_t numGpu = 0;
	double sumDraws = 0, sumUpBuf = 0, sumUpTex = 0, sumCbMap = 0, sumArena = 0, sumCmdKB = 0;
	double sumD9Drw3d = 0, sumD9Drw2d = 0, sumD9Prm3d = 0, sumD9Prm2d = 0;
	double sumD9Dip = 0, sumD9Dp = 0, sumD9Dpup = 0;
	double sumD9Tex = 0, sumD9Rs = 0, sumD9Xf = 0, sumD9Vsc = 0, sumD9Sb = 0, sumD9Lock = 0;
	double sumVisEnt = 0, sumVisLod = 0, sumInvis = 0, sumPeds = 0, sumVehs = 0, sumObjs = 0;
	uint32_t maxVisEnt = 0, maxPeds = 0, maxVehs = 0, maxObjs = 0;
	uint32_t totSyncCnt = 0, totResCnt = 0, totPsoCnt = 0, allSyncReasons = 0;
	float maxGame = 0, maxPreIn = 0, maxW3d = 0, maxUi2d = 0, maxRes = 0, maxSync = 0, maxPace = 0, maxReflex = 0;
	float maxSubmit = 0, maxWait = 0, maxMisc = 0, maxExec = 0, maxPost = 0, maxPres = 0;
	uint32_t maxDraws = 0, maxArena = 0, maxUpTex = 0, maxCbMap = 0;
	size_t spikes6 = 0, spikes12 = 0, spikes20 = 0;
	double sumBetween = 0, worstBetween = 0;
	size_t numBetween = 0, numWorstBetween = 0;

	for (const auto &s : g_samples) {
		sumDt     += s.dtMs;
		sumGame   += s.gameMs;
		sumPreIn  += s.preInputMs;
		sumW3d    += s.world3dMs;
		sumUi2d   += s.ui2dMs;
		if (s.betweenPresentsMs >= 0) {
			sumBetween += s.betweenPresentsMs;
			++numBetween;
		}
		if (s.gpuMs > 0.0f) {
			sumGpu += s.gpuMs;
			sumPcLat += s.pcLatMs;
			++numGpu;
		}
		sumRes    += s.resCreateMs;
		sumSync   += s.syncFlushMs;
		sumPace   += s.paceMs;
		sumReflex += s.reflexMs;
		sumSubmit += s.submitMs;
		sumWait   += s.waitSlotMs;
		sumMisc   += s.presentMiscMs;
		sumExec   += s.execMs;
		sumPost   += s.postMs;
		sumPres   += s.presMs;
		sumDraws  += s.draws;
		sumUpBuf  += s.upBuf;
		sumUpTex  += s.upTex;
		sumCbMap  += s.cbMaps;
		sumArena  += s.arenaKB;
		sumCmdKB  += s.cmdKB;
		sumD9Drw3d += s.d9Draws3d;
		sumD9Drw2d += s.d9Draws2d;
		sumD9Prm3d += s.d9Prims3d;
		sumD9Prm2d += s.d9Prims2d;
		sumD9Dip   += s.d9Dip;
		sumD9Dp    += s.d9Dp;
		sumD9Dpup  += s.d9Dpup;
		sumD9Tex   += s.d9SetTex;
		sumD9Rs    += s.d9SetRs;
		sumD9Xf    += s.d9SetXform;
		sumD9Vsc   += s.d9SetVsConst;
		sumD9Sb    += s.d9SbApply;
		sumD9Lock  += s.d9LockBuf;
		sumVisEnt  += s.sceneVisEnt;
		sumVisLod  += s.sceneVisLod;
		sumInvis   += s.sceneInvis;
		sumPeds    += s.scenePeds;
		sumVehs    += s.sceneVehs;
		sumObjs    += s.sceneObjs;
		if (s.sceneVisEnt > maxVisEnt) maxVisEnt = s.sceneVisEnt;
		if (s.scenePeds   > maxPeds)   maxPeds   = s.scenePeds;
		if (s.sceneVehs   > maxVehs)   maxVehs   = s.sceneVehs;
		if (s.sceneObjs   > maxObjs)   maxObjs   = s.sceneObjs;
		totSyncCnt += s.syncFlushCnt;
		totResCnt  += s.resCreateCnt;
		totPsoCnt  += s.psoCreates;
		allSyncReasons |= s.syncReasons;

		if (s.gameMs       > maxGame)   maxGame   = s.gameMs;
		if (s.preInputMs   > maxPreIn)  maxPreIn  = s.preInputMs;
		if (s.world3dMs    > maxW3d)    maxW3d    = s.world3dMs;
		if (s.ui2dMs       > maxUi2d)   maxUi2d   = s.ui2dMs;
		if (s.resCreateMs  > maxRes)    maxRes    = s.resCreateMs;
		if (s.syncFlushMs  > maxSync)   maxSync   = s.syncFlushMs;
		if (s.paceMs       > maxPace)   maxPace   = s.paceMs;
		if (s.reflexMs     > maxReflex) maxReflex = s.reflexMs;
		if (s.submitMs     > maxSubmit) maxSubmit = s.submitMs;
		if (s.waitSlotMs   > maxWait)   maxWait   = s.waitSlotMs;
		if (s.presentMiscMs> maxMisc)   maxMisc   = s.presentMiscMs;
		if (s.execMs       > maxExec)   maxExec   = s.execMs;
		if (s.postMs       > maxPost)   maxPost   = s.postMs;
		if (s.presMs       > maxPres)   maxPres   = s.presMs;
		if (s.draws        > maxDraws)  maxDraws  = s.draws;
		if (s.arenaKB      > maxArena)  maxArena  = s.arenaKB;
		if (s.upTex        > maxUpTex)  maxUpTex  = s.upTex;
		if (s.cbMaps       > maxCbMap)  maxCbMap  = s.cbMaps;
		if (s.dtMs >= 6.0f)  ++spikes6;
		if (s.dtMs >= 12.0f) ++spikes12;
		if (s.dtMs >= 20.0f) ++spikes20;
	}

	double w1Dt = 0, w1Game = 0, w1PreIn = 0, w1W3d = 0, w1Ui2d = 0;
	double w1Res = 0, w1Sync = 0, w1Pace = 0, w1Reflex = 0;
	double w1Submit = 0, w1Wait = 0, w1Misc = 0, w1Exec = 0, w1Post = 0, w1Pres = 0;
	for (size_t i = 0; i < k1Pct; ++i) {
		const auto &s = g_samples[order[i]];
		w1Dt     += s.dtMs;
		w1Game   += s.gameMs;
		w1PreIn  += s.preInputMs;
		w1W3d    += s.world3dMs;
		w1Ui2d   += s.ui2dMs;
		if (s.betweenPresentsMs >= 0) {
			worstBetween += s.betweenPresentsMs;
			++numWorstBetween;
		}
		w1Res    += s.resCreateMs;
		w1Sync   += s.syncFlushMs;
		w1Pace   += s.paceMs;
		w1Reflex += s.reflexMs;
		w1Submit += s.submitMs;
		w1Wait   += s.waitSlotMs;
		w1Misc   += s.presentMiscMs;
		w1Exec   += s.execMs;
		w1Post   += s.postMs;
		w1Pres   += s.presMs;
	}
	double w01Dt = 0;
	for (size_t i = 0; i < k01Pct; ++i) w01Dt += g_samples[order[i]].dtMs;

	const double invN  = 1.0 / (double)n;
	const double invW1 = 1.0 / (double)k1Pct;
	const double avgDt   = sumDt * invN;
	const double low1Dt  = w1Dt * invW1;
	const double low01Dt = w01Dt / (double)k01Pct;
	const double avgFps   = (avgDt   > 0.01) ? (1000.0 / avgDt)   : 0.0;
	const double low1Fps  = (low1Dt  > 0.01) ? (1000.0 / low1Dt)  : 0.0;
	const double low01Fps = (low01Dt > 0.01) ? (1000.0 / low01Dt) : 0.0;
	const float  p50Dt    = g_samples[order[n / 2]].dtMs;
	const float  p95Dt    = g_samples[order[n / 20]].dtMs;
	const float  p99Dt    = g_samples[order[n / 100]].dtMs;
	const float  maxDt    = g_samples[order[0]].dtMs;

	char reasonsBuf[64];
	FormatReasons(allSyncReasons, reasonsBuf, sizeof(reasonsBuf));

	Log("==================== ModernDisplay Profiler Report ====================");
	Log("Prof CFG: backend=%s async=%d reflex=%s fpsLimit=%d ao=%d aa=%d ssr=%d gi=%.2f bloom=%.2f tm=%d af=%d",
	    RenderBackendName(g_cfg.backend), g_cfg.asyncPresent ? 1 : 0, ReflexModeName(g_cfg.reflex),
	    g_cfg.fpsLimit, g_cfg.aoQuality, g_cfg.aaQuality, g_cfg.ssrQuality,
	    g_cfg.giStrength, g_cfg.bloomStrength, g_cfg.tonemapMode, g_cfg.anisotropy);
	Log("Prof FPS: frames=%u | avg=%.1f FPS (%.2fms) | 1%%LOW=%.1f FPS (%.2fms) | 0.1%%LOW=%.1f FPS (%.2fms)",
	    (unsigned)n, avgFps, avgDt, low1Fps, low1Dt, low01Fps, low01Dt);
	UINT lastPresent = 0, lastRefresh = 0;
	unsigned sameRefresh = 0, nextRefresh = 0, lateRefresh = 0, skipped = 0, statsSamples = 0;
	for (const auto &sample : g_samples) {
		if (!sample.displayPresentCount) {
			lastPresent = 0;
			continue;
		}
		++statsSamples;
		if (lastPresent && sample.displayPresentCount > lastPresent &&
		    sample.displayRefreshCount >= lastRefresh) {
			const UINT presents = sample.displayPresentCount - lastPresent;
			const UINT refreshes = sample.displayRefreshCount - lastRefresh;
			if (presents == 1) {
				if (refreshes == 0) ++sameRefresh;
				else if (refreshes == 1) ++nextRefresh;
				else ++lateRefresh;
			} else skipped += presents - 1;
		}
		lastPresent = sample.displayPresentCount;
		lastRefresh = sample.displayRefreshCount;
	}
	Log("Prof DISPLAY: vsync=%d DXGI samples=%u consecutive presents by refresh gap: 0=%u 1=%u 2+=%u | unobserved=%u",
	    g_cfg.vsync ? 1 : 0, statsSamples, sameRefresh, nextRefresh, lateRefresh, skipped);
	Log("Prof DIST: p50=%.2fms p95=%.2fms p99=%.2fms max=%.2fms | spikes: >=6ms:%u >=12ms:%u >=20ms:%u",
	    p50Dt, p95Dt, p99Dt, maxDt, (unsigned)spikes6, (unsigned)spikes12, (unsigned)spikes20);
	Log("Prof AVG(ms):  game=%.2f (res=%.2f sync=%.2f) pace=%.2f reflex=%.2f submit=%.2f waitSlot=%.2f misc=%.2f | rt: exec=%.2f post=%.2f pres=%.2f",
	    sumGame * invN, sumRes * invN, sumSync * invN, sumPace * invN, sumReflex * invN,
	    sumSubmit * invN, sumWait * invN, sumMisc * invN, sumExec * invN, sumPost * invN, sumPres * invN);
	Log("Prof 1%%W(ms): game=%.2f (res=%.2f sync=%.2f) pace=%.2f reflex=%.2f submit=%.2f waitSlot=%.2f misc=%.2f | rt: exec=%.2f post=%.2f pres=%.2f",
	    w1Game * invW1, w1Res * invW1, w1Sync * invW1, w1Pace * invW1, w1Reflex * invW1,
	    w1Submit * invW1, w1Wait * invW1, w1Misc * invW1, w1Exec * invW1, w1Post * invW1, w1Pres * invW1);
	Log("Prof MAX(ms):  game=%.2f (res=%.2f sync=%.2f) pace=%.2f reflex=%.2f submit=%.2f waitSlot=%.2f misc=%.2f | rt: exec=%.2f post=%.2f pres=%.2f",
	    maxGame, maxRes, maxSync, maxPace, maxReflex, maxSubmit, maxWait, maxMisc, maxExec, maxPost, maxPres);
	Log("Prof PHASE(ms): avg preIn=%.2f world3d=%.2f ui2d=%.2f | 1%%W preIn=%.2f world3d=%.2f ui2d=%.2f | max preIn=%.2f world3d=%.2f ui2d=%.2f | gpu=%.2f pcLat=%.2f",
	    sumPreIn * invN, sumW3d * invN, sumUi2d * invN,
	    w1PreIn * invW1, w1W3d * invW1, w1Ui2d * invW1,
	    maxPreIn, maxW3d, maxUi2d,
	    numGpu ? (sumGpu / (double)numGpu) : 0.0, numGpu ? (sumPcLat / (double)numGpu) : 0.0);
	Log("Prof D3D9: avg draws3d=%.0f draws2d=%.0f (prims3d=%.0f prims2d=%.0f) | dip=%.0f dp=%.0f dpup=%.0f | tex=%.0f rs=%.0f xf=%.0f vsc=%.0f sb=%.0f lock=%.0f",
	    sumD9Drw3d * invN, sumD9Drw2d * invN, sumD9Prm3d * invN, sumD9Prm2d * invN,
	    sumD9Dip * invN, sumD9Dp * invN, sumD9Dpup * invN,
	    sumD9Tex * invN, sumD9Rs * invN, sumD9Xf * invN, sumD9Vsc * invN, sumD9Sb * invN, sumD9Lock * invN);
	Log("Prof SCENE: avg visEnt=%.0f(max %u) visLod=%.0f invis=%.0f | pools: peds=%.0f(max %u) vehs=%.0f(max %u) objs=%.0f(max %u)",
	    sumVisEnt * invN, maxVisEnt, sumVisLod * invN, sumInvis * invN,
	    sumPeds * invN, maxPeds, sumVehs * invN, maxVehs, sumObjs * invN, maxObjs);
	Log("Prof WORK: avg draws=%.0f(max %u) upBuf=%.1f upTex=%.1f(max %u) cbMap=%.0f(max %u) arena=%.0fKB(max %uKB) cmd=%.0fKB | tot: sync=%u(%s) res=%u pso=%u",
	    sumDraws * invN, maxDraws, sumUpBuf * invN, sumUpTex * invN, maxUpTex,
	    sumCbMap * invN, maxCbMap, sumArena * invN, maxArena, sumCmdKB * invN, totSyncCnt, reasonsBuf, totResCnt, totPsoCnt);
	{
		HiZStats hs = HiZGetStats(false);
		if (hs.hookInstalled) {
			const uint64_t totTested = hs.testedTotal + hs.testedAtomic + hs.testedFx;
			const uint64_t totCulled = hs.culledTotal + hs.culledAtomic + hs.culledFx;
			double pct = totTested ? (100.0 * (double)totCulled / (double)totTested) : 0.0;
			Log("Prof HIZ: enabled=%d activeFrames=%u/%u skipMotion=%u | culled=%llu/%llu (%.1f%%) | byType: Bld=%llu/%llu Veh=%llu/%llu Ped=%llu/%llu Obj=%llu/%llu Atom=%llu/%llu Fx=%llu/%llu | skip: minDist=%llu uninst=%llu nearPl=%llu edge=%llu",
			    g_cfg.hizCull ? 1 : 0, hs.activeFrames, (unsigned)n, hs.skipMotion,
			    (unsigned long long)totCulled, (unsigned long long)totTested, pct,
			    (unsigned long long)hs.culledByType[1], (unsigned long long)hs.testedByType[1],
			    (unsigned long long)hs.culledByType[2], (unsigned long long)hs.testedByType[2],
			    (unsigned long long)hs.culledByType[3], (unsigned long long)hs.testedByType[3],
			    (unsigned long long)hs.culledByType[4], (unsigned long long)hs.testedByType[4],
			    (unsigned long long)hs.culledAtomic, (unsigned long long)hs.testedAtomic,
			    (unsigned long long)hs.culledFx, (unsigned long long)hs.testedFx,
			    (unsigned long long)hs.skipMinDist, (unsigned long long)hs.skipUninst,
			    (unsigned long long)hs.skipNearPlane, (unsigned long long)hs.skipNearEdge);
		}
	}

	const size_t topSpikes = std::min<size_t>(15u, n);
	uint64_t spikeFrames[15] = {};
	if (numBetween) {
		Log("Prof MAIN: elapsed outside Present avg=%.2fms worst1%%=%.2fms valid=%u/%u (includes pacing; game is the post-input subset)",
		    sumBetween / numBetween, numWorstBetween ? worstBetween / numWorstBetween : -1.0,
		    (unsigned)numBetween, (unsigned)n);
	}
	for (size_t i = 0; i < topSpikes; ++i) {
		const auto &s = g_samples[order[i]];
		spikeFrames[i] = s.frameId;
		char rbuf[48];
		FormatReasons(s.syncReasons, rbuf, sizeof(rbuf));
		Log("Prof SPIKE #%02u: dt=%.2fms | main: game=%.2f(res=%.2fx%u sync=%.2fx%u[%s]) pace=%.2f reflex=%.2f sub=%.2f wait=%.2f misc=%.2f | rt: exec=%.2f(drw=%u uB=%u uT=%u cb=%u pso=%u ar=%uKB) post=%.2f pres=%.2f | outsidePresent=%.2f",
		    (unsigned)(i + 1), s.dtMs, s.gameMs, s.resCreateMs, s.resCreateCnt,
		    s.syncFlushMs, s.syncFlushCnt, rbuf, s.paceMs, s.reflexMs, s.submitMs, s.waitSlotMs, s.presentMiscMs,
		    s.execMs, s.draws, s.upBuf, s.upTex, s.cbMaps, s.psoCreates, s.arenaKB, s.postMs, s.presMs, s.betweenPresentsMs);
	}
	ProfStackReport(spikeFrames, topSpikes);
	Log("=======================================================================");

	snprintf(g_chatLine1, sizeof(g_chatLine1),
	         "Prof (%u fr): AVG %.0f FPS | 1%% LOW %.0f (%.1fms) | MAX %.1fms | spikes>=12ms: %u",
	         (unsigned)n, avgFps, low1Fps, low1Dt, maxDt, (unsigned)spikes12);
	snprintf(g_chatLine2, sizeof(g_chatLine2),
	         "1%%W: game=%.1f res=%.1f sync=%.1f pace=%.1f rfx=%.1f wait=%.1f exec=%.1f pres=%.1f (log saved)",
	         w1Game * invW1, w1Res * invW1, w1Sync * invW1, w1Pace * invW1, w1Reflex * invW1,
	         w1Wait * invW1, w1Exec * invW1, w1Pres * invW1);
	InterlockedExchange(&g_profHasReport, 1);
	g_samples.clear();
}

} // namespace

float ProfTicksToMs(int64_t ticks)
{
	if (ticks <= 0) return 0.0f;
	if (g_invFreqMs <= 0.0) {
		LARGE_INTEGER f = {};
		QueryPerformanceFrequency(&f);
		g_invFreqMs = (f.QuadPart > 0) ? (1000.0 / (double)f.QuadPart) : 0.0;
	}
	return (float)((double)ticks * g_invFreqMs);
}

void ProfStart(int durationSec)
{
	EnsureInit();
	if (durationSec < 3) durationSec = 3;
	if (durationSec > 60) durationSec = 60;
	EnterCriticalSection(&g_profCs);
	g_samples.clear();
	g_samples.reserve((size_t)durationSec * 400u);
	g_slots[0] = {};
	g_slots[1] = {};
	g_startTick = GetTickCount();
	g_durationMs = (DWORD)durationSec * 1000u;
	g_chatLine1[0] = 0;
	g_chatLine2[0] = 0;
	(void)HiZGetStats(true);
	ProfStackStart(g_durationMs);
	InterlockedExchange(&g_profHasReport, 0);
	InterlockedExchange(&g_profActive, 1);
	LeaveCriticalSection(&g_profCs);
	Log("Prof: capture started (%ds)", durationSec);
}

void ProfStopAndFinalize()
{
	EnsureInit();
	EnterCriticalSection(&g_profCs);
	if (ProfIsActive())
		FinalizeLocked();
	LeaveCriticalSection(&g_profCs);
}

FrameProfSample &ProfSlot(int slot)
{
	return g_slots[slot & 1];
}

void ProfResetSlotMain(int slot)
{
	FrameProfSample &s = g_slots[slot & 1];
	s.frameId = 0;
	s.gameMs = 0.0f;
	s.preInputMs = 0.0f;
	s.world3dMs = 0.0f;
	s.ui2dMs = 0.0f;
	s.betweenPresentsMs = -1.0f;
	s.resCreateMs = 0.0f;
	s.resCreateCnt = 0;
	s.syncFlushMs = 0.0f;
	s.syncFlushCnt = 0;
	s.syncReasons = 0;
	s.paceMs = 0.0f;
	s.reflexMs = 0.0f;
	s.submitMs = 0.0f;
	s.waitSlotMs = 0.0f;
	s.presentMiscMs = 0.0f;
	s.d9Draws3d = 0;
	s.d9Draws2d = 0;
	s.d9Prims3d = 0;
	s.d9Prims2d = 0;
	s.d9Dip = 0;
	s.d9Dp = 0;
	s.d9Dpup = 0;
	s.d9SetTex = 0;
	s.d9SetRs = 0;
	s.d9SetXform = 0;
	s.d9SetVsConst = 0;
	s.d9SbApply = 0;
	s.d9LockBuf = 0;
	s.sceneVisEnt = 0;
	s.sceneVisLod = 0;
	s.sceneInvis = 0;
	s.scenePeds = 0;
	s.sceneVehs = 0;
	s.sceneObjs = 0;
}

void ProfResetSlotRender(int slot)
{
	FrameProfSample &s = g_slots[slot & 1];
	s.execMs = 0.0f;
	s.draws = 0;
	s.upBuf = 0;
	s.upTex = 0;
	s.cbMaps = 0;
	s.psoCreates = 0;
	s.arenaKB = 0;
	s.cmdKB = 0;
	s.postMs = 0.0f;
	s.presMs = 0.0f;
	s.gpuMs = 0.0f;
	s.pcLatMs = 0.0f;
	s.displayPresentCount = 0;
	s.displayRefreshCount = 0;
	s.dtMs = 0.0f;
}

void ProfOnFrameComplete(int slot, uint64_t frameId, float dtMs)
{
	if (!ProfIsActive()) return;
	EnsureInit();
	EnterCriticalSection(&g_profCs);
	if (ProfIsActive()) {
		FrameProfSample copy = g_slots[slot & 1];
		copy.frameId = frameId;
		copy.dtMs = dtMs;
		if (g_samples.size() < 40000u)
			g_samples.push_back(copy);
		if ((GetTickCount() - g_startTick) >= g_durationMs)
			FinalizeLocked();
	}
	LeaveCriticalSection(&g_profCs);
}

bool ProfPopChatReport(char *line1, size_t cap1, char *line2, size_t cap2)
{
	if (InterlockedCompareExchange(&g_profHasReport, 0, 0) == 0)
		return false;
	EnsureInit();
	EnterCriticalSection(&g_profCs);
	bool ok = (InterlockedExchange(&g_profHasReport, 0) != 0);
	if (ok) {
		strncpy_s(line1, cap1, g_chatLine1, _TRUNCATE);
		strncpy_s(line2, cap2, g_chatLine2, _TRUNCATE);
	}
	LeaveCriticalSection(&g_profCs);
	return ok;
}
