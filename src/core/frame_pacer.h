// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
#pragma once

#include <windows.h>
#include <stdint.h>

bool IsPresentationForeground(HWND gameWindow);
double PresentationFpsLimit(UINT refreshHz, bool background);

// High-precision phase-locked dual-stage frame pacer:
// Uses Win10 CREATE_WAITABLE_TIMER_HIGH_RESOLUTION for coarse sleep (~0.5ms accuracy, zero CPU burn)
// followed by a tight QPC + _mm_pause() spin-wait for the final sub-millisecond (<0.01ms jitter).
//
// Stage 1 (PaceInput, Main Thread): assigns a drift-free monotonic target Present deadline and sleeps
// until (targetPresentQpc - adaptiveLead), preserving low input latency while giving game + render
// thread enough headroom to absorb 1% CPU/driver wakeup spikes.
// Stage 2 (PacePresent, Render Thread): measures actual input-to-Present CPU work, adapts lead time,
// and releases IDXGISwapChain::Present() on the exact targetPresentQpc tick for flat 1% low frametimes.
class FramePacer {
public:
	FramePacer();
	~FramePacer();

	void Reset();
	void Pace(double targetFps);

	int64_t PaceInput(double targetFps);
	void    PacePresent(int64_t targetPresentQpc, int64_t inputQpc, double targetFps);

private:
	static HANDLE CreateTimerHandle(bool &highResOut);
	void SleepUntilQpc(HANDLE timer, bool highRes, int64_t deadlineQpc, double spinMarginMs) const;

	HANDLE        m_inputTimer = nullptr;
	bool          m_inputHighRes = false;
	HANDLE        m_presentTimer = nullptr;
	bool          m_presentHighRes = false;
	LARGE_INTEGER m_freq = {};

	// Single-stage / Stage-1 (Main Thread owned)
	LONGLONG      m_nextDeadline = 0;
	int64_t       m_originQpc = 0;
	uint64_t      m_frameIndex = 0;
	double        m_lastTarget = 0.0;

	// Lock-free Stage-2 -> Stage-1 feedback & reset epoch
	volatile LONG64 m_leadTicks = 0;
	volatile LONG   m_resetGen = 0;

	// Stage-2 (Render Thread owned) rolling work-time peak window
	static constexpr int kWorkHistCap = 128;
	int64_t       m_workHist[kWorkHistCap] = {};
	int           m_workHistIdx = 0;
	int           m_workHistCount = 0;
	LONG          m_seenResetGen = 0;
};
