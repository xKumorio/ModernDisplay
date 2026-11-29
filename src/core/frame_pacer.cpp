// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
#include "frame_pacer.h"
#include "config.h"

#include <intrin.h>
#include <math.h>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

HANDLE FramePacer::CreateTimerHandle(bool &highResOut)
{
	highResOut = false;
	typedef HANDLE(WINAPI *CreateWaitableTimerExW_t)(LPSECURITY_ATTRIBUTES, LPCWSTR, DWORD, DWORD);
	HMODULE k32 = GetModuleHandleA("kernel32.dll");
	auto fnEx = k32 ? (CreateWaitableTimerExW_t)GetProcAddress(k32, "CreateWaitableTimerExW") : nullptr;
	HANDLE h = nullptr;
	if (fnEx) {
		h = fnEx(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
		if (h) {
			highResOut = true;
			return h;
		}
	}
	return CreateWaitableTimerW(nullptr, TRUE, nullptr);
}

FramePacer::FramePacer()
{
	QueryPerformanceFrequency(&m_freq);
	m_inputTimer   = CreateTimerHandle(m_inputHighRes);
	m_presentTimer = CreateTimerHandle(m_presentHighRes);
}

FramePacer::~FramePacer()
{
	if (m_inputTimer) {
		CloseHandle(m_inputTimer);
		m_inputTimer = nullptr;
	}
	if (m_presentTimer) {
		CloseHandle(m_presentTimer);
		m_presentTimer = nullptr;
	}
}

void FramePacer::Reset()
{
	m_nextDeadline = 0;
	m_originQpc = 0;
	m_frameIndex = 0;
	m_lastTarget = 0.0;
	InterlockedExchange64(&m_leadTicks, 0);
	InterlockedIncrement(&m_resetGen);
}

void FramePacer::SleepUntilQpc(HANDLE timer, bool highRes, int64_t deadlineQpc, double spinMarginMs) const
{
	LARGE_INTEGER now = {};
	QueryPerformanceCounter(&now);
	if (now.QuadPart >= deadlineQpc)
		return;

	(void)highRes;
	const int64_t spinMarginTicks = (int64_t)((double)m_freq.QuadPart * (spinMarginMs * 0.001));
	if (timer) {
		const int64_t rem = deadlineQpc - now.QuadPart;
		if (rem > spinMarginTicks) {
			const double sleepSec = (double)(rem - spinMarginTicks) / (double)m_freq.QuadPart;
			const LONGLONG due100ns = -(LONGLONG)(sleepSec * 10000000.0);
			if (due100ns < -1000) {
				LARGE_INTEGER li = {};
				li.QuadPart = due100ns;
				DWORD waitMs = (DWORD)(sleepSec * 1000.0) + 50u;
				if (waitMs < 50u) waitMs = 50u;
				if (SetWaitableTimer(timer, &li, 0, nullptr, nullptr, FALSE))
					WaitForSingleObject(timer, waitMs);
			}
		}
	}

	// Final sub-millisecond precision spin-wait (also wakes CPU core to C0 boost clock)
	for (;;) {
		QueryPerformanceCounter(&now);
		if (now.QuadPart >= deadlineQpc)
			break;
		_mm_pause();
	}
}

void FramePacer::Pace(double targetFps)
{
	if (targetFps <= 0.5 || m_freq.QuadPart <= 0) {
		m_nextDeadline = 0;
		m_lastTarget = 0.0;
		return;
	}

	LARGE_INTEGER now = {};
	QueryPerformanceCounter(&now);

	const LONGLONG intervalTicks = (LONGLONG)((double)m_freq.QuadPart / targetFps + 0.5);
	if (intervalTicks <= 0) return;

	if (m_nextDeadline == 0 || fabs(targetFps - m_lastTarget) > 0.01) {
		m_lastTarget = targetFps;
		m_nextDeadline = now.QuadPart + intervalTicks;
		return;
	}

	// If a frame hitch exceeded 1 interval, snap forward cleanly so we never burst-replay frames.
	if (now.QuadPart >= m_nextDeadline) {
		if (now.QuadPart - m_nextDeadline >= intervalTicks)
			m_nextDeadline = now.QuadPart + intervalTicks;
		else
			m_nextDeadline += intervalTicks;
		return;
	}

	SleepUntilQpc(m_inputTimer, m_inputHighRes, m_nextDeadline, m_inputHighRes ? 0.75 : 2.0);
	QueryPerformanceCounter(&now);

	// Advance deadline strictly by exact interval to eliminate cumulative timing drift
	m_nextDeadline += intervalTicks;
	if (now.QuadPart - m_nextDeadline > intervalTicks)
		m_nextDeadline = now.QuadPart + intervalTicks;
}

int64_t FramePacer::PaceInput(double targetFps)
{
	if (targetFps <= 0.5 || m_freq.QuadPart <= 0) {
		m_originQpc = 0;
		m_frameIndex = 0;
		m_lastTarget = 0.0;
		return 0;
	}

	const double intervalSec = 1.0 / targetFps;
	const double intervalMs  = intervalSec * 1000.0;
	const double minLeadMs   = fmin(2.75, 0.50 * intervalMs);
	const double maxLeadMs   = 0.80 * intervalMs;
	const int64_t minLeadTicks = (int64_t)((double)m_freq.QuadPart * (minLeadMs * 0.001) + 0.5);
	const int64_t maxLeadTicks = (int64_t)((double)m_freq.QuadPart * (maxLeadMs * 0.001) + 0.5);

	int64_t leadTicks = InterlockedCompareExchange64(&m_leadTicks, 0, 0);
	if (leadTicks < minLeadTicks) leadTicks = minLeadTicks;
	if (leadTicks > maxLeadTicks) leadTicks = maxLeadTicks;

	LARGE_INTEGER now = {};
	QueryPerformanceCounter(&now);

	if (m_originQpc == 0 || fabs(targetFps - m_lastTarget) > 0.01) {
		m_lastTarget = targetFps;
		m_originQpc = now.QuadPart + leadTicks;
		m_frameIndex = 0;
		return m_originQpc;
	}

	++m_frameIndex;
	int64_t targetPresentQpc = m_originQpc + (int64_t)((double)m_frameIndex * (double)m_freq.QuadPart * intervalSec + 0.5);

	// If a stall/GPU bottleneck already pushed us past this frame's Present deadline, resync forward cleanly.
	if (now.QuadPart >= targetPresentQpc) {
		m_originQpc = now.QuadPart + leadTicks;
		m_frameIndex = 0;
		return m_originQpc;
	}

	const int64_t wakeQpc = targetPresentQpc - leadTicks;
	if (now.QuadPart < wakeQpc)
		SleepUntilQpc(m_inputTimer, m_inputHighRes, wakeQpc, m_inputHighRes ? 0.50 : 1.50);

	return targetPresentQpc;
}

void FramePacer::PacePresent(int64_t targetPresentQpc, int64_t inputQpc, double targetFps)
{
	if (targetPresentQpc <= 0 || targetFps <= 0.5 || m_freq.QuadPart <= 0)
		return;

	const LONG gen = InterlockedCompareExchange(&m_resetGen, 0, 0);
	if (gen != m_seenResetGen) {
		m_seenResetGen = gen;
		m_workHistIdx = 0;
		m_workHistCount = 0;
		return;
	}

	LARGE_INTEGER now = {};
	QueryPerformanceCounter(&now);

	if (inputQpc > 0 && now.QuadPart > inputQpc) {
		const int64_t workTicks = now.QuadPart - inputQpc;
		const double maxValidSec = fmin(0.016, 1.5 / targetFps);
		const int64_t maxValidTicks = (int64_t)((double)m_freq.QuadPart * maxValidSec);
		if (workTicks <= maxValidTicks) {
			m_workHist[m_workHistIdx] = workTicks;
			m_workHistIdx = (m_workHistIdx + 1) % kWorkHistCap;
			if (m_workHistCount < kWorkHistCap) ++m_workHistCount;

			int64_t peakWork = 0;
			for (int i = 0; i < m_workHistCount; ++i) {
				if (m_workHist[i] > peakWork) peakWork = m_workHist[i];
			}
			const int64_t marginTicks = (int64_t)((double)m_freq.QuadPart * 0.00075 + 0.5);
			InterlockedExchange64(&m_leadTicks, peakWork + marginTicks);
		}
	}

	if (now.QuadPart < targetPresentQpc)
		SleepUntilQpc(m_presentTimer, m_presentHighRes, targetPresentQpc, m_presentHighRes ? 1.00 : 2.25);
}
bool IsPresentationForeground(HWND gameWindow)
{
	if (!gameWindow) return false;
	const HWND foreground = GetForegroundWindow();
	return foreground && (foreground == gameWindow ||
	       GetAncestor(foreground, GA_ROOTOWNER) == gameWindow);
}

double PresentationFpsLimit(UINT refreshHz, bool background)
{
	if (background && g_cfg.bgFpsLimit > 0) return g_cfg.bgFpsLimit;
	if (g_cfg.vsync && (g_cfg.fpsLimit <= 0 ||
	                   (refreshHz && static_cast<UINT>(g_cfg.fpsLimit) >= refreshHz))) return 0.0;
	if (g_cfg.fpsLimit < 0) return refreshHz > 40 ? refreshHz - 3 : 60.0;
	return g_cfg.fpsLimit;
}
