// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
#include <windows.h>
#include <d3d9.h>
#include <intrin.h>
#include <algorithm>
#include <math.h>
#include <stdio.h>
#include <string.h>

#pragma intrinsic(_ReturnAddress)

#include "core/config.h"
#include "core/frame_pacer.h"
#include "core/log.h"
#include "core/patch.h"
#include "gfx/d3d9_proxy.h"
#include "ui/settings_menu.h"

typedef HRESULT(WINAPI *Direct3DCreate9Ex_t)(UINT, IDirect3D9Ex **);
typedef HMODULE(WINAPI *LoadLibraryA_t)(LPCSTR);
typedef FARPROC(WINAPI *GetProcAddress_t)(HMODULE, LPCSTR);
typedef BOOL(WINAPI *ClipCursor_t)(const RECT *);
typedef BOOL(WINAPI *ScreenToClient_t)(HWND, LPPOINT);
typedef BOOL(WINAPI *ClientToScreen_t)(HWND, LPPOINT);
typedef LRESULT(WINAPI *DispatchMessageA_t)(const MSG *);
typedef LRESULT(WINAPI *DispatchMessageW_t)(const MSG *);
typedef int(WINAPI *MultiByteToWideChar_t)(UINT, DWORD, LPCCH, int, LPWSTR, int);
typedef void(WINAPI *RaiseException_t)(DWORD, DWORD, DWORD, const ULONG_PTR *);

static bool IsWindows10OrNewer()
{
	typedef LONG(WINAPI *RtlGetVersion_t)(OSVERSIONINFOEXW *);
	HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
	if (!ntdll) return false;
	auto fn = (RtlGetVersion_t)GetProcAddress(ntdll, "RtlGetVersion");
	if (!fn) return false;
	OSVERSIONINFOEXW vi = {};
	vi.dwOSVersionInfoSize = sizeof(vi);
	return fn(&vi) == 0 && vi.dwMajorVersion >= 10;
}

static Direct3DCreate9_t   g_origDirect3DCreate9 = nullptr;
static Direct3DCreate9Ex_t g_fnDirect3DCreate9Ex = nullptr;
static LoadLibraryA_t      g_origLoadLibraryA = nullptr;
static GetProcAddress_t    g_origGetProcAddress = nullptr;
static SetCursorPos_t      g_origSetCursorPos = nullptr;
static ClipCursor_t        g_origClipCursor = nullptr;
static GetClientRect_t     g_origGetClientRect = nullptr;
static ScreenToClient_t    g_origScreenToClient = nullptr;
static ClientToScreen_t    g_origClientToScreen = nullptr;
static DispatchMessageA_t  g_origDispatchMessageA = nullptr;
static DispatchMessageW_t  g_origDispatchMessageW = nullptr;
static MultiByteToWideChar_t g_origMultiByteToWideChar = nullptr;
static RaiseException_t    g_origRaiseException = nullptr;
static bool                g_d3d9Hooked = false;
static bool                g_d3d9Incompatible = false;
static HMODULE             g_pinnedD3D9 = nullptr;
static volatile LONG       g_d3d9HookStarted = 0;

namespace {

struct ModRange {
	uintptr_t start;
	uintptr_t end;
	bool      isSystem;
};

constexpr LONG kMaxModRanges = 64;
ModRange       g_modRanges[kMaxModRanges] = {};
volatile LONG  g_modRangeCount = 0;
SRWLOCK        g_modRangeLock = SRWLOCK_INIT;
wchar_t        g_winDirW[MAX_PATH] = {};

DWORD SafeGetImageSize(HMODULE mod)
{
	__try {
		const BYTE *base = (const BYTE *)mod;
		auto *dos = (const IMAGE_DOS_HEADER *)base;
		if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
		auto *nt = (const IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
		if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
		return nt->OptionalHeader.SizeOfImage;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return 0;
	}
}

bool IsSystemModulePath(HMODULE mod)
{
	if (!mod) return false;
	if (mod == g_module) return true;
	wchar_t path[MAX_PATH] = {};
	if (!GetModuleFileNameW(mod, path, MAX_PATH)) return false;

	size_t winLen = wcslen(g_winDirW);
	if (winLen == 0 || _wcsnicmp(path, g_winDirW, winLen) != 0 ||
	    (path[winLen] != L'\\' && path[winLen] != L'/'))
		return false;

	// Treat d3dx9_* (if ever calling GetClientRect) as game/UI caller, everything else under C:\Windows as OS/driver.
	const wchar_t *baseName = wcsrchr(path, L'\\');
	baseName = baseName ? baseName + 1 : path;
	if (_wcsnicmp(baseName, L"d3dx9", 5) == 0)
		return false;
	return true;
}

bool IsSystemModuleCaller(void *retAddr)
{
	const uintptr_t addr = (uintptr_t)retAddr;
	LONG n = InterlockedCompareExchange(&g_modRangeCount, 0, 0);
	for (LONG i = 0; i < n; ++i) {
		if (addr >= g_modRanges[i].start && addr < g_modRanges[i].end)
			return g_modRanges[i].isSystem;
	}

	HMODULE mod = nullptr;
	if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
	                        (LPCWSTR)retAddr, &mod) || !mod) {
		return false; // Dynamic/JIT/mod trampoline code -> game caller
	}

	const bool isSys = IsSystemModulePath(mod);
	const DWORD imgSize = SafeGetImageSize(mod);
	if (imgSize > 0) {
		const uintptr_t start = (uintptr_t)mod;
		const uintptr_t end   = start + imgSize;
		AcquireSRWLockExclusive(&g_modRangeLock);
		LONG cur = g_modRangeCount;
		bool exists = false;
		for (LONG i = 0; i < cur; ++i) {
			if (g_modRanges[i].start == start) { exists = true; break; }
		}
		if (!exists && cur < kMaxModRanges) {
			g_modRanges[cur] = { start, end, isSys };
			InterlockedIncrement(&g_modRangeCount);
		}
		ReleaseSRWLockExclusive(&g_modRangeLock);
	}
	return isSys;
}

} // namespace

static inline bool IsClientMouseMsg(UINT msg)
{
	return (msg >= WM_MOUSEMOVE && msg <= WM_MBUTTONDBLCLK) ||
	       (msg >= WM_XBUTTONDOWN && msg <= WM_XBUTTONDBLCLK);
}

static BOOL WINAPI hkGetClientRect(HWND hwnd, LPRECT lpRect)
{
	BOOL ok = g_origGetClientRect ? g_origGetClientRect(hwnd, lpRect) : FALSE;
	if (ok && lpRect && hwnd && hwnd == GetActiveGameWindow() && NeedsVirtualClientMapping() && !IsSystemModuleCaller(_ReturnAddress())) {
		UINT gw = 0, gh = 0;
		if (GetActiveGameSize(gw, gh)) {
			lpRect->left   = 0;
			lpRect->top    = 0;
			lpRect->right  = (LONG)gw;
			lpRect->bottom = (LONG)gh;
		}
	}
	return ok;
}

static BOOL WINAPI hkScreenToClient(HWND hwnd, LPPOINT lpPoint)
{
	BOOL ok = g_origScreenToClient ? g_origScreenToClient(hwnd, lpPoint) : FALSE;
	if (ok && lpPoint && hwnd && hwnd == GetActiveGameWindow() && NeedsVirtualClientMapping() && !IsSystemModuleCaller(_ReturnAddress()))
		MapPhysicalClientToGame(lpPoint->x, lpPoint->y);
	return ok;
}

static BOOL WINAPI hkClientToScreen(HWND hwnd, LPPOINT lpPoint)
{
	if (!g_origClientToScreen) return FALSE;
	if (lpPoint && hwnd && hwnd == GetActiveGameWindow() && NeedsVirtualClientMapping() && !IsSystemModuleCaller(_ReturnAddress())) {
		POINT pt = *lpPoint;
		MapGameToPhysicalClient(pt.x, pt.y);
		if (!g_origClientToScreen(hwnd, &pt)) return FALSE;
		*lpPoint = pt;
		return TRUE;
	}
	return g_origClientToScreen(hwnd, lpPoint);
}

static bool IsValidUtf8WithHighBytes(const char *s, int len, bool &hasHigh)
{
	hasHigh = false;
	if (!s || len == 0) return true;
	int i = 0;
	while (len < 0 ? (s[i] != '\0') : (i < len)) {
		const unsigned char c = (unsigned char)s[i];
		if (c < 0x80u) {
			++i;
			continue;
		}
		hasHigh = true;
		int need = 0;
		if ((c & 0xE0u) == 0xC0u) {
			if (c < 0xC2u) return false; // overlong
			need = 1;
		} else if ((c & 0xF0u) == 0xE0u) {
			need = 2;
		} else if ((c & 0xF8u) == 0xF0u && c <= 0xF4u) {
			need = 3;
		} else {
			return false;
		}
		for (int k = 1; k <= need; ++k) {
			if (len >= 0 && i + k >= len) return false;
			const unsigned char cont = (unsigned char)s[i + k];
			if ((cont & 0xC0u) != 0x80u) return false;
		}
		i += need + 1;
	}
	return true;
}

static LONG CALLBACK VecModloaderExcGuard(PEXCEPTION_POINTERS ep)
{
	// Belt-and-suspenders guard alongside kernelbase!RaiseException hook:
	// if a GPU driver worker calls ntdll!RtlRaiseException directly (or RaiseException hotpatch was blocked),
	// swallow MS_VC_EXCEPTION (0x406D1388) at the head of the VEH chain before modloader.asi's VEH sees it.
	if (ep && ep->ExceptionRecord &&
	    ep->ExceptionRecord->ExceptionCode == 0x406D1388u &&
	    !IsDebuggerPresent()) {
		return EXCEPTION_CONTINUE_EXECUTION;
	}
	return EXCEPTION_CONTINUE_SEARCH;
}

static void WINAPI hkRaiseException(DWORD dwExceptionCode, DWORD dwExceptionFlags,
                                    DWORD nNumberOfArguments, const ULONG_PTR *lpArguments)
{
	// 0x406D1388 is MS_VC_EXCEPTION (SetThreadName for Visual Studio debugger), raised by D3D11/DXGI
	// GPU driver worker threads (e.g. nvwgf2um.dll) inside __try/__except. Without a debugger attached
	// it is a pure no-op — EXCEPT modloader.asi's VectoredExceptionHandler intercepts it BEFORE the
	// driver's __except, logs "Unhandled exception 0x406D1388", shuts down Mod Loader mid-game, unloads
	// all std.*.dll plugins, and crashes gta_sa.exe with 0xC0000005!
	if (dwExceptionCode == 0x406D1388u && !IsDebuggerPresent())
		return;
	if (g_origRaiseException)
		g_origRaiseException(dwExceptionCode, dwExceptionFlags, nNumberOfArguments, lpArguments);
}

static int WINAPI hkMultiByteToWideChar(UINT CodePage, DWORD dwFlags, LPCCH lpMultiByteStr, int cbMultiByte,
                                        LPWSTR lpWideCharStr, int cchWideChar)
{
	if (CodePage == CP_ACP && lpMultiByteStr && cbMultiByte != 0 && !IsSystemModuleCaller(_ReturnAddress())) {
		bool hasHigh = false;
		if (!IsValidUtf8WithHighBytes(lpMultiByteStr, cbMultiByte, hasHigh) && hasHigh) {
			CodePage = 1251u;
			dwFlags &= ~MB_ERR_INVALID_CHARS;
		}
	}
	return g_origMultiByteToWideChar
		? g_origMultiByteToWideChar(CodePage, dwFlags, lpMultiByteStr, cbMultiByte, lpWideCharStr, cchWideChar)
		: 0;
}

namespace {

MSG       g_deferredMoveMsg = {};
bool      g_deferredMoveWide = false;
bool      g_hasDeferredMove = false;
bool      g_inDeferredFlush = false;
int64_t   g_lastMoveDispatchQpc = 0;
int64_t   g_moveQpc1Ms = 0;
LPARAM    g_lastMoveLParam = (LPARAM)-1;
WPARAM    g_lastMoveWParam = (WPARAM)-1;

static inline int64_t QueryMoveQpc()
{
	LARGE_INTEGER q = {};
	QueryPerformanceCounter(&q);
	return q.QuadPart;
}

static inline void EnsureMoveQpcFreq()
{
	if (g_moveQpc1Ms == 0) {
		LARGE_INTEGER f = {};
		QueryPerformanceFrequency(&f);
		g_moveQpc1Ms = (f.QuadPart >= 1000) ? (f.QuadPart / 1000) : 1;
	}
}

static inline LRESULT DispatchMouseMapped(const MSG &inMsg, bool isWide)
{
	if (NeedsVirtualClientMapping()) {
		MSG m = inMsg;
		LONG mx = (LONG)(SHORT)LOWORD(m.lParam);
		LONG my = (LONG)(SHORT)HIWORD(m.lParam);
		MapPhysicalClientToGame(mx, my);
		if (mx < -32768) mx = -32768; else if (mx > 32767) mx = 32767;
		if (my < -32768) my = -32768; else if (my > 32767) my = 32767;
		m.lParam = MAKELPARAM((WORD)(SHORT)mx, (WORD)(SHORT)my);
		if (isWide) return g_origDispatchMessageW ? g_origDispatchMessageW(&m) : 0;
		return g_origDispatchMessageA ? g_origDispatchMessageA(&m) : 0;
	}
	if (isWide) return g_origDispatchMessageW ? g_origDispatchMessageW(&inMsg) : 0;
	return g_origDispatchMessageA ? g_origDispatchMessageA(&inMsg) : 0;
}

static LRESULT HandleDispatchMessage(const MSG *lpMsg, bool isWide)
{
	if (!lpMsg) return 0;
	const HWND gameHwnd = GetActiveGameWindow();
	if (gameHwnd && lpMsg->hwnd == gameHwnd && IsClientMouseMsg(lpMsg->message) && !MenuIsOpen()) {
		if (lpMsg->message == WM_MOUSEMOVE) {
			// Zero-syscall 1000 Hz throttle for 4K/8K Hz mouse WM_MOUSEMOVE storms:
			// never call PeekMessage here (avoids re-entering WH_GETMESSAGE / DINPUT8 hooks).
			if (lpMsg->lParam == g_lastMoveLParam && lpMsg->wParam == g_lastMoveWParam)
				return 0;

			EnsureMoveQpcFreq();
			const int64_t now = QueryMoveQpc();
			if (!g_inDeferredFlush && g_lastMoveDispatchQpc != 0 &&
			    (now - g_lastMoveDispatchQpc) < g_moveQpc1Ms &&
			    lpMsg->wParam == g_lastMoveWParam) {
				g_deferredMoveMsg = *lpMsg;
				g_deferredMoveWide = isWide;
				g_hasDeferredMove = true;
				return 0;
			}
			g_hasDeferredMove = false;
			g_lastMoveDispatchQpc = now;
			g_lastMoveLParam = lpMsg->lParam;
			g_lastMoveWParam = lpMsg->wParam;
			return DispatchMouseMapped(*lpMsg, isWide);
		}
		// Flush latest deferred cursor position right before any mouse click/wheel so clicks stay pixel-exact
		if (g_hasDeferredMove && !g_inDeferredFlush)
			FlushDeferredMouseMove();
		return DispatchMouseMapped(*lpMsg, isWide);
	}
	if (isWide) return g_origDispatchMessageW ? g_origDispatchMessageW(lpMsg) : 0;
	return g_origDispatchMessageA ? g_origDispatchMessageA(lpMsg) : 0;
}

} // namespace

void FlushDeferredMouseMove()
{
	if (!g_hasDeferredMove || g_inDeferredFlush) return;
	MSG m = g_deferredMoveMsg;
	bool isWide = g_deferredMoveWide;
	g_hasDeferredMove = false;
	if (!m.hwnd || !IsWindow(m.hwnd)) return;
	g_inDeferredFlush = true;
	g_lastMoveDispatchQpc = QueryMoveQpc();
	g_lastMoveLParam = m.lParam;
	g_lastMoveWParam = m.wParam;
	DispatchMouseMapped(m, isWide);
	g_inDeferredFlush = false;
}

static LRESULT WINAPI hkDispatchMessageA(const MSG *lpMsg)
{
	return HandleDispatchMessage(lpMsg, false);
}

static LRESULT WINAPI hkDispatchMessageW(const MSG *lpMsg)
{
	return HandleDispatchMessage(lpMsg, true);
}

static BOOL WINAPI hkSetCursorPos(int x, int y)
{
	HWND gw = GetActiveGameWindow();
	if (gw && (MenuIsOpen() || IsGameFrontendOpen() || IsGameWindowDeactivating() || IsIconic(gw) || !IsPresentationForeground(gw)))
		return TRUE;
	return g_origSetCursorPos ? g_origSetCursorPos(x, y) : TRUE;
}

static BOOL WINAPI hkClipCursor(const RECT *lpRect)
{
	HWND gw = GetActiveGameWindow();
	if (lpRect && gw) {
		if ((MenuIsOpen() || IsGameFrontendOpen()) && IsPresentationForeground(gw))
			return g_origClipCursor ? g_origClipCursor(nullptr) : TRUE;
		bool degenerate = (lpRect->right - lpRect->left <= 4) || (lpRect->bottom - lpRect->top <= 4);
		if (degenerate || IsGameWindowDeactivating())
			return g_origClipCursor ? g_origClipCursor(nullptr) : TRUE;
		if (IsIconic(gw) || !IsPresentationForeground(gw))
			return TRUE;
	}
	return g_origClipCursor ? g_origClipCursor(lpRect) : TRUE;
}

static DWORD g_origGameProcess = 0;
static DWORD g_origConstructRenderList = 0;
static DWORD g_origRenderEffects = 0;
static DWORD g_origCameraSizeHorizon = 0;
static DWORD g_origCameraSizeStart = 0;
typedef void(__cdecl *RwCameraSetFarClipPlane_t)(void *cam, float farClip);
static RwCameraSetFarClipPlane_t g_origSetFarClip = nullptr;
static float g_lastOrigFarClip = 0.0f;

bool IsGameFrontendOpen()
{
	if (!g_origRenderEffects) return false;
	__try {
		return *reinterpret_cast<const BYTE *>(0xBA67A4) != 0;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
}

void PollGameFrontendMouse()
{
	static bool wasActive = false;
	static POINT lastPos = { LONG_MIN, LONG_MIN };
	HWND window = GetActiveGameWindow();
	const bool active = IsGameFrontendOpen() && IsPresentationForeground(window) && !IsIconic(window);
	const bool justOpened = active && !wasActive;
	if (justOpened) {
		if (g_origClipCursor) g_origClipCursor(nullptr);
		else ClipCursor(nullptr);
		lastPos = { LONG_MIN, LONG_MIN };
	}
	wasActive = active;
	if (!active) return;

	POINT pos = {};
	RECT rect = {};
	if (!GetCursorPos(&pos) ||
	    !(g_origScreenToClient ? g_origScreenToClient(window, &pos) : ScreenToClient(window, &pos)) ||
	    !(g_origGetClientRect ? g_origGetClientRect(window, &rect) : GetClientRect(window, &rect)) ||
	    !PtInRect(&rect, pos)) return;
	if (NeedsVirtualClientMapping()) MapPhysicalClientToGame(pos.x, pos.y);

	if (justOpened || (pos.x == lastPos.x && pos.y == lastPos.y)) {
		lastPos = pos;
		return;
	}
	lastPos = pos;

	__try {
		*reinterpret_cast<LONG *>(0xBA6828) = pos.x;
		*reinterpret_cast<LONG *>(0xBA682C) = pos.y;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
	}
}

static bool  g_worldWeatherWasForced = false;
static int   g_worldLastForcedWeather = -1;
static bool  g_worldLodWasForced = false;
static float g_worldOrigLodScale = 1.2f;

static void ApplyWorldOverridesPre()
{
	if (!g_origGameProcess || IsGameFrontendOpen()) return;
	if (!g_cfg.timeOverride && !g_cfg.weatherOverride && !g_worldWeatherWasForced) return;

	__try {
		if (g_cfg.timeOverride) {
			const uint8_t h = (uint8_t)((g_cfg.timeHour < 0) ? 0 : (g_cfg.timeHour > 23 ? 23 : g_cfg.timeHour));
			const uint8_t m = (uint8_t)((g_cfg.timeMinute < 0) ? 0 : (g_cfg.timeMinute > 59 ? 59 : g_cfg.timeMinute));
			*reinterpret_cast<uint8_t *>(0x00B70153)  = h; // CClock::ms_nGameClockHours
			*reinterpret_cast<uint8_t *>(0x00B70152)  = m; // CClock::ms_nGameClockMinutes
			*reinterpret_cast<uint16_t *>(0x00B70150) = 0; // CClock::ms_nGameClockSeconds
		}
		if (g_cfg.weatherOverride) {
			const int16_t wid = (int16_t)((g_cfg.weatherId < 0) ? 0 : (g_cfg.weatherId > 45 ? 45 : g_cfg.weatherId));
			*reinterpret_cast<int16_t *>(0x00C81318) = wid;  // CWeather::ForcedWeatherType
			*reinterpret_cast<int16_t *>(0x00C81320) = wid;  // CWeather::OldWeatherType
			*reinterpret_cast<int16_t *>(0x00C8131C) = wid;  // CWeather::NewWeatherType
			*reinterpret_cast<float *>(0x00C8130C)   = 0.0f; // CWeather::InterpolationValue
			if (g_worldLastForcedWeather != (int)wid && wid != 8 && wid != 16) {
				*reinterpret_cast<float *>(0x00C81324) = 0.0f; // CWeather::Rain (stop lingering rain immediately)
			}
			g_worldLastForcedWeather = (int)wid;
			g_worldWeatherWasForced = true;
		} else if (g_worldWeatherWasForced) {
			*reinterpret_cast<int16_t *>(0x00C81318) = -1; // release CWeather::ForcedWeatherType cleanly
			g_worldWeatherWasForced = false;
			g_worldLastForcedWeather = -1;
		}
	} __except (EXCEPTION_EXECUTE_HANDLER) {
	}
}

static void ApplyWorldOverridesPost()
{
	if ((!g_origGameProcess && !g_origConstructRenderList) || IsGameFrontendOpen()) return;
	const bool anyPost = g_cfg.timeOverride || g_cfg.weatherOverride ||
	                     g_cfg.drawDistOverride || g_cfg.fogDistOverride ||
	                     g_cfg.lodDistOverride || g_worldLodWasForced;
	if (!anyPost) return;

	__try {
		// Authoritative priority pass AFTER CGame::Process & Arizona/SA-MP hooks, right BEFORE
		// CRenderer::ConstructRenderList / DoRWStuffStartOfFrame_Horizon / RenderScene:
		// enforce our time/weather and refresh CTimeCycle::Update() on the same frame so Arizona's
		// core.asi/arizona_configurator.asi cannot overwrite our overrides.
		bool needTcRefresh = false;
		if (g_cfg.timeOverride) {
			const uint8_t h = (uint8_t)((g_cfg.timeHour < 0) ? 0 : (g_cfg.timeHour > 23 ? 23 : g_cfg.timeHour));
			const uint8_t m = (uint8_t)((g_cfg.timeMinute < 0) ? 0 : (g_cfg.timeMinute > 59 ? 59 : g_cfg.timeMinute));
			*reinterpret_cast<uint8_t *>(0x00B70153)  = h;
			*reinterpret_cast<uint8_t *>(0x00B70152)  = m;
			*reinterpret_cast<uint16_t *>(0x00B70150) = 0;
			needTcRefresh = true;
		}
		if (g_cfg.weatherOverride) {
			const int16_t wid = (int16_t)((g_cfg.weatherId < 0) ? 0 : (g_cfg.weatherId > 45 ? 45 : g_cfg.weatherId));
			*reinterpret_cast<int16_t *>(0x00C81318) = wid;
			*reinterpret_cast<int16_t *>(0x00C81320) = wid;
			*reinterpret_cast<int16_t *>(0x00C8131C) = wid;
			*reinterpret_cast<float *>(0x00C8130C)   = 0.0f;
			if (g_worldLastForcedWeather != (int)wid && wid != 8 && wid != 16)
				*reinterpret_cast<float *>(0x00C81324) = 0.0f;
			g_worldLastForcedWeather = (int)wid;
			g_worldWeatherWasForced = true;
			needTcRefresh = true;
		}
		if (needTcRefresh) {
			((void(__cdecl *)())0x00561760)(); // CTimeCycle::Update()
		}

		if (g_cfg.drawDistOverride) {
			float fc = g_cfg.drawDist;
			if (fc < 100.0f) fc = 100.0f;
			if (fc > 3600.0f) fc = 3600.0f;
			*reinterpret_cast<float *>(0x00B7C4F0) = fc; // CTimeCycle::m_CurrentColours.m_fFarClip
			void *rwCam = *reinterpret_cast<void *const *>(0x00C1703C);
			if (rwCam) {
				if (g_origSetFarClip) g_origSetFarClip(rwCam, fc);
				else ((RwCameraSetFarClipPlane_t)0x007EE2A0)(rwCam, fc);
			}
		}
		if (g_cfg.fogDistOverride) {
			float fg = g_cfg.fogDist;
			if (fg < 0.0f) fg = 0.0f;
			if (fg > 3600.0f) fg = 3600.0f;
			*reinterpret_cast<float *>(0x00B7C4F4) = fg; // CTimeCycle::m_CurrentColours.m_fFogStart
		}
		if (g_cfg.lodDistOverride) {
			float lm = g_cfg.lodDistMult;
			if (lm < 0.50f) lm = 0.50f;
			if (lm > 5.00f) lm = 5.00f;
			if (!g_worldLodWasForced) {
				float cur = *reinterpret_cast<const float *>(0x008CD800);
				g_worldOrigLodScale = (cur >= 0.25f && cur <= 10.0f) ? cur : 1.2f;
				g_worldLodWasForced = true;
			}
			const float genDist = *reinterpret_cast<const float *>(0x00B6F11C); // TheCamera.m_fGenerationDistMultiplier
			const float baseGen = (genDist >= 0.25f && genDist <= 8.0f) ? genDist : 1.0f;
			*reinterpret_cast<float *>(0x00B7C548) = lm;                                // CTimeCycle::m_CurrentColours.m_fLODMultiplier
			*reinterpret_cast<float *>(0x008CD800) = g_worldOrigLodScale * lm;          // CRenderer::ms_lodDistScale
			*reinterpret_cast<float *>(0x00B6F118) = baseGen * g_worldOrigLodScale * lm; // TheCamera.m_fLODDistMultiplier
		} else if (g_worldLodWasForced) {
			*reinterpret_cast<float *>(0x008CD800) = g_worldOrigLodScale;
			g_worldLodWasForced = false;
		}
	} __except (EXCEPTION_EXECUTE_HANDLER) {
	}
}

static void __cdecl hkGameProcess()
{
	NotifyInputSample();
	ApplyWorldOverridesPre();
	((void(__cdecl *)())g_origGameProcess)();
	if (!g_origConstructRenderList)
		ApplyWorldOverridesPost();
}

static void __cdecl hkConstructRenderList()
{
	ApplyWorldOverridesPost();
	((void(__cdecl *)())g_origConstructRenderList)();
}

static void __cdecl hkRwCameraSetFarClipPlane(void *cam, float farClip)
{
	if (g_cfg.drawDistOverride && cam && !IsGameFrontendOpen()) {
		__try {
			if (cam == *reinterpret_cast<void *const *>(0x00C1703C)) {
				float fc = g_cfg.drawDist;
				if (fc < 100.0f) fc = 100.0f;
				if (fc > 3600.0f) fc = 3600.0f;
				// Preserve RenderScene's tiny shadow z-bias bump (< 1.0m) around the previous clip plane
				const float delta = farClip - g_lastOrigFarClip;
				g_lastOrigFarClip = farClip;
				farClip = (delta > 0.0f && delta < 1.0f) ? (fc + delta) : fc;
				*reinterpret_cast<float *>(0x00B7C4F0) = fc;
			}
		} __except (EXCEPTION_EXECUTE_HANDLER) {
		}
	} else {
		g_lastOrigFarClip = farClip;
	}
	if (g_origSetFarClip) g_origSetFarClip(cam, farClip);
}

static void __cdecl hkRenderEffects()
{
	((void(__cdecl *)())g_origRenderEffects)();
	NotifyBefore2dStuff();
}

static void ApplyCameraOverrides(void *cam, float &viewWindow, float &aspectRatio)
{
	if ((!g_cfg.aspectOverride && !g_cfg.fovOverride) || !cam || IsGameFrontendOpen()) return;
	__try {
		if (cam != *reinterpret_cast<void *const *>(0x00C1703C)) return;
		if (g_cfg.aspectOverride) {
			float ar = g_cfg.aspectRatio;
			if (ar < 0.75f) ar = 0.75f;
			if (ar > 2.50f) ar = 2.50f;
			aspectRatio = ar;
			*reinterpret_cast<float *>(0x00C3EFA4) = ar; // CDraw::ms_fAspectRatio
		}
		if (g_cfg.fovOverride && viewWindow > 0.05f && viewWindow < 5.0f) {
			// Override viewWindow directly inside CameraSize so Arizona Launcher / WidescreenFix /
			// CCamera::Process hooks on CDraw::ms_fFOV cannot undo it; keep sniper/RPG zoom (< 55 deg) intact.
			constexpr float kRadToDeg = 180.0f / 3.14159265358979323846f;
			constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
			const float curFov = 2.0f * atanf(viewWindow) * kRadToDeg;
			if (curFov >= 55.0f && curFov <= 125.0f) {
				float baseFov = g_cfg.fovValue;
				if (baseFov < 50.0f) baseFov = 50.0f;
				if (baseFov > 115.0f) baseFov = 115.0f;
				float targetFov = baseFov + (curFov - 70.0f);
				if (targetFov < 50.0f) targetFov = 50.0f;
				if (targetFov > 120.0f) targetFov = 120.0f;
				viewWindow = tanf(targetFov * 0.5f * kDegToRad);
				*reinterpret_cast<float *>(0x008D5038) = targetFov; // CDraw::ms_fFOV
			}
		}
	} __except (EXCEPTION_EXECUTE_HANDLER) {
	}
}

static void __cdecl hkCameraSizeHorizon(void *cam, void *rect, float viewWindow, float aspectRatio)
{
	ApplyCameraOverrides(cam, viewWindow, aspectRatio);
	((void(__cdecl *)(void *, void *, float, float))g_origCameraSizeHorizon)(cam, rect, viewWindow, aspectRatio);
}

static void __cdecl hkCameraSizeStart(void *cam, void *rect, float viewWindow, float aspectRatio)
{
	ApplyCameraOverrides(cam, viewWindow, aspectRatio);
	((void(__cdecl *)(void *, void *, float, float))g_origCameraSizeStart)(cam, rect, viewWindow, aspectRatio);
}

static bool IsSystemD3D9Path(const wchar_t *path)
{
	wchar_t sysDir[MAX_PATH] = {}, wowDir[MAX_PATH] = {};
	GetSystemDirectoryW(sysDir, MAX_PATH);
	GetSystemWow64DirectoryW(wowDir, MAX_PATH);

	auto matches = [](const wchar_t *s, const wchar_t *prefix) -> bool {
		size_t n = wcslen(prefix);
		return n > 0 && _wcsnicmp(s, prefix, n) == 0 &&
		       (s[n] == L'\\' || s[n] == L'/') && _wcsicmp(s + n + 1, L"d3d9.dll") == 0;
	};
	return matches(path, sysDir) || matches(path, wowDir);
}

static IDirect3D9 *WINAPI hkDirect3DCreate9(UINT sdkVersion)
{
	if (g_fnDirect3DCreate9Ex && !g_d3d9Incompatible) {
		IDirect3D9Ex *d3d9Ex = nullptr;
		HRESULT hr = g_fnDirect3DCreate9Ex(D3D_SDK_VERSION, &d3d9Ex);
		if (SUCCEEDED(hr) && d3d9Ex) {
			Log("Hook: Direct3DCreate9(%u) upgraded to IDirect3D9Ex", sdkVersion);
			return CreateProxyDirect3D9(d3d9Ex, g_origDirect3DCreate9, sdkVersion);
		}
		Log("Hook: Direct3DCreate9Ex failed (0x%08lX) - falling back to native D3D9", hr);
	}
	return g_origDirect3DCreate9 ? g_origDirect3DCreate9(sdkVersion) : nullptr;
}

static bool IsPinnedD3D9Code(HMODULE module, FARPROC address)
{
	MEMORY_BASIC_INFORMATION region = {};
	if (!address || !VirtualQuery(reinterpret_cast<const void *>(address), &region, sizeof(region)) ||
	    region.AllocationBase != module || region.Type != MEM_IMAGE || region.State != MEM_COMMIT ||
	    (region.Protect & PAGE_GUARD))
		return false;
	return (region.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}

static FARPROC ResolvePinnedD3D9Export(HMODULE module, const char *name)
{
	FARPROC address = GetProcAddress(module, name);
	if (IsPinnedD3D9Code(module, address)) return address;

	// The legacy display shim can redirect loader lookups. Read the direct export from the pinned image.
	using FindImageExport = PVOID(NTAPI *)(PVOID, LPCSTR);
	auto lookup = reinterpret_cast<FindImageExport>(
		GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlFindExportedRoutineByName"));
	FARPROC imageAddress = lookup ? reinterpret_cast<FARPROC>(lookup(module, name)) : nullptr;
	if (IsPinnedD3D9Code(module, imageAddress)) {
		Log("Compatibility: %s redirected by Windows; using the pinned d3d9.dll export", name);
		return imageAddress;
	}
	Log("Compatibility: %s in d3d9.dll %p did not resolve to executable image code (loader=%p image=%p)",
	    name, module, address, imageAddress);
	return nullptr;
}

static void TryHookD3D9(HMODULE mod)
{
	if (g_d3d9Hooked || g_d3d9Incompatible || !mod) return;

	wchar_t path[MAX_PATH] = {};
	const DWORD len = GetModuleFileNameW(mod, path, _countof(path));
	if (!len || len >= _countof(path)) return;
	const wchar_t *base = wcsrchr(path, L'\\');
	if (!base || _wcsicmp(base + 1, L"d3d9.dll") != 0) return;
	if (!IsSystemD3D9Path(path)) {
		g_d3d9Incompatible = true;
		char utf8[MAX_PATH * 2] = {};
		WideCharToMultiByte(CP_UTF8, 0, path, -1, utf8, sizeof(utf8), nullptr, nullptr);
		Log("Compatibility: non-system d3d9.dll detected (%s) - bridge disabled", utf8);
		return;
	}

	if (InterlockedCompareExchange(&g_d3d9HookStarted, 1, 0) != 0) return;
	HMODULE pinned = nullptr;
	if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN, path, &pinned) || pinned != mod) {
		g_d3d9Incompatible = true;
		Log("Compatibility: could not pin system d3d9.dll; using native Direct3D9");
		return;
	}
	FARPROC fn9 = ResolvePinnedD3D9Export(pinned, "Direct3DCreate9");
	FARPROC fn9Ex = ResolvePinnedD3D9Export(pinned, "Direct3DCreate9Ex");
	if (!fn9 || !fn9Ex) {
		g_d3d9Incompatible = true;
		Log("Compatibility: could not verify Direct3DCreate9 exports; using native Direct3D9");
		return;
	}
	g_pinnedD3D9 = pinned;
	g_fnDirect3DCreate9Ex = reinterpret_cast<Direct3DCreate9Ex_t>(fn9Ex);

	void *tramp = nullptr;
	if (HookHotpatchFn((void *)fn9, (void *)hkDirect3DCreate9, &tramp)) {
		g_origDirect3DCreate9 = (Direct3DCreate9_t)tramp;
		g_d3d9Hooked = true;
		Log("Hook: pinned system d3d9.dll; Direct3DCreate9 hooked");
	} else {
		g_origDirect3DCreate9 = reinterpret_cast<Direct3DCreate9_t>(fn9);
		g_d3d9Hooked = true;
		Log("Hook: pinned system d3d9.dll; using GetProcAddress hook for Direct3DCreate9");
	}
}

static HMODULE WINAPI hkLoadLibraryA(LPCSTR name)
{
	HMODULE mod = g_origLoadLibraryA(name);
	if (mod && name && !g_d3d9Hooked && !g_d3d9Incompatible) {
		const char *base = strrchr(name, '\\');
		base = base ? base + 1 : name;
		if (_stricmp(base, "d3d9.dll") == 0 || _stricmp(base, "d3d9") == 0)
			TryHookD3D9(mod);
	}
	return mod;
}

static FARPROC WINAPI hkGetProcAddress(HMODULE mod, LPCSTR proc)
{
	if (!g_d3d9Incompatible && proc && ((uintptr_t)proc >> 16) != 0 && strcmp(proc, "Direct3DCreate9") == 0) {
		TryHookD3D9(mod);
		if (g_d3d9Hooked && !g_d3d9Incompatible && mod == g_pinnedD3D9)
			return (FARPROC)hkDirect3DCreate9;
	}
	return g_origGetProcAddress(mod, proc);
}

static void HookGtaInputMarker()
{
	auto tryHookCall = [](DWORD site, DWORD expectedTarget, bool allowChained, void *detour, DWORD *origOut, const char *label) {
		MEMORY_BASIC_INFORMATION mbi = {};
		if (!VirtualQuery((void *)(uintptr_t)site, &mbi, sizeof(mbi)) ||
		    mbi.State != MEM_COMMIT ||
		    (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
			return;
		BYTE *p = (BYTE *)(uintptr_t)site;
		if (p[0] == 0xE8) {
			int32_t rel = 0;
			memcpy(&rel, p + 1, 4);
			DWORD curTarget = (DWORD)(site + 5 + rel);
			if (curTarget == expectedTarget) {
				if (HookCallSite(site, detour, origOut))
					Log("%s hooked at 0x%08lX", label, site);
			} else if (allowChained) {
				// Another ASI (CLEO / FramerateVigilante / SilentPatch / SAMPFUNCS) already hooked this call site;
				// verify this is GTA:SA 1.0 US and chain cleanly onto the existing target!
				bool isUs10 = false;
				__try {
					isUs10 = (*(const DWORD *)0x0082457C == 0x94BFu || *(const DWORD *)0x008245BC == 0x94BFu);
				} __except (EXCEPTION_EXECUTE_HANDLER) { isUs10 = false; }
				MEMORY_BASIC_INFORMATION tmbi = {};
				if (isUs10 && VirtualQuery((void *)(uintptr_t)curTarget, &tmbi, sizeof(tmbi)) &&
				    tmbi.State == MEM_COMMIT && !(tmbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
					if (HookCallSite(site, detour, origOut))
						Log("%s hooked at 0x%08lX (chained -> 0x%08lX)", label, site, curTarget);
				}
			}
		}
	};

	tryHookCall(0x53E981, 0x53BEE0, true, (void *)hkGameProcess, &g_origGameProcess, "Reflex: input marker");
	tryHookCall(0x53E9F9, 0x5556E0, true, (void *)hkConstructRenderList, &g_origConstructRenderList, "Engine: world override (pre-render)");
	tryHookCall(0x53EAD3, 0x53E170, true, (void *)hkRenderEffects, &g_origRenderEffects, "Engine: 3D/2D boundary");
	tryHookCall(0x53D7D3, 0x72FC70, true, (void *)hkCameraSizeHorizon, &g_origCameraSizeHorizon, "Engine: camera FOV/aspect (horizon)");
	tryHookCall(0x53D708, 0x72FC70, true, (void *)hkCameraSizeStart, &g_origCameraSizeStart, "Engine: camera FOV/aspect (frame)");

	// Hook RwCameraSetFarClipPlane (0x7EE2A0) cleanly (supports both original 5-byte prologue and pre-chained E9)
	// so Custom Draw Distance overrides Arizona Launcher / core.asi / RenderScene farClip writes authoritatively.
	{
		BYTE *fn = (BYTE *)(uintptr_t)0x007EE2A0;
		MEMORY_BASIC_INFORMATION mbi = {};
		if (VirtualQuery(fn, &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT &&
		    !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
			bool hooked = false;
			if (fn[0] == 0xE9) {
				int32_t rel = 0;
				memcpy(&rel, fn + 1, 4);
				g_origSetFarClip = (RwCameraSetFarClipPlane_t)(uintptr_t)(0x007EE2A5u + (DWORD)rel);
				DWORD oldP = 0;
				if (VirtualProtect(fn, 5, PAGE_EXECUTE_READWRITE, &oldP)) {
					int32_t newRel = (int32_t)((uintptr_t)hkRwCameraSetFarClipPlane - (uintptr_t)(fn + 5));
					memcpy(fn + 1, &newRel, 4);
					FlushInstructionCache(GetCurrentProcess(), fn, 5);
					VirtualProtect(fn, 5, oldP, &oldP);
					hooked = true;
					Log("Engine: farClip hooked at 0x007EE2A0 (chained)");
				}
			} else if (fn[0] == 0xD9 && fn[1] == 0x44 && fn[2] == 0x24 && fn[3] == 0x08 && fn[4] == 0x56) {
				BYTE *tr = (BYTE *)VirtualAlloc(nullptr, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
				if (tr) {
					memcpy(tr, fn, 5);
					tr[5] = 0xE9;
					int32_t backRel = (int32_t)((uintptr_t)(fn + 5) - (uintptr_t)(tr + 10));
					memcpy(tr + 6, &backRel, 4);
					FlushInstructionCache(GetCurrentProcess(), tr, 10);
					DWORD oldP = 0;
					if (VirtualProtect(fn, 5, PAGE_EXECUTE_READWRITE, &oldP)) {
						fn[0] = 0xE9;
						int32_t newRel = (int32_t)((uintptr_t)hkRwCameraSetFarClipPlane - (uintptr_t)(fn + 5));
						memcpy(fn + 1, &newRel, 4);
						FlushInstructionCache(GetCurrentProcess(), fn, 5);
						VirtualProtect(fn, 5, oldP, &oldP);
						g_origSetFarClip = (RwCameraSetFarClipPlane_t)tr;
						hooked = true;
						Log("Engine: farClip hooked at 0x007EE2A0");
					}
				}
			}
			(void)hooked;
		}
	}
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID)
{
	if (reason == DLL_PROCESS_ATTACH) {
		DisableThreadLibraryCalls(inst);
		g_module = inst;
		GetModuleFileNameA(inst, g_dir, MAX_PATH);
		if (char *s = strrchr(g_dir, '\\')) *s = 0;
		GetModuleFileNameW(inst, g_dirW, MAX_PATH);
		if (wchar_t *s = wcsrchr(g_dirW, L'\\')) *s = 0;

		LogInit();
		Log(MD_NAME " v" MD_VERSION " - (c) 2026 " MD_AUTHOR " (" MD_AUTHOR_URL ")");
		ConfigLoad();

		if (!IsWindows10OrNewer()) {
			g_d3d9Incompatible = true;
			Log("Compatibility: Windows 10 or newer is required for DXGI Flip Model - staying passive");
			return TRUE;
		}

		// Check game executable directory (works even if the .asi is inside a scripts/ subfolder).
		wchar_t exeDirW[MAX_PATH] = {};
		GetModuleFileNameW(nullptr, exeDirW, MAX_PATH);
		if (wchar_t *s = wcsrchr(exeDirW, L'\\')) *s = 0;
		wchar_t localD3D9[MAX_PATH];
		swprintf_s(localD3D9, L"%ls\\d3d9.dll", exeDirW);
		if (GetFileAttributesW(localD3D9) != INVALID_FILE_ATTRIBUTES) {
			g_d3d9Incompatible = true;
			Log("Compatibility: local d3d9.dll found in game folder (DXVK/ENB/ReShade) - staying passive");
			return TRUE;
		}

		GetWindowsDirectoryW(g_winDirW, MAX_PATH);
		HMODULE exe = GetModuleHandleA(nullptr);
		PatchIat(exe, "kernel32.dll", "LoadLibraryA", (void *)hkLoadLibraryA, (void **)&g_origLoadLibraryA);
		PatchIat(exe, "kernel32.dll", "GetProcAddress", (void *)hkGetProcAddress, (void **)&g_origGetProcAddress);
		if (HMODULE u32 = GetModuleHandleA("user32.dll")) {
			void *fn = (void *)GetProcAddress(u32, "SetCursorPos");
			void *tramp = nullptr;
			if (fn && HookHotpatchFn(fn, (void *)hkSetCursorPos, &tramp)) {
				g_origSetCursorPos = (SetCursorPos_t)tramp;
				SetRawCursorPosFn(g_origSetCursorPos);
			} else if (PatchIat(exe, "user32.dll", "SetCursorPos", (void *)hkSetCursorPos, (void **)&g_origSetCursorPos)) {
				SetRawCursorPosFn(g_origSetCursorPos);
			}
			void *fnClip = (void *)GetProcAddress(u32, "ClipCursor");
			void *trampClip = nullptr;
			if (fnClip && HookHotpatchFn(fnClip, (void *)hkClipCursor, &trampClip))
				g_origClipCursor = (ClipCursor_t)trampClip;
			else
				PatchIat(exe, "user32.dll", "ClipCursor", (void *)hkClipCursor, (void **)&g_origClipCursor);

			void *fnGcr = (void *)GetProcAddress(u32, "GetClientRect");
			void *trampGcr = nullptr;
			if (fnGcr && HookHotpatchFn(fnGcr, (void *)hkGetClientRect, &trampGcr)) {
				g_origGetClientRect = (GetClientRect_t)trampGcr;
				SetRawGetClientRectFn(g_origGetClientRect);
			} else if (PatchIat(exe, "user32.dll", "GetClientRect", (void *)hkGetClientRect, (void **)&g_origGetClientRect)) {
				SetRawGetClientRectFn(g_origGetClientRect);
			}
			void *fnStc = (void *)GetProcAddress(u32, "ScreenToClient");
			void *trampStc = nullptr;
			if (fnStc && HookHotpatchFn(fnStc, (void *)hkScreenToClient, &trampStc)) {
				g_origScreenToClient = (ScreenToClient_t)trampStc;
				SetRawScreenToClientFn(g_origScreenToClient);
			} else if (PatchIat(exe, "user32.dll", "ScreenToClient", (void *)hkScreenToClient, (void **)&g_origScreenToClient)) {
				SetRawScreenToClientFn(g_origScreenToClient);
			}

			void *fnCts = (void *)GetProcAddress(u32, "ClientToScreen");
			void *trampCts = nullptr;
			if (fnCts && HookHotpatchFn(fnCts, (void *)hkClientToScreen, &trampCts)) {
				g_origClientToScreen = (ClientToScreen_t)trampCts;
				SetRawClientToScreenFn(g_origClientToScreen);
			} else if (PatchIat(exe, "user32.dll", "ClientToScreen", (void *)hkClientToScreen, (void **)&g_origClientToScreen)) {
				SetRawClientToScreenFn(g_origClientToScreen);
			}

			void *fnDma = (void *)GetProcAddress(u32, "DispatchMessageA");
			void *trampDma = nullptr;
			if (fnDma && HookHotpatchFn(fnDma, (void *)hkDispatchMessageA, &trampDma))
				g_origDispatchMessageA = (DispatchMessageA_t)trampDma;

			void *fnDmw = (void *)GetProcAddress(u32, "DispatchMessageW");
			void *trampDmw = nullptr;
			if (fnDmw && HookHotpatchFn(fnDmw, (void *)hkDispatchMessageW, &trampDmw))
				g_origDispatchMessageW = (DispatchMessageW_t)trampDmw;

			if (!g_origGetClientRect || !g_origScreenToClient || !g_origClientToScreen ||
			    !g_origSetCursorPos || !g_origClipCursor || !g_origDispatchMessageA || !g_origDispatchMessageW) {
				Log("Hook: partial Win32 hooks (gcr=%d stc=%d cts=%d scp=%d cc=%d dma=%d dmw=%d)",
				    g_origGetClientRect ? 1 : 0, g_origScreenToClient ? 1 : 0,
				    g_origClientToScreen ? 1 : 0, g_origSetCursorPos ? 1 : 0,
				    g_origClipCursor ? 1 : 0, g_origDispatchMessageA ? 1 : 0,
				    g_origDispatchMessageW ? 1 : 0);
			}
		}
		AddVectoredExceptionHandler(1, VecModloaderExcGuard);
		if (HMODULE kbRe = GetModuleHandleA("kernelbase.dll")) {
			void *fnRe = (void *)GetProcAddress(kbRe, "RaiseException");
			void *trampRe = nullptr;
			if (fnRe && HookHotpatchFn(fnRe, (void *)hkRaiseException, &trampRe)) {
				g_origRaiseException = (RaiseException_t)trampRe;
				Log("Compatibility: kernelbase!RaiseException + VEH guard active (prevents modloader.asi 0x406D1388 shutdown)");
			} else {
				Log("Compatibility: VEH guard active for modloader.asi 0x406D1388 (RaiseException hotpatch unavailable)");
			}
		}
		if (GetACP() == CP_UTF8) {
			HMODULE kb = GetModuleHandleA("kernelbase.dll");
			if (!kb) kb = GetModuleHandleA("kernel32.dll");
			void *fnMb = kb ? (void *)GetProcAddress(kb, "MultiByteToWideChar") : nullptr;
			void *trampMb = nullptr;
			if (fnMb && HookHotpatchFn(fnMb, (void *)hkMultiByteToWideChar, &trampMb)) {
				g_origMultiByteToWideChar = (MultiByteToWideChar_t)trampMb;
				Log("Compatibility: Windows Beta UTF-8 (ACP=65001) detected - enabled CP1251 fallback for legacy SA-MP/mod strings");
			}
		}
		if (HMODULE existing = GetModuleHandleA("d3d9.dll"))
			TryHookD3D9(existing);

		HookGtaInputMarker();
	}
	return TRUE;
}
