// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
#include <windows.h>
#include <d3d9.h>
#include <intrin.h>
#include <algorithm>
#include <stdio.h>
#include <string.h>

#pragma intrinsic(_ReturnAddress)

#include "core/config.h"
#include "core/frame_pacer.h"
#include "core/log.h"
#include "core/patch.h"
#include "gfx/d3d9_proxy.h"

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
	if (gameHwnd && lpMsg->hwnd == gameHwnd && IsClientMouseMsg(lpMsg->message)) {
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
	if (gw && (IsGameFrontendOpen() || IsGameWindowDeactivating() || IsIconic(gw) || !IsPresentationForeground(gw)))
		return TRUE;
	return g_origSetCursorPos ? g_origSetCursorPos(x, y) : TRUE;
}

static BOOL WINAPI hkClipCursor(const RECT *lpRect)
{
	HWND gw = GetActiveGameWindow();
	if (lpRect && gw) {
		if (IsGameFrontendOpen() && IsPresentationForeground(gw))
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
static DWORD g_origRenderEffects = 0;

bool IsGameFrontendOpen()
{
	if (!g_origRenderEffects) return false;
	__try {
		return *reinterpret_cast<const BYTE *>(0xBA67A4) != 0;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
}

void ReadRadarBounds(UINT width, UINT height, float (&bounds)[4])
{
	if (!g_origRenderEffects || IsGameFrontendOpen() || !width || !height) return;
	struct RadarPoint { float x, y; };
	using ToScreen = void (__cdecl *)(RadarPoint &, const RadarPoint &);
	const auto transform = reinterpret_cast<ToScreen>(0x583480);
	const RadarPoint corners[] = { {-1, -1}, {-1, 1}, {1, -1}, {1, 1} };
	RadarPoint points[4] = {};
	__try {
		for (int i = 0; i < 4; ++i) transform(points[i], corners[i]);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return;
	}
	float left = points[0].x, right = left, top = points[0].y, bottom = top;
	for (const auto &p : points) {
		left = (std::min)(left, p.x);
		right = (std::max)(right, p.x);
		top = (std::min)(top, p.y);
		bottom = (std::max)(bottom, p.y);
	}
	if (!(right - left > 16 && right - left < width * 0.5f &&
	      bottom - top > 16 && bottom - top < height * 0.5f)) return;
	const float pad = height / 90.0f;
	bounds[0] = (left - pad) / width;
	bounds[1] = (top - pad) / height;
	bounds[2] = (right + pad) / width;
	bounds[3] = (bottom + pad) / height;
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

	// Only write when the Win32 cursor actually moved — when DirectInput owns the mouse,
	// GetCursorPos() stays stationary and writing it every frame would pin the ESC cursor in place.
	if (justOpened || (pos.x == lastPos.x && pos.y == lastPos.y)) {
		lastPos = pos;
		return;
	}
	lastPos = pos;

	// GTA's menu reads these WM_MOUSEMOVE coordinates. SA-MP can consume that message.
	__try {
		*reinterpret_cast<LONG *>(0xBA6828) = pos.x;
		*reinterpret_cast<LONG *>(0xBA682C) = pos.y;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
	}
}
static DWORD g_origWheelSpray = 0;
static DWORD g_origClumpRender = 0;
static void *__cdecl hkEntityClumpRender(void *clump)
{
	auto render = reinterpret_cast<RenderRwObject>(g_origClumpRender);
	if (g_cfg.rainFx && g_cfg.ssrQuality) {
		const BYTE *player = *reinterpret_cast<const BYTE *const *>(0xB6F5F0);
		if (player && *reinterpret_cast<void *const *>(player + 0x18) == clump)
			return RenderPlayerClump(clump, render);
	}
	return render(clump);
}

static DWORD g_origWeaponAtomicRender = 0;
static void *__cdecl hkWeaponAtomicRender(void *atomic)
{
	auto render = reinterpret_cast<RenderRwObject>(g_origWeaponAtomicRender);
	const BYTE *player = *reinterpret_cast<const BYTE *const *>(0xB6F5F0);
	if (atomic && player) {
		const void *owner = *reinterpret_cast<void *const *>(static_cast<const BYTE *>(atomic) + 0x3C);
		if (owner && *reinterpret_cast<void *const *>(player + 0x4F4) == owner)
			return RenderEquippedAtomic(atomic, render);
	}
	return render(atomic);
}

static DWORD g_origRainHaze = 0;
static DWORD g_origRainSplash = 0;

static inline bool ShouldSuppressVanillaEntityShadows()
{
	// Hide GTA:SA's 2004 black circular ped blob and dark rectangular vehicle shadow decal
	// ONLY when ModernDisplay's custom GPU shadow pipeline (CSM or Screen-Space Sun Shadows)
	// is actually active (outdoors, daytime sun above horizon, not in heavy rain).
	const bool gpuShadowsEnabled = (g_cfg.backend == RenderBackend::D3D11 && g_cfg.csmQuality > 0) || g_cfg.sunShadows > 0.001f;
	if (!gpuShadowsEnabled) return false;
	__try {
		if (*(const int *)0x00B72914 != 0) return false; // interior -> keep vanilla shadows
		const float rain = *(const float *)0x00C81324;
		if (rain >= 0.88f) return false;
		const int sunIdx = *(const int *)0x00B79FD0;
		if (sunIdx >= 0 && sunIdx < 16) {
			const float *sv = (const float *)(0x00B7CA50 + (size_t)sunIdx * 12u);
			const float slen = sv[0] * sv[0] + sv[1] * sv[1] + sv[2] * sv[2];
			if (slen <= 1e-4f || (sv[2] * sv[2] < 0.0009f * slen) || sv[2] <= 0.0f) return false; // night
		}
	} __except (EXCEPTION_EXECUTE_HANDLER) {}
	return true;
}

static DWORD g_origRtShadowUpdate = 0;
static void __fastcall hkRtShadowUpdate(void *mgr, void *)
{
	if (ShouldSuppressVanillaEntityShadows()) return;
	if (g_origRtShadowUpdate)
		reinterpret_cast<void(__thiscall *)(void *)>(g_origRtShadowUpdate)(mgr);
}

static DWORD g_origDoRtShadow[2] = {};
template <int Site>
static void __fastcall hkDoRtShadowT(void *mgr, void *, void *entity)
{
	if (ShouldSuppressVanillaEntityShadows()) return;
	if (g_origDoRtShadow[Site])
		reinterpret_cast<void(__thiscall *)(void *, void *)>(g_origDoRtShadow[Site])(mgr, entity);
}

static DWORD g_origPedBlobShadow[2] = {};
template <int Site>
static void __cdecl hkPedBlobShadowT(void *ped, float dX, float dY, float fX, float fY, float sX, float sY)
{
	if (ShouldSuppressVanillaEntityShadows()) return;
	if (g_origPedBlobShadow[Site])
		reinterpret_cast<void(__cdecl *)(void *, float, float, float, float, float, float)>(g_origPedBlobShadow[Site])(ped, dX, dY, fX, fY, sX, sY);
}

static DWORD g_origVehShadow[5] = {};
template <int Site>
static void __cdecl hkVehShadowT(void *veh, int vehType)
{
	if (ShouldSuppressVanillaEntityShadows()) return;
	if (g_origVehShadow[Site])
		reinterpret_cast<void(__cdecl *)(void *, int)>(g_origVehShadow[Site])(veh, vehType);
}

// In GTA:SA 1.0 US, CWeather::AddRain (0x72A9A0) and CWeather::RenderRainStreaks (0x72AF70)
// call CCullZones::CamNoRain (0x72DDB0) / PlayerNoRain (0x72DDC0), which suppress rain under
// bridges and overpasses. Restrict rain suppression strictly to interiors (CGame::currArea != 0).
static int __cdecl hkWeatherCamNoRain()
{
	if (!g_cfg.rainFx && g_cfg.ssrQuality == 0)
		return reinterpret_cast<bool(__cdecl *)()>(0x72DDB0)() ? 1 : 0;
	return (*(const int *)0x00B72914 != 0) ? 1 : 0;
}

static int __cdecl hkWeatherPlayerNoRain()
{
	if (!g_cfg.rainFx && g_cfg.ssrQuality == 0)
		return reinterpret_cast<bool(__cdecl *)()>(0x72DDC0)() ? 1 : 0;
	return (*(const int *)0x00B72914 != 0) ? 1 : 0;
}

static void __cdecl hkGameProcess()
{
	NotifyInputSample();
	((void(__cdecl *)())g_origGameProcess)();
}

static void __cdecl hkRenderEffects()
{
	((void(__cdecl *)())g_origRenderEffects)();
	NotifyBefore2dStuff();
}

struct WheelPosition {
	float x, y, z;
};

// GTA SA 1.0 US, FxPrtMult_c and the position overload of FxSystem_c::AddParticle.
struct RainParticleMult {
	float red, green, blue, alpha, size, rotation, life;
};
using AddRainParticle = void(__thiscall *)(void *, WheelPosition *, WheelPosition *, float,
                                          RainParticleMult *, float, float, float, unsigned char);

struct RainParticleBudget {
	DWORD lastTick = 0;
	float credits = 1.0f;

	bool Take(float perSecond, float burst)
	{
		const DWORD now = GetTickCount();
		if (now != lastTick) {
			const float replenished = credits + (now - lastTick) * (perSecond * .001f);
			credits = replenished < burst ? replenished : burst;
			lastTick = now;
		}
		if (credits < 1.0f) return false;
		credits -= 1.0f;
		return true;
	}
};

static void __fastcall hkRainHaze(void *fx, void *, WheelPosition *pos, WheelPosition *velocity,
                                 float age, RainParticleMult *mult, float rotation,
                                 float brightness, float localTime, unsigned char flags)
{
	auto emit = reinterpret_cast<AddRainParticle>(g_origRainHaze);
	if (!g_cfg.rainFx || !mult || !pos) {
		emit(fx, pos, velocity, age, mult, rotation, brightness, localTime, flags);
		return;
	}
	// Same camera origin used by CWeather::AddRain when it places the haze.
	const BYTE *matrix = *reinterpret_cast<const BYTE *const *>(0xB6F03C);
	const auto *camera = reinterpret_cast<const WheelPosition *>(matrix ? matrix + 0x30 : (const BYTE *)0xB6F02C);
	const float dx = pos->x - camera->x, dy = pos->y - camera->y;
	const float distance2 = dx * dx + dy * dy;
	if (distance2 <= 144.0f || mult->alpha <= 0.0f) return;
	static RainParticleBudget budget;
	if (!budget.Take(12.0f, 1.0f)) return;
	float fade = (distance2 - 144.0f) / (400.0f - 144.0f);
	if (fade > 1.0f) fade = 1.0f;
	auto mist = *mult;
	mist.alpha *= fade * .16f;
	mist.size *= .55f;
	emit(fx, pos, velocity, age, &mist, rotation, brightness, localTime, flags);
}

static void __fastcall hkRainSplash(void *fx, void *, WheelPosition *pos, WheelPosition *velocity,
                                   float age, RainParticleMult *mult, float rotation,
                                   float brightness, float localTime, unsigned char flags)
{
	auto emit = reinterpret_cast<AddRainParticle>(g_origRainSplash);
	if (!g_cfg.rainFx || !mult) {
		emit(fx, pos, velocity, age, mult, rotation, brightness, localTime, flags);
		return;
	}
	static RainParticleBudget budget;
	if (!budget.Take(160.0f, 10.0f)) return;
	auto splash = *mult;
	splash.alpha *= .65f;
	splash.size *= .75f;
	emit(fx, pos, velocity, age, &splash, rotation, brightness, localTime, flags);
}

static void __fastcall hkWheelSpray(void *fx, void *, void *vehicle, WheelPosition position,
                                   unsigned char spinning, unsigned char inWater, float brightness)
{
	const int mode = g_cfg.wheelSpray;
	if (mode == 0) {
		static bool logged = false;
		if (!logged) { logged = true; Log("Graphics: wheel spray suppressed"); }
		return;
	}
	if (mode == 2 && inWater) {
		struct VehicleSpray {
			void *vehicle;
			DWORD lastBurst;
			unsigned count;
		};
		static VehicleSpray recent[256] = {};
		auto &entry = recent[(reinterpret_cast<uintptr_t>(vehicle) >> 4) & 255u];
		const DWORD now = GetTickCount();
		if (entry.vehicle != vehicle || now - entry.lastBurst >= 33) {
			entry = { vehicle, now, 0 };
		}
		if (entry.count >= 2) {
			static bool logged = false;
			if (!logged) { logged = true; Log("Graphics: water spray rate limit active"); }
			return;
		}
		++entry.count;
	}
	using AddWheelSpray = void(__thiscall *)(void *, void *, WheelPosition, unsigned char, unsigned char, float);
	((AddWheelSpray)g_origWheelSpray)(fx, vehicle, position, spinning, inWater, brightness);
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

	// GTA:SA 1.0 US: CGame::Process call in Idle (0x53E981 -> 0x53BEE0), right before CPad::UpdatePads.
	// allowChained=true so we seamlessly chain on top of CLEO / SilentPatch / FramerateVigilante / SAMPFUNCS!
	tryHookCall(0x53E981, 0x53BEE0, true, (void *)hkGameProcess, &g_origGameProcess, "Reflex: input marker");
	// GTA:SA 1.0 US: RenderEffects + CPostEffects::Render call in Idle (0x53EAD3 -> 0x53E170).
	// samp.dll overwrites 0x53EB12 (Render2dStuff), so hooking 0x53EAD3 and running NotifyBefore2dStuff()
	// right after it returns guarantees we capture the complete 3D color + INTZ depth buffer BEFORE
	// both SA-MP (chat/dialogs/nametags) and GTA SA (HUD/radar) draw any 2D UI.
	tryHookCall(0x53EAD3, 0x53E170, true,  (void *)hkRenderEffects, &g_origRenderEffects, "Graphics: 3D/2D boundary");
	tryHookCall(0x6D2DA8, 0x49FB30, false, (void *)hkWheelSpray, &g_origWheelSpray, "Graphics: wheel spray in water");
	tryHookCall(0x6D2FE7, 0x49FB30, false, (void *)hkWheelSpray, &g_origWheelSpray, "Graphics: wheel spray on roads");
	tryHookCall(0x53439C, 0x749B20, false, (void *)hkEntityClumpRender, &g_origClumpRender, "Rain: player reflection");
	// RenderWeaponCB submits the positioned atomic through this call in both GTA and SilentPatch.
	tryHookCall(0x7336D7, 0x7491C0, false, (void *)hkWeaponAtomicRender, &g_origWeaponAtomicRender, "Rain: equipped weapon");
	tryHookCall(0x72AF59, 0x4AA440, false, (void *)hkRainHaze, &g_origRainHaze, "Rain: camera haze");
	tryHookCall(0x72AD55, 0x4AA440, false, (void *)hkRainSplash, &g_origRainSplash, "Rain: surface splashes");

	// Suppress GTA:SA's legacy black ped blob / realtime shadow and square vehicle underside decal when custom GPU shadows are active
	// (leaves CShadows::StoreCarLightShadow at 0x70C500 untouched so headlights, brake lights & sirens stay 100% intact).
	tryHookCall(0x53EA0D, 0x706AB0, true, (void *)hkRtShadowUpdate,       &g_origRtShadowUpdate,   "Shadows: realtime manager");
	tryHookCall(0x5B1F3C, 0x706BA0, true, (void *)hkDoRtShadowT<0>,       &g_origDoRtShadow[0],    "Shadows: player realtime");
	tryHookCall(0x5E68A8, 0x706BA0, true, (void *)hkDoRtShadowT<1>,       &g_origDoRtShadow[1],    "Shadows: ped realtime");
	tryHookCall(0x5B1F81, 0x707B40, true, (void *)hkPedBlobShadowT<0>,    &g_origPedBlobShadow[0], "Shadows: player blob");
	tryHookCall(0x5E6900, 0x707B40, true, (void *)hkPedBlobShadowT<1>,    &g_origPedBlobShadow[1], "Shadows: ped blob");
	tryHookCall(0x6ABCF5, 0x70BDA0, true, (void *)hkVehShadowT<0>,        &g_origVehShadow[0],     "Shadows: car decal");
	tryHookCall(0x6BD667, 0x70BDA0, true, (void *)hkVehShadowT<1>,        &g_origVehShadow[1],     "Shadows: bike decal");
	tryHookCall(0x6C0B21, 0x70BDA0, true, (void *)hkVehShadowT<2>,        &g_origVehShadow[2],     "Shadows: bmx decal");
	tryHookCall(0x6C58A0, 0x70BDA0, true, (void *)hkVehShadowT<3>,        &g_origVehShadow[3],     "Shadows: heli decal");
	tryHookCall(0x6CA73A, 0x70BDA0, true, (void *)hkVehShadowT<4>,        &g_origVehShadow[4],     "Shadows: plane decal");

	// Hook CCullZones::CamNoRain (0x72DDB0) and PlayerNoRain (0x72DDC0) calls inside
	// CWeather::AddRain (0x72A9A0) and CWeather::RenderRainStreaks (0x72AF70) so rain does not
	// vanish under bridges/overpasses and is suppressed only in real interiors (CGame::currArea != 0).
	bool isUs10 = false;
	__try {
		isUs10 = (*(const DWORD *)0x0082457C == 0x94BFu || *(const DWORD *)0x008245BC == 0x94BFu);
	} __except (EXCEPTION_EXECUTE_HANDLER) { isUs10 = false; }
	if (isUs10) {
		constexpr DWORD kWeatherRainStart = 0x72A9A0;
		constexpr DWORD kWeatherRainEnd   = 0x72B630;
		MEMORY_BASIC_INFORMATION mbi = {};
		if (VirtualQuery((void *)(uintptr_t)kWeatherRainStart, &mbi, sizeof(mbi)) &&
		    mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
		    (uintptr_t)mbi.BaseAddress + mbi.RegionSize >= (uintptr_t)kWeatherRainEnd) {
			int hookedSites = 0;
			for (DWORD addr = kWeatherRainStart; addr + 5 <= kWeatherRainEnd; ++addr) {
				const BYTE *p = (const BYTE *)(uintptr_t)addr;
				if (p[0] != 0xE8) continue;
				int32_t rel = 0;
				memcpy(&rel, p + 1, 4);
				const DWORD target = (DWORD)(addr + 5 + rel);
				if (target == 0x72DDB0) {
					if (HookCallSite(addr, (void *)hkWeatherCamNoRain, nullptr)) {
						++hookedSites;
						addr += 4;
					}
				} else if (target == 0x72DDC0) {
					if (HookCallSite(addr, (void *)hkWeatherPlayerNoRain, nullptr)) {
						++hookedSites;
						addr += 4;
					}
				}
			}
			if (hookedSites > 0)
				Log("Rain: cull-zone suppression replaced with interior-only check (%d sites)", hookedSites);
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
		if (HMODULE kbRe = GetModuleHandleA("kernelbase.dll")) {
			void *fnRe = (void *)GetProcAddress(kbRe, "RaiseException");
			void *trampRe = nullptr;
			if (fnRe && HookHotpatchFn(fnRe, (void *)hkRaiseException, &trampRe)) {
				g_origRaiseException = (RaiseException_t)trampRe;
				Log("Compatibility: kernelbase!RaiseException guard active (prevents modloader.asi 0x406D1388 shutdown)");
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
