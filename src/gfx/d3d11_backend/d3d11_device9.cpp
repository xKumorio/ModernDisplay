// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
#include "d3d11_device9.h"
#include "../async_screenshot.h"
#include "../hiz_culler.h"
#include "../../core/log.h"
#include "../../core/patch.h"
#include "../../core/profiler.h"
#include "../../core/profiler_stack.h"
#include "../../core/samp.h"
#include "../../core/scheduler.h"
#include "../../ui/settings_menu.h"

#include <algorithm>
#include <d3d11_1.h>
#include <emmintrin.h>
#include <intrin.h>
#include <math.h>
#include <shobjidl.h>
#include <string.h>

namespace d11 {

namespace {

// Single-pass SSE2 compare+copy for D3D9 float4 shader constants; returns true iff any register changed
// and outputs the exact [firstDiff..lastDiff] inclusive register range that actually changed.
static inline bool UpdateConstFDirect(float (*dst)[4], const float *src, UINT start, UINT n,
                                      int &firstDiff, int &lastDiff)
{
	int lo = 256, hi = -1;
	for (UINT i = 0; i < n; ++i) {
		__m128i sv = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i * 4u));
		__m128i *dp = reinterpret_cast<__m128i *>(dst[start + i]);
		__m128i dv = _mm_loadu_si128(dp);
		if (_mm_movemask_epi8(_mm_cmpeq_epi32(sv, dv)) != 0xFFFF) {
			_mm_storeu_si128(dp, sv);
			const int reg = (int)(start + i);
			if (lo == 256) lo = reg;
			hi = reg;
		}
	}
	if (hi < 0) return false;
	firstDiff = lo;
	lastDiff = hi;
	return true;
}

static inline int FindFirstConstFDiff(const float (*dst)[4], const float *src, UINT start, UINT n)
{
	for (UINT i = 0; i < n; ++i) {
		__m128i sv = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i * 4u));
		__m128i dv = _mm_loadu_si128(reinterpret_cast<const __m128i *>(dst[start + i]));
		if (_mm_movemask_epi8(_mm_cmpeq_epi32(sv, dv)) != 0xFFFF)
			return (int)i;
	}
	return -1;
}

static inline unsigned long BitScan64(uint64_t v)
{
	unsigned long idx = 0;
	uint32_t lo = (uint32_t)(v & 0xFFFFFFFFu);
	if (lo) { _BitScanForward(&idx, lo); return idx; }
	uint32_t hi = (uint32_t)(v >> 32);
	_BitScanForward(&idx, hi);
	return idx + 32u;
}

static constexpr UINT kMsgDeferMinimize   = WM_APP + 0x4D2;
static constexpr UINT kMsgRecoverTaskbar  = WM_APP + 0x4D3;
static UINT           g_msgTaskbarCreated = 0;

typedef HRESULT(WINAPI *D3DXLoadSurfaceFromSurface_t)(
	IDirect3DSurface9 *pDestSurface, CONST PALETTEENTRY *pDestPalette, CONST RECT *pDestRect,
	IDirect3DSurface9 *pSrcSurface,  CONST PALETTEENTRY *pSrcPalette,  CONST RECT *pSrcRect,
	DWORD Filter, D3DCOLOR ColorKey);

static constexpr int kMaxD3dxModules = 5;
static const char *const kD3dxModuleNames[kMaxD3dxModules] = {
	"d3dx9_25.dll", "d3dx9_43.dll", "d3dx9_42.dll", "d3dx9_40.dll", "d3dx9_36.dll"
};
static D3DXLoadSurfaceFromSurface_t g_origD3dxLoadSurface[kMaxD3dxModules] = {};
static bool                         g_d3dxLoadSurfaceHooked[kMaxD3dxModules] = {};

static HRESULT RunD3dxLoadSurfaceHook(
	int slotIdx,
	IDirect3DSurface9 *pDestSurface, CONST PALETTEENTRY *pDestPalette, CONST RECT *pDestRect,
	IDirect3DSurface9 *pSrcSurface,  CONST PALETTEENTRY *pSrcPalette,  CONST RECT *pSrcRect,
	DWORD Filter, D3DCOLOR ColorKey)
{
	// GPU fast path for D3DXLoadSurfaceFromSurface (e.g. SA-MP CObject::SetMaterialText copying
	// from an ID3DXRenderToSurface RenderTarget to a managed object texture): avoids d3dx9's
	// CPU LockRect fallback which would otherwise force synchronous GPU->CPU staging readbacks (rbSurf)!
	D3D11Device9 *dev = GetActiveD3D11Device();
	const bool filterOk = (Filter == 0xFFFFFFFFu) || (((Filter & 0x00670000u) == 0u) && ((Filter & 0xFFFFu) <= 5u));
	if (dev && GetCurrentThreadId() == dev->MainThreadId() &&
	    pDestSurface && pSrcSurface && !pDestPalette && !pSrcPalette && ColorKey == 0 && filterOk) {
		D11Surface9 *s = nullptr;
		D11Surface9 *d = nullptr;
		if (SUCCEEDED(pSrcSurface->QueryInterface(IID_D11Surface9, (void **)&s)) && s) {
			if (SUCCEEDED(pDestSurface->QueryInterface(IID_D11Surface9, (void **)&d)) && d) {
				if (s->D3DTex() && d->D3DTex() && !s->NeedsCpuConv() && !d->NeedsCpuConv()) {
					RECT srcRc = pSrcRect ? *pSrcRect : RECT{ 0, 0, (LONG)s->Desc().Width, (LONG)s->Desc().Height };
					RECT dstRc = pDestRect ? *pDestRect : RECT{ 0, 0, (LONG)d->Desc().Width, (LONG)d->Desc().Height };
					if (srcRc.left < 0) srcRc.left = 0;
					if (srcRc.top  < 0) srcRc.top  = 0;
					if (srcRc.right  > (LONG)s->Desc().Width)  srcRc.right  = (LONG)s->Desc().Width;
					if (srcRc.bottom > (LONG)s->Desc().Height) srcRc.bottom = (LONG)s->Desc().Height;
					if (dstRc.left < 0) dstRc.left = 0;
					if (dstRc.top  < 0) dstRc.top  = 0;
					if (dstRc.right  > (LONG)d->Desc().Width)  dstRc.right  = (LONG)d->Desc().Width;
					if (dstRc.bottom > (LONG)d->Desc().Height) dstRc.bottom = (LONG)d->Desc().Height;
					const LONG sw = srcRc.right - srcRc.left, sh = srcRc.bottom - srcRc.top;
					const LONG dw = dstRc.right - dstRc.left, dh = dstRc.bottom - dstRc.top;
					if (sw > 0 && sh > 0 && dw > 0 && dh > 0) {
						D3D11_TEXTURE2D_DESC sd = {}, dd = {};
						s->D3DTex()->GetDesc(&sd);
						d->D3DTex()->GetDesc(&dd);
						const bool sameFmt = (sd.Format == dd.Format);
						const bool dstIsBC = (dd.Format == DXGI_FORMAT_BC1_UNORM ||
						                      dd.Format == DXGI_FORMAT_BC2_UNORM ||
						                      dd.Format == DXGI_FORMAT_BC3_UNORM);
						const bool directCopyOk = sameFmt && sw == dw && sh == dh && s->D3DTex() != d->D3DTex() &&
						    (!dstIsBC || ((srcRc.left & 3) == 0 && (srcRc.top & 3) == 0 &&
						                  (dstRc.left & 3) == 0 && (dstRc.top & 3) == 0));
						const bool dstRtvFmtOk = !dstIsBC && sd.ArraySize == 1 && dd.ArraySize == 1 &&
						    (dd.Format == DXGI_FORMAT_B8G8R8A8_UNORM || dd.Format == DXGI_FORMAT_B8G8R8X8_UNORM ||
						     dd.Format == DXGI_FORMAT_R8G8B8A8_UNORM || dd.Format == DXGI_FORMAT_A8_UNORM ||
						     dd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT || dd.Format == DXGI_FORMAT_R32G32B32A32_FLOAT ||
						     dd.Format == DXGI_FORMAT_R32_FLOAT || dd.Format == DXGI_FORMAT_R16G16_FLOAT);
						const bool shaderBlitOk = dstRtvFmtOk && s->Srv() != nullptr;
						if (directCopyOk || shaderBlitOk) {
							const D3DTEXTUREFILTERTYPE flt =
								((Filter & 0xFFFFu) == 1u || (Filter & 0xFFFFu) == 2u) ? D3DTEXF_POINT : D3DTEXF_LINEAR;
							if (SUCCEEDED(dev->StretchRect(pSrcSurface, &srcRc, pDestSurface, &dstRc, flt))) {
								if (d->AutogenMips() && d->Subresource() == 0 && d->OwnerTex())
									d->OwnerTex()->GenerateMipSubLevels();
								d->ReleasePrivate();
								s->ReleasePrivate();
								return S_OK;
							}
						}
					}
				}
				d->ReleasePrivate();
			}
			s->ReleasePrivate();
		}
	}
	D3DXLoadSurfaceFromSurface_t orig = g_origD3dxLoadSurface[slotIdx];
	return orig ? orig(pDestSurface, pDestPalette, pDestRect, pSrcSurface, pSrcPalette, pSrcRect, Filter, ColorKey) : E_FAIL;
}

template <int SlotIdx>
static HRESULT WINAPI hkD3DXLoadSurfaceFromSurfaceT(
	IDirect3DSurface9 *pDestSurface, CONST PALETTEENTRY *pDestPalette, CONST RECT *pDestRect,
	IDirect3DSurface9 *pSrcSurface,  CONST PALETTEENTRY *pSrcPalette,  CONST RECT *pSrcRect,
	DWORD Filter, D3DCOLOR ColorKey)
{
	return RunD3dxLoadSurfaceHook(SlotIdx, pDestSurface, pDestPalette, pDestRect, pSrcSurface, pSrcPalette, pSrcRect, Filter, ColorKey);
}

static void TryInstallD3dxSurfaceHook()
{
	static void *const kHooks[kMaxD3dxModules] = {
		(void *)&hkD3DXLoadSurfaceFromSurfaceT<0>,
		(void *)&hkD3DXLoadSurfaceFromSurfaceT<1>,
		(void *)&hkD3DXLoadSurfaceFromSurfaceT<2>,
		(void *)&hkD3DXLoadSurfaceFromSurfaceT<3>,
		(void *)&hkD3DXLoadSurfaceFromSurfaceT<4>,
	};
	for (int i = 0; i < kMaxD3dxModules; ++i) {
		if (g_d3dxLoadSurfaceHooked[i]) continue;
		HMODULE mod = GetModuleHandleA(kD3dxModuleNames[i]);
		if (!mod) continue;
		void *fn = (void *)GetProcAddress(mod, "D3DXLoadSurfaceFromSurface");
		if (!fn) continue;
		void *tramp = nullptr;
		if (HookHotpatchFn(fn, kHooks[i], &tramp) || HookInlineFn(fn, kHooks[i], &tramp)) {
			g_origD3dxLoadSurface[i] = (D3DXLoadSurfaceFromSurface_t)tramp;
			g_d3dxLoadSurfaceHooked[i] = true;
			Log("D3D11Backend: GPU surface copy hook ready (%s!D3DXLoadSurfaceFromSurface)", kD3dxModuleNames[i]);
		}
	}
}

struct ScopedProfRes {
	int     slot;
	int64_t t0;
	explicit ScopedProfRes(int s) : slot(s), t0(ProfIsActive() ? ProfQpcNow() : 0) {}
	~ScopedProfRes() {
		if (t0) {
			auto &p = ProfSlot(slot);
			p.resCreateMs += ProfTicksToMs(ProfQpcNow() - t0);
			p.resCreateCnt++;
		}
	}
};

struct ScopedProfSync {
	int      slot;
	uint32_t reason;
	int64_t  t0;
	ScopedProfSync(int s, uint32_t r) : slot(s), reason(r), t0(ProfIsActive() ? ProfQpcNow() : 0) {}
	~ScopedProfSync() {
		if (t0) {
			auto &p = ProfSlot(slot);
			p.syncFlushMs += ProfTicksToMs(ProfQpcNow() - t0);
			p.syncFlushCnt++;
			p.syncReasons |= reason;
		}
	}
};
static D3D11Device9  *g_activeD11 = nullptr;
static WNDPROC        g_savedWndProc = nullptr;
static bool           g_savedWndUnicode = false;
static SetCursorPos_t   g_rawSetCursorPos = nullptr;
static GetClientRect_t  g_rawGetClientRect = nullptr;
static ScreenToClient_t g_rawScreenToClient = nullptr;
static ClientToScreen_t g_rawClientToScreen = nullptr;

typedef HRESULT(STDMETHODCALLTYPE *D11PresentEntry_t)(IDirect3DDevice9 *, CONST RECT *, CONST RECT *, HWND, CONST RGNDATA *);
typedef HRESULT(STDMETHODCALLTYPE *D11ResetEntry_t)(IDirect3DDevice9 *, D3DPRESENT_PARAMETERS *);
typedef HRESULT(STDMETHODCALLTYPE *D11EndSceneEntry_t)(IDirect3DDevice9 *);
static D11PresentEntry_t  g_detourPresent  = nullptr;
static D11ResetEntry_t    g_detourReset    = nullptr;
static D11EndSceneEntry_t g_detourEndScene = nullptr;

static bool ShouldSkipAutoMinimize(HWND gameHwnd)
{
	HWND fg = GetForegroundWindow();
	if (!fg || fg == gameHwnd) return true;
	if (MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST) != MonitorFromWindow(gameHwnd, MONITOR_DEFAULTTONEAREST))
		return true;
	LONG ex = GetWindowLongW(fg, GWL_EXSTYLE);
	if ((ex & (WS_EX_TOPMOST | WS_EX_LAYERED)) == (WS_EX_TOPMOST | WS_EX_LAYERED))
		return true;
	DWORD fgPid = 0;
	GetWindowThreadProcessId(fg, &fgPid);
	if (fgPid) {
		HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, fgPid);
		if (hp) {
			wchar_t exePath[MAX_PATH] = {};
			DWORD len = MAX_PATH;
			bool isOverlay = false;
			if (QueryFullProcessImageNameW(hp, 0, exePath, &len)) {
				const wchar_t *base = wcsrchr(exePath, L'\\');
				base = base ? base + 1 : exePath;
				if (_wcsicmp(base, L"NVIDIA Overlay.exe") == 0 ||
				    _wcsicmp(base, L"NVIDIA Share.exe") == 0 ||
				    _wcsicmp(base, L"GameBar.exe") == 0)
					isOverlay = true;
			}
			CloseHandle(hp);
			if (isOverlay) return true;
		}
	}
	return false;
}

template <typename T>
static inline void SafeRel(T *&p) { if (p) { p->Release(); p = nullptr; } }

static inline BOOL GetRealClientRect(HWND hwnd, LPRECT rc)
{
	return g_rawGetClientRect ? g_rawGetClientRect(hwnd, rc) : GetClientRect(hwnd, rc);
}

static inline BOOL RealScreenToClient(HWND hwnd, LPPOINT pt)
{
	return g_rawScreenToClient ? g_rawScreenToClient(hwnd, pt) : ScreenToClient(hwnd, pt);
}

static inline BOOL RealClientToScreen(HWND hwnd, LPPOINT pt)
{
	return g_rawClientToScreen ? g_rawClientToScreen(hwnd, pt) : ClientToScreen(hwnd, pt);
}

static void EnsureTaskbarTab(HWND hwnd)
{
	if (!IsWindow(hwnd)) return;
	static const CLSID kClsid = { 0x56FDF344, 0xFD6D, 0x11D0, { 0x95, 0x8A, 0x00, 0x60, 0x97, 0xC9, 0xA0, 0x90 } };
	static const IID   kIid   = { 0x56FDF342, 0xFD6D, 0x11D0, { 0x95, 0x8A, 0x00, 0x60, 0x97, 0xC9, 0xA0, 0x90 } };
	bool didInit = false;
	ITaskbarList *tb = nullptr;
	HRESULT hr = CoCreateInstance(kClsid, nullptr, CLSCTX_INPROC_SERVER, kIid, (void **)&tb);
	if (hr == CO_E_NOTINITIALIZED && SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) {
		didInit = true;
		hr = CoCreateInstance(kClsid, nullptr, CLSCTX_INPROC_SERVER, kIid, (void **)&tb);
	}
	if (SUCCEEDED(hr) && tb) {
		if (SUCCEEDED(tb->HrInit())) tb->AddTab(hwnd);
		tb->Release();
	}
	if (didInit) CoUninitialize();
}

static void QueryMonitorRect(HWND hwnd, RECT &rc, UINT &refreshHz, RECT *workRcOut = nullptr)
{
	HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
	MONITORINFOEXW mi = {};
	mi.cbSize = sizeof(mi);
	if (GetMonitorInfoW(mon, &mi)) {
		rc = mi.rcMonitor;
		if (workRcOut) *workRcOut = mi.rcWork;
		DEVMODEW dm = {};
		dm.dmSize = sizeof(dm);
		refreshHz = (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 0)
			? dm.dmDisplayFrequency : 60u;
	} else {
		rc = { 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
		if (workRcOut) *workRcOut = rc;
		refreshHz = 60u;
	}
}

static void BringGameWindowToFront(HWND hwnd)
{
	if (!IsWindow(hwnd)) return;
	if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
	HWND fg = GetForegroundWindow();
	if (fg == hwnd) return;
	DWORD curTid = GetCurrentThreadId();
	DWORD fgPid = 0;
	DWORD fgTid = fg ? GetWindowThreadProcessId(fg, &fgPid) : 0;
	// Never AttachThreadInput cross-process (e.g. to an external launcher UI thread on Win10):
	// if that external launcher is busy/waiting on gta_sa.exe, cross-process AttachThreadInput deadlocks.
	bool attached = (fgTid != 0 && fgTid != curTid && fgPid == GetCurrentProcessId() &&
	                 AttachThreadInput(fgTid, curTid, TRUE) != FALSE);
	SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
	SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
	BringWindowToTop(hwnd);
	SetForegroundWindow(hwnd);
	if (GetForegroundWindow() == hwnd && GetFocus() != hwnd) SetFocus(hwnd);
	SetActiveWindow(hwnd);
	if (attached) AttachThreadInput(fgTid, curTid, FALSE);
}

static bool IsGtaSaUs10()
{
	static int s_cached = -1;
	if (s_cached >= 0) return s_cached != 0;
	bool ok = false;
	__try {
		if (*(const DWORD *)0x0082457C == 0x94BFu || *(const DWORD *)0x008245BC == 0x94BFu)
			ok = true;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		ok = false;
	}
	s_cached = ok ? 1 : 0;
	return ok;
}

static void ComputeScaledGameSize(UINT baseW, UINT baseH, UINT &outW, UINT &outH)
{
	outW = baseW;
	outH = baseH;
}

static bool IsSceneProjection(const D3DMATRIX &p)
{
	return fabsf(p._34 - 1.0f) < 0.02f && fabsf(p._44) < 0.02f &&
	       fabsf(p._11) > 0.30f && fabsf(p._22) > 0.30f && p._33 > 0.99f && p._33 < 1.15f;
}

static bool IsRigidSceneView(const D3DMATRIX &m)
{
	const float r0 = m._11 * m._11 + m._12 * m._12 + m._13 * m._13;
	const float r1 = m._21 * m._21 + m._22 * m._22 + m._23 * m._23;
	const float r2 = m._31 * m._31 + m._32 * m._32 + m._33 * m._33;
	return fabsf(r0 - 1.0f) < 0.05f && fabsf(r1 - 1.0f) < 0.05f && fabsf(r2 - 1.0f) < 0.05f &&
	       fabsf(m._44 - 1.0f) < 0.02f &&
	       (fabsf(m._41) + fabsf(m._42) + fabsf(m._43) > 0.05f);
}

static int MapTransformSlot(D3DTRANSFORMSTATETYPE st)
{
	if (st == D3DTS_VIEW) return 0;
	if (st == D3DTS_PROJECTION) return 1;
	if (st >= D3DTS_TEXTURE0 && st <= D3DTS_TEXTURE3) return 2 + (int)(st - D3DTS_TEXTURE0);
	if (st == D3DTS_WORLD || (UINT)st == 256u) return 6;
	return -1;
}

static UINT ComputePrimVerts(D3DPRIMITIVETYPE type, UINT primCount)
{
	switch (type) {
	case D3DPT_POINTLIST:     return primCount;
	case D3DPT_LINELIST:      return primCount * 2u;
	case D3DPT_LINESTRIP:     return primCount + 1u;
	case D3DPT_TRIANGLELIST:  return primCount * 3u;
	case D3DPT_TRIANGLESTRIP: return primCount + 2u;
	case D3DPT_TRIANGLEFAN:   return primCount + 2u;
	default:                  return 0u;
	}
}

static size_t CountD3D9ShaderDwords(const DWORD *fn)
{
	if (!fn) return 0;
	const DWORD ver = fn[0];
	const UINT majorVer = D3DSHADER_VERSION_MAJOR(ver);
	size_t i = 1;
	constexpr size_t kMax = 65536;
	while (i < kMax) {
		DWORD tok = fn[i++];
		DWORD op = tok & D3DSI_OPCODE_MASK;
		if (op == D3DSIO_END) return i;
		if (op == D3DSIO_COMMENT) {
			i += (tok & D3DSI_COMMENTSIZE_MASK) >> D3DSI_COMMENTSIZE_SHIFT;
			continue;
		}
		if (majorVer >= 2u) {
			i += (tok & D3DSI_INSTLENGTH_MASK) >> D3DSI_INSTLENGTH_SHIFT;
		} else {
			if (op == D3DSIO_DEF || op == D3DSIO_DEFI) {
				i += 5u;
			} else if (op == D3DSIO_DEFB) {
				i += 2u;
			} else {
				while (i < kMax && (fn[i] & 0x80000000u) != 0u) ++i;
			}
		}
	}
	return 0;
}

static void MatIdentity(D3DMATRIX &m)
{
	memset(&m, 0, sizeof(m));
	m._11 = m._22 = m._33 = m._44 = 1.0f;
}

} // namespace

// ============================================================================
// D11SwapChain9 & D11StateBlock9
// ============================================================================

class D11SwapChain9 final : public IDirect3DSwapChain9 {
public:
	explicit D11SwapChain9(D3D11Device9 *dev) : m_dev(dev) {}
	void Detach() { m_dev = nullptr; }

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObj) override
	{
		if (!ppvObj) return E_POINTER;
		if (riid == IID_IUnknown || riid == IID_IDirect3DSwapChain9) { *ppvObj = this; AddRef(); return S_OK; }
		*ppvObj = nullptr; return E_NOINTERFACE;
	}
	ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&m_ref); }
	ULONG STDMETHODCALLTYPE Release() override
	{
		ULONG r = (ULONG)InterlockedDecrement(&m_ref);
		if (r == 0) delete this;
		return r;
	}
	HRESULT STDMETHODCALLTYPE Present(CONST RECT *s, CONST RECT *d, HWND h, CONST RGNDATA *r, DWORD) override
	{
		return m_dev ? m_dev->Present(s, d, h, r) : D3DERR_INVALIDCALL;
	}
	HRESULT STDMETHODCALLTYPE GetFrontBufferData(IDirect3DSurface9 *dst) override
	{
		return m_dev ? m_dev->GetFrontBufferData(0, dst) : D3DERR_INVALIDCALL;
	}
	HRESULT STDMETHODCALLTYPE GetBackBuffer(UINT i, D3DBACKBUFFER_TYPE t, IDirect3DSurface9 **pp) override
	{
		return m_dev ? m_dev->GetBackBuffer(0, i, t, pp) : D3DERR_INVALIDCALL;
	}
	HRESULT STDMETHODCALLTYPE GetRasterStatus(D3DRASTER_STATUS *st) override
	{
		return m_dev ? m_dev->GetRasterStatus(0, st) : D3DERR_INVALIDCALL;
	}
	HRESULT STDMETHODCALLTYPE GetDisplayMode(D3DDISPLAYMODE *m) override
	{
		return m_dev ? m_dev->GetDisplayMode(0, m) : D3DERR_INVALIDCALL;
	}
	HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **pp) override
	{
		if (!pp || !m_dev) return D3DERR_INVALIDCALL;
		*pp = m_dev; m_dev->AddRef(); return S_OK;
	}
	HRESULT STDMETHODCALLTYPE GetPresentParameters(D3DPRESENT_PARAMETERS *pp) override
	{
		if (!pp || !m_dev) return D3DERR_INVALIDCALL;
		*pp = m_dev->PresentParams(); return S_OK;
	}
private:
	D3D11Device9 *m_dev;
	volatile LONG m_ref = 1;
};

class D11StateBlock9 final : public IDirect3DStateBlock9 {
public:
	D11StateBlock9(D3D11Device9 *dev, const D3D11Device9::StateSnapshot &snap, bool isFull)
		: m_dev(dev), m_snap(snap), m_isFull(isFull)
	{
		AddRefObjects();
	}
	~D11StateBlock9() { ReleaseObjects(); }

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObj) override
	{
		if (!ppvObj) return E_POINTER;
		if (riid == IID_IUnknown || riid == IID_IDirect3DStateBlock9) { *ppvObj = this; AddRef(); return S_OK; }
		*ppvObj = nullptr; return E_NOINTERFACE;
	}
	ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&m_ref); }
	ULONG STDMETHODCALLTYPE Release() override
	{
		ULONG r = (ULONG)InterlockedDecrement(&m_ref);
		if (r == 0) delete this;
		return r;
	}
	HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **pp) override
	{
		if (!pp || !m_dev) return D3DERR_INVALIDCALL;
		*pp = m_dev; m_dev->AddRef(); return S_OK;
	}
	HRESULT STDMETHODCALLTYPE Capture() override
	{
		if (!m_dev) return D3DERR_INVALIDCALL;
		ReleaseObjects();
		m_dev->CaptureStateBlock(m_snap, m_isFull);
		AddRefObjects();
		return S_OK;
	}
	HRESULT STDMETHODCALLTYPE Apply() override
	{
		if (!m_dev) return D3DERR_INVALIDCALL;
		m_dev->ApplyStateBlock(m_snap);
		return S_OK;
	}

private:
	void AddRefObjects()
	{
		uint32_t tm = m_snap.texMask;
		while (tm) {
			unsigned long i = 0; _BitScanForward(&i, tm); tm &= tm - 1u;
			if (m_snap.tex[i]) PrivAddRef(m_snap.tex[i]);
		}
		if (m_snap.hasVS && m_snap.vs) PrivAddRef(m_snap.vs);
		if (m_snap.hasPS && m_snap.ps) PrivAddRef(m_snap.ps);
		if (m_snap.hasVDecl && m_snap.vdecl) PrivAddRef(m_snap.vdecl);
		if (m_snap.hasIB && m_snap.ib) PrivAddRef(m_snap.ib);
		uint32_t sm = m_snap.streamMask;
		while (sm) {
			unsigned long i = 0; _BitScanForward(&i, sm); sm &= sm - 1u;
			if (m_snap.streams[i].vb) PrivAddRef(m_snap.streams[i].vb);
		}
	}
	void ReleaseObjects()
	{
		uint32_t tm = m_snap.texMask;
		while (tm) {
			unsigned long i = 0; _BitScanForward(&i, tm); tm &= tm - 1u;
			if (m_snap.tex[i]) SafePrivRel(m_snap.tex[i]);
		}
		if (m_snap.hasVS && m_snap.vs) SafePrivRel(m_snap.vs);
		if (m_snap.hasPS && m_snap.ps) SafePrivRel(m_snap.ps);
		if (m_snap.hasVDecl && m_snap.vdecl) SafePrivRel(m_snap.vdecl);
		if (m_snap.hasIB && m_snap.ib) SafePrivRel(m_snap.ib);
		uint32_t sm = m_snap.streamMask;
		while (sm) {
			unsigned long i = 0; _BitScanForward(&i, sm); sm &= sm - 1u;
			if (m_snap.streams[i].vb) SafePrivRel(m_snap.streams[i].vb);
		}
	}

	D3D11Device9 *m_dev;
	D3D11Device9::StateSnapshot m_snap;
	bool m_isFull = false;
	volatile LONG m_ref = 1;
};

// ============================================================================
// D3D11Device9 Lifecycle & Targets
// ============================================================================

D3D11Device9::D3D11Device9(IDirect3D9 *parentD3D, HWND gameHwnd, const D3DPRESENT_PARAMETERS &pp,
                           UINT adapter, D3DDEVTYPE devType, DWORD behaviorFlags, LUID luid, bool hasLuid)
	: m_parentD3D(parentD3D), m_gameHwnd(gameHwnd), m_pp(pp), m_adapter(adapter),
	  m_devType(devType), m_behaviorFlags(behaviorFlags), m_luid(luid), m_hasLuid(hasLuid)
{
	InitializeCriticalSectionAndSpinCount(&m_apiLock, 4000);
	if (m_parentD3D) m_parentD3D->AddRef();
	for (int i = 0; i < 256; ++i) {
		WORD v = (WORD)((i << 8) | i);
		m_gamma.red[i] = m_gamma.green[i] = m_gamma.blue[i] = v;
	}
	InitDefaultState();
}

D3D11Device9::~D3D11Device9()
{
	m_closing = true;
	AsyncScreenshotFlush();
	UnhookWindowProc();
	if (m_hD3dCursor) { DestroyIcon(m_hD3dCursor); m_hD3dCursor = nullptr; }
	if (g_activeD11 == this) g_activeD11 = nullptr;

	m_presenter.DrainAsync();
	DiscardDeferredTexUploads();
	m_cmdBuf[0].Reset(0);
	m_cmdBuf[1].Reset(0);

	for (int i = 0; i < 4; ++i) SafePrivRel(m_curRT[i]);
	SafePrivRel(m_curDS);
	for (int i = 0; i < 16; ++i) {
		if (!m_texNative2D[i] && !m_texNativeCube[i] && m_tex[i]) m_tex[i]->Release();
		m_texNative2D[i] = nullptr;
		m_texNativeCube[i] = nullptr;
		m_tex[i] = nullptr;
		if (m_streams[i].native) { m_streams[i].native->ReleasePrivate(); m_streams[i].native = nullptr; }
		else if (m_streams[i].vb) m_streams[i].vb->Release();
		m_streams[i].vb = nullptr;
	}
	m_boundTexMask = 0;
	if (m_vsNative) { m_vsNative->ReleasePrivate(); m_vsNative = nullptr; }
	else if (m_vs) m_vs->Release();
	m_vs = nullptr;
	if (m_psNative) { m_psNative->ReleasePrivate(); m_psNative = nullptr; }
	else if (m_ps) m_ps->Release();
	m_ps = nullptr;
	if (m_vdeclNative) { m_vdeclNative->ReleasePrivate(); m_vdeclNative = nullptr; }
	else if (m_vdecl) m_vdecl->Release();
	m_vdecl = nullptr;
	if (m_ibNative) { m_ibNative->ReleasePrivate(); m_ibNative = nullptr; }
	else if (m_ib) m_ib->Release();
	m_ib = nullptr;
	for (auto &kv : m_fvfCache) if (kv.second) kv.second->Release();
	m_fvfCache.clear();

	if (m_mainBBSurf) { m_mainBBSurf->DetachDevice(); SafeRel(m_mainBBSurf); }
	if (m_mainDSSurf) { m_mainDSSurf->DetachDevice(); SafeRel(m_mainDSSurf); }
	if (m_swapChain9) { m_swapChain9->Detach(); SafeRel(m_swapChain9); }

	DrainResourcePool(true);
	for (auto &st : m_stagingPool) SafeRel(st.tex);
	m_stagingPool.clear();
	AcquireSRWLockExclusive(&m_texScratchLock);
	for (int i = 0; i < kTexScratchSlots; ++i) {
		if (m_texScratch[i].buf) { free(m_texScratch[i].buf); m_texScratch[i].buf = nullptr; }
		m_texScratch[i] = {};
	}
	ReleaseSRWLockExclusive(&m_texScratchLock);
	ReleaseGameTargets();
	TrilogyPipeline::SyncTimeCycleOverride(false);
	m_trilogy.Shutdown();
	m_executor.Shutdown();
	ShutdownShaderTranspiler();
	m_presenter.Shutdown();
	SchedulerUnregisterGamesThread(m_mmcssGame);
	m_mmcssGame = nullptr;
	SchedulerShutdownProcess();
	SafeRel(m_parentD3D);
	DeleteCriticalSection(&m_apiLock);
}

void D3D11Device9::InitDefaultState()
{
	memset(m_rs, 0, sizeof(m_rs));
	m_rs[D3DRS_ZENABLE] = D3DZB_TRUE;
	HiZSetZTestEnabled(true);
	m_rs[D3DRS_FILLMODE] = D3DFILL_SOLID;
	m_rs[D3DRS_SHADEMODE] = D3DSHADE_GOURAUD;
	m_rs[D3DRS_ZWRITEENABLE] = TRUE;
	m_rs[D3DRS_SRCBLEND] = D3DBLEND_ONE;
	m_rs[D3DRS_DESTBLEND] = D3DBLEND_ZERO;
	m_rs[D3DRS_CULLMODE] = D3DCULL_CCW;
	m_rs[D3DRS_ZFUNC] = D3DCMP_LESSEQUAL;
	m_rs[D3DRS_ALPHAFUNC] = D3DCMP_ALWAYS;
	m_rs[D3DRS_FOGEND] = 0x3F800000u;
	m_rs[D3DRS_FOGDENSITY] = 0x3F800000u;
	m_rs[D3DRS_STENCILFAIL] = m_rs[D3DRS_STENCILZFAIL] = m_rs[D3DRS_STENCILPASS] = D3DSTENCILOP_KEEP;
	m_rs[D3DRS_STENCILFUNC] = D3DCMP_ALWAYS;
	m_rs[D3DRS_STENCILMASK] = m_rs[D3DRS_STENCILWRITEMASK] = 0xFFFFFFFFu;
	m_rs[D3DRS_TEXTUREFACTOR] = 0xFFFFFFFFu;
	m_rs[D3DRS_LIGHTING] = TRUE;
	m_rs[D3DRS_COLORVERTEX] = TRUE;
	m_rs[D3DRS_LOCALVIEWER] = TRUE;
	m_rs[D3DRS_DIFFUSEMATERIALSOURCE] = D3DMCS_COLOR1;
	m_rs[D3DRS_SPECULARMATERIALSOURCE] = D3DMCS_COLOR2;
	m_rs[D3DRS_AMBIENTMATERIALSOURCE] = D3DMCS_MATERIAL;
	m_rs[D3DRS_EMISSIVEMATERIALSOURCE] = D3DMCS_MATERIAL;
	m_rs[D3DRS_COLORWRITEENABLE]  = 0x0Fu;
	m_rs[D3DRS_COLORWRITEENABLE1] = 0x0Fu;
	m_rs[D3DRS_COLORWRITEENABLE2] = 0x0Fu;
	m_rs[D3DRS_COLORWRITEENABLE3] = 0x0Fu;
	m_rs[D3DRS_BLENDOP] = D3DBLENDOP_ADD;
	m_rs[D3DRS_BLENDFACTOR] = 0xFFFFFFFFu;
	m_rs[D3DRS_SRCBLENDALPHA] = D3DBLEND_ONE;
	m_rs[D3DRS_DESTBLENDALPHA] = D3DBLEND_ZERO;
	m_rs[D3DRS_BLENDOPALPHA] = D3DBLENDOP_ADD;
	m_rs[D3DRS_CCW_STENCILFAIL] = m_rs[D3DRS_CCW_STENCILZFAIL] = m_rs[D3DRS_CCW_STENCILPASS] = D3DSTENCILOP_KEEP;
	m_rs[D3DRS_CCW_STENCILFUNC] = D3DCMP_ALWAYS;

	for (int s = 0; s < 8; ++s) {
		memset(m_tss[s], 0, sizeof(m_tss[s]));
		m_tss[s][D3DTSS_COLOROP] = (s == 0) ? D3DTOP_MODULATE : D3DTOP_DISABLE;
		m_tss[s][D3DTSS_COLORARG1] = D3DTA_TEXTURE;
		m_tss[s][D3DTSS_COLORARG2] = D3DTA_CURRENT;
		m_tss[s][D3DTSS_COLORARG0] = D3DTA_CURRENT;
		m_tss[s][D3DTSS_ALPHAOP] = (s == 0) ? D3DTOP_SELECTARG1 : D3DTOP_DISABLE;
		m_tss[s][D3DTSS_ALPHAARG1] = D3DTA_TEXTURE;
		m_tss[s][D3DTSS_ALPHAARG2] = D3DTA_CURRENT;
		m_tss[s][D3DTSS_ALPHAARG0] = D3DTA_CURRENT;
		m_tss[s][D3DTSS_TEXCOORDINDEX] = (DWORD)s;
		m_tss[s][D3DTSS_TEXTURETRANSFORMFLAGS] = D3DTTFF_DISABLE;
		m_tss[s][D3DTSS_RESULTARG] = D3DTA_CURRENT;
		m_tss[s][D3DTSS_CONSTANT] = 0xFFFFFFFFu;
	}
	for (int s = 0; s < 16; ++s) {
		memset(m_ss[s], 0, sizeof(m_ss[s]));
		m_ss[s][D3DSAMP_ADDRESSU] = m_ss[s][D3DSAMP_ADDRESSV] = m_ss[s][D3DSAMP_ADDRESSW] = D3DTADDRESS_WRAP;
		m_ss[s][D3DSAMP_MAGFILTER] = m_ss[s][D3DSAMP_MINFILTER] = D3DTEXF_POINT;
		m_ss[s][D3DSAMP_MIPFILTER] = D3DTEXF_NONE;
		m_ss[s][D3DSAMP_MAXANISOTROPY] = 1;
	}
	for (int i = 0; i < 7; ++i) MatIdentity(m_transforms[i]);
	m_mat = {};
	m_mat.Diffuse = { 1, 1, 1, 1 };
	m_mat.Ambient = { 1, 1, 1, 1 };
}

bool D3D11Device9::Initialize()
{
	SchedulerInitProcess();
	m_mmcssGame = SchedulerRegisterGamesThread();

	RECT monRc = {};
	QueryMonitorRect(m_gameHwnd, monRc, m_refreshHz);
	UINT monW = (UINT)(monRc.right - monRc.left);
	UINT monH = (UINT)(monRc.bottom - monRc.top);

	UINT baseW = m_pp.BackBufferWidth  ? m_pp.BackBufferWidth  : monW;
	UINT baseH = m_pp.BackBufferHeight ? m_pp.BackBufferHeight : monH;

	bool callerWindowed = (m_pp.Windowed != FALSE);
	const LONG initStyle = IsWindow(m_gameHwnd) ? GetWindowLongA(m_gameHwnd, GWL_STYLE) : 0;
	const bool initBorderlessWin = callerWindowed && !g_cfg.forceWindowed &&
	                               ((initStyle & WS_CAPTION) == 0) &&
	                               baseW >= monW && baseH >= monH;
	m_lastCallerWindowed = callerWindowed;
	m_pendingForceWindowed = g_cfg.forceWindowed && !callerWindowed;
	m_forceWinInverted = m_pendingForceWindowed;
	m_startupBorderlessInvert = initBorderlessWin;
	m_borderless = !callerWindowed || initBorderlessWin;
	m_initTick = GetTickCount();
	m_fullscreenW = baseW;
	m_fullscreenH = baseH;
	m_logicalBaseW = baseW;
	m_logicalBaseH = baseH;

	UINT gameW = baseW, gameH = baseH;
	if (!m_pendingForceWindowed) {
		UseNativeOutputSize(m_borderless, monW, monH, gameW, gameH);
		ComputeScaledGameSize(gameW, gameH, gameW, gameH);
	}
	m_pp.BackBufferWidth  = gameW;
	m_pp.BackBufferHeight = gameH;
	m_pp.BackBufferFormat = D3DFMT_A8R8G8B8;

	m_mainThreadId = GetCurrentThreadId();
	g_activeD11 = this;
	HookWindowProc();
	if (m_borderless) ApplyBorderless(true);
	else              ApplyWindowed(baseW, baseH, false);
	ApplyD3DCursor(false);

	RECT cr = {};
	UINT swapW = monW, swapH = monH;
	if (GetRealClientRect(m_gameHwnd, &cr) && cr.right > cr.left && cr.bottom > cr.top) {
		swapW = (UINT)(cr.right - cr.left);
		swapH = (UINT)(cr.bottom - cr.top);
	}
	m_cachedClientW = swapW;
	m_cachedClientH = swapH;

	if (!m_presenter.Init(m_gameHwnd, swapW, swapH, m_luid, m_hasLuid)) {
		Log("D3D11Backend: D3D11Presenter::Init failed");
		return false;
	}
	m_presenter.SetGammaRamp(m_gamma);

	if (!m_executor.Init(m_presenter.Device())) {
		Log("D3D11Backend: D3D11Executor::Init failed");
		return false;
	}
	if (m_trilogy.Init(m_presenter.Device()))
		m_executor.SetAfter3DCallback(After3DCallback, this);

	D3DSURFACE_DESC bbDesc = {};
	bbDesc.Format = D3DFMT_A8R8G8B8;
	bbDesc.Type   = D3DRTYPE_SURFACE;
	bbDesc.Usage  = D3DUSAGE_RENDERTARGET;
	bbDesc.Pool   = D3DPOOL_DEFAULT;
	bbDesc.Width  = gameW;
	bbDesc.Height = gameH;
	m_mainBBSurf = new D11Surface9(this, nullptr, nullptr, nullptr, nullptr, nullptr, 0, bbDesc, false, true, false);

	D3DSURFACE_DESC dsDesc = {};
	dsDesc.Format = D3DFMT_D24S8;
	dsDesc.Type   = D3DRTYPE_SURFACE;
	dsDesc.Usage  = D3DUSAGE_DEPTHSTENCIL;
	dsDesc.Pool   = D3DPOOL_DEFAULT;
	dsDesc.Width  = gameW;
	dsDesc.Height = gameH;
	m_mainDSSurf = new D11Surface9(this, nullptr, nullptr, nullptr, nullptr, nullptr, 0, dsDesc, false, false, true);

	m_swapChain9 = new D11SwapChain9(this);

	if (!CreateGameTargets(gameW, gameH)) {
		Log("D3D11Backend: CreateGameTargets(%ux%u) failed", gameW, gameH);
		return false;
	}

	m_curRT[0] = m_mainBBSurf; PrivAddRef(m_curRT[0]);
	m_curDS    = m_mainDSSurf; PrivAddRef(m_curDS);
	m_rt0IsBackBuffer = true;
	m_curVp = { 0, 0, gameW, gameH, 0.0f, 1.0f };
	m_curScissor = { 0, 0, (LONG)gameW, (LONG)gameH };

	m_curFrameId = 0;
	m_hasPresented = false;
	m_inputSampledThisFrame = false;
	m_renderStartedThisFrame = false;
	m_cfgSeq = InterlockedCompareExchange(&g_cfgSeq, 0, 0);
	TryInstallAsyncScreenshotHook();
	TryInstallD3dxSurfaceHook();
	HiZInstallHook();

	Log("D3D11Backend: Native D3D11 renderer active (%ux%u game -> %ux%u swap, 0 d3d9.dll calls, async=%d)",
	    gameW, gameH, swapW, swapH, g_cfg.asyncPresent ? 1 : 0);
	return true;
}

void D3D11Device9::ReleaseGameTargets()
{
	m_presenter.DrainAsync();
	m_trilogy.ResetHistory();
	m_executor.ClearBoundResources();
	DrainResourcePool(false);
	m_presenter.UnbindSharedTextures();
	if (m_mainBBSurf) m_mainBBSurf->UpdateMainTargets(nullptr, nullptr, nullptr, nullptr, 0, 0);
	if (m_mainDSSurf) m_mainDSSurf->UpdateMainTargets(nullptr, nullptr, nullptr, nullptr, 0, 0);
	for (int i = 0; i < 2; ++i) {
		SafeRel(m_colorSrv[i]); SafeRel(m_colorRtv[i]); SafeRel(m_colorTex[i]);
		SafeRel(m_hudWeightSrv[i]); SafeRel(m_hudWeightRtv[i]);
		SafeRel(m_matMaskSrv[i]); SafeRel(m_matMaskRtv[i]); SafeRel(m_matMaskTex[i]);
		SafeRel(m_world3dSrv[i]); SafeRel(m_world3dTex[i]);
		SafeRel(m_depthDirectSrv[i]); SafeRel(m_depthDsv[i]); SafeRel(m_depthTex[i]);
		SafeRel(m_depthSnapSrv[i]); SafeRel(m_depthSnapTex[i]);
		SafeRel(m_actorSrv[i]); SafeRel(m_actorTex[i]);
		SafeRel(m_msaaColorSrv[i]); SafeRel(m_msaaColorRtv[i]); SafeRel(m_msaaColorTex[i]);
		SafeRel(m_msaaDepthSrv[i]); SafeRel(m_msaaDepthDsv[i]); SafeRel(m_msaaDepthTex[i]);
		SafeRel(m_msaaMatMaskSrv[i]); SafeRel(m_msaaMatMaskRtv[i]); SafeRel(m_msaaMatMaskTex[i]);
	}
	m_activeMsaaSamples = 1;
	m_executor.BindSlotTargets(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, false, nullptr);
	m_executor.BindMsaaSlotTargets(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, 1, 0, 0);
}

static UINT ResolveDesiredMsaaSamples(const D3DPRESENT_PARAMETERS &pp)
{
	if (g_cfg.trilogyEnabled) {
		return (g_cfg.msaaSamples >= 2) ? (UINT)g_cfg.msaaSamples : 1u;
	}
	// When /md off (pure vanilla mode), honor GTA:SA's own in-game Anti-Aliasing setting!
	switch (pp.MultiSampleType) {
	case D3DMULTISAMPLE_2_SAMPLES: return 2u;
	case D3DMULTISAMPLE_4_SAMPLES: return 4u;
	case D3DMULTISAMPLE_8_SAMPLES: return 8u;
	case D3DMULTISAMPLE_NONMASKABLE:
		if (pp.MultiSampleQuality >= 2) return 4u;
		if (pp.MultiSampleQuality == 1) return 2u;
		return 1u;
	default:
		if ((UINT)pp.MultiSampleType >= 2u && (UINT)pp.MultiSampleType <= 8u)
			return (UINT)pp.MultiSampleType;
		return 1u;
	}
}

bool D3D11Device9::CreateGameTargets(UINT w, UINT h)
{
	ID3D11Device *dev = m_presenter.Device();
	if (!dev || w == 0 || h == 0) return false;
	ReleaseGameTargets();

	D3D11_TEXTURE2D_DESC cDesc = {};
	cDesc.Width = w; cDesc.Height = h; cDesc.MipLevels = 1; cDesc.ArraySize = 1;
	cDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	cDesc.SampleDesc.Count = 1;
	cDesc.Usage = D3D11_USAGE_DEFAULT;
	cDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

	D3D11_TEXTURE2D_DESC dDesc = {};
	dDesc.Width = w; dDesc.Height = h; dDesc.MipLevels = 1; dDesc.ArraySize = 1;
	dDesc.Format = DXGI_FORMAT_R24G8_TYPELESS;
	dDesc.SampleDesc.Count = 1;
	dDesc.Usage = D3D11_USAGE_DEFAULT;
	dDesc.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;

	D3D11_TEXTURE2D_DESC dsSnapDesc = dDesc;
	dsSnapDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

	D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc = {};
	dsvDesc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
	dsvDesc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;

	D3D11_SHADER_RESOURCE_VIEW_DESC dsSrvDesc = {};
	dsSrvDesc.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
	dsSrvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
	dsSrvDesc.Texture2D.MipLevels = 1;

	// 16-bit UNORM G-Buffer normal + material mask (0.0017 deg angular precision -> 256x finer than 8-bit,
	// completely eliminates R8G8B8A8 quantization triangles on curved car windshields, roofs & hoods!)
	DXGI_FORMAT matMaskFmt = DXGI_FORMAT_R16G16B16A16_UNORM;
	UINT mmSupport = 0;
	if (FAILED(dev->CheckFormatSupport(matMaskFmt, &mmSupport)) ||
	    (mmSupport & (D3D11_FORMAT_SUPPORT_RENDER_TARGET | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE)) !=
	        (D3D11_FORMAT_SUPPORT_RENDER_TARGET | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE)) {
		matMaskFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
	}

	D3D11_TEXTURE2D_DESC mmDesc = {};
	mmDesc.Width = w; mmDesc.Height = h; mmDesc.MipLevels = 1; mmDesc.ArraySize = 1;
	mmDesc.Format = matMaskFmt;
	mmDesc.SampleDesc.Count = 1;
	mmDesc.Usage = D3D11_USAGE_DEFAULT;
	mmDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

	for (int i = 0; i < 2; ++i) {
		if (FAILED(dev->CreateTexture2D(&cDesc, nullptr, &m_colorTex[i])) ||
		    FAILED(dev->CreateRenderTargetView(m_colorTex[i], nullptr, &m_colorRtv[i])) ||
		    FAILED(dev->CreateShaderResourceView(m_colorTex[i], nullptr, &m_colorSrv[i])) ||
		    FAILED(dev->CreateTexture2D(&dDesc, nullptr, &m_depthTex[i])) ||
		    FAILED(dev->CreateDepthStencilView(m_depthTex[i], &dsvDesc, &m_depthDsv[i])) ||
		    FAILED(dev->CreateTexture2D(&dsSnapDesc, nullptr, &m_depthSnapTex[i])) ||
		    FAILED(dev->CreateShaderResourceView(m_depthSnapTex[i], &dsSrvDesc, &m_depthSnapSrv[i]))) {
			ReleaseGameTargets();
			return false;
		}
		dev->CreateShaderResourceView(m_depthTex[i], &dsSrvDesc, &m_depthDirectSrv[i]);
		if (SUCCEEDED(dev->CreateTexture2D(&mmDesc, nullptr, &m_matMaskTex[i]))) {
			dev->CreateRenderTargetView(m_matMaskTex[i], nullptr, &m_matMaskRtv[i]);
			dev->CreateShaderResourceView(m_matMaskTex[i], nullptr, &m_matMaskSrv[i]);
		}
	}

	m_activeMsaaSamples = 1u;
	const UINT reqMsaa = ResolveDesiredMsaaSamples(m_pp);
	m_appliedMsaaCfg = (reqMsaa >= 2u) ? (int)reqMsaa : 0;

	// Create 3D Hardware MSAA targets (2x / 4x / 8x, resolved cleanly at Snapshot3D before 2D HUD!)
	if (reqMsaa > 1u) {
		const bool needMsaaMat = g_cfg.trilogyEnabled;
		UINT qCol = 0, qDep = 0, qMat = 0;
		DXGI_FORMAT msaaMatFmt = matMaskFmt;
		if (needMsaaMat) {
			if (FAILED(dev->CheckMultisampleQualityLevels(msaaMatFmt, reqMsaa, &qMat)) || qMat == 0) {
				msaaMatFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
				dev->CheckMultisampleQualityLevels(msaaMatFmt, reqMsaa, &qMat);
			}
		} else {
			qMat = 1u;
		}
		if (SUCCEEDED(dev->CheckMultisampleQualityLevels(DXGI_FORMAT_B8G8R8A8_UNORM, reqMsaa, &qCol)) && qCol > 0 &&
		    SUCCEEDED(dev->CheckMultisampleQualityLevels(DXGI_FORMAT_R24G8_TYPELESS, reqMsaa, &qDep)) && qDep > 0 &&
		    qMat > 0) {
			D3D11_TEXTURE2D_DESC mc = cDesc; mc.SampleDesc.Count = reqMsaa; mc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
			D3D11_TEXTURE2D_DESC md = dDesc; md.SampleDesc.Count = reqMsaa;
			D3D11_TEXTURE2D_DESC mm = mmDesc; mm.Format = msaaMatFmt; mm.SampleDesc.Count = reqMsaa;

			D3D11_SHADER_RESOURCE_VIEW_DESC mcsrv = {};
			mcsrv.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
			mcsrv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;

			D3D11_DEPTH_STENCIL_VIEW_DESC mdsv = {};
			mdsv.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
			mdsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;

			D3D11_SHADER_RESOURCE_VIEW_DESC mdsrv = {};
			mdsrv.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
			mdsrv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;

			D3D11_SHADER_RESOURCE_VIEW_DESC mmsrv = {};
			mmsrv.Format = msaaMatFmt;
			mmsrv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;

			bool msaaOk = true;
			for (int i = 0; i < 2; ++i) {
				if (FAILED(dev->CreateTexture2D(&mc, nullptr, &m_msaaColorTex[i])) ||
				    FAILED(dev->CreateRenderTargetView(m_msaaColorTex[i], nullptr, &m_msaaColorRtv[i])) ||
				    FAILED(dev->CreateShaderResourceView(m_msaaColorTex[i], &mcsrv, &m_msaaColorSrv[i])) ||
				    FAILED(dev->CreateTexture2D(&md, nullptr, &m_msaaDepthTex[i])) ||
				    FAILED(dev->CreateDepthStencilView(m_msaaDepthTex[i], &mdsv, &m_msaaDepthDsv[i])) ||
				    FAILED(dev->CreateShaderResourceView(m_msaaDepthTex[i], &mdsrv, &m_msaaDepthSrv[i]))) {
					msaaOk = false;
					break;
				}
				if (needMsaaMat) {
					if (FAILED(dev->CreateTexture2D(&mm, nullptr, &m_msaaMatMaskTex[i])) ||
					    FAILED(dev->CreateRenderTargetView(m_msaaMatMaskTex[i], nullptr, &m_msaaMatMaskRtv[i])) ||
					    FAILED(dev->CreateShaderResourceView(m_msaaMatMaskTex[i], &mmsrv, &m_msaaMatMaskSrv[i]))) {
						msaaOk = false;
						break;
					}
				}
			}
			if (msaaOk) {
				m_activeMsaaSamples = reqMsaa;
				Log("D3D11Backend: Hardware %ux MSAA + Alpha-to-Coverage active (%ux%u, 3D-only, 0%% HUD blur)", reqMsaa, w, h);
			} else {
				for (int i = 0; i < 2; ++i) {
					SafeRel(m_msaaColorSrv[i]); SafeRel(m_msaaColorRtv[i]); SafeRel(m_msaaColorTex[i]);
					SafeRel(m_msaaDepthSrv[i]); SafeRel(m_msaaDepthDsv[i]); SafeRel(m_msaaDepthTex[i]);
					SafeRel(m_msaaMatMaskSrv[i]); SafeRel(m_msaaMatMaskRtv[i]); SafeRel(m_msaaMatMaskTex[i]);
				}
			}
		}
	}

	const bool directDepthOk = (m_depthDirectSrv[0] != nullptr && m_depthDirectSrv[1] != nullptr);
	m_executor.BindSlotTargets(m_colorTex, nullptr, m_depthTex, m_depthSnapTex, nullptr, nullptr, directDepthOk, m_matMaskRtv);
	m_executor.BindMsaaSlotTargets(m_activeMsaaSamples > 1u ? m_msaaColorTex : nullptr,
	                               m_activeMsaaSamples > 1u ? m_msaaColorRtv : nullptr,
	                               m_activeMsaaSamples > 1u ? m_msaaColorSrv : nullptr,
	                               m_activeMsaaSamples > 1u ? m_msaaDepthDsv : nullptr,
	                               m_activeMsaaSamples > 1u ? m_msaaDepthSrv : nullptr,
	                               m_activeMsaaSamples > 1u ? m_msaaMatMaskRtv : nullptr,
	                               m_activeMsaaSamples > 1u ? m_msaaMatMaskSrv : nullptr,
	                               m_colorRtv, m_depthDsv, m_activeMsaaSamples, w, h);
	m_presenter.BindNativeTextures(m_colorTex, m_colorSrv, m_depthSnapTex, m_depthSnapSrv, w, h, m_depthDirectSrv);

	m_writeSlot = 0;
	if (m_mainBBSurf) m_mainBBSurf->UpdateMainTargets(m_colorTex[0], m_colorRtv[0], nullptr, m_colorSrv[0], w, h);
	if (m_mainDSSurf) m_mainDSSurf->UpdateMainTargets(m_depthTex[0], nullptr, m_depthDsv[0], nullptr, w, h);
	// ReleaseGameTargets() called m_executor.ClearBoundResources(), so force full re-commit on next draw.
	for (int i = 0; i < 4; ++i) m_dirtyRs[i] = ~0ULL;
	for (int s = 0; s < 8; ++s) m_dirtyTss[s] = (1ULL << 36) - 1ULL;
	for (int s = 0; s < 16; ++s) m_dirtySs[s] = 0xFFFFu;
	m_dirtyRsMask = 0x0Fu;
	m_dirtyTssMask = 0xFFu;
	m_dirtySsMask = 0xFFFFu;
	m_dirtyTex = 0xFFFFu;
	m_dirtyStream = 0xFFFFu;
	m_dirtyTransform = 0x7Fu;
	m_dirtyMat = m_dirtyVS = m_dirtyPS = m_dirtyVDecl = m_dirtyIB = true;
	m_dirtyTargets = true;
	m_dirtyVp = true;
	m_dirtyScissor = true;
	m_dirtyAny |= kDirtyTargets | kDirtyVp | kDirtyScissor | kDirtyRS | kDirtyTSS | kDirtySS |
	              kDirtyTex | kDirtyTransform | kDirtyMat | kDirtyVS | kDirtyPS | kDirtyVDecl |
	              kDirtyStream | kDirtyIB;
	return true;
}

// ============================================================================
// IUnknown & Core Queries
// ============================================================================

HRESULT STDMETHODCALLTYPE D3D11Device9::QueryInterface(REFIID riid, void **ppvObj)
{
	if (!ppvObj) return E_POINTER;
	if (riid == IID_IUnknown || riid == IID_IDirect3DDevice9) { *ppvObj = this; AddRef(); return S_OK; }
	*ppvObj = nullptr; return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE D3D11Device9::Release()
{
	ULONG r = (ULONG)InterlockedDecrement(&m_ref);
	if (r == 0) delete this;
	return r;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetDirect3D(IDirect3D9 **ppD3D9)
{
	if (!ppD3D9 || !m_parentD3D) return D3DERR_INVALIDCALL;
	*ppD3D9 = m_parentD3D; m_parentD3D->AddRef(); return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetDeviceCaps(D3DCAPS9 *pCaps)
{
	if (!pCaps) return D3DERR_INVALIDCALL;
	if (m_parentD3D && SUCCEEDED(m_parentD3D->GetDeviceCaps(m_adapter, m_devType, pCaps))) {
		pCaps->VertexShaderVersion = D3DVS_VERSION(3, 0);
		pCaps->PixelShaderVersion  = D3DPS_VERSION(3, 0);
		pCaps->MaxSimultaneousTextures = 8;
		pCaps->MaxTextureBlendStages   = 8;
		pCaps->MaxActiveLights         = 8;
		pCaps->NumSimultaneousRTs      = 4;
		return S_OK;
	}
	return D3DERR_INVALIDCALL;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetDisplayMode(UINT, D3DDISPLAYMODE *pMode)
{
	if (!pMode) return D3DERR_INVALIDCALL;
	pMode->Width = m_pp.BackBufferWidth;
	pMode->Height = m_pp.BackBufferHeight;
	pMode->RefreshRate = m_refreshHz;
	pMode->Format = D3DFMT_X8R8G8B8;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetCreationParameters(D3DDEVICE_CREATION_PARAMETERS *p)
{
	if (!p) return D3DERR_INVALIDCALL;
	p->AdapterOrdinal = m_adapter;
	p->DeviceType = m_devType;
	p->hFocusWindow = m_gameHwnd;
	p->BehaviorFlags = m_behaviorFlags;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::SetCursorProperties(UINT XHotSpot, UINT YHotSpot, IDirect3DSurface9 *pCursorBitmap)
{
	if (!pCursorBitmap) return D3DERR_INVALIDCALL;
	D11Surface9 *surf = AsD11Surface(pCursorBitmap);
	if (!surf) return D3DERR_INVALIDCALL;

	if (surf->D3DTex() && surf->CpuBuf().empty() && surf->HasUploadedOnce()) {
		if (!ReadbackSurfaceToCpu(surf)) return D3DERR_INVALIDCALL;
	} else {
		surf->EnsureCpuBuf();
	}

	const D3DSURFACE_DESC &sd = surf->Desc();
	if (sd.Width == 0 || sd.Height == 0 || sd.Width > 256 || sd.Height > 256)
		return D3DERR_INVALIDCALL;

	std::vector<uint8_t> bgra((size_t)sd.Width * sd.Height * 4u, 0);
	if (surf->NeedsCpuConv()) {
		ConvertSurfaceRectToBgra8(sd.Format, surf->CpuBuf().data(), surf->CpuPitch(),
		                          bgra.data(), (int)(sd.Width * 4u), sd.Width, sd.Height);
	} else {
		if (sd.Format != D3DFMT_A8R8G8B8 && sd.Format != D3DFMT_X8R8G8B8 &&
		    sd.Format != D3DFMT_A8B8G8R8 && sd.Format != D3DFMT_X8B8G8R8)
			return D3DERR_INVALIDCALL;
		const size_t srcPitch = (size_t)surf->CpuPitch();
		const UINT copyW = std::min((UINT)srcPitch, sd.Width * 4u);
		if (srcPitch == 0 || (size_t)(sd.Height - 1u) * srcPitch + copyW > surf->CpuBuf().size())
			return D3DERR_INVALIDCALL;
		for (UINT y = 0; y < sd.Height; ++y)
			memcpy(bgra.data() + (size_t)y * sd.Width * 4u,
			       surf->CpuBuf().data() + (size_t)y * srcPitch, copyW);
		if (sd.Format == D3DFMT_X8R8G8B8 || sd.Format == D3DFMT_X8B8G8R8) {
			for (size_t i = 0; i < (size_t)sd.Width * sd.Height; ++i)
				bgra[i * 4u + 3u] = 255u;
		}
	}

	const UINT maskStride = ((sd.Width + 15u) / 16u) * 2u;
	std::vector<uint8_t> maskBits((size_t)maskStride * sd.Height, 0);
	for (UINT y = 0; y < sd.Height; ++y) {
		for (UINT x = 0; x < sd.Width; ++x) {
			uint8_t *px = &bgra[((size_t)y * sd.Width + x) * 4u];
			if (px[3] == 0) {
				px[0] = px[1] = px[2] = 0;
				maskBits[(size_t)y * maskStride + (x >> 3)] |= (uint8_t)(0x80u >> (x & 7u));
			}
		}
	}

	BITMAPV5HEADER bi = {};
	bi.bV5Size        = sizeof(BITMAPV5HEADER);
	bi.bV5Width       = (LONG)sd.Width;
	bi.bV5Height      = -(LONG)sd.Height; // top-down DIB
	bi.bV5Planes      = 1;
	bi.bV5BitCount    = 32;
	bi.bV5Compression = BI_BITFIELDS;
	bi.bV5RedMask     = 0x00FF0000u;
	bi.bV5GreenMask   = 0x0000FF00u;
	bi.bV5BlueMask    = 0x000000FFu;
	bi.bV5AlphaMask   = 0xFF000000u;

	void *dibBits = nullptr;
	HDC hdc = GetDC(nullptr);
	HBITMAP hColor = CreateDIBSection(hdc, reinterpret_cast<BITMAPINFO *>(&bi), DIB_RGB_COLORS, &dibBits, nullptr, 0);
	ReleaseDC(nullptr, hdc);
	if (!hColor || !dibBits) {
		if (hColor) DeleteObject(hColor);
		return E_FAIL;
	}
	memcpy(dibBits, bgra.data(), bgra.size());

	HBITMAP hMask = CreateBitmap((int)sd.Width, (int)sd.Height, 1, 1, maskBits.data());

	ICONINFO ii = {};
	ii.fIcon    = FALSE;
	ii.xHotspot = XHotSpot;
	ii.yHotspot = YHotSpot;
	ii.hbmMask  = hMask;
	ii.hbmColor = hColor;
	HCURSOR newCur = CreateIconIndirect(&ii);

	if (hMask)  DeleteObject(hMask);
	if (hColor) DeleteObject(hColor);
	if (!newCur) return E_FAIL;

	HCURSOR oldCur = m_hD3dCursor;
	m_hD3dCursor = newCur;
	if (m_d3dCursorVisible) {
		ApplyD3DCursor(false);
	} else if (oldCur && ::GetCursor() == oldCur) {
		::SetCursor(nullptr);
	}
	if (oldCur) DestroyIcon(oldCur);
	return S_OK;
}

void D3D11Device9::ApplyD3DCursor(bool forceIgnorePos)
{
	if (m_closing || m_deactivating || m_isMinimized || !IsWindow(m_gameHwnd))
		return;
	if (!IsPresentationForeground(m_gameHwnd))
		return;
	if (!forceIgnorePos) {
		POINT pt = {};
		RECT cr = {};
		if (GetCursorPos(&pt) && RealScreenToClient(m_gameHwnd, &pt) && GetRealClientRect(m_gameHwnd, &cr)) {
			if (!PtInRect(&cr, pt))
				return;
		}
	}
	static HCURSOR s_arrowCursor = LoadCursorA(nullptr, IDC_ARROW);
	HCURSOR want = m_d3dCursorVisible ? (m_hD3dCursor ? m_hD3dCursor : s_arrowCursor) : nullptr;
	if (::GetCursor() != want)
		::SetCursor(want);
}

void STDMETHODCALLTYPE D3D11Device9::SetCursorPosition(int X, int Y, DWORD)
{
	if (IsGameFrontendOpen() || m_deactivating || IsIconic(m_gameHwnd) || !IsPresentationForeground(m_gameHwnd)) return;
	if (m_borderless) {
		LONG lx = X, ly = Y;
		if (NeedsVirtualMapping()) MapGameToClient(lx, ly);
		POINT pt = { lx, ly };
		if (RealClientToScreen(m_gameHwnd, &pt)) { X = pt.x; Y = pt.y; }
	}
	if (g_rawSetCursorPos) g_rawSetCursorPos(X, Y);
	else                   SetCursorPos(X, Y);
}

BOOL STDMETHODCALLTYPE D3D11Device9::ShowCursor(BOOL bShow)
{
	const BOOL prev = m_d3dCursorVisible ? TRUE : FALSE;
	const bool next = (bShow != FALSE);
	if (m_d3dCursorVisible != next) {
		m_d3dCursorVisible = next;
		ApplyD3DCursor(false);
	}
	return prev;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::CreateAdditionalSwapChain(D3DPRESENT_PARAMETERS *, IDirect3DSwapChain9 **pp)
{
	return GetSwapChain(0, pp);
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetSwapChain(UINT iSwapChain, IDirect3DSwapChain9 **pp)
{
	if (!pp || iSwapChain != 0 || !m_swapChain9) return D3DERR_INVALIDCALL;
	*pp = m_swapChain9; m_swapChain9->AddRef(); return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetBackBuffer(UINT iSwapChain, UINT iBackBuffer, D3DBACKBUFFER_TYPE, IDirect3DSurface9 **pp)
{
	if (!pp || iSwapChain != 0 || iBackBuffer != 0 || !m_mainBBSurf) return D3DERR_INVALIDCALL;
	*pp = m_mainBBSurf; m_mainBBSurf->AddRef(); return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetRasterStatus(UINT, D3DRASTER_STATUS *p)
{
	if (!p) return D3DERR_INVALIDCALL;
	p->InVBlank = FALSE; p->ScanLine = 0;
	return S_OK;
}

void STDMETHODCALLTYPE D3D11Device9::SetGammaRamp(UINT, DWORD, CONST D3DGAMMARAMP *pRamp)
{
	if (!pRamp) return;
	m_gamma = *pRamp;
	m_presenter.SetGammaRamp(*pRamp);
}

void STDMETHODCALLTYPE D3D11Device9::GetGammaRamp(UINT, D3DGAMMARAMP *pRamp)
{
	if (pRamp) *pRamp = m_gamma;
}

// ============================================================================
// Thread-Safe LRU GPU Resource Pool & Resource Creation
// ============================================================================

static uint32_t EstimateTex2DBytes(UINT w, UINT h, UINT mips, DXGI_FORMAT fmt)
{
	const bool isBC1 = (fmt == DXGI_FORMAT_BC1_UNORM);
	const bool isBC23 = (fmt == DXGI_FORMAT_BC2_UNORM || fmt == DXGI_FORMAT_BC3_UNORM);
	uint32_t bpp = 4u;
	if (fmt == DXGI_FORMAT_A8_UNORM) bpp = 1u;
	else if (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) bpp = 8u;
	else if (fmt == DXGI_FORMAT_R32G32B32A32_FLOAT) bpp = 16u;
	uint64_t total = 0;
	UINT cw = w ? w : 1u, ch = h ? h : 1u;
	for (UINT m = 0; m < (mips ? mips : 1u); ++m) {
		if (isBC1) total += (uint64_t)((cw + 3u) / 4u) * ((ch + 3u) / 4u) * 8u;
		else if (isBC23) total += (uint64_t)((cw + 3u) / 4u) * ((ch + 3u) / 4u) * 16u;
		else total += (uint64_t)cw * ch * bpp;
		cw = (cw > 1u) ? (cw >> 1) : 1u;
		ch = (ch > 1u) ? (ch >> 1) : 1u;
	}
	return (total > 0x7FFFFFFFull) ? 0x7FFFFFFFu : (uint32_t)total;
}

uint8_t *D3D11Device9::BorrowTexLockScratch(size_t bytes)
{
	if (bytes == 0u || bytes > kTexScratchMaxBytes)
		return nullptr;

	AcquireSRWLockExclusive(&m_texScratchLock);
	// Pick best available slot: prefer unowned with cap >= bytes, then unowned, then LRU stashed slot.
	int best = -1;
	int bestScore = -1;
	uint32_t bestLru = UINT_MAX;
	for (int i = 0; i < kTexScratchSlots; ++i) {
		const auto &s = m_texScratch[i];
		if (s.inUse) continue;
		const int score = (s.owner == nullptr ? 2 : 0) + (s.cap >= bytes ? 1 : 0);
		if (best < 0 || score > bestScore || (score == bestScore && s.lruSeq < bestLru)) {
			best = i;
			bestScore = score;
			bestLru = s.lruSeq;
		}
	}
	if (best < 0) {
		ReleaseSRWLockExclusive(&m_texScratchLock);
		return nullptr;
	}

	auto &slot = m_texScratch[best];
	slot.owner = nullptr;
	slot.validBytes = 0;
	if (bytes > slot.cap) {
		size_t newCap = slot.cap ? slot.cap : (1024u * 1024u);
		while (newCap < bytes) newCap *= 2u;
		if (newCap > kTexScratchMaxBytes) newCap = kTexScratchMaxBytes;

		// Enforce strict 32 MB peak combined capacity across all slots so 32-bit VAS never balloons
		auto totalCap = [&]() {
			size_t sum = 0;
			for (int i = 0; i < kTexScratchSlots; ++i) sum += (i == best) ? newCap : m_texScratch[i].cap;
			return sum;
		};
		while (totalCap() > kTexScratchMaxBytes) {
			int victim = -1;
			uint32_t vLru = UINT_MAX;
			for (int i = 0; i < kTexScratchSlots; ++i) {
				if (i == best || m_texScratch[i].inUse || !m_texScratch[i].buf) continue;
				if (victim < 0 || m_texScratch[i].lruSeq < vLru) {
					victim = i;
					vLru = m_texScratch[i].lruSeq;
				}
			}
			if (victim < 0) break;
			free(m_texScratch[victim].buf);
			m_texScratch[victim] = {};
		}

		uint8_t *p = (uint8_t *)realloc(slot.buf, newCap);
		if (!p) {
			ReleaseSRWLockExclusive(&m_texScratchLock);
			return nullptr;
		}
		slot.buf = p;
		slot.cap = newCap;
	}
	slot.inUse = true;
	slot.lruSeq = ++m_texScratchSeq;
	uint8_t *out = slot.buf;
	ReleaseSRWLockExclusive(&m_texScratchLock);
	return out;
}

void D3D11Device9::StashTexLockScratch(D11Surface9 *owner, uint8_t *ptr, size_t validBytes)
{
	if (!ptr) return;
	AcquireSRWLockExclusive(&m_texScratchLock);
	for (int i = 0; i < kTexScratchSlots; ++i) {
		auto &s = m_texScratch[i];
		if (s.buf == ptr) {
			s.inUse = false;
			s.owner = owner;
			s.validBytes = (validBytes <= s.cap) ? validBytes : s.cap;
			s.lruSeq = ++m_texScratchSeq;
		} else if (owner && s.owner == owner) {
			s.owner = nullptr;
			s.validBytes = 0;
		}
	}
	ReleaseSRWLockExclusive(&m_texScratchLock);
}

void D3D11Device9::ReleaseTexLockScratch(uint8_t *ptr)
{
	if (!ptr) return;
	AcquireSRWLockExclusive(&m_texScratchLock);
	for (int i = 0; i < kTexScratchSlots; ++i) {
		auto &s = m_texScratch[i];
		if (s.buf == ptr) {
			s.inUse = false;
			s.owner = nullptr;
			s.validBytes = 0;
			ReleaseSRWLockExclusive(&m_texScratchLock);
			return;
		}
	}
	ReleaseSRWLockExclusive(&m_texScratchLock);
}

bool D3D11Device9::TryClaimTexLockScratch(D11Surface9 *owner, std::vector<uint8_t> &dst, size_t expectedBytes)
{
	if (!owner || expectedBytes == 0u) return false;
	uint8_t *claimedBuf = nullptr;
	int claimedIdx = -1;
	AcquireSRWLockExclusive(&m_texScratchLock);
	for (int i = 0; i < kTexScratchSlots; ++i) {
		auto &s = m_texScratch[i];
		if (!s.inUse && s.owner == owner && s.buf && s.validBytes >= expectedBytes) {
			s.inUse = true;
			s.owner = nullptr;
			s.validBytes = 0;
			claimedBuf = s.buf;
			claimedIdx = i;
			break;
		}
	}
	ReleaseSRWLockExclusive(&m_texScratchLock);
	if (!claimedBuf) return false;
	bool copied = false;
	try {
		dst.resize(expectedBytes);
		memcpy(dst.data(), claimedBuf, expectedBytes);
		copied = true;
	} catch (...) {
		copied = false;
	}
	AcquireSRWLockExclusive(&m_texScratchLock);
	if (claimedIdx >= 0 && m_texScratch[claimedIdx].buf == claimedBuf)
		m_texScratch[claimedIdx].inUse = false;
	ReleaseSRWLockExclusive(&m_texScratchLock);
	return copied;
}

void D3D11Device9::DropTexLockScratchOwner(D11Surface9 *owner)
{
	if (!owner) return;
	AcquireSRWLockExclusive(&m_texScratchLock);
	for (int i = 0; i < kTexScratchSlots; ++i) {
		if (m_texScratch[i].owner == owner) {
			m_texScratch[i].owner = nullptr;
			m_texScratch[i].validBytes = 0;
		}
	}
	ReleaseSRWLockExclusive(&m_texScratchLock);
}

bool D3D11Device9::AcquirePooledTex2D(UINT w, UINT h, UINT mips, DXGI_FORMAT fmt, bool autogen,
                                      ID3D11Texture2D *&outTex, ID3D11ShaderResourceView *&outSrv)
{
	AcquireSRWLockExclusive(&m_poolLock);
	for (int i = (int)m_texPool.size() - 1; i >= 0; --i) {
		const PooledTex &e = m_texPool[(size_t)i];
		if (e.w == w && e.h == h && e.mips == mips && e.fmt == fmt && e.autogen == autogen) {
			outTex = e.tex;
			outSrv = e.srv;
			if (m_texPoolBytes >= e.estBytes) m_texPoolBytes -= e.estBytes;
			else m_texPoolBytes = 0;
			m_texPool[(size_t)i] = m_texPool.back();
			m_texPool.pop_back();
			ReleaseSRWLockExclusive(&m_poolLock);
			return true;
		}
	}
	ReleaseSRWLockExclusive(&m_poolLock);
	return false;
}

static bool IsExclusiveComOwner(IUnknown *obj)
{
	if (!obj) return false;
	obj->AddRef();
	return obj->Release() == 1u;
}

static HRESULT OpenSharedTex2D(ID3D11Device *dev, HANDLE hShared, ID3D11Texture2D **outTex)
{
	if (!dev || !hShared || !outTex) return E_INVALIDARG;
	*outTex = nullptr;
	HRESULT hr = dev->OpenSharedResource(hShared, __uuidof(ID3D11Texture2D), (void **)outTex);
	if (SUCCEEDED(hr) && *outTex) return hr;
	ID3D11Device1 *dev1 = nullptr;
	if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D11Device1), (void **)&dev1)) && dev1) {
		hr = dev1->OpenSharedResource1(hShared, __uuidof(ID3D11Texture2D), (void **)outTex);
		dev1->Release();
	}
	return hr;
}

static DXGI_FORMAT MapSharedSrvFormat(DXGI_FORMAT fmt)
{
	switch (fmt) {
	case DXGI_FORMAT_R24G8_TYPELESS:      return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
	case DXGI_FORMAT_R32_TYPELESS:        return DXGI_FORMAT_R32_FLOAT;
	case DXGI_FORMAT_R16_TYPELESS:        return DXGI_FORMAT_R16_UNORM;
	case DXGI_FORMAT_B8G8R8A8_TYPELESS:   return DXGI_FORMAT_B8G8R8A8_UNORM;
	case DXGI_FORMAT_B8G8R8X8_TYPELESS:   return DXGI_FORMAT_B8G8R8X8_UNORM;
	case DXGI_FORMAT_R8G8B8A8_TYPELESS:   return DXGI_FORMAT_R8G8B8A8_UNORM;
	default:                              return fmt;
	}
}

static D3DFORMAT MapSharedD3d9Format(DXGI_FORMAT fmt, D3DFORMAT fallback)
{
	switch (fmt) {
	case DXGI_FORMAT_B8G8R8A8_UNORM:
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
	case DXGI_FORMAT_B8G8R8A8_TYPELESS:   return D3DFMT_A8R8G8B8;
	case DXGI_FORMAT_B8G8R8X8_UNORM:
	case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
	case DXGI_FORMAT_B8G8R8X8_TYPELESS:   return D3DFMT_X8R8G8B8;
	case DXGI_FORMAT_R8G8B8A8_UNORM:
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
	case DXGI_FORMAT_R8G8B8A8_TYPELESS:   return D3DFMT_A8B8G8R8;
	default:                              return fallback;
	}
}

bool D3D11Device9::RecyclePooledTex2D(UINT w, UINT h, UINT mips, DXGI_FORMAT fmt, bool autogen,
                                      ID3D11Texture2D *tex, ID3D11ShaderResourceView *srv)
{
	if (!tex || !srv) return false;
	// Never recycle a COM resource still referenced by D3D11Executor state caches or deferred release queue (prevents ABA / use-while-in-use).
	if (!IsExclusiveComOwner(tex) || !IsExclusiveComOwner(srv)) return false;
	const uint32_t est = EstimateTex2DBytes(w, h, mips, fmt);
	constexpr size_t kMaxTexEntries = 512u;
	constexpr size_t kMaxTexBytes   = 128u * 1024u * 1024u;
	if (est == 0u || est > 16u * 1024u * 1024u) return false;

	std::vector<PooledTex> evicted;
	AcquireSRWLockExclusive(&m_poolLock);
	if (m_poolShuttingDown) {
		ReleaseSRWLockExclusive(&m_poolLock);
		return false;
	}
	while (!m_texPool.empty() && (m_texPool.size() >= kMaxTexEntries || m_texPoolBytes + est > kMaxTexBytes)) {
		evicted.push_back(m_texPool.front());
		if (m_texPoolBytes >= m_texPool.front().estBytes) m_texPoolBytes -= m_texPool.front().estBytes;
		else m_texPoolBytes = 0;
		m_texPool.erase(m_texPool.begin());
	}
	m_texPool.push_back({ w, h, mips, fmt, autogen, est, tex, srv });
	m_texPoolBytes += est;
	ReleaseSRWLockExclusive(&m_poolLock);

	for (auto &e : evicted) {
		if (e.srv) e.srv->Release();
		if (e.tex) e.tex->Release();
	}
	return true;
}

bool D3D11Device9::AcquirePooledBuffer(UINT byteWidth, UINT bindFlags, ID3D11Buffer *&outBuf)
{
	AcquireSRWLockExclusive(&m_poolLock);
	for (int i = (int)m_bufPool.size() - 1; i >= 0; --i) {
		const PooledBuf &e = m_bufPool[(size_t)i];
		if (e.byteWidth == byteWidth && e.bindFlags == bindFlags) {
			outBuf = e.buf;
			if (m_bufPoolBytes >= e.byteWidth) m_bufPoolBytes -= e.byteWidth;
			else m_bufPoolBytes = 0;
			m_bufPool[(size_t)i] = m_bufPool.back();
			m_bufPool.pop_back();
			ReleaseSRWLockExclusive(&m_poolLock);
			return true;
		}
	}
	ReleaseSRWLockExclusive(&m_poolLock);
	return false;
}

bool D3D11Device9::RecyclePooledBuffer(UINT byteWidth, UINT bindFlags, ID3D11Buffer *buf)
{
	if (!buf || byteWidth == 0u || byteWidth > 8u * 1024u * 1024u) return false;
	if (!IsExclusiveComOwner(buf)) return false;
	constexpr size_t kMaxBufEntries = 256u;
	constexpr size_t kMaxBufBytes   = 48u * 1024u * 1024u;

	std::vector<ID3D11Buffer *> evicted;
	AcquireSRWLockExclusive(&m_poolLock);
	if (m_poolShuttingDown) {
		ReleaseSRWLockExclusive(&m_poolLock);
		return false;
	}
	while (!m_bufPool.empty() && (m_bufPool.size() >= kMaxBufEntries || m_bufPoolBytes + byteWidth > kMaxBufBytes)) {
		evicted.push_back(m_bufPool.front().buf);
		if (m_bufPoolBytes >= m_bufPool.front().byteWidth) m_bufPoolBytes -= m_bufPool.front().byteWidth;
		else m_bufPoolBytes = 0;
		m_bufPool.erase(m_bufPool.begin());
	}
	m_bufPool.push_back({ byteWidth, bindFlags, buf });
	m_bufPoolBytes += byteWidth;
	ReleaseSRWLockExclusive(&m_poolLock);

	for (ID3D11Buffer *b : evicted)
		if (b) b->Release();
	return true;
}

void D3D11Device9::DrainResourcePool(bool shuttingDown)
{
	std::vector<PooledTex> oldTex;
	std::vector<PooledBuf> oldBuf;
	AcquireSRWLockExclusive(&m_poolLock);
	if (shuttingDown) m_poolShuttingDown = true;
	oldTex.swap(m_texPool);
	oldBuf.swap(m_bufPool);
	m_texPoolBytes = 0;
	m_bufPoolBytes = 0;
	ReleaseSRWLockExclusive(&m_poolLock);

	for (auto &e : oldTex) {
		if (e.srv) e.srv->Release();
		if (e.tex) e.tex->Release();
	}
	for (auto &e : oldBuf) {
		if (e.buf) e.buf->Release();
	}
}

HRESULT STDMETHODCALLTYPE D3D11Device9::CreateTexture(UINT Width, UINT Height, UINT Levels, DWORD Usage, D3DFORMAT Format,
                                                      D3DPOOL Pool, IDirect3DTexture9 **ppTexture, HANDLE *pSharedHandle)
{
	if (!ppTexture || Width == 0 || Height == 0) return D3DERR_INVALIDCALL;
	*ppTexture = nullptr;

	UINT mipCnt = Levels;
	if (mipCnt == 0) {
		UINT dim = (Width > Height) ? Width : Height;
		mipCnt = 1;
		while (dim > 1) { dim >>= 1; ++mipCnt; }
	}
	const bool isRT = (Usage & D3DUSAGE_RENDERTARGET) != 0;
	const bool isDS = (Usage & D3DUSAGE_DEPTHSTENCIL) != 0;
	const bool isDynamic = (Usage & D3DUSAGE_DYNAMIC) != 0;
	const bool autogenReq = (Usage & D3DUSAGE_AUTOGENMIPMAP) != 0;
	const bool isSysMem = (Pool == D3DPOOL_SYSTEMMEM || Pool == D3DPOOL_SCRATCH);
	FormatInfo fi = GetFormatInfo(Format, isRT || autogenReq, Width, Height);
	const bool isDepthTex = isDS || fi.isDepth;

	// Upgrade unmipped static power-of-two textures (Levels == 1, e.g. SA-MP modpack HD roads/hedges/cars)
	// to full GPU mip chains so 16x Anisotropic Filtering has real mips and 0% texture sparkling/shimmering!
	const bool isDxtFmt = (Format == D3DFMT_DXT1 || Format == D3DFMT_DXT2 || Format == D3DFMT_DXT3 ||
	                       Format == D3DFMT_DXT4 || Format == D3DFMT_DXT5);
	const bool isStdColor = (Format == D3DFMT_A8R8G8B8 || Format == D3DFMT_X8R8G8B8 || Format == D3DFMT_A8B8G8R8 ||
	                         Format == D3DFMT_X8B8G8R8 || Format == D3DFMT_R5G6B5   || Format == D3DFMT_A1R5G5B5 ||
	                         Format == D3DFMT_X1R5G5B5 || Format == D3DFMT_A4R4G4B4 || Format == D3DFMT_X4R4G4B4 ||
	                         Format == D3DFMT_R8G8B8);
	const bool isPow2 = (Width >= 32u && Height >= 32u && Width <= 1024u && Height <= 1024u &&
	                     (Width & (Width - 1u)) == 0u && (Height & (Height - 1u)) == 0u);
	const bool upgradeUnmipped = g_cfg.trilogyEnabled && !isSysMem && !isRT && !isDepthTex && !isDynamic &&
	                             !(pSharedHandle && *pSharedHandle != nullptr) &&
	                             (Levels == 1u) && isPow2 && (isDxtFmt || isStdColor);

	ID3D11Texture2D *tex = nullptr;
	ID3D11ShaderResourceView *srv = nullptr;
	bool poolable = false;
	UINT gpuMips = mipCnt;
	bool autogen = !isSysMem && !fi.isBlockCompressed && !isDepthTex &&
	               (autogenReq && mipCnt > 1) && fi.rtvFmt != DXGI_FORMAT_UNKNOWN;

	if (upgradeUnmipped) {
		UINT dim = (Width > Height) ? Width : Height;
		gpuMips = 1;
		while (dim > 1) { dim >>= 1; ++gpuMips; }
		if (isDxtFmt) {
			// Decode BC1/BC2/BC3 strictly on GPU RenderThread (0.00 ms game CPU + 8x smaller cmdBuf arena!)
			fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
			fi.needsCpuConv = false;
		} else if (Format == D3DFMT_X8R8G8B8) {
			fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
			fi.needsCpuConv = true;
		}
		autogen = (gpuMips > 1u && fi.rtvFmt != DXGI_FORMAT_UNKNOWN);
	}

	if (!isSysMem) {
		ID3D11Device *dev = m_presenter.Device();
		if (!dev) return D3DERR_INVALIDCALL;
		if (pSharedHandle && *pSharedHandle != nullptr) {
			// D3D9Ex shared-handle open semantics: non-null *pSharedHandle opens an existing KMT or NT shared texture
			// (e.g. Arizona CEF / external GPU publisher) without creating a blank copy or clobbering *pSharedHandle.
			ScopedProfRes profRes(m_writeSlot);
			HRESULT openHr = OpenSharedTex2D(dev, *pSharedHandle, &tex);
			if (FAILED(openHr) || !tex) {
				Log("D3D11Backend: OpenSharedResource(tex %ux%u, fmt=%u) failed (hr=0x%08lX)",
				    Width, Height, (unsigned)Format, openHr);
				return D3DERR_INVALIDCALL;
			}
			D3D11_TEXTURE2D_DESC openedDesc = {};
			tex->GetDesc(&openedDesc);
			if (openedDesc.Width > 0 && openedDesc.Height > 0) {
				Width = openedDesc.Width;
				Height = openedDesc.Height;
			}
			Format = MapSharedD3d9Format(openedDesc.Format, Format);
			fi = GetFormatInfo(Format, (openedDesc.BindFlags & D3D11_BIND_RENDER_TARGET) != 0, Width, Height);
			gpuMips = openedDesc.MipLevels ? openedDesc.MipLevels : 1u;
			if (mipCnt > gpuMips) mipCnt = gpuMips;
			autogen = false;
			poolable = false;
			D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
			sd.Format = MapSharedSrvFormat(openedDesc.Format);
			sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			sd.Texture2D.MostDetailedMip = 0;
			sd.Texture2D.MipLevels = gpuMips;
			if (FAILED(dev->CreateShaderResourceView(tex, &sd, &srv))) {
				tex->Release();
				return D3DERR_OUTOFVIDEOMEMORY;
			}
		} else {
			if (autogen) {
				const UINT fmtIdx = (UINT)fi.texFmt;
				bool ok = false;
				if (fmtIdx < _countof(m_autogenFmtCache) && m_autogenFmtCache[fmtIdx] != 0) {
					ok = (m_autogenFmtCache[fmtIdx] == 2);
				} else {
					UINT fmtSup = 0;
					ok = SUCCEEDED(dev->CheckFormatSupport(fi.texFmt, &fmtSup)) &&
					     (fmtSup & D3D11_FORMAT_SUPPORT_MIP_AUTOGEN) &&
					     (fmtSup & D3D11_FORMAT_SUPPORT_RENDER_TARGET);
					if (fmtIdx < _countof(m_autogenFmtCache))
						m_autogenFmtCache[fmtIdx] = ok ? 2u : 1u;
				}
				if (!ok) autogen = false;
			}
			poolable = (!isRT && !isDepthTex && !pSharedHandle && fi.srvFmt == fi.texFmt);
			if (!poolable || !AcquirePooledTex2D(Width, Height, gpuMips, fi.texFmt, autogen, tex, srv)) {
				D3D11_TEXTURE2D_DESC td = {};
				td.Width = Width;
				td.Height = Height;
				td.MipLevels = gpuMips;
				td.ArraySize = 1;
				td.Format = fi.texFmt;
				td.SampleDesc.Count = 1;
				td.Usage = D3D11_USAGE_DEFAULT;
				td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
				if (isDepthTex) td.BindFlags |= D3D11_BIND_DEPTH_STENCIL;
				else if (isRT || autogen) td.BindFlags |= D3D11_BIND_RENDER_TARGET;
				if (autogen) td.MiscFlags |= D3D11_RESOURCE_MISC_GENERATE_MIPS;
				if (pSharedHandle) td.MiscFlags |= D3D11_RESOURCE_MISC_SHARED;

				ScopedProfRes profRes(m_writeSlot);
				HRESULT create = dev->CreateTexture2D(&td, nullptr, &tex);
				if (FAILED(create) || !tex) {
					static int s_texFailLogs = 0;
					if (++s_texFailLogs <= 10) {
						const HRESULT rem = dev->GetDeviceRemovedReason();
						Log("D3D11Backend: CreateTexture2D(%ux%u, mips=%u, fmt=%u, dxgi=%u) failed (hr=0x%08lX, removed=0x%08lX)",
						    Width, Height, mipCnt, (unsigned)Format, (unsigned)fi.texFmt, create, rem);
					}
					return D3DERR_OUTOFVIDEOMEMORY;
				}

				D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
				sd.Format = fi.srvFmt;
				sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
				sd.Texture2D.MostDetailedMip = 0;
				sd.Texture2D.MipLevels = td.MipLevels;
				if (FAILED(dev->CreateShaderResourceView(tex, &sd, &srv))) {
					tex->Release();
					return D3DERR_OUTOFVIDEOMEMORY;
				}
				poolable = (!isRT && !isDepthTex && !pSharedHandle && fi.srvFmt == fi.texFmt);
				if (pSharedHandle) {
					IDXGIResource *dxgiRes = nullptr;
					if (SUCCEEDED(tex->QueryInterface(__uuidof(IDXGIResource), (void **)&dxgiRes)) && dxgiRes) {
						dxgiRes->GetSharedHandle(pSharedHandle);
						dxgiRes->Release();
					}
				}
			}
		}
	}

	*ppTexture = new D11Texture9(this, Width, Height, mipCnt, gpuMips, Usage, Format, Pool, tex, srv, fi, autogen, poolable);
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::CreateCubeTexture(UINT EdgeLength, UINT Levels, DWORD Usage, D3DFORMAT Format,
                                                          D3DPOOL Pool, IDirect3DCubeTexture9 **ppCubeTexture, HANDLE *)
{
	if (!ppCubeTexture || EdgeLength == 0) return D3DERR_INVALIDCALL;
	*ppCubeTexture = nullptr;

	UINT mipCnt = Levels;
	if (mipCnt == 0) {
		UINT dim = EdgeLength; mipCnt = 1;
		while (dim > 1) { dim >>= 1; ++mipCnt; }
	}
	const bool isRT = (Usage & D3DUSAGE_RENDERTARGET) != 0;
	const bool autogenReq = (Usage & D3DUSAGE_AUTOGENMIPMAP) != 0;
	const bool isSysMem = (Pool == D3DPOOL_SYSTEMMEM || Pool == D3DPOOL_SCRATCH);
	FormatInfo fi = GetFormatInfo(Format, isRT || autogenReq, EdgeLength, EdgeLength);
	bool autogen = !isSysMem && !fi.isBlockCompressed && !fi.isDepth &&
	               (autogenReq && mipCnt > 1) && fi.rtvFmt != DXGI_FORMAT_UNKNOWN;

	ID3D11Texture2D *tex = nullptr;
	ID3D11ShaderResourceView *srv = nullptr;
	if (!isSysMem) {
		ID3D11Device *dev = m_presenter.Device();
		if (!dev) return D3DERR_INVALIDCALL;
		if (autogen) {
			const UINT fmtIdx = (UINT)fi.texFmt;
			bool ok = false;
			if (fmtIdx < _countof(m_autogenFmtCache) && m_autogenFmtCache[fmtIdx] != 0) {
				ok = (m_autogenFmtCache[fmtIdx] == 2);
			} else {
				UINT fmtSup = 0;
				ok = SUCCEEDED(dev->CheckFormatSupport(fi.texFmt, &fmtSup)) &&
				     (fmtSup & D3D11_FORMAT_SUPPORT_MIP_AUTOGEN) &&
				     (fmtSup & D3D11_FORMAT_SUPPORT_RENDER_TARGET);
				if (fmtIdx < _countof(m_autogenFmtCache))
					m_autogenFmtCache[fmtIdx] = ok ? 2u : 1u;
			}
			if (!ok) autogen = false;
		}
		D3D11_TEXTURE2D_DESC td = {};
		td.Width = td.Height = EdgeLength;
		td.MipLevels = mipCnt;
		td.ArraySize = 6;
		td.Format = fi.texFmt;
		td.SampleDesc.Count = 1;
		td.Usage = D3D11_USAGE_DEFAULT;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE | ((isRT || autogen) ? D3D11_BIND_RENDER_TARGET : 0u);
		td.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE | (autogen ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0u);
		if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex)) || !tex) return D3DERR_OUTOFVIDEOMEMORY;

		D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
		sd.Format = fi.srvFmt;
		sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
		sd.TextureCube.MostDetailedMip = 0;
		sd.TextureCube.MipLevels = mipCnt;
		if (FAILED(dev->CreateShaderResourceView(tex, &sd, &srv))) { tex->Release(); return D3DERR_OUTOFVIDEOMEMORY; }
	}
	*ppCubeTexture = new D11CubeTexture9(this, EdgeLength, mipCnt, Usage, Format, Pool, tex, srv, fi, autogen);
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::CreateVertexBuffer(UINT Length, DWORD Usage, DWORD FVF, D3DPOOL Pool,
                                                           IDirect3DVertexBuffer9 **ppVertexBuffer, HANDLE *)
{
	if (!ppVertexBuffer || Length == 0) return D3DERR_INVALIDCALL;
	ID3D11Device *dev = m_presenter.Device();
	if (!dev) return D3DERR_INVALIDCALL;

	const UINT byteW = (Length + 15u) & ~15u;
	ID3D11Buffer *buf = nullptr;
	if (!AcquirePooledBuffer(byteW, D3D11_BIND_VERTEX_BUFFER, buf)) {
		ScopedProfRes profRes(m_writeSlot);
		// Use D3D11_USAGE_DEFAULT for all VBs (including D3DUSAGE_DYNAMIC) so partial sub-range Locks
		// with flags=0 / D3DLOCK_NOSYSLOCK upload strictly [off, off+sz) via UpdateSubresource(&box)
		// without ever wiping untouched vertices or copying a full 384 KB RenderWare dynamic ring VB.
		D3D11_BUFFER_DESC bd = {};
		bd.ByteWidth = byteW;
		bd.Usage = D3D11_USAGE_DEFAULT;
		bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
		bd.CPUAccessFlags = 0u;
		if (FAILED(dev->CreateBuffer(&bd, nullptr, &buf)) || !buf) return D3DERR_OUTOFVIDEOMEMORY;
	}
	*ppVertexBuffer = new D11VertexBuffer9(this, Length, Usage, FVF, Pool, buf);
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::CreateIndexBuffer(UINT Length, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool,
                                                          IDirect3DIndexBuffer9 **ppIndexBuffer, HANDLE *)
{
	if (!ppIndexBuffer || Length == 0) return D3DERR_INVALIDCALL;
	ID3D11Device *dev = m_presenter.Device();
	if (!dev) return D3DERR_INVALIDCALL;

	const UINT byteW = (Length + 15u) & ~15u;
	ID3D11Buffer *buf = nullptr;
	if (!AcquirePooledBuffer(byteW, D3D11_BIND_INDEX_BUFFER, buf)) {
		ScopedProfRes profRes(m_writeSlot);
		D3D11_BUFFER_DESC bd = {};
		bd.ByteWidth = byteW;
		bd.Usage = D3D11_USAGE_DEFAULT;
		bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
		bd.CPUAccessFlags = 0u;
		if (FAILED(dev->CreateBuffer(&bd, nullptr, &buf)) || !buf) return D3DERR_OUTOFVIDEOMEMORY;
	}
	*ppIndexBuffer = new D11IndexBuffer9(this, Length, Usage, Format, Pool, buf);
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::CreateRenderTarget(UINT Width, UINT Height, D3DFORMAT Format,
                                                           D3DMULTISAMPLE_TYPE, DWORD, BOOL,
                                                           IDirect3DSurface9 **ppSurface, HANDLE *pSharedHandle)
{
	if (!ppSurface || Width == 0 || Height == 0) return D3DERR_INVALIDCALL;
	ID3D11Device *dev = m_presenter.Device();
	if (!dev) return D3DERR_INVALIDCALL;

	FormatInfo fi = GetFormatInfo(Format, true, Width, Height);
	D3D11_TEXTURE2D_DESC td = {};
	td.Width = Width; td.Height = Height; td.MipLevels = 1; td.ArraySize = 1;
	td.Format = fi.texFmt;
	td.SampleDesc.Count = 1;
	td.Usage = D3D11_USAGE_DEFAULT;
	td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
	if (pSharedHandle) td.MiscFlags = D3D11_RESOURCE_MISC_SHARED;

	ID3D11Texture2D *tex = nullptr;
	ID3D11RenderTargetView *rtv = nullptr;
	ID3D11ShaderResourceView *srv = nullptr;
	if (pSharedHandle && *pSharedHandle != nullptr) {
		if (FAILED(OpenSharedTex2D(dev, *pSharedHandle, &tex)) || !tex) {
			SafeRel(tex);
			return D3DERR_INVALIDCALL;
		}
		D3D11_TEXTURE2D_DESC openedDesc = {};
		tex->GetDesc(&openedDesc);
		if (openedDesc.Width > 0 && openedDesc.Height > 0) {
			Width = openedDesc.Width;
			Height = openedDesc.Height;
		}
		Format = MapSharedD3d9Format(openedDesc.Format, Format);
		fi = GetFormatInfo(Format, true, Width, Height);
		D3D11_RENDER_TARGET_VIEW_DESC rtvd = {};
		rtvd.Format = MapSharedSrvFormat(openedDesc.Format);
		rtvd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
		rtvd.Texture2D.MipSlice = 0;
		if (FAILED(dev->CreateRenderTargetView(tex, &rtvd, &rtv))) {
			SafeRel(rtv); SafeRel(tex);
			return D3DERR_INVALIDCALL;
		}
		if (openedDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE) {
			D3D11_SHADER_RESOURCE_VIEW_DESC srvd = {};
			srvd.Format = MapSharedSrvFormat(openedDesc.Format);
			srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			srvd.Texture2D.MostDetailedMip = 0;
			srvd.Texture2D.MipLevels = openedDesc.MipLevels ? openedDesc.MipLevels : 1u;
			dev->CreateShaderResourceView(tex, &srvd, &srv);
		}
	} else {
		if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex)) ||
		    FAILED(dev->CreateRenderTargetView(tex, nullptr, &rtv)) ||
		    FAILED(dev->CreateShaderResourceView(tex, nullptr, &srv))) {
			SafeRel(srv); SafeRel(rtv); SafeRel(tex);
			return D3DERR_OUTOFVIDEOMEMORY;
		}
		if (pSharedHandle) {
			IDXGIResource *dxgiRes = nullptr;
			if (SUCCEEDED(tex->QueryInterface(__uuidof(IDXGIResource), (void **)&dxgiRes)) && dxgiRes) {
				dxgiRes->GetSharedHandle(pSharedHandle);
				dxgiRes->Release();
			}
		}
	}
	D3DSURFACE_DESC sd = {};
	sd.Format = Format; sd.Type = D3DRTYPE_SURFACE; sd.Usage = D3DUSAGE_RENDERTARGET;
	sd.Pool = D3DPOOL_DEFAULT; sd.Width = Width; sd.Height = Height;
	*ppSurface = new D11Surface9(this, nullptr, tex, rtv, nullptr, srv, 0, sd, fi.needsCpuConv);
	SafeRel(srv); SafeRel(rtv); SafeRel(tex);
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::CreateDepthStencilSurface(UINT Width, UINT Height, D3DFORMAT Format,
                                                                  D3DMULTISAMPLE_TYPE, DWORD, BOOL,
                                                                  IDirect3DSurface9 **ppSurface, HANDLE *)
{
	if (!ppSurface || Width == 0 || Height == 0) return D3DERR_INVALIDCALL;
	ID3D11Device *dev = m_presenter.Device();
	if (!dev) return D3DERR_INVALIDCALL;

	FormatInfo fi = GetFormatInfo(Format, false, Width, Height);
	if (!fi.isDepth) fi = GetFormatInfo(D3DFMT_D24S8, false, Width, Height);
	D3D11_TEXTURE2D_DESC td = {};
	td.Width = Width; td.Height = Height; td.MipLevels = 1; td.ArraySize = 1;
	td.Format = fi.texFmt;
	td.SampleDesc.Count = 1;
	td.Usage = D3D11_USAGE_DEFAULT;
	td.BindFlags = D3D11_BIND_DEPTH_STENCIL;

	ID3D11Texture2D *tex = nullptr;
	ID3D11DepthStencilView *dsv = nullptr;
	D3D11_DEPTH_STENCIL_VIEW_DESC dsvd = {};
	dsvd.Format = fi.dsvFmt;
	dsvd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
	if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex)) ||
	    FAILED(dev->CreateDepthStencilView(tex, &dsvd, &dsv))) {
		SafeRel(dsv); SafeRel(tex);
		return D3DERR_OUTOFVIDEOMEMORY;
	}
	D3DSURFACE_DESC sd = {};
	sd.Format = Format; sd.Type = D3DRTYPE_SURFACE; sd.Usage = D3DUSAGE_DEPTHSTENCIL;
	sd.Pool = D3DPOOL_DEFAULT; sd.Width = Width; sd.Height = Height;
	*ppSurface = new D11Surface9(this, nullptr, tex, nullptr, dsv, nullptr, 0, sd, false);
	SafeRel(dsv); SafeRel(tex);
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::CreateOffscreenPlainSurface(UINT Width, UINT Height, D3DFORMAT Format, D3DPOOL Pool,
                                                                    IDirect3DSurface9 **ppSurface, HANDLE *)
{
	if (!ppSurface || Width == 0 || Height == 0) return D3DERR_INVALIDCALL;
	D3DSURFACE_DESC sd = {};
	sd.Format = Format; sd.Type = D3DRTYPE_SURFACE; sd.Usage = 0; sd.Pool = Pool; sd.Width = Width; sd.Height = Height;
	*ppSurface = new D11Surface9(this, nullptr, nullptr, nullptr, nullptr, nullptr, 0, sd, false);
	return S_OK;
}

// ============================================================================
// Resource Transfer / Readback
// ============================================================================

void D3D11Device9::EnsureArenaRoom(uint32_t neededBytes, bool flushUp)
{
	FrameCmdBuffer &cb = m_cmdBuf[m_writeSlot];
	constexpr size_t kAutoFlushArenaBytes = 96u * 1024u * 1024u;
	if (!cb.Empty() && (cb.ArenaSize() + (size_t)neededBytes + 32u > kAutoFlushArenaBytes)) {
		ScopedProfSync profSync(m_writeSlot, kProfSyncArena);
		FlushPendingCmdsSync(flushUp);
	}
}

void D3D11Device9::RecordUploadBuffer(D11VertexBuffer9 *owner, ID3D11Buffer *buf, uint32_t offset, const void *data,
                                      uint32_t size, bool isDynamic, bool discard, bool noOverwrite)
{
	ApiLockGuard apiLock(this);
	if (ProfIsActive()) ++ProfSlot(m_writeSlot).d9LockBuf;
	if (!buf || !data || size == 0) return;
	FlushUpBatch();
	EnsureArenaRoom(size, false);
	FrameCmdBuffer &cb = m_cmdBuf[m_writeSlot];
	uint32_t arenaOff = cb.AllocArena(data, size);
	if (arenaOff == ~0u) return;
	cb.Retain(owner);
	PayUploadBuffer p = { buf, offset, size, arenaOff, (uint8_t)(isDynamic ? 1 : 0),
	                      (uint8_t)(discard ? 1 : 0), (uint8_t)(noOverwrite ? 1 : 0), 0 };
	cb.Emit(CmdOp::UploadBuffer, p);
}

void D3D11Device9::RecordUploadBuffer(D11IndexBuffer9 *owner, ID3D11Buffer *buf, uint32_t offset, const void *data,
                                      uint32_t size, bool isDynamic, bool discard, bool noOverwrite)
{
	ApiLockGuard apiLock(this);
	if (ProfIsActive()) ++ProfSlot(m_writeSlot).d9LockBuf;
	if (!buf || !data || size == 0) return;
	FlushUpBatch();
	EnsureArenaRoom(size, false);
	FrameCmdBuffer &cb = m_cmdBuf[m_writeSlot];
	uint32_t arenaOff = cb.AllocArena(data, size);
	if (arenaOff == ~0u) return;
	cb.Retain(owner);
	PayUploadBuffer p = { buf, offset, size, arenaOff, (uint8_t)(isDynamic ? 1 : 0),
	                      (uint8_t)(discard ? 1 : 0), (uint8_t)(noOverwrite ? 1 : 0), 0 };
	cb.Emit(CmdOp::UploadBuffer, p);
}

void D3D11Device9::RecordUploadTex2D(D11Surface9 *owner, ID3D11Texture2D *tex, ID3D11ShaderResourceView *srv,
                                     uint32_t subres, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                     const void *data, uint32_t rowPitch, bool genMips, bool fullSubres,
                                     bool isBlockCompressed, bool flushUp, uint8_t gpuDxtFmt)
{
	ApiLockGuard apiLock(this);
	if (!tex || !data || w == 0 || h == 0 || rowPitch == 0) return;
	if (flushUp) FlushUpBatch();
	const uint32_t rows = isBlockCompressed ? ((h + 3u) / 4u) : h;
	const uint32_t totalBytes = rowPitch * rows;
	EnsureArenaRoom(totalBytes, false);
	FrameCmdBuffer &cb = m_cmdBuf[m_writeSlot];
	uint32_t arenaOff = cb.AllocArena(data, totalBytes);
	if (arenaOff == ~0u) return;
	cb.Retain(owner);
	if (owner) owner->SetDirtyCmdSeq(m_frameSeq);
	PayUploadTex2D p = { tex, srv, owner ? owner->OwnerTex() : nullptr, subres, x, y, w, h, rowPitch, arenaOff,
	                     (uint8_t)(genMips ? 1 : 0), (uint8_t)(fullSubres ? 1 : 0), gpuDxtFmt, 0 };
	cb.Emit(CmdOp::UploadTex2D, p);
}

void D3D11Device9::QueueDeferredTexUpload(D11Surface9 *surf, const RECT &rc, bool genMips)
{
	ApiLockGuard apiLock(this);
	if (!surf) return;
	if (!surf->HasDeferredUpload()) {
		// Flush any previously batched UP quads BEFORE dirtying this surface so they sample old contents
		FlushUpBatch();
	}
	if (surf->MergeDeferredUploadRect(rc, genMips)) {
		surf->AddRefPrivate();
		m_deferredTexUploads.push_back(surf);
	}
}

void D3D11Device9::FlushDeferredTexUploadsSlow()
{
	ApiLockGuard apiLock(this);
	if (m_deferredTexUploads.empty()) return;
	std::vector<D11Surface9 *> pending;
	pending.swap(m_deferredTexUploads);
	for (D11Surface9 *surf : pending) {
		if (!surf) continue;
		surf->FlushDeferredUpload();
		surf->ReleasePrivate();
	}
}

void D3D11Device9::DiscardDeferredTexUploads()
{
	ApiLockGuard apiLock(this);
	if (m_deferredTexUploads.empty()) return;
	std::vector<D11Surface9 *> pending;
	pending.swap(m_deferredTexUploads);
	for (D11Surface9 *surf : pending) {
		if (!surf) continue;
		surf->ClearDeferredUploadFlag();
		surf->ReleasePrivate();
	}
}

void D3D11Device9::RecordGenerateMips(D11Texture9 *owner, ID3D11ShaderResourceView *srv)
{
	ApiLockGuard apiLock(this);
	if (!srv) return;
	FlushUpBatch();
	FlushDeferredTexUploads();
	FrameCmdBuffer &cb = m_cmdBuf[m_writeSlot];
	cb.Retain(owner);
	cb.RetainRaw(srv);
	PayGenerateMips p = { srv };
	cb.Emit(CmdOp::GenerateMips, p);
}

void D3D11Device9::RecordGenerateMipsCube(D11CubeTexture9 *owner, ID3D11ShaderResourceView *srv)
{
	ApiLockGuard apiLock(this);
	if (!srv) return;
	FlushUpBatch();
	FlushDeferredTexUploads();
	FrameCmdBuffer &cb = m_cmdBuf[m_writeSlot];
	cb.Retain(owner);
	cb.RetainRaw(srv);
	PayGenerateMips p = { srv };
	cb.Emit(CmdOp::GenerateMips, p);
}

void D3D11Device9::FlushPendingCmdsSync(bool flushUp)
{
	ApiLockGuard apiLock(this);
	if (flushUp) FlushUpBatch();
	FlushDeferredTexUploads();
	FrameCmdBuffer &cb = m_cmdBuf[m_writeSlot];
	if (cb.Empty()) return;
	BoundTexPin pin(this);
	struct FlushCtx { D3D11Executor *exec; FrameCmdBuffer *cb; uint32_t nextSeq; int slot; };
	FlushCtx fc = { &m_executor, &cb, ++m_frameSeq, m_writeSlot };
	m_presenter.RunOnRenderThread([](void *u, ID3D11DeviceContext *ctx) {
		auto *f = static_cast<FlushCtx *>(u);
		// Negative encoded slot (-2 - slot) tells Executor this is a mid-frame flush for `slot`
		f->exec->Execute(ctx, *f->cb, -2 - f->slot);
		f->cb->Reset(f->nextSeq);
	}, &fc);
}

bool D3D11Device9::ReadbackSurfaceToCpu(D11Surface9 *surf)
{
	ApiLockGuard apiLock(this);
	if (!surf || !surf->D3DTex()) return false;
	const D3DFORMAT fmt = surf->Desc().Format;
	const bool isDxtFmt = (fmt == D3DFMT_DXT1 || fmt == D3DFMT_DXT2 || fmt == D3DFMT_DXT3 ||
	                       fmt == D3DFMT_DXT4 || fmt == D3DFMT_DXT5);
	if (isDxtFmt && surf->NeedsCpuConv()) {
		// Non-4x4-aligned DXT textures are decoded to BGRA8 on GPU and keep their original DXT CPU shadow resident.
		surf->EnsureCpuBuf();
		return true;
	}
	ID3D11Device *dev = m_presenter.Device();
	if (!dev) return false;
	ScopedProfSync profSync(m_writeSlot, kProfSyncReadbackSurf);

	// Only flush the current command buffer if this exact surface has pending GPU writes in it
	// (avoids flushing hundreds of unrelated streaming texture uploads during an independent readback),
	// and combine any needed flush + staging copy + map into a single Render Thread round-trip.
	FrameCmdBuffer &cb = m_cmdBuf[m_writeSlot];
	FlushUpBatch();
	FlushDeferredTexUploads();
	const bool needFlush = (surf->DirtyCmdSeq() == m_frameSeq) && !cb.Empty();
	const uint32_t nextSeq = needFlush ? ++m_frameSeq : m_frameSeq;
	BoundTexPin pin(needFlush ? this : nullptr);
	surf->EnsureCpuBuf();

	struct ReadCtx {
		ID3D11Device                  *dev;
		D3D11Executor                 *exec;
		FrameCmdBuffer                *cb;
		uint32_t                       nextSeq;
		int                            slot;
		bool                           needFlush;
		ID3D11Texture2D               *srcTex;
		UINT                           subres;
		D11Surface9                   *dstSurf;
		std::vector<PooledStagingTex> *stagingPool;
		bool                           ok;
	};
	ReadCtx rc = { dev, &m_executor, &cb, nextSeq, m_writeSlot, needFlush,
	               surf->D3DTex(), surf->Subresource(), surf, &m_stagingPool, false };
	m_presenter.RunOnRenderThread([](void *u, ID3D11DeviceContext *ctx) {
		auto *r = static_cast<ReadCtx *>(u);
		if (r->needFlush) {
			r->exec->Execute(ctx, *r->cb, -2 - r->slot);
			r->cb->Reset(r->nextSeq);
		}
		D3D11_TEXTURE2D_DESC td = {};
		r->srcTex->GetDesc(&td);
		const D3DSURFACE_DESC &sd = r->dstSurf->Desc();
		const bool isBC = (td.Format == DXGI_FORMAT_BC1_UNORM || td.Format == DXGI_FORMAT_BC2_UNORM || td.Format == DXGI_FORMAT_BC3_UNORM);
		const UINT surfW = sd.Width  ? sd.Width  : td.Width;
		const UINT surfH = sd.Height ? sd.Height : td.Height;
		const UINT stgW  = isBC ? ((surfW < 4u) ? 4u : ((surfW + 3u) & ~3u)) : surfW;
		const UINT stgH  = isBC ? ((surfH < 4u) ? 4u : ((surfH + 3u) & ~3u)) : surfH;

		ID3D11Texture2D *stg = nullptr;
		auto &pool = *r->stagingPool;
		for (size_t i = 0; i < pool.size(); ++i) {
			if (pool[i].w == stgW && pool[i].h == stgH && pool[i].fmt == td.Format && pool[i].tex) {
				stg = pool[i].tex;
				// Move hit to back (MRU)
				if (i + 1 < pool.size()) {
					PooledStagingTex hit = pool[i];
					pool.erase(pool.begin() + (ptrdiff_t)i);
					pool.push_back(hit);
				}
				break;
			}
		}
		bool pooled = (stg != nullptr);
		if (!stg) {
			D3D11_TEXTURE2D_DESC st = {};
			st.Width = stgW; st.Height = stgH;
			st.MipLevels = 1; st.ArraySize = 1;
			st.Format = td.Format;
			st.SampleDesc.Count = 1;
			st.Usage = D3D11_USAGE_STAGING;
			st.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			if (SUCCEEDED(r->dev->CreateTexture2D(&st, nullptr, &stg)) && stg) {
				if ((uint64_t)stgW * stgH <= 2048ull * 2048ull) {
					constexpr size_t kMaxStagingPool = 8u;
					while (pool.size() >= kMaxStagingPool) {
						SafeRel(pool.front().tex);
						pool.erase(pool.begin());
					}
					pool.push_back({ stgW, stgH, td.Format, stg });
					pooled = true;
				}
			}
		}
		if (stg) {
			ctx->CopySubresourceRegion(stg, 0, 0, 0, 0, r->srcTex, r->subres, nullptr);
			D3D11_MAPPED_SUBRESOURCE ms = {};
			if (SUCCEEDED(ctx->Map(stg, 0, D3D11_MAP_READ, 0, &ms))) {
				const UINT dstPitch = (UINT)r->dstSurf->CpuPitch();
				uint8_t *dst = r->dstSurf->CpuBuf().data();
				if (r->dstSurf->NeedsCpuConv() && !isBC) {
					ConvertBgra8ToSurfaceRect(sd.Format, (const uint8_t *)ms.pData, (int)ms.RowPitch,
					                          dst, (int)dstPitch, surfW, surfH);
				} else {
					const UINT copyW = std::min(dstPitch, ms.RowPitch);
					const UINT copyRows = isBC ? ((surfH + 3u) / 4u) : surfH;
					for (UINT y = 0; y < copyRows; ++y)
						memcpy(dst + (size_t)y * dstPitch, (const uint8_t *)ms.pData + (size_t)y * ms.RowPitch, copyW);
				}
				ctx->Unmap(stg, 0);
				r->ok = true;
			}
			if (!pooled) stg->Release();
		}
	}, &rc);
	return rc.ok;
}

bool D3D11Device9::ReadbackBufferToCpu(ID3D11Buffer *buf, uint8_t *dst, UINT bytes)
{
	ApiLockGuard apiLock(this);
	if (!buf || !dst || bytes == 0) return false;
	ID3D11Device *dev = m_presenter.Device();
	if (!dev) return false;
	ScopedProfSync profSync(m_writeSlot, kProfSyncReadbackBuf);
	FlushPendingCmdsSync();

	struct ReadBufCtx {
		ID3D11Device *dev;
		ID3D11Buffer *srcBuf;
		uint8_t      *dst;
		UINT          bytes;
		bool          ok;
	};
	ReadBufCtx rc = { dev, buf, dst, bytes, false };
	m_presenter.RunOnRenderThread([](void *u, ID3D11DeviceContext *ctx) {
		auto *r = static_cast<ReadBufCtx *>(u);
		D3D11_BUFFER_DESC bd = {};
		r->srcBuf->GetDesc(&bd);
		D3D11_BUFFER_DESC st = {};
		st.ByteWidth = bd.ByteWidth;
		st.Usage = D3D11_USAGE_STAGING;
		st.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		ID3D11Buffer *stg = nullptr;
		if (SUCCEEDED(r->dev->CreateBuffer(&st, nullptr, &stg)) && stg) {
			ctx->CopyResource(stg, r->srcBuf);
			D3D11_MAPPED_SUBRESOURCE ms = {};
			if (SUCCEEDED(ctx->Map(stg, 0, D3D11_MAP_READ, 0, &ms))) {
				const UINT n = std::min(r->bytes, bd.ByteWidth);
				memcpy(r->dst, ms.pData, n);
				ctx->Unmap(stg, 0);
				r->ok = true;
			}
			stg->Release();
		}
	}, &rc);
	return rc.ok;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::UpdateSurface(IDirect3DSurface9 *pSrc, CONST RECT *pSrcRect,
                                                      IDirect3DSurface9 *pDst, CONST POINT *pDstPt)
{
	ApiLockGuard apiLock(this);
	FlushDeferredTexUploads();
	D11Surface9 *s = AsD11Surface(pSrc);
	D11Surface9 *d = AsD11Surface(pDst);
	if (!s || !d) return D3DERR_INVALIDCALL;
	if (s->Desc().Format != d->Desc().Format) return D3DERR_INVALIDCALL;
	if (s->D3DTex() && s->CpuBuf().empty() && s->HasUploadedOnce()) {
		const UINT srcBytes = CalcMipSliceSize(s->Desc().Format, s->Desc().Width, s->Desc().Height);
		if (TryClaimTexLockScratch(s, s->CpuBuf(), srcBytes)) {
			s->EnsureCpuBuf();
		} else if (!ReadbackSurfaceToCpu(s)) {
			return D3DERR_INVALIDCALL;
		}
	} else {
		s->EnsureCpuBuf();
	}
	d->EnsureCpuBuf();
	const LONG srcW = (LONG)s->Desc().Width, srcH = (LONG)s->Desc().Height;
	const LONG dstW = (LONG)d->Desc().Width, dstH = (LONG)d->Desc().Height;
	RECT sr = pSrcRect ? *pSrcRect : RECT{ 0, 0, srcW, srcH };
	LONG dx = pDstPt ? pDstPt->x : 0;
	LONG dy = pDstPt ? pDstPt->y : 0;
	if (sr.left < 0) { dx -= sr.left; sr.left = 0; }
	if (sr.top  < 0) { dy -= sr.top;  sr.top  = 0; }
	if (dx < 0) { sr.left -= dx; dx = 0; }
	if (dy < 0) { sr.top  -= dy; dy = 0; }
	if (sr.right  > srcW) sr.right  = srcW;
	if (sr.bottom > srcH) sr.bottom = srcH;
	LONG rw = std::min(sr.right - sr.left, dstW - dx);
	LONG rh = std::min(sr.bottom - sr.top, dstH - dy);
	if (rw <= 0 || rh <= 0) return S_OK;
	D3DLOCKED_RECT lr = {};
	const bool fullDst = (dx == 0 && dy == 0 && rw == dstW && rh == dstH);
	RECT dr = { dx, dy, dx + rw, dy + rh };
	if (FAILED(d->LockRect(&lr, fullDst ? nullptr : &dr, fullDst ? D3DLOCK_DISCARD : 0))) return D3DERR_INVALIDCALL;
	FormatInfo fi = GetFormatInfo(s->Desc().Format, false, s->Desc().Width, s->Desc().Height);
	UINT rowBytes = fi.isBlockCompressed ? ((((UINT)rw + 3u) / 4u) * fi.bytesPerPixel) : ((UINT)rw * fi.bytesPerPixel);
	UINT rows = fi.isBlockCompressed ? (((UINT)rh + 3u) / 4u) : (UINT)rh;
	const UINT maxRow = std::min(rowBytes, (UINT)lr.Pitch);
	for (UINT y = 0; y < rows; ++y) {
		const uint8_t *srcRow = s->CpuBuf().data() + (size_t)(fi.isBlockCompressed ? (sr.top / 4 + (LONG)y) : (sr.top + (LONG)y)) * (size_t)s->CpuPitch() +
		                        (size_t)(fi.isBlockCompressed ? (sr.left / 4) : sr.left) * fi.bytesPerPixel;
		memcpy((uint8_t *)lr.pBits + (size_t)y * (size_t)lr.Pitch, srcRow, maxRow);
	}
	d->UnlockRect();
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::UpdateTexture(IDirect3DBaseTexture9 *pSrc, IDirect3DBaseTexture9 *pDst)
{
	if (!pSrc || !pDst) return D3DERR_INVALIDCALL;
	if (D11Texture9 *s = AsD11Texture(pSrc)) {
		D11Texture9 *d = AsD11Texture(pDst);
		if (!d) return D3DERR_INVALIDCALL;
		D11Surface9 *d0 = d->Surface(0);
		if (!d0) return D3DERR_INVALIDCALL;
		const UINT srcCnt = (UINT)s->GetLevelCount();
		const UINT dstCnt = (UINT)d->GetLevelCount();
		// D3D9 UpdateTexture matches top destination mip by dimensions (src may have larger top mips)
		UINT srcStart = 0;
		for (UINT m = 0; m < srcCnt; ++m) {
			D11Surface9 *sm = s->Surface(m);
			if (sm && sm->Desc().Width == d0->Desc().Width && sm->Desc().Height == d0->Desc().Height) {
				srcStart = m;
				break;
			}
		}
		const UINT mips = std::min(srcCnt - srcStart, dstCnt);
		for (UINT m = 0; m < mips; ++m)
			UpdateSurface(s->Surface(srcStart + m), nullptr, d->Surface(m), nullptr);
		return S_OK;
	}
	if (D11CubeTexture9 *sc = AsD11Cube(pSrc)) {
		D11CubeTexture9 *dc = AsD11Cube(pDst);
		if (!dc) return D3DERR_INVALIDCALL;
		const UINT mips = std::min((UINT)sc->GetLevelCount(), (UINT)dc->GetLevelCount());
		for (UINT face = 0; face < 6; ++face) {
			for (UINT m = 0; m < mips; ++m) {
				IDirect3DSurface9 *ss = nullptr, *ds = nullptr;
				if (SUCCEEDED(sc->GetCubeMapSurface((D3DCUBEMAP_FACES)face, m, &ss)) &&
				    SUCCEEDED(dc->GetCubeMapSurface((D3DCUBEMAP_FACES)face, m, &ds))) {
					UpdateSurface(ss, nullptr, ds, nullptr);
				}
				if (ss) ss->Release();
				if (ds) ds->Release();
			}
		}
		return S_OK;
	}
	return D3DERR_INVALIDCALL;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetRenderTargetData(IDirect3DSurface9 *pRT, IDirect3DSurface9 *pDst)
{
	ApiLockGuard apiLock(this);
	D11Surface9 *s = AsD11Surface(pRT);
	D11Surface9 *d = AsD11Surface(pDst);
	if (!s || !d || !s->D3DTex()) return D3DERR_INVALIDCALL;
	if (s->Desc().Width != d->Desc().Width || s->Desc().Height != d->Desc().Height || s->Desc().Format != d->Desc().Format)
		return D3DERR_INVALIDCALL;
	if (!ReadbackSurfaceToCpu(s)) return D3DERR_INVALIDCALL;
	d->EnsureCpuBuf();
	UINT copyBytes = (UINT)std::min(s->CpuBuf().size(), d->CpuBuf().size());
	memcpy(d->CpuBuf().data(), s->CpuBuf().data(), copyBytes);
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetFrontBufferData(UINT, IDirect3DSurface9 *pDst)
{
	ApiLockGuard apiLock(this);
	D11Surface9 *d = AsD11Surface(pDst);
	ID3D11Device *dev = m_presenter.Device();
	if (!d || !dev) return D3DERR_INVALIDCALL;
	ScopedProfSync profSync(m_writeSlot, kProfSyncFrontBuf);

	// Use the last presented front slot (after waiting for its async render to finish);
	// fall back to current write slot if Present hasn't been called yet.
	ID3D11Texture2D *srcTex = nullptr;
	if (m_hasPresented && m_colorTex[m_frontSlot]) {
		m_presenter.WaitForSlotCpu(m_frontSlot);
		srcTex = m_colorTex[m_frontSlot];
	} else {
		FlushPendingCmdsSync();
		srcTex = m_colorTex[m_writeSlot];
	}
	if (!srcTex) return D3DERR_INVALIDCALL;

	d->EnsureCpuBuf();
	const D3DFORMAT dstFmt = d->Desc().Format;
	if (dstFmt != D3DFMT_A8R8G8B8 && dstFmt != D3DFMT_X8R8G8B8)
		return D3DERR_INVALIDCALL;
	const UINT dstW = d->Desc().Width, dstH = d->Desc().Height;
	const UINT dstPitch = (UINT)d->CpuPitch();
	uint8_t *dstBits = d->CpuBuf().data();

	struct FrontCtx {
		ID3D11Device    *dev;
		ID3D11Texture2D *srcTex;
		uint8_t         *dstBits;
		UINT             dstW, dstH, dstPitch;
		UINT             clientW, clientH;
		HWND             gameHwnd;
		bool             borderless;
		bool             ok;
	};
	FrontCtx fc = { dev, srcTex, dstBits, dstW, dstH, dstPitch, m_cachedClientW, m_cachedClientH, m_gameHwnd, m_borderless, false };
	m_presenter.RunOnRenderThread([](void *u, ID3D11DeviceContext *ctx) {
		auto *f = static_cast<FrontCtx *>(u);
		D3D11_TEXTURE2D_DESC td = {};
		f->srcTex->GetDesc(&td);
		D3D11_TEXTURE2D_DESC st = {};
		st.Width = td.Width; st.Height = td.Height; st.MipLevels = 1; st.ArraySize = 1;
		st.Format = td.Format; st.SampleDesc.Count = 1;
		st.Usage = D3D11_USAGE_STAGING; st.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		ID3D11Texture2D *stg = nullptr;
		if (SUCCEEDED(f->dev->CreateTexture2D(&st, nullptr, &stg)) && stg) {
			ctx->CopyResource(stg, f->srcTex);
			D3D11_MAPPED_SUBRESOURCE ms = {};
			if (SUCCEEDED(ctx->Map(stg, 0, D3D11_MAP_READ, 0, &ms))) {
				RECT monRc = {};
				UINT monHz = 60;
				bool haveMon = IsWindow(f->gameHwnd) != FALSE;
				if (haveMon) QueryMonitorRect(f->gameHwnd, monRc, monHz);
				const UINT monW = haveMon ? (UINT)std::max(1L, monRc.right - monRc.left) : 0u;
				const UINT monH = haveMon ? (UINT)std::max(1L, monRc.bottom - monRc.top) : 0u;
				const bool dstIsDesktopSized = !f->borderless && haveMon && f->dstW >= monW && f->dstH >= monH;

				if (!dstIsDesktopSized && td.Width == f->dstW && td.Height == f->dstH) {
					const UINT rowBytes = td.Width * 4u;
					for (UINT y = 0; y < td.Height; ++y)
						memcpy(f->dstBits + (size_t)y * f->dstPitch, (const uint8_t *)ms.pData + (size_t)y * ms.RowPitch, rowBytes);
				} else if (dstIsDesktopSized) {
					POINT pt = { 0, 0 };
					RealClientToScreen(f->gameHwnd, &pt);
					pt.x -= monRc.left;
					pt.y -= monRc.top;
					for (UINT y = 0; y < f->dstH; ++y)
						memset(f->dstBits + (size_t)y * f->dstPitch, 0, (size_t)f->dstW * 4u);
					const UINT cwWin = f->clientW ? f->clientW : td.Width;
					const UINT chWin = f->clientH ? f->clientH : td.Height;
					LONG sx0 = (pt.x < 0) ? -pt.x : 0, sy0 = (pt.y < 0) ? -pt.y : 0;
					LONG dx0 = (pt.x > 0) ?  pt.x : 0, dy0 = (pt.y > 0) ?  pt.y : 0;
					LONG cw = std::min((LONG)cwWin - sx0, (LONG)f->dstW - dx0);
					LONG ch = std::min((LONG)chWin - sy0, (LONG)f->dstH - dy0);
					if (cw > 0 && ch > 0) {
						if (cwWin == td.Width && chWin == td.Height) {
							for (LONG y = 0; y < ch; ++y)
								memcpy(f->dstBits + (size_t)(dy0 + y) * f->dstPitch + (size_t)dx0 * 4u,
								       (const uint8_t *)ms.pData + (size_t)(sy0 + y) * ms.RowPitch + (size_t)sx0 * 4u,
								       (size_t)cw * 4u);
						} else {
							for (LONG y = 0; y < ch; ++y) {
								UINT sy = (UINT)((uint64_t)(sy0 + y) * td.Height / chWin);
								const DWORD *srcRow = (const DWORD *)((const uint8_t *)ms.pData + (size_t)sy * ms.RowPitch);
								DWORD *dstRow = (DWORD *)(f->dstBits + (size_t)(dy0 + y) * f->dstPitch) + dx0;
								for (LONG x = 0; x < cw; ++x)
									dstRow[x] = srcRow[(UINT)((uint64_t)(sx0 + x) * td.Width / cwWin)];
							}
						}
					}
				} else {
					for (UINT y = 0; y < f->dstH; ++y) {
						UINT sy = (UINT)((uint64_t)y * td.Height / f->dstH);
						const DWORD *srcRow = (const DWORD *)((const uint8_t *)ms.pData + (size_t)sy * ms.RowPitch);
						DWORD *dstRow = (DWORD *)(f->dstBits + (size_t)y * f->dstPitch);
						for (UINT x = 0; x < f->dstW; ++x)
							dstRow[x] = srcRow[(UINT)((uint64_t)x * td.Width / f->dstW)];
					}
				}
				ctx->Unmap(stg, 0);
				f->ok = true;
			}
			stg->Release();
		}
	}, &fc);
	return fc.ok ? S_OK : D3DERR_INVALIDCALL;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::StretchRect(IDirect3DSurface9 *pSrc, CONST RECT *pSrcRect,
                                                    IDirect3DSurface9 *pDst, CONST RECT *pDstRect,
                                                    D3DTEXTUREFILTERTYPE Filter)
{
	ApiLockGuard apiLock(this);
	FlushUpBatch();
	FlushDeferredTexUploads();
	D11Surface9 *s = AsD11Surface(pSrc);
	D11Surface9 *d = AsD11Surface(pDst);
	if (!s || !d || !s->D3DTex() || !d->D3DTex()) {
		static int s_stretchFailLog = 0;
		if (s_stretchFailLog < 4) {
			++s_stretchFailLog;
			Log("D3D11Backend: StretchRect invalid surface (src=%p/%p dst=%p/%p)",
			    pSrc, s ? s->D3DTex() : nullptr, pDst, d ? d->D3DTex() : nullptr);
		}
		return D3DERR_INVALIDCALL;
	}

	FrameCmdBuffer &cb = m_cmdBuf[m_writeSlot];
	cb.RetainPriv(s);
	cb.RetainPriv(d);
	PayStretchRect p = {};
	p.srcTex = s->D3DTex(); p.srcSrv = s->Srv(); p.srcSub = s->Subresource();
	p.srcW = s->Desc().Width; p.srcH = s->Desc().Height;
	p.srcRc = pSrcRect ? *pSrcRect : RECT{ 0, 0, (LONG)p.srcW, (LONG)p.srcH };
	p.dstTex = d->D3DTex(); p.dstRtv = d->Rtv(); p.dstSub = d->Subresource();
	p.dstW = d->Desc().Width; p.dstH = d->Desc().Height;
	p.dstRc = pDstRect ? *pDstRect : RECT{ 0, 0, (LONG)p.dstW, (LONG)p.dstH };
	p.linear = (Filter >= D3DTEXF_LINEAR) ? 1 : 0;
	cb.RetainRaw(p.srcTex);
	cb.RetainRaw(p.srcSrv);
	cb.RetainRaw(p.dstTex);
	cb.RetainRaw(p.dstRtv);
	D3D11_TEXTURE2D_DESC sd = {}, dd = {};
	p.srcTex->GetDesc(&sd); p.dstTex->GetDesc(&dd);
	p.sameFmt = (sd.Format == dd.Format) ? 1 : 0;
	d->MarkGpuWritten();
	d->SetDirtyCmdSeq(m_frameSeq);
	cb.Emit(CmdOp::StretchRect, p);
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::ColorFill(IDirect3DSurface9 *pSurface, CONST RECT *pRect, D3DCOLOR color)
{
	ApiLockGuard apiLock(this);
	D11Surface9 *d = AsD11Surface(pSurface);
	if (!d || !d->Rtv()) return S_OK;
	FlushUpBatch();
	// D3D9 ColorFill ignores active viewport and scissor state and must preserve caller's target/viewport/scissor.
	IDirect3DSurface9 *oldRt = m_curRT[0];
	if (oldRt) PrivAddRef(oldRt);
	const D3DVIEWPORT9 oldVp = m_curVp;
	const RECT oldScissor = m_curScissor;
	const DWORD oldScissorEn = m_rs[D3DRS_SCISSORTESTENABLE];

	if (oldScissorEn != 0) SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
	if (m_curRT[0] != pSurface) SetRenderTarget(0, pSurface);
	D3DVIEWPORT9 fullVp = { 0, 0, d->Desc().Width, d->Desc().Height, 0.0f, 1.0f };
	SetViewport(&fullVp);
	if (pRect) {
		D3DRECT dr = { pRect->left, pRect->top, pRect->right, pRect->bottom };
		Clear(1, &dr, D3DCLEAR_TARGET, color, 1.0f, 0);
	} else {
		Clear(0, nullptr, D3DCLEAR_TARGET, color, 1.0f, 0);
	}
	if (m_curRT[0] != oldRt) SetRenderTarget(0, oldRt);
	SetViewport(&oldVp);
	SetScissorRect(&oldScissor);
	if (oldScissorEn != 0) SetRenderState(D3DRS_SCISSORTESTENABLE, oldScissorEn);
	SafePrivRel(oldRt);
	return S_OK;
}

// ============================================================================
// Targets, Viewport, Scissor, Clear
// ============================================================================

HRESULT STDMETHODCALLTYPE D3D11Device9::SetRenderTarget(DWORD idx, IDirect3DSurface9 *pRT)
{
	if (idx >= 4) return D3DERR_INVALIDCALL;
	ApiLockGuard apiLock(this);
	const bool changed = (m_curRT[idx] != pRT);
	if (changed) {
		FlushUpBatch();
		if (pRT) PrivAddRef(pRT);
		SafePrivRel(m_curRT[idx]);
		m_curRT[idx] = pRT;
		m_dirtyTargets = true;
		m_dirtyAny |= kDirtyTargets;
	}
	if (idx == 0) {
		m_rt0IsBackBuffer = (pRT == m_mainBBSurf);
		HiZSetPaused(!m_rt0IsBackBuffer || m_captured3dThisFrame);
		if (pRT) {
			D3DSURFACE_DESC sd = {};
			if (SUCCEEDED(pRT->GetDesc(&sd)) && sd.Width > 0 && sd.Height > 0) {
				D3DVIEWPORT9 fullVp = { 0, 0, sd.Width, sd.Height, 0.0f, 1.0f };
				if (memcmp(&m_curVp, &fullVp, sizeof(D3DVIEWPORT9)) != 0) {
					if (!changed) FlushUpBatch();
					m_curVp = fullVp;
					m_dirtyVp = true;
					m_dirtyAny |= kDirtyVp;
				}
			}
		}
	}
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetRenderTarget(DWORD idx, IDirect3DSurface9 **ppRT)
{
	if (!ppRT || idx >= 4) return D3DERR_INVALIDCALL;
	*ppRT = m_curRT[idx];
	if (!*ppRT) return D3DERR_NOTFOUND;
	(*ppRT)->AddRef();
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::SetDepthStencilSurface(IDirect3DSurface9 *pDS)
{
	ApiLockGuard apiLock(this);
	if (m_curDS == pDS) return S_OK;
	FlushUpBatch();
	if (pDS) PrivAddRef(pDS);
	SafePrivRel(m_curDS);
	m_curDS = pDS;
	m_scene3dDrawsOnCurDs = 0;
	m_dirtyTargets = true;
	m_dirtyAny |= kDirtyTargets;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetDepthStencilSurface(IDirect3DSurface9 **ppDS)
{
	if (!ppDS) return D3DERR_INVALIDCALL;
	*ppDS = m_curDS;
	if (!*ppDS) return D3DERR_NOTFOUND;
	(*ppDS)->AddRef();
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::BeginScene()
{
	if (!m_renderStartedThisFrame) {
		m_renderStartedThisFrame = true;
		if (IsGtaSaUs10()) {
			__try { m_frontEndFrame = (*(const BYTE *)0xBA67A4 != 0); }
			__except (EXCEPTION_EXECUTE_HANDLER) { m_frontEndFrame = false; }
		}
		if (!m_inputSampledThisFrame)
			MarkInputSampled();
		m_presenter.Reflex().MarkFrame(m_curFrameId, RM_SIMULATION_END);
	}
	return S_OK;
}

HRESULT D3D11Device9::EndSceneInternal()
{
	ApiLockGuard apiLock(this);
	FlushUpBatch();
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::EndScene()
{
	if (g_detourEndScene && !m_inEndScene && !IsObsGameCaptureAttached()) {
		m_inEndScene = true;
		HRESULT hr = g_detourEndScene(this);
		m_inEndScene = false;
		return hr;
	}
	return EndSceneInternal();
}

HRESULT STDMETHODCALLTYPE D3D11Device9::Clear(DWORD Count, CONST D3DRECT *pRects, DWORD Flags, D3DCOLOR Color, float Z, DWORD Stencil)
{
	ApiLockGuard apiLock(this);
	FlushUpBatch();
	FlushDeferredTexUploads();
	FrameCmdBuffer &cb = m_cmdBuf[m_writeSlot];

	// Commit pending target/viewport/scissor changes before clearing
	if (m_dirtyTargets) {
		m_dirtyTargets = false;
		m_dirtyAny &= ~kDirtyTargets;
		PaySetTargets pt = {};
		pt.rtW = m_pp.BackBufferWidth; pt.rtH = m_pp.BackBufferHeight;
		for (int i = 0; i < 4; ++i) {
			if (D11Surface9 *s = AsD11Surface(m_curRT[i])) {
				cb.RetainPriv(s);
				pt.rtv[i] = s->Rtv(); pt.rtTex[i] = s->D3DTex();
				cb.RetainRaw(pt.rtv[i]); cb.RetainRaw(pt.rtTex[i]);
				if (i == 0 && s->Desc().Width > 0) { pt.rtW = s->Desc().Width; pt.rtH = s->Desc().Height; }
			}
		}
		if (D11Surface9 *ds = AsD11Surface(m_curDS)) {
			cb.RetainPriv(ds);
			pt.dsv = ds->Dsv(); pt.dsTex = ds->D3DTex();
			cb.RetainRaw(pt.dsv); cb.RetainRaw(pt.dsTex);
		}
		cb.Emit(CmdOp::SetTargets, pt);
	}
	if (m_dirtyVp) {
		m_dirtyVp = false;
		m_dirtyAny &= ~kDirtyVp;
		PaySetViewport pv = { { (float)m_curVp.X, (float)m_curVp.Y, (float)m_curVp.Width, (float)m_curVp.Height, m_curVp.MinZ, m_curVp.MaxZ } };
		cb.Emit(CmdOp::SetViewport, pv);
	}
	if (m_dirtyScissor) {
		m_dirtyScissor = false;
		m_dirtyAny &= ~kDirtyScissor;
		PaySetScissor ps = { m_curScissor };
		cb.Emit(CmdOp::SetScissor, ps);
	}
	if (m_dirtyRsMask) {
		const UINT scisState = (UINT)D3DRS_SCISSORTESTENABLE;
		if (m_dirtyRs[scisState >> 6] & (1ULL << (scisState & 63u))) {
			m_dirtyRs[scisState >> 6] &= ~(1ULL << (scisState & 63u));
			PaySetRS prs = { scisState, m_rs[scisState] };
			cb.Emit(CmdOp::SetRS, prs);
		}
	}

	UINT rtW = m_pp.BackBufferWidth, rtH = m_pp.BackBufferHeight;
	if (D11Surface9 *s0 = AsD11Surface(m_curRT[0])) { rtW = s0->Desc().Width; rtH = s0->Desc().Height; }
	else if (D11Surface9 *ds0 = AsD11Surface(m_curDS)) { rtW = ds0->Desc().Width; rtH = ds0->Desc().Height; }
	const bool fullVp = (m_curVp.X == 0 && m_curVp.Y == 0 && m_curVp.Width >= rtW && m_curVp.Height >= rtH);
	const bool scisOff = (m_rs[D3DRS_SCISSORTESTENABLE] == 0);

	PayClear pc = {};
	pc.flags = Flags;
	pc.rgba[0] = (float)((Color >> 16) & 0xFFu) * (1.0f / 255.0f);
	pc.rgba[1] = (float)((Color >> 8)  & 0xFFu) * (1.0f / 255.0f);
	pc.rgba[2] = (float)((Color >> 0)  & 0xFFu) * (1.0f / 255.0f);
	pc.rgba[3] = (float)((Color >> 24) & 0xFFu) * (1.0f / 255.0f);
	pc.z = Z;
	pc.stencil = (uint8_t)(Stencil & 0xFFu);
	pc.fullTarget = ((Count == 0 || pRects == nullptr) && fullVp && scisOff) ? 1 : 0;
	if (Count > 0 && pRects) {
		UINT n = (Count > 1024u) ? 1024u : Count;
		uint32_t off = cb.AllocArena(pRects, n * sizeof(D3DRECT));
		if (off != ~0u) {
			pc.rectCount = (uint16_t)n;
			pc.arenaOff = off;
		}
	}
	if (Flags & D3DCLEAR_TARGET) {
		for (int i = 0; i < 4; ++i) {
			if (m_curRT[i] && m_curRT[i] != m_mainBBSurf) {
				if (D11Surface9 *s = AsD11Surface(m_curRT[i])) {
					if (!s->IsGpuWritten()) s->MarkGpuWritten();
					s->SetDirtyCmdSeq(m_frameSeq);
				}
			}
		}
	}
	// If GTA:SA or a vehicle/script overlay (e.g. Hydra targeting reticle / 3D marker) clears ONLY the Z-buffer
	// AFTER the 3D world has already been rendered, capture Snapshot3D + TrilogyPipeline BEFORE the depth buffer
	// is wiped to 1.0 (otherwise EvalTrilogySky sees hwDepth==1.0 everywhere and fills the entire screen with sky!).
	if (!m_frontEndFrame && !m_captured3dThisFrame && m_rt0IsBackBuffer &&
	    m_hasSceneViewThisFrame && m_scene3dDrawsOnCurDs >= 16u &&
	    (Flags & D3DCLEAR_ZBUFFER) != 0 && (Flags & D3DCLEAR_TARGET) == 0 && pc.fullTarget != 0) {
		OnBefore2dStuff();
	}
	cb.Emit(CmdOp::Clear, pc);
	return S_OK;
}

// ============================================================================
// State Setters (Zero-Overhead RAM Recording + Lazy Dirty Tracking)
// ============================================================================

HRESULT STDMETHODCALLTYPE D3D11Device9::SetTransform(D3DTRANSFORMSTATETYPE State, CONST D3DMATRIX *pMatrix)
{
	if (!pMatrix) return D3DERR_INVALIDCALL;
	if (ProfIsActive()) ++ProfSlot(m_writeSlot).d9SetXform;
	int slot = MapTransformSlot(State);
	if (slot < 0) return S_OK;
	if (m_recordingSB) {
		m_recSnap.transformMask |= (uint8_t)(1u << slot);
		m_recSnap.transforms[slot] = *pMatrix;
		return S_OK;
	}
	if (slot == 0 || slot == 1) {
		const D3DMATRIX &vm = (slot == 0) ? *pMatrix : m_transforms[0];
		const D3DMATRIX &pm = (slot == 1) ? *pMatrix : m_transforms[1];
		// Provisional main-camera capture BEFORE the first 3D draw on the backbuffer:
		// Never lock on a half-updated pair (e.g. offscreen ShadowDepthPass setting ortho Proj + rigid View
		// before calling SetRenderTarget, or 1:1 square cubemap EnvMap passes!). Both View AND Perspective Proj
		// must be valid together, viewport must cover the main backbuffer, and CaptureMainSceneCameraOnDraw()
		// authoritatively overwrites & locks these on the first real Z-tested 3D draw to the main backbuffer!
		if (!m_hasSceneDrawMats && !m_captured3dThisFrame && !m_frontEndFrame &&
		    m_rt0IsBackBuffer && m_curDS != nullptr &&
		    IsRigidSceneView(vm) && IsSceneProjection(pm)) {
			const UINT minW = (m_pp.BackBufferWidth  * 3u) / 4u;
			const UINT minH = (m_pp.BackBufferHeight * 3u) / 4u;
			const bool vpFull = (m_curVp.Width >= minW && m_curVp.Height >= minH);
			const float bbAspect = (m_pp.BackBufferHeight > 0)
			                     ? ((float)m_pp.BackBufferWidth / (float)m_pp.BackBufferHeight) : 1.0f;
			const float projAspect = (fabsf(pm._11) > 1e-4f) ? fabsf(pm._22 / pm._11) : 1.0f;
			const bool notSquareCubeOnWide = (bbAspect <= 1.15f) || (fabsf(projAspect - 1.0f) > 0.05f);
			if (vpFull && notSquareCubeOnWide) {
				m_sceneViewMat = vm;
				m_sceneProjMat = pm;
				m_hasSceneViewThisFrame = true;
				m_hasSceneProjThisFrame = true;
				m_hasSceneMats = true;
				if (g_cfg.hizCull && !m_hizBegunThisFrame) {
					m_hizBegunThisFrame = true;
					bool inInt = false;
					if (IsGtaSaUs10()) { __try { inInt = (*(const int *)0x00B72914 != 0); } __except (EXCEPTION_EXECUTE_HANDLER) {} }
					HiZBeginFrame(m_curFrameId, &m_sceneViewMat._11, &m_sceneProjMat._11, inInt, m_frontEndFrame);
				}
			}
		}
		if (m_hizBegunThisFrame && !m_captured3dThisFrame) {
			const bool viewOk = (fabsf(vm._41 - m_sceneViewMat._41) + fabsf(vm._42 - m_sceneViewMat._42) +
			                     fabsf(vm._43 - m_sceneViewMat._43) < 0.1f) &&
			                    (fabsf(vm._33 - m_sceneViewMat._33) < 0.02f) &&
			                    (fabsf(vm._11 - m_sceneViewMat._11) < 0.02f);
			const bool projOk = IsSceneProjection(pm) &&
			                    (fabsf(pm._11 - m_sceneProjMat._11) < 0.02f) &&
			                    (fabsf(pm._22 - m_sceneProjMat._22) < 0.02f);
			HiZSetMainCameraActive(viewOk && projOk);
		}
	}
	if (memcmp(&m_transforms[slot], pMatrix, sizeof(D3DMATRIX)) == 0) return S_OK;
	FlushUpBatch();
	m_transforms[slot] = *pMatrix;
	m_dirtyTransform |= (uint8_t)(1u << slot);
	m_dirtyAny |= kDirtyTransform;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetTransform(D3DTRANSFORMSTATETYPE State, D3DMATRIX *pMatrix)
{
	if (!pMatrix) return D3DERR_INVALIDCALL;
	int slot = MapTransformSlot(State);
	if (slot >= 0) *pMatrix = m_transforms[slot];
	else MatIdentity(*pMatrix);
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::MultiplyTransform(D3DTRANSFORMSTATETYPE State, CONST D3DMATRIX *pM)
{
	if (!pM) return D3DERR_INVALIDCALL;
	int slot = MapTransformSlot(State);
	if (slot < 0) return S_OK;
	D3DMATRIX res = {};
	const float *a = &pM->_11;
	const float *b = &m_transforms[slot]._11;
	float *o = &res._11;
	for (int r = 0; r < 4; ++r)
		for (int c = 0; c < 4; ++c)
			o[r * 4 + c] = a[r * 4 + 0] * b[0 + c] + a[r * 4 + 1] * b[4 + c] + a[r * 4 + 2] * b[8 + c] + a[r * 4 + 3] * b[12 + c];
	return SetTransform(State, &res);
}

HRESULT STDMETHODCALLTYPE D3D11Device9::SetViewport(CONST D3DVIEWPORT9 *pViewport)
{
	if (!pViewport) return D3DERR_INVALIDCALL;
	if (m_recordingSB) { m_recSnap.hasVp = true; m_recSnap.vp = *pViewport; return S_OK; }
	if (memcmp(&m_curVp, pViewport, sizeof(D3DVIEWPORT9)) == 0) return S_OK;
	FlushUpBatch();
	m_curVp = *pViewport;
	m_dirtyVp = true;
	m_dirtyAny |= kDirtyVp;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetViewport(D3DVIEWPORT9 *pViewport)
{
	if (!pViewport) return D3DERR_INVALIDCALL;
	*pViewport = m_curVp;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::SetMaterial(CONST D3DMATERIAL9 *pMat)
{
	if (!pMat) return D3DERR_INVALIDCALL;
	if (m_recordingSB) { m_recSnap.hasMat = true; m_recSnap.mat = *pMat; return S_OK; }
	if (memcmp(&m_mat, pMat, sizeof(D3DMATERIAL9)) == 0) return S_OK;
	FlushUpBatch();
	m_mat = *pMat;
	m_dirtyMat = true;
	m_dirtyAny |= kDirtyMat;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetMaterial(D3DMATERIAL9 *pMat)
{
	if (!pMat) return D3DERR_INVALIDCALL;
	*pMat = m_mat;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::SetLight(DWORD Index, CONST D3DLIGHT9 *pLight)
{
	if (!pLight || Index >= 32) return S_OK;
	if (m_recordingSB) {
		m_recSnap.lightRecorded |= (1u << Index);
		m_recSnap.lights[Index] = *pLight;
		return S_OK;
	}
	const bool wasInit = (m_lightInitMask & (1u << Index)) != 0u;
	if (wasInit && memcmp(&m_lights[Index], pLight, sizeof(D3DLIGHT9)) == 0) return S_OK;
	FlushUpBatch();
	m_lights[Index] = *pLight;
	m_lightInitMask |= (1u << Index);
	m_dirtyLight |= (1u << Index);
	m_dirtyAny |= kDirtyLight;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetLight(DWORD Index, D3DLIGHT9 *pLight)
{
	if (!pLight || Index >= 32) return D3DERR_INVALIDCALL;
	*pLight = m_lights[Index];
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::LightEnable(DWORD Index, BOOL Enable)
{
	if (Index >= 32) return S_OK;
	bool en = (Enable != FALSE);
	if (m_recordingSB) {
		m_recSnap.hasLightOn = true;
		m_recSnap.lightOnRecorded |= (1u << Index);
		if (en) m_recSnap.lightOnMask |= (1u << Index);
		else    m_recSnap.lightOnMask &= ~(1u << Index);
		return S_OK;
	}
	if (en && !(m_lightInitMask & (1u << Index))) {
		// Per D3D9 spec: enabling an uninitialized light creates default white directional light (0, 0, 1)
		D3DLIGHT9 def = {};
		def.Type = D3DLIGHT_DIRECTIONAL;
		def.Diffuse = { 1.0f, 1.0f, 1.0f, 0.0f };
		def.Direction = { 0.0f, 0.0f, 1.0f };
		m_lights[Index] = def;
		m_lightInitMask |= (1u << Index);
		m_dirtyLight |= (1u << Index);
		m_dirtyAny |= kDirtyLight;
	}
	if (m_lightOn[Index] == en) return S_OK;
	FlushUpBatch();
	m_lightOn[Index] = en;
	m_dirtyLightEn |= (1u << Index);
	m_dirtyAny |= kDirtyLightEn;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetLightEnable(DWORD Index, BOOL *pEnable)
{
	if (!pEnable || Index >= 32) return D3DERR_INVALIDCALL;
	*pEnable = m_lightOn[Index] ? TRUE : FALSE;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::SetClipPlane(DWORD Index, CONST float *pPlane)
{
	if (Index < 6 && pPlane) memcpy(m_clipPlanes[Index], pPlane, 16);
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetClipPlane(DWORD Index, float *pPlane)
{
	if (Index < 6 && pPlane) memcpy(pPlane, m_clipPlanes[Index], 16);
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::SetRenderState(D3DRENDERSTATETYPE State, DWORD Value)
{
	const UINT s = (UINT)State;
	if (s >= 256) return S_OK;
	if (ProfIsActive()) ++ProfSlot(m_writeSlot).d9SetRs;
	if (m_recordingSB) {
		m_recSnap.rsMask[s >> 6] |= (1ULL << (s & 63u));
		m_recSnap.rsVal[s] = Value;
		return S_OK;
	}
	if (m_rs[s] == Value) return S_OK;
	FlushUpBatch();
	m_rs[s] = Value;
	if (s == (UINT)D3DRS_ZENABLE) HiZSetZTestEnabled(Value != 0);
	m_dirtyRs[s >> 6] |= (1ULL << (s & 63u));
	m_dirtyRsMask |= (uint8_t)(1u << (s >> 6));
	m_dirtyAny |= kDirtyRS;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetRenderState(D3DRENDERSTATETYPE State, DWORD *pValue)
{
	if (!pValue) return D3DERR_INVALIDCALL;
	const UINT s = (UINT)State;
	*pValue = (s < 256) ? m_rs[s] : 0;
	return S_OK;
}

void D3D11Device9::RetainBoundTextures(FrameCmdBuffer &cb)
{
	uint32_t m = m_boundTexMask;
	while (m) {
		unsigned long s = 0; _BitScanForward(&s, m); m &= m - 1u;
		if (m_texNative2D[s])        cb.Retain(m_texNative2D[s]);
		else if (m_texNativeCube[s]) cb.Retain(m_texNativeCube[s]);
	}
}

D3D11Device9::BoundTexPin::BoundTexPin(D3D11Device9 *d)
	: dev(d), mask(d ? d->m_boundTexMask : 0)
{
	uint32_t m = mask;
	while (m) {
		unsigned long s = 0; _BitScanForward(&s, m); m &= m - 1u;
		if (dev->m_texNative2D[s])        dev->m_texNative2D[s]->AddRefPrivate();
		else if (dev->m_texNativeCube[s]) dev->m_texNativeCube[s]->AddRefPrivate();
	}
}

D3D11Device9::BoundTexPin::~BoundTexPin()
{
	if (!dev) return;
	dev->RetainBoundTextures(dev->m_cmdBuf[dev->m_writeSlot]);
	uint32_t m = mask;
	while (m) {
		unsigned long s = 0; _BitScanForward(&s, m); m &= m - 1u;
		if (dev->m_texNative2D[s])        dev->m_texNative2D[s]->ReleasePrivate();
		else if (dev->m_texNativeCube[s]) dev->m_texNativeCube[s]->ReleasePrivate();
	}
}

HRESULT STDMETHODCALLTYPE D3D11Device9::SetTexture(DWORD Stage, IDirect3DBaseTexture9 *pTexture)
{
	if (Stage >= 16) return S_OK;
	ApiLockGuard apiLock(this);
	if (ProfIsActive()) ++ProfSlot(m_writeSlot).d9SetTex;
	if (m_recordingSB) {
		if ((m_recSnap.texMask & (1u << Stage)) && m_recSnap.tex[Stage]) SafePrivRel(m_recSnap.tex[Stage]);
		m_recSnap.texMask |= (uint16_t)(1u << Stage);
		m_recSnap.tex[Stage] = pTexture;
		if (pTexture) PrivAddRef(pTexture);
		return S_OK;
	}
	if (m_tex[Stage] == pTexture) {
		if (m_texNative2D[Stage] && m_texNative2D[Stage]->ConsumeMipGenDirty() && m_texNative2D[Stage]->Srv())
			RecordGenerateMips(m_texNative2D[Stage], m_texNative2D[Stage]->Srv());
		else if (m_texNativeCube[Stage] && m_texNativeCube[Stage]->ConsumeMipGenDirty() && m_texNativeCube[Stage]->Srv())
			RecordGenerateMipsCube(m_texNativeCube[Stage], m_texNativeCube[Stage]->Srv());
		return S_OK;
	}
	FlushUpBatch();
	// Native D11Texture9 / D11CubeTexture9 lifetimes are retained once per frame in m_cmdBuf[m_writeSlot]
	// (zero atomic LOCK XADD on repeated binds/unbinds; carried across Present/Flush via RetainBoundTextures/BoundTexPin).
	if (!m_texNative2D[Stage] && !m_texNativeCube[Stage] && m_tex[Stage])
		m_tex[Stage]->Release();
	D11Texture9 *new2D = nullptr;
	D11CubeTexture9 *newCube = nullptr;
	const uint16_t bit = (uint16_t)(1u << Stage);
	if (pTexture) {
		new2D = AsD11Texture(pTexture);
		if (new2D) {
			m_cmdBuf[m_writeSlot].Retain(new2D);
			if (new2D->ConsumeMipGenDirty() && new2D->Srv())
				RecordGenerateMips(new2D, new2D->Srv());
			m_boundTexMask |= bit;
		} else {
			newCube = AsD11Cube(pTexture);
			if (newCube) {
				m_cmdBuf[m_writeSlot].Retain(newCube);
				if (newCube->ConsumeMipGenDirty() && newCube->Srv())
					RecordGenerateMipsCube(newCube, newCube->Srv());
				m_boundTexMask |= bit;
			} else {
				pTexture->AddRef();
				m_boundTexMask &= (uint16_t)~bit;
			}
		}
	} else {
		m_boundTexMask &= (uint16_t)~bit;
	}
	m_tex[Stage] = pTexture;
	m_texNative2D[Stage] = new2D;
	m_texNativeCube[Stage] = newCube;
	m_dirtyTex |= bit;
	m_dirtyAny |= kDirtyTex;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetTexture(DWORD Stage, IDirect3DBaseTexture9 **ppTexture)
{
	if (!ppTexture || Stage >= 16) return D3DERR_INVALIDCALL;
	*ppTexture = m_tex[Stage];
	if (*ppTexture) (*ppTexture)->AddRef();
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::SetTextureStageState(DWORD Stage, D3DTEXTURESTAGESTATETYPE Type, DWORD Value)
{
	const UINT t = (UINT)Type;
	if (Stage >= 8 || t >= 36) return S_OK;
	if (m_recordingSB) {
		m_recSnap.tssMask[Stage] |= (1ULL << t);
		m_recSnap.tssVal[Stage][t] = Value;
		return S_OK;
	}
	if (m_tss[Stage][t] == Value) return S_OK;
	FlushUpBatch();
	m_tss[Stage][t] = Value;
	m_dirtyTss[Stage] |= (1ULL << t);
	m_dirtyTssMask |= (uint8_t)(1u << Stage);
	m_dirtyAny |= kDirtyTSS;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetTextureStageState(DWORD Stage, D3DTEXTURESTAGESTATETYPE Type, DWORD *pValue)
{
	const UINT t = (UINT)Type;
	if (!pValue || Stage >= 8 || t >= 36) return D3DERR_INVALIDCALL;
	*pValue = m_tss[Stage][t];
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::SetSamplerState(DWORD Sampler, D3DSAMPLERSTATETYPE Type, DWORD Value)
{
	const UINT t = (UINT)Type;
	if (Sampler >= 16 || t >= 16) return S_OK;
	if (m_recordingSB) {
		m_recSnap.ssMask[Sampler] |= (1u << t);
		m_recSnap.ssVal[Sampler][t] = Value;
		return S_OK;
	}
	if (m_ss[Sampler][t] == Value) return S_OK;
	FlushUpBatch();
	m_ss[Sampler][t] = Value;
	m_dirtySs[Sampler] |= (1u << t);
	m_dirtySsMask |= (uint16_t)(1u << Sampler);
	m_dirtyAny |= kDirtySS;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetSamplerState(DWORD Sampler, D3DSAMPLERSTATETYPE Type, DWORD *pValue)
{
	const UINT t = (UINT)Type;
	if (!pValue || Sampler >= 16 || t >= 16) return D3DERR_INVALIDCALL;
	*pValue = m_ss[Sampler][t];
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::SetScissorRect(CONST RECT *pRect)
{
	if (!pRect) return D3DERR_INVALIDCALL;
	if (m_recordingSB) { m_recSnap.hasScissor = true; m_recSnap.scissor = *pRect; return S_OK; }
	if (memcmp(&m_curScissor, pRect, sizeof(RECT)) == 0) return S_OK;
	FlushUpBatch();
	m_curScissor = *pRect;
	m_dirtyScissor = true;
	m_dirtyAny |= kDirtyScissor;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetScissorRect(RECT *pRect)
{
	if (!pRect) return D3DERR_INVALIDCALL;
	*pRect = m_curScissor;
	return S_OK;
}

// ============================================================================
// Vertex Declarations, Shaders, Constants, Streams, Indices
// ============================================================================

D11VertexDecl9 *D3D11Device9::GetOrCreateFvfDecl(DWORD fvf)
{
	ApiLockGuard apiLock(this);
	auto it = m_fvfCache.find(fvf);
	if (it != m_fvfCache.end()) return it->second;
	std::vector<D3DVERTEXELEMENT9> elems;
	FvfToVertexElements(fvf, elems);
	auto *decl = new D11VertexDecl9(this, elems.data());
	m_fvfCache.emplace(fvf, decl);
	return decl;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::CreateVertexDeclaration(CONST D3DVERTEXELEMENT9 *pElems, IDirect3DVertexDeclaration9 **ppDecl)
{
	if (!ppDecl || !pElems) return D3DERR_INVALIDCALL;
	*ppDecl = new D11VertexDecl9(this, pElems);
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::SetVertexDeclaration(IDirect3DVertexDeclaration9 *pDecl)
{
	if (m_recordingSB) {
		if (m_recSnap.hasVDecl && m_recSnap.vdecl) SafePrivRel(m_recSnap.vdecl);
		m_recSnap.hasVDecl = true;
		m_recSnap.vdecl = pDecl;
		m_recSnap.useFvf = false;
		if (pDecl) PrivAddRef(pDecl);
		return S_OK;
	}
	if (!m_useFvf && m_vdecl == pDecl) return S_OK;
	FlushUpBatch();
	D11VertexDecl9 *newDecl = nullptr;
	if (pDecl) {
		newDecl = AcquireD11VDecl(pDecl);
		if (!newDecl) pDecl->AddRef();
	}
	if (m_vdeclNative) m_vdeclNative->ReleasePrivate();
	else if (m_vdecl)  m_vdecl->Release();
	m_vdecl = pDecl;
	m_vdeclNative = newDecl;
	m_fvf = 0;
	m_useFvf = false;
	m_dirtyVDecl = true;
	m_dirtyAny |= kDirtyVDecl;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetVertexDeclaration(IDirect3DVertexDeclaration9 **ppDecl)
{
	if (!ppDecl) return D3DERR_INVALIDCALL;
	if (m_useFvf && m_fvf != 0) {
		*ppDecl = GetOrCreateFvfDecl(m_fvf);
	} else {
		*ppDecl = m_vdecl;
	}
	if (*ppDecl) (*ppDecl)->AddRef();
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::SetFVF(DWORD FVF)
{
	// Per D3D9 spec (and DXVK): SetFVF(0) is a no-op and must NOT clobber an active VertexDeclaration.
	// State-saving overlays (ID3DXSprite, SAMPFUNCS, ImGui) call GetVertexDeclaration + GetFVF (which
	// returns 0 when a VDecl is bound) and then restore SetVertexDeclaration(decl) followed by SetFVF(0).
	if (FVF == 0) return S_OK;
	if (m_recordingSB) { m_recSnap.hasFVF = true; m_recSnap.fvf = FVF; m_recSnap.useFvf = true; return S_OK; }
	if (m_useFvf && m_fvf == FVF) return S_OK;
	FlushUpBatch();
	if (m_vdeclNative) { m_vdeclNative->ReleasePrivate(); m_vdeclNative = nullptr; }
	else if (m_vdecl)  m_vdecl->Release();
	m_vdecl = nullptr;
	m_fvf = FVF;
	m_useFvf = true;
	m_dirtyVDecl = true;
	m_dirtyAny |= kDirtyVDecl;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetFVF(DWORD *pFVF)
{
	if (!pFVF) return D3DERR_INVALIDCALL;
	*pFVF = m_useFvf ? m_fvf : 0;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::CreateVertexShader(CONST DWORD *pFunc, IDirect3DVertexShader9 **ppShader)
{
	if (!pFunc || !ppShader) return D3DERR_INVALIDCALL;
	size_t n = CountD3D9ShaderDwords(pFunc);
	if (n < 2) return D3DERR_INVALIDCALL;
	TranspiledShader comp = {};
	ScopedProfRes profRes(m_writeSlot);
	if (!TranspileAndCompileD3D9Shader(m_presenter.Device(), pFunc, n, comp) || !comp.vs)
		return D3DERR_INVALIDCALL;
	*ppShader = new D11VertexShader9(this, pFunc, n, std::move(comp));
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::SetVertexShader(IDirect3DVertexShader9 *pShader)
{
	if (m_recordingSB) {
		if (m_recSnap.hasVS && m_recSnap.vs) SafePrivRel(m_recSnap.vs);
		m_recSnap.hasVS = true; m_recSnap.vs = pShader;
		if (pShader) PrivAddRef(pShader);
		return S_OK;
	}
	if (m_vs == pShader) return S_OK;
	FlushUpBatch();
	D11VertexShader9 *newVs = nullptr;
	if (pShader) {
		newVs = AcquireD11VS(pShader);
		if (!newVs) pShader->AddRef();
	}
	if (m_vsNative) m_vsNative->ReleasePrivate();
	else if (m_vs)  m_vs->Release();
	m_vs = pShader;
	m_vsNative = newVs;
	m_dirtyVS = true;
	m_dirtyAny |= kDirtyVS;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetVertexShader(IDirect3DVertexShader9 **ppShader)
{
	if (!ppShader) return D3DERR_INVALIDCALL;
	*ppShader = m_vs;
	if (*ppShader) (*ppShader)->AddRef();
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::CreatePixelShader(CONST DWORD *pFunc, IDirect3DPixelShader9 **ppShader)
{
	if (!pFunc || !ppShader) return D3DERR_INVALIDCALL;
	size_t n = CountD3D9ShaderDwords(pFunc);
	if (n < 2) return D3DERR_INVALIDCALL;
	TranspiledShader comp = {};
	ScopedProfRes profRes(m_writeSlot);
	if (!TranspileAndCompileD3D9Shader(m_presenter.Device(), pFunc, n, comp) || !comp.ps)
		return D3DERR_INVALIDCALL;
	*ppShader = new D11PixelShader9(this, pFunc, n, std::move(comp));
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::SetPixelShader(IDirect3DPixelShader9 *pShader)
{
	if (m_recordingSB) {
		if (m_recSnap.hasPS && m_recSnap.ps) SafePrivRel(m_recSnap.ps);
		m_recSnap.hasPS = true; m_recSnap.ps = pShader;
		if (pShader) PrivAddRef(pShader);
		return S_OK;
	}
	if (m_ps == pShader) return S_OK;
	FlushUpBatch();
	D11PixelShader9 *newPs = nullptr;
	if (pShader) {
		newPs = AcquireD11PS(pShader);
		if (!newPs) pShader->AddRef();
	}
	if (m_psNative) m_psNative->ReleasePrivate();
	else if (m_ps)  m_ps->Release();
	m_ps = pShader;
	m_psNative = newPs;
	m_dirtyPS = true;
	m_dirtyAny |= kDirtyPS;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetPixelShader(IDirect3DPixelShader9 **ppShader)
{
	if (!ppShader) return D3DERR_INVALIDCALL;
	*ppShader = m_ps;
	if (*ppShader) (*ppShader)->AddRef();
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::SetVertexShaderConstantF(UINT StartRegister, CONST float *pData, UINT Count)
{
	if (!pData || StartRegister >= 256 || Count == 0) return S_OK;
	if (ProfIsActive()) ++ProfSlot(m_writeSlot).d9SetVsConst;
	const UINT n = (StartRegister + Count > 256) ? (256 - StartRegister) : Count;
	int firstDiff = 0, lastDiff = -1;
	if (m_upPrimCount == 0) {
		if (!UpdateConstFDirect(m_vsConstF, pData, StartRegister, n, firstDiff, lastDiff))
			return S_OK;
	} else {
		const int idx = FindFirstConstFDiff(m_vsConstF, pData, StartRegister, n);
		if (idx < 0) return S_OK;
		FlushUpBatch();
		UpdateConstFDirect(m_vsConstF, pData + (size_t)idx * 4u, StartRegister + (UINT)idx, n - (UINT)idx, firstDiff, lastDiff);
	}
	if (firstDiff < 16) {
		const int loEnd = (lastDiff < 15) ? lastDiff : 15;
		if (firstDiff < m_vsConstFLoMin) m_vsConstFLoMin = firstDiff;
		if (loEnd     > m_vsConstFLoMax) m_vsConstFLoMax = loEnd;
	}
	if (lastDiff >= 16) {
		const int hiStart = (firstDiff > 16) ? firstDiff : 16;
		if (hiStart  < m_vsConstFHiMin) m_vsConstFHiMin = hiStart;
		if (lastDiff > m_vsConstFHiMax) m_vsConstFHiMax = lastDiff;
	}
	m_dirtyAny |= kDirtyVsConstF;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetVertexShaderConstantF(UINT StartRegister, float *pData, UINT Count)
{
	if (!pData || StartRegister >= 256) return D3DERR_INVALIDCALL;
	UINT n = (StartRegister + Count > 256) ? (256 - StartRegister) : Count;
	memcpy(pData, m_vsConstF[StartRegister], (size_t)n * 16u);
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::SetVertexShaderConstantI(UINT StartRegister, CONST int *pData, UINT Count)
{
	if (!pData || StartRegister >= 16 || Count == 0) return S_OK;
	UINT n = (StartRegister + Count > 16) ? (16 - StartRegister) : Count;
	if (memcmp(m_vsConstI[StartRegister], pData, (size_t)n * 16u) == 0) return S_OK;
	FlushUpBatch();
	memcpy(m_vsConstI[StartRegister], pData, (size_t)n * 16u);
	m_dirtyVsI = true;
	m_dirtyAny |= kDirtyVsI;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetVertexShaderConstantI(UINT StartRegister, int *pData, UINT Count)
{
	if (!pData || StartRegister >= 16) return D3DERR_INVALIDCALL;
	UINT n = (StartRegister + Count > 16) ? (16 - StartRegister) : Count;
	memcpy(pData, m_vsConstI[StartRegister], (size_t)n * 16u);
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::SetVertexShaderConstantB(UINT StartRegister, CONST BOOL *pData, UINT Count)
{
	if (!pData || StartRegister >= 16 || Count == 0) return S_OK;
	UINT n = (StartRegister + Count > 16) ? (16 - StartRegister) : Count;
	bool changed = false;
	for (UINT i = 0; i < n; ++i) {
		uint32_t v = pData[i] ? 1u : 0u;
		if (m_vsConstB[StartRegister + i] != v) { changed = true; break; }
	}
	if (!changed) return S_OK;
	FlushUpBatch();
	for (UINT i = 0; i < n; ++i) m_vsConstB[StartRegister + i] = pData[i] ? 1u : 0u;
	m_dirtyVsB = true;
	m_dirtyAny |= kDirtyVsB;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetVertexShaderConstantB(UINT StartRegister, BOOL *pData, UINT Count)
{
	if (!pData || StartRegister >= 16) return D3DERR_INVALIDCALL;
	UINT n = (StartRegister + Count > 16) ? (16 - StartRegister) : Count;
	for (UINT i = 0; i < n; ++i) pData[i] = m_vsConstB[StartRegister + i] ? TRUE : FALSE;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::SetPixelShaderConstantF(UINT StartRegister, CONST float *pData, UINT Count)
{
	if (!pData || StartRegister >= 256 || Count == 0) return S_OK;
	const UINT n = (StartRegister + Count > 256) ? (256 - StartRegister) : Count;
	int firstDiff = 0, lastDiff = -1;
	if (m_upPrimCount == 0) {
		if (!UpdateConstFDirect(m_psConstF, pData, StartRegister, n, firstDiff, lastDiff))
			return S_OK;
	} else {
		const int idx = FindFirstConstFDiff(m_psConstF, pData, StartRegister, n);
		if (idx < 0) return S_OK;
		FlushUpBatch();
		UpdateConstFDirect(m_psConstF, pData + (size_t)idx * 4u, StartRegister + (UINT)idx, n - (UINT)idx, firstDiff, lastDiff);
	}
	if (firstDiff < m_psConstFMin) m_psConstFMin = firstDiff;
	if (lastDiff  > m_psConstFMax) m_psConstFMax = lastDiff;
	m_dirtyAny |= kDirtyPsConstF;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetPixelShaderConstantF(UINT StartRegister, float *pData, UINT Count)
{
	if (!pData || StartRegister >= 256) return D3DERR_INVALIDCALL;
	UINT n = (StartRegister + Count > 256) ? (256 - StartRegister) : Count;
	memcpy(pData, m_psConstF[StartRegister], (size_t)n * 16u);
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::SetPixelShaderConstantI(UINT StartRegister, CONST int *pData, UINT Count)
{
	if (!pData || StartRegister >= 16 || Count == 0) return S_OK;
	UINT n = (StartRegister + Count > 16) ? (16 - StartRegister) : Count;
	if (memcmp(m_psConstI[StartRegister], pData, (size_t)n * 16u) == 0) return S_OK;
	FlushUpBatch();
	memcpy(m_psConstI[StartRegister], pData, (size_t)n * 16u);
	m_dirtyPsI = true;
	m_dirtyAny |= kDirtyPsI;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetPixelShaderConstantI(UINT StartRegister, int *pData, UINT Count)
{
	if (!pData || StartRegister >= 16) return D3DERR_INVALIDCALL;
	UINT n = (StartRegister + Count > 16) ? (16 - StartRegister) : Count;
	memcpy(pData, m_psConstI[StartRegister], (size_t)n * 16u);
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::SetPixelShaderConstantB(UINT StartRegister, CONST BOOL *pData, UINT Count)
{
	if (!pData || StartRegister >= 16 || Count == 0) return S_OK;
	UINT n = (StartRegister + Count > 16) ? (16 - StartRegister) : Count;
	bool changed = false;
	for (UINT i = 0; i < n; ++i) {
		uint32_t v = pData[i] ? 1u : 0u;
		if (m_psConstB[StartRegister + i] != v) { changed = true; break; }
	}
	if (!changed) return S_OK;
	FlushUpBatch();
	for (UINT i = 0; i < n; ++i) m_psConstB[StartRegister + i] = pData[i] ? 1u : 0u;
	m_dirtyPsB = true;
	m_dirtyAny |= kDirtyPsB;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetPixelShaderConstantB(UINT StartRegister, BOOL *pData, UINT Count)
{
	if (!pData || StartRegister >= 16) return D3DERR_INVALIDCALL;
	UINT n = (StartRegister + Count > 16) ? (16 - StartRegister) : Count;
	for (UINT i = 0; i < n; ++i) pData[i] = m_psConstB[StartRegister + i] ? TRUE : FALSE;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::SetStreamSource(UINT StreamNumber, IDirect3DVertexBuffer9 *pVB, UINT Offset, UINT Stride)
{
	if (StreamNumber >= 16) return S_OK;
	if (m_recordingSB) {
		if ((m_recSnap.streamMask & (1u << StreamNumber)) && m_recSnap.streams[StreamNumber].vb)
			SafePrivRel(m_recSnap.streams[StreamNumber].vb);
		m_recSnap.streamMask |= (uint16_t)(1u << StreamNumber);
		m_recSnap.streams[StreamNumber] = { pVB, Offset, Stride };
		if (pVB) PrivAddRef(pVB);
		return S_OK;
	}
	auto &st = m_streams[StreamNumber];
	if (st.vb == pVB && st.offset == Offset && st.stride == Stride) return S_OK;
	FlushUpBatch();
	if (st.vb != pVB) {
		D11VertexBuffer9 *newVb = nullptr;
		if (pVB) {
			newVb = AcquireD11VB(pVB);
			if (!newVb) pVB->AddRef();
		}
		if (st.native) st.native->ReleasePrivate();
		else if (st.vb) st.vb->Release();
		st.vb = pVB;
		st.native = newVb;
	}
	st.offset = Offset;
	st.stride = Stride;
	const auto bit = static_cast<uint16_t>(1u << StreamNumber);
	if (st.native && st.native->CanDeferUploads()) m_deferredStreams |= bit;
	else m_deferredStreams &= ~bit;
	m_dirtyStream |= bit;
	m_dirtyAny |= kDirtyStream;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetStreamSource(UINT StreamNumber, IDirect3DVertexBuffer9 **ppVB, UINT *pOff, UINT *pStride)
{
	if (StreamNumber >= 16) return D3DERR_INVALIDCALL;
	if (ppVB) { *ppVB = m_streams[StreamNumber].vb; if (*ppVB) (*ppVB)->AddRef(); }
	if (pOff) *pOff = m_streams[StreamNumber].offset;
	if (pStride) *pStride = m_streams[StreamNumber].stride;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::SetIndices(IDirect3DIndexBuffer9 *pIB)
{
	if (m_recordingSB) {
		if (m_recSnap.hasIB && m_recSnap.ib) SafePrivRel(m_recSnap.ib);
		m_recSnap.hasIB = true; m_recSnap.ib = pIB;
		if (pIB) PrivAddRef(pIB);
		return S_OK;
	}
	if (m_ib == pIB) return S_OK;
	FlushUpBatch();
	D11IndexBuffer9 *newIb = nullptr;
	if (pIB) {
		newIb = AcquireD11IB(pIB);
		if (!newIb) pIB->AddRef();
	}
	if (m_ibNative) m_ibNative->ReleasePrivate();
	else if (m_ib)  m_ib->Release();
	m_ib = pIB;
	m_ibNative = newIb;
	m_dirtyIB = true;
	m_dirtyAny |= kDirtyIB;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::GetIndices(IDirect3DIndexBuffer9 **ppIB)
{
	if (!ppIB) return D3DERR_INVALIDCALL;
	*ppIB = m_ib;
	if (*ppIB) (*ppIB)->AddRef();
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::CreateQuery(D3DQUERYTYPE Type, IDirect3DQuery9 **ppQuery)
{
	if (!ppQuery) return S_OK;
	*ppQuery = new D11Query9(this, Type);
	return S_OK;
}

// ============================================================================
// StateBlocks (Instant RAM Capture/Apply)
// ============================================================================

void D3D11Device9::CaptureStateBlock(StateSnapshot &sb, bool fullCapture)
{
	if (fullCapture) {
		for (int i = 0; i < 4; ++i) sb.rsMask[i] = ~0ULL;
		for (int s = 0; s < 8; ++s) sb.tssMask[s] = (1ULL << 36) - 1ULL;
		for (int s = 0; s < 16; ++s) sb.ssMask[s] = 0xFFFFu;
		sb.texMask = 0xFFFFu;
		sb.transformMask = 0x7Fu;
		sb.hasMat = sb.hasVp = sb.hasScissor = sb.hasVS = sb.hasPS = sb.hasFVF = sb.hasVDecl = sb.hasIB = sb.hasLightOn = true;
		sb.lightRecorded = 0xFFFFFFFFu;
		sb.lightOnRecorded = 0xFFFFFFFFu;
		sb.streamMask = 0xFFFFu;

		memcpy(sb.rsVal, m_rs, sizeof(m_rs));
		memcpy(sb.tssVal, m_tss, sizeof(m_tss));
		memcpy(sb.ssVal, m_ss, sizeof(m_ss));
		memcpy(sb.tex, m_tex, sizeof(m_tex));
		memcpy(sb.transforms, m_transforms, sizeof(m_transforms));
		memcpy(sb.lights, m_lights, sizeof(m_lights));
		sb.mat = m_mat;
		sb.vp = m_curVp;
		sb.scissor = m_curScissor;
		sb.vs = m_vs;
		sb.ps = m_ps;
		sb.fvf = m_fvf;
		sb.vdecl = m_vdecl;
		sb.useFvf = m_useFvf;
		sb.ib = m_ib;
		for (int i = 0; i < 16; ++i)
			sb.streams[i] = { m_streams[i].vb, m_streams[i].offset, m_streams[i].stride };
		uint32_t lm = 0;
		for (int i = 0; i < 32; ++i)
			if (m_lightOn[i]) lm |= (1u << i);
		sb.lightOnMask = lm;
		return;
	}

	for (int g = 0; g < 4; ++g) {
		uint64_t m = sb.rsMask[g];
		while (m) {
			unsigned long bit = BitScan64(m); m &= m - 1ULL;
			const UINT s = (UINT)(g * 64 + bit);
			sb.rsVal[s] = m_rs[s];
		}
	}
	for (int st = 0; st < 8; ++st) {
		uint64_t tm = sb.tssMask[st];
		while (tm) {
			unsigned long bit = BitScan64(tm); tm &= tm - 1ULL;
			if (bit < 36) sb.tssVal[st][bit] = m_tss[st][bit];
		}
	}
	for (int st = 0; st < 16; ++st) {
		uint32_t sm = sb.ssMask[st];
		while (sm) {
			unsigned long bit = 0; _BitScanForward(&bit, sm); sm &= sm - 1u;
			if (bit < 16) sb.ssVal[st][bit] = m_ss[st][bit];
		}
	}
	uint32_t tm = sb.texMask;
	while (tm) {
		unsigned long i = 0; _BitScanForward(&i, tm); tm &= tm - 1u;
		sb.tex[i] = m_tex[i];
	}
	uint32_t tfm = sb.transformMask;
	while (tfm) {
		unsigned long i = 0; _BitScanForward(&i, tfm); tfm &= tfm - 1u;
		sb.transforms[i] = m_transforms[i];
	}
	if (sb.hasMat) sb.mat = m_mat;
	if (sb.hasVp) sb.vp = m_curVp;
	if (sb.hasScissor) sb.scissor = m_curScissor;
	if (sb.hasVS) sb.vs = m_vs;
	if (sb.hasPS) sb.ps = m_ps;
	if (sb.hasFVF || sb.hasVDecl) {
		sb.fvf = m_fvf;
		sb.vdecl = m_vdecl;
		sb.useFvf = m_useFvf;
	}
	if (sb.hasIB) sb.ib = m_ib;
	uint32_t sm = sb.streamMask;
	while (sm) {
		unsigned long i = 0; _BitScanForward(&i, sm); sm &= sm - 1u;
		sb.streams[i] = { m_streams[i].vb, m_streams[i].offset, m_streams[i].stride };
	}
	uint32_t lmMask = sb.lightRecorded;
	while (lmMask) {
		unsigned long i = 0; _BitScanForward(&i, lmMask); lmMask &= lmMask - 1u;
		sb.lights[i] = m_lights[i];
	}
	if (sb.hasLightOn) {
		uint32_t lm = sb.lightOnMask;
		uint32_t mask = sb.lightOnRecorded ? sb.lightOnRecorded : 0xFFFFFFFFu;
		uint32_t rem = mask;
		while (rem) {
			unsigned long i = 0; _BitScanForward(&i, rem); rem &= rem - 1u;
			if (m_lightOn[i]) lm |= (1u << i);
			else              lm &= ~(1u << i);
		}
		sb.lightOnMask = lm;
		sb.lightOnRecorded = mask;
	}
}

void D3D11Device9::ApplyStateBlock(const StateSnapshot &sb)
{
	if (ProfIsActive()) ++ProfSlot(m_writeSlot).d9SbApply;
	FlushUpBatch();
	for (int g = 0; g < 4; ++g) {
		uint64_t m = sb.rsMask[g];
		while (m) {
			unsigned long bit = BitScan64(m);
			m &= m - 1;
			UINT s = (UINT)(g * 64 + bit);
			if (m_rs[s] != sb.rsVal[s]) {
				m_rs[s] = sb.rsVal[s];
				if (s == (UINT)D3DRS_ZENABLE) HiZSetZTestEnabled(m_rs[s] != 0);
				m_dirtyRs[g] |= (1ULL << bit);
				m_dirtyRsMask |= (uint8_t)(1u << g);
				m_dirtyAny |= kDirtyRS;
			}
		}
	}
	for (int st = 0; st < 8; ++st) {
		uint64_t tm = sb.tssMask[st];
		while (tm) {
			unsigned long bit = BitScan64(tm); tm &= tm - 1;
			if (bit < 36 && m_tss[st][bit] != sb.tssVal[st][bit]) {
				m_tss[st][bit] = sb.tssVal[st][bit]; m_dirtyTss[st] |= (1ULL << bit); m_dirtyTssMask |= (uint8_t)(1u << st);
				m_dirtyAny |= kDirtyTSS;
			}
		}
	}
	for (int st = 0; st < 16; ++st) {
		uint32_t sm = sb.ssMask[st];
		while (sm) {
			unsigned long bit = 0; _BitScanForward(&bit, sm); sm &= sm - 1;
			if (bit < 16 && m_ss[st][bit] != sb.ssVal[st][bit]) {
				m_ss[st][bit] = sb.ssVal[st][bit]; m_dirtySs[st] |= (1u << bit); m_dirtySsMask |= (uint16_t)(1u << st);
				m_dirtyAny |= kDirtySS;
			}
		}
	}
	uint32_t texM = sb.texMask;
	while (texM) {
		unsigned long i = 0; _BitScanForward(&i, texM); texM &= texM - 1u;
		SetTexture((DWORD)i, sb.tex[i]);
	}
	static const D3DTRANSFORMSTATETYPE kTfSlots[7] = {
		D3DTS_VIEW, D3DTS_PROJECTION, D3DTS_TEXTURE0, D3DTS_TEXTURE1, D3DTS_TEXTURE2, D3DTS_TEXTURE3, D3DTS_WORLD
	};
	uint32_t tfM = sb.transformMask;
	while (tfM) {
		unsigned long i = 0; _BitScanForward(&i, tfM); tfM &= tfM - 1u;
		SetTransform(kTfSlots[i], &sb.transforms[i]);
	}
	if (sb.hasMat) SetMaterial(&sb.mat);
	if (sb.hasVp) SetViewport(&sb.vp);
	if (sb.hasScissor) SetScissorRect(&sb.scissor);
	if (sb.hasVS) SetVertexShader(sb.vs);
	if (sb.hasPS) SetPixelShader(sb.ps);
	if (sb.hasVDecl || sb.hasFVF) {
		if (sb.useFvf) {
			if (sb.fvf != 0) SetFVF(sb.fvf);
		} else {
			SetVertexDeclaration(sb.vdecl);
		}
	}
	if (sb.hasIB) SetIndices(sb.ib);
	uint32_t stM = sb.streamMask;
	while (stM) {
		unsigned long i = 0; _BitScanForward(&i, stM); stM &= stM - 1u;
		SetStreamSource((UINT)i, sb.streams[i].vb, sb.streams[i].off, sb.streams[i].stride);
	}
	uint32_t ltM = sb.lightRecorded;
	while (ltM) {
		unsigned long i = 0; _BitScanForward(&i, ltM); ltM &= ltM - 1u;
		SetLight((DWORD)i, &sb.lights[i]);
	}
	if (sb.hasLightOn) {
		uint32_t mask = sb.lightOnRecorded ? sb.lightOnRecorded : 0xFFFFFFFFu;
		while (mask) {
			unsigned long i = 0; _BitScanForward(&i, mask); mask &= mask - 1u;
			LightEnable((DWORD)i, (sb.lightOnMask & (1u << i)) ? TRUE : FALSE);
		}
	}
}

HRESULT STDMETHODCALLTYPE D3D11Device9::CreateStateBlock(D3DSTATEBLOCKTYPE Type, IDirect3DStateBlock9 **ppSB)
{
	if (!ppSB) return D3DERR_INVALIDCALL;
	StateSnapshot snap = {};
	bool full = (Type == D3DSBT_ALL);
	auto setRs = [&](D3DRENDERSTATETYPE rs) {
		UINT idx = (UINT)rs;
		if (idx < 256) snap.rsMask[idx >> 6] |= (1ULL << (idx & 63u));
	};
	if (Type == D3DSBT_PIXELSTATE) {
		for (int s = 0; s < 8; ++s) {
			snap.tssMask[s] = ((1ULL << 36) - 1ULL) & ~((1ULL << D3DTSS_TEXCOORDINDEX) | (1ULL << D3DTSS_TEXTURETRANSFORMFLAGS));
		}
		for (int s = 0; s < 16; ++s) snap.ssMask[s] = 0xFFFFu;
		snap.hasPS = true;
		static const D3DRENDERSTATETYPE kPixelRS[] = {
			D3DRS_ZENABLE, D3DRS_FILLMODE, D3DRS_SHADEMODE, D3DRS_ZWRITEENABLE, D3DRS_ALPHATESTENABLE,
			D3DRS_LASTPIXEL, D3DRS_SRCBLEND, D3DRS_DESTBLEND, D3DRS_ZFUNC, D3DRS_ALPHAREF, D3DRS_ALPHAFUNC,
			D3DRS_DITHERENABLE, D3DRS_ALPHABLENDENABLE, D3DRS_FOGENABLE, D3DRS_SPECULARENABLE, D3DRS_FOGCOLOR,
			D3DRS_FOGTABLEMODE, D3DRS_FOGSTART, D3DRS_FOGEND, D3DRS_FOGDENSITY, D3DRS_STENCILENABLE,
			D3DRS_STENCILFAIL, D3DRS_STENCILZFAIL, D3DRS_STENCILPASS, D3DRS_STENCILFUNC, D3DRS_STENCILREF,
			D3DRS_STENCILMASK, D3DRS_STENCILWRITEMASK, D3DRS_TEXTUREFACTOR, D3DRS_WRAP0, D3DRS_WRAP1,
			D3DRS_WRAP2, D3DRS_WRAP3, D3DRS_COLORWRITEENABLE, D3DRS_BLENDOP, D3DRS_SCISSORTESTENABLE,
			D3DRS_SLOPESCALEDEPTHBIAS, D3DRS_ANTIALIASEDLINEENABLE, D3DRS_TWOSIDEDSTENCILMODE,
			D3DRS_CCW_STENCILFAIL, D3DRS_CCW_STENCILZFAIL, D3DRS_CCW_STENCILPASS, D3DRS_CCW_STENCILFUNC,
			D3DRS_COLORWRITEENABLE1, D3DRS_COLORWRITEENABLE2, D3DRS_COLORWRITEENABLE3, D3DRS_BLENDFACTOR,
			D3DRS_SRGBWRITEENABLE, D3DRS_DEPTHBIAS, D3DRS_SEPARATEALPHABLENDENABLE, D3DRS_SRCBLENDALPHA,
			D3DRS_DESTBLENDALPHA, D3DRS_BLENDOPALPHA
		};
		for (auto rs : kPixelRS) setRs(rs);
	} else if (Type == D3DSBT_VERTEXSTATE) {
		snap.hasVS = snap.hasFVF = snap.hasVDecl = snap.hasLightOn = true;
		snap.lightRecorded = 0xFFFFFFFFu;
		snap.lightOnRecorded = 0xFFFFFFFFu;
		for (int s = 0; s < 8; ++s)
			snap.tssMask[s] = (1ULL << D3DTSS_TEXCOORDINDEX) | (1ULL << D3DTSS_TEXTURETRANSFORMFLAGS);
		static const D3DRENDERSTATETYPE kVertexRS[] = {
			D3DRS_SHADEMODE, D3DRS_CULLMODE, D3DRS_FOGENABLE, D3DRS_SPECULARENABLE, D3DRS_FOGCOLOR,
			D3DRS_FOGSTART, D3DRS_FOGEND, D3DRS_FOGDENSITY, D3DRS_RANGEFOGENABLE, D3DRS_LIGHTING,
			D3DRS_AMBIENT, D3DRS_FOGVERTEXMODE, D3DRS_COLORVERTEX, D3DRS_LOCALVIEWER, D3DRS_NORMALIZENORMALS,
			D3DRS_DIFFUSEMATERIALSOURCE, D3DRS_SPECULARMATERIALSOURCE, D3DRS_AMBIENTMATERIALSOURCE,
			D3DRS_EMISSIVEMATERIALSOURCE, D3DRS_VERTEXBLEND, D3DRS_CLIPPLANEENABLE, D3DRS_POINTSIZE,
			D3DRS_POINTSIZE_MIN, D3DRS_POINTSPRITEENABLE, D3DRS_POINTSCALEENABLE, D3DRS_POINTSCALE_A,
			D3DRS_POINTSCALE_B, D3DRS_POINTSCALE_C, D3DRS_MULTISAMPLEANTIALIAS, D3DRS_MULTISAMPLEMASK,
			D3DRS_PATCHEDGESTYLE, D3DRS_POINTSIZE_MAX, D3DRS_INDEXEDVERTEXBLENDENABLE, D3DRS_TWEENFACTOR,
			D3DRS_POSITIONDEGREE, D3DRS_NORMALDEGREE, D3DRS_MINTESSELLATIONLEVEL, D3DRS_MAXTESSELLATIONLEVEL,
			D3DRS_ADAPTIVETESS_X, D3DRS_ADAPTIVETESS_Y, D3DRS_ADAPTIVETESS_Z, D3DRS_ADAPTIVETESS_W,
			D3DRS_ENABLEADAPTIVETESSELLATION
		};
		for (auto rs : kVertexRS) setRs(rs);
	}
	CaptureStateBlock(snap, full);
	*ppSB = new D11StateBlock9(this, snap, full);
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::BeginStateBlock()
{
	if (m_recordingSB) {
		for (int i = 0; i < 16; ++i)
			if ((m_recSnap.texMask & (1u << i)) && m_recSnap.tex[i]) SafePrivRel(m_recSnap.tex[i]);
		if (m_recSnap.hasVS && m_recSnap.vs) SafePrivRel(m_recSnap.vs);
		if (m_recSnap.hasPS && m_recSnap.ps) SafePrivRel(m_recSnap.ps);
		if (m_recSnap.hasVDecl && m_recSnap.vdecl) SafePrivRel(m_recSnap.vdecl);
		if (m_recSnap.hasIB && m_recSnap.ib) SafePrivRel(m_recSnap.ib);
		for (int i = 0; i < 16; ++i)
			if ((m_recSnap.streamMask & (1u << i)) && m_recSnap.streams[i].vb) SafePrivRel(m_recSnap.streams[i].vb);
	}
	m_recordingSB = true;
	m_recSnap = {};
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::EndStateBlock(IDirect3DStateBlock9 **ppSB)
{
	m_recordingSB = false;
	auto releaseRecRefs = [&]() {
		for (int i = 0; i < 16; ++i)
			if ((m_recSnap.texMask & (1u << i)) && m_recSnap.tex[i]) SafePrivRel(m_recSnap.tex[i]);
		if (m_recSnap.hasVS && m_recSnap.vs) SafePrivRel(m_recSnap.vs);
		if (m_recSnap.hasPS && m_recSnap.ps) SafePrivRel(m_recSnap.ps);
		if (m_recSnap.hasVDecl && m_recSnap.vdecl) SafePrivRel(m_recSnap.vdecl);
		if (m_recSnap.hasIB && m_recSnap.ib) SafePrivRel(m_recSnap.ib);
		for (int i = 0; i < 16; ++i)
			if ((m_recSnap.streamMask & (1u << i)) && m_recSnap.streams[i].vb) SafePrivRel(m_recSnap.streams[i].vb);
		m_recSnap = {};
	};
	if (!ppSB) { releaseRecRefs(); return D3DERR_INVALIDCALL; }
	*ppSB = new D11StateBlock9(this, m_recSnap, false);
	releaseRecRefs();
	return S_OK;
}

// ============================================================================
// Lazy Dirty Commit + UP Batching + Draw Calls
// ============================================================================

void D3D11Device9::CommitDirtyStateBeforeDraw(bool isUpDraw)
{
	FlushDeferredTexUploads();
	if (m_boundTexMask) {
		uint16_t bm = m_boundTexMask;
		while (bm) {
			unsigned long s = 0; _BitScanForward(&s, bm); bm &= (uint16_t)(bm - 1u);
			if (m_texNative2D[s] && m_texNative2D[s]->ConsumeMipGenDirty() && m_texNative2D[s]->Srv())
				RecordGenerateMips(m_texNative2D[s], m_texNative2D[s]->Srv());
			else if (m_texNativeCube[s] && m_texNativeCube[s]->ConsumeMipGenDirty() && m_texNativeCube[s]->Srv())
				RecordGenerateMipsCube(m_texNativeCube[s], m_texNativeCube[s]->Srv());
		}
	}
	if (!m_rt0IsBackBuffer || m_curRT[1] || m_curRT[2] || m_curRT[3]) {
		for (int i = 0; i < 4; ++i) {
			if (m_curRT[i] && m_curRT[i] != m_mainBBSurf) {
				if (D11Surface9 *s = AsD11Surface(m_curRT[i])) {
					if (!s->IsGpuWritten()) s->MarkGpuWritten();
					s->SetDirtyCmdSeq(m_frameSeq);
				}
			}
		}
	}

	const uint32_t activeMask = isUpDraw ? ~kDirtyUpSkip : ~0u;
	const uint32_t dirty = m_dirtyAny & activeMask;
	if (!dirty) return;
	m_dirtyAny &= ~dirty;

	FrameCmdBuffer &cb = m_cmdBuf[m_writeSlot];
	if (dirty & kDirtyTargets) {
		m_dirtyTargets = false;
		PaySetTargets pt = {};
		pt.rtW = m_pp.BackBufferWidth; pt.rtH = m_pp.BackBufferHeight;
		for (int i = 0; i < 4; ++i) {
			if (D11Surface9 *s = AsD11Surface(m_curRT[i])) {
				cb.RetainPriv(s);
				pt.rtv[i] = s->Rtv(); pt.rtTex[i] = s->D3DTex();
				cb.RetainRaw(pt.rtv[i]); cb.RetainRaw(pt.rtTex[i]);
				if (i == 0 && s->Desc().Width > 0) { pt.rtW = s->Desc().Width; pt.rtH = s->Desc().Height; }
			}
		}
		if (D11Surface9 *ds = AsD11Surface(m_curDS)) {
			cb.RetainPriv(ds);
			pt.dsv = ds->Dsv(); pt.dsTex = ds->D3DTex();
			cb.RetainRaw(pt.dsv); cb.RetainRaw(pt.dsTex);
		}
		cb.Emit(CmdOp::SetTargets, pt);
	}
	if (dirty & kDirtyVp) {
		m_dirtyVp = false;
		PaySetViewport pv = { { (float)m_curVp.X, (float)m_curVp.Y, (float)m_curVp.Width, (float)m_curVp.Height, m_curVp.MinZ, m_curVp.MaxZ } };
		cb.Emit(CmdOp::SetViewport, pv);
	}
	if (dirty & kDirtyScissor) {
		m_dirtyScissor = false;
		PaySetScissor ps = { m_curScissor };
		cb.Emit(CmdOp::SetScissor, ps);
	}
	if (dirty & kDirtyRS) {
		uint32_t gm = m_dirtyRsMask;
		m_dirtyRsMask = 0;
		while (gm) {
			unsigned long g = 0; _BitScanForward(&g, gm); gm &= gm - 1u;
			uint64_t m = m_dirtyRs[g];
			m_dirtyRs[g] = 0;
			while (m) {
				unsigned long bit = BitScan64(m); m &= m - 1;
				uint32_t s = (uint32_t)(g * 64 + bit);
				PaySetRS p = { s, m_rs[s] };
				cb.Emit(CmdOp::SetRS, p);
			}
		}
	}
	if (dirty & kDirtyTSS) {
		uint32_t sm = m_dirtyTssMask;
		m_dirtyTssMask = 0;
		while (sm) {
			unsigned long st = 0; _BitScanForward(&st, sm); sm &= sm - 1u;
			uint64_t tm = m_dirtyTss[st];
			m_dirtyTss[st] = 0;
			while (tm) {
				unsigned long bit = BitScan64(tm); tm &= tm - 1;
				PaySetTSS p = { (uint32_t)st, (uint32_t)bit, m_tss[st][bit] };
				cb.Emit(CmdOp::SetTSS, p);
			}
		}
	}
	if (dirty & kDirtySS) {
		uint32_t sm = m_dirtySsMask;
		m_dirtySsMask = 0;
		while (sm) {
			unsigned long st = 0; _BitScanForward(&st, sm); sm &= sm - 1u;
			uint32_t b = m_dirtySs[st];
			m_dirtySs[st] = 0;
			while (b) {
				unsigned long bit = 0; _BitScanForward(&bit, b); b &= b - 1u;
				PaySetSampler p = { (uint32_t)st, (uint32_t)bit, m_ss[st][bit] };
				cb.Emit(CmdOp::SetSampler, p);
			}
		}
	}
	if (dirty & kDirtyTex) {
		uint32_t m = m_dirtyTex; m_dirtyTex = 0;
		while (m) {
			unsigned long s = 0; _BitScanForward(&s, m); m &= m - 1u;
			PaySetTexture pt = { (uint32_t)s, nullptr, nullptr, nullptr };
			if (D11Texture9 *t2 = m_texNative2D[s]) {
				cb.Retain(t2);
				pt.tex = t2->D3DTex(); pt.srv = t2->Srv(); pt.texObj = t2;
			} else if (D11CubeTexture9 *tc = m_texNativeCube[s]) {
				cb.Retain(tc);
				pt.tex = tc->D3DTex(); pt.srv = tc->Srv(); pt.texObj = nullptr;
			}
			cb.Emit(CmdOp::SetTexture, pt);
		}
	}
	if (dirty & kDirtyTransform) {
		uint32_t m = m_dirtyTransform; m_dirtyTransform = 0;
		while (m) {
			unsigned long s = 0; _BitScanForward(&s, m); m &= m - 1u;
			PaySetTransform pt = { (uint32_t)s, {} };
			memcpy(pt.m, &m_transforms[s]._11, 64);
			cb.Emit(CmdOp::SetTransform, pt);
		}
	}
	if (dirty & kDirtyMat) {
		m_dirtyMat = false;
		PaySetMaterial pm = { m_mat };
		cb.Emit(CmdOp::SetMaterial, pm);
	}
	if (dirty & kDirtyLight) {
		uint32_t m = m_dirtyLight; m_dirtyLight = 0;
		while (m) {
			unsigned long i = 0; _BitScanForward(&i, m); m &= m - 1u;
			PaySetLight pl = { (uint32_t)i, m_lights[i] };
			cb.Emit(CmdOp::SetLight, pl);
		}
	}
	if (dirty & kDirtyLightEn) {
		uint32_t m = m_dirtyLightEn; m_dirtyLightEn = 0;
		while (m) {
			unsigned long i = 0; _BitScanForward(&i, m); m &= m - 1u;
			PayLightEnable pe = { (uint32_t)i, (uint8_t)(m_lightOn[i] ? 1 : 0), {} };
			cb.Emit(CmdOp::LightEnable, pe);
		}
	}
	if (dirty & kDirtyVS) {
		m_dirtyVS = false;
		D11VertexShader9 *vs = m_vsNative;
		if (vs) cb.Retain(vs);
		PaySetVS pv = { vs };
		cb.Emit(CmdOp::SetVS, pv);
	}
	if (dirty & kDirtyPS) {
		m_dirtyPS = false;
		D11PixelShader9 *ps = m_psNative;
		if (ps) cb.Retain(ps);
		PaySetPS pp = { ps };
		cb.Emit(CmdOp::SetPS, pp);
	}
	if (dirty & kDirtyVsConstF) {
		if (m_vsConstFLoMin <= m_vsConstFLoMax) {
			uint32_t start = (uint32_t)m_vsConstFLoMin;
			uint32_t cnt = (uint32_t)(m_vsConstFLoMax - m_vsConstFLoMin + 1);
			m_vsConstFLoMin = 16; m_vsConstFLoMax = -1;
			uint32_t off = cb.AllocArena(m_vsConstF[start], cnt * 16u);
			if (off != ~0u) {
				PaySetConstF pf = { start, cnt, off };
				cb.Emit(CmdOp::SetVSConstF, pf);
			}
		}
		if (m_vsConstFHiMin <= m_vsConstFHiMax) {
			uint32_t start = (uint32_t)m_vsConstFHiMin;
			uint32_t cnt = (uint32_t)(m_vsConstFHiMax - m_vsConstFHiMin + 1);
			m_vsConstFHiMin = 256; m_vsConstFHiMax = -1;
			uint32_t off = cb.AllocArena(m_vsConstF[start], cnt * 16u);
			if (off != ~0u) {
				PaySetConstF pf = { start, cnt, off };
				cb.Emit(CmdOp::SetVSConstF, pf);
			}
		}
	}
	if (dirty & kDirtyPsConstF) {
		if (m_psConstFMin <= m_psConstFMax) {
			uint32_t start = (uint32_t)m_psConstFMin;
			uint32_t cnt = (uint32_t)(m_psConstFMax - m_psConstFMin + 1);
			m_psConstFMin = 256; m_psConstFMax = -1;
			uint32_t off = cb.AllocArena(m_psConstF[start], cnt * 16u);
			if (off != ~0u) {
				PaySetConstF pf = { start, cnt, off };
				cb.Emit(CmdOp::SetPSConstF, pf);
			}
		}
	}
	if (dirty & kDirtyVsI) {
		m_dirtyVsI = false;
		uint32_t off = cb.AllocArena(m_vsConstI, 16 * 16);
		if (off != ~0u) {
			PaySetConstI pi = { 0, 16, off };
			cb.Emit(CmdOp::SetVSConstI, pi);
		}
	}
	if (dirty & kDirtyVsB) {
		m_dirtyVsB = false;
		uint32_t off = cb.AllocArena(m_vsConstB, 16 * 4);
		if (off != ~0u) {
			PaySetConstB pb = { 0, 16, off };
			cb.Emit(CmdOp::SetVSConstB, pb);
		}
	}
	if (dirty & kDirtyPsI) {
		m_dirtyPsI = false;
		uint32_t off = cb.AllocArena(m_psConstI, 16 * 16);
		if (off != ~0u) {
			PaySetConstI pi = { 0, 16, off };
			cb.Emit(CmdOp::SetPSConstI, pi);
		}
	}
	if (dirty & kDirtyPsB) {
		m_dirtyPsB = false;
		uint32_t off = cb.AllocArena(m_psConstB, 16 * 4);
		if (off != ~0u) {
			PaySetConstB pb = { 0, 16, off };
			cb.Emit(CmdOp::SetPSConstB, pb);
		}
	}
	if (dirty & kDirtyVDecl) {
		m_dirtyVDecl = false;
		D11VertexDecl9 *decl = m_useFvf ? GetOrCreateFvfDecl(m_fvf ? m_fvf : (D3DFVF_XYZ | D3DFVF_DIFFUSE))
		                                : m_vdeclNative;
		if (!decl) decl = GetOrCreateFvfDecl(D3DFVF_XYZ | D3DFVF_DIFFUSE);
		cb.Retain(decl);
		PaySetVDecl pd = { decl };
		cb.Emit(CmdOp::SetVDecl, pd);
	}
	if (dirty & kDirtyStream) {
		uint32_t m = m_dirtyStream; m_dirtyStream = 0;
		while (m) {
			unsigned long i = 0; _BitScanForward(&i, m); m &= m - 1u;
			D11VertexBuffer9 *vb = m_streams[i].native;
			if (vb) cb.Retain(vb);
			PaySetStream ps = { (uint32_t)i, vb ? vb->D3DBuf() : nullptr, m_streams[i].offset, m_streams[i].stride };
			cb.Emit(CmdOp::SetStream, ps);
		}
	}
	if (dirty & kDirtyIB) {
		m_dirtyIB = false;
		D11IndexBuffer9 *ib = m_ibNative;
		if (ib) cb.Retain(ib);
		PaySetIndices pi = { ib, ib ? ib->D3DBuf() : nullptr, ib ? ib->DxgiFormat() : DXGI_FORMAT_R16_UINT,
		                     ib ? ib->CpuData() : nullptr, ib ? ib->Length() : 0u };
		cb.Emit(CmdOp::SetIndices, pi);
	}
}

void D3D11Device9::FlushUpBatchSlow()
{
	ApiLockGuard apiLock(this);
	if (m_upPrimCount == 0) return;
	EnsureArenaRoom(m_upVertBytes + m_upIdxCount * 2u + 64u, false);
	CommitDirtyStateBeforeDraw(true);
	FrameCmdBuffer &cb = m_cmdBuf[m_writeSlot];
	if (m_upIndexed) {
		uint32_t vOff = cb.AllocArena(m_upVertBuf, m_upVertBytes);
		uint32_t iOff = (vOff != ~0u) ? cb.AllocArena(m_upIdxBuf, m_upIdxCount * 2u) : ~0u;
		if (vOff != ~0u && iOff != ~0u) {
			PayDrawIndexedUP p = { D3DPT_TRIANGLELIST, m_upVertCount, m_upPrimCount, m_upIdxCount, m_upStride, vOff, iOff, 0, {} };
			cb.Emit(CmdOp::DrawIndexedUP, p);
		}
	} else {
		uint32_t vOff = cb.AllocArena(m_upVertBuf, m_upVertBytes);
		if (vOff != ~0u) {
			PayDrawUP p = { D3DPT_TRIANGLELIST, m_upPrimCount, m_upPrimCount * 3u, m_upStride, vOff };
			cb.Emit(CmdOp::DrawUP, p);
		}
	}
	m_upPrimCount = 0;
	m_upVertBytes = 0;
	m_upVertCount = 0;
	m_upIdxCount  = 0;
}

void D3D11Device9::SyncVertexStreams(int64_t, UINT)
{
	uint16_t remaining = m_deferredStreams;
	for (unsigned long stream; _BitScanForward(&stream, remaining);) {
		remaining &= static_cast<uint16_t>(remaining - 1);
		auto &buffer = *m_streams[stream].native;
		if (!buffer.HasPendingUpload()) continue;
		// Synchronize the dirty deferred range ONCE (pure user-mode SSE2 trim) instead of
		// slicing one Lock/Unlock into thousands of tiny per-draw UpdateSubresource calls.
		buffer.SyncPendingUpload(0, buffer.Length());
	}
}

void D3D11Device9::SyncIndexedVertexStreams(D3DPRIMITIVETYPE, INT, UINT, UINT)
{
	if (m_deferredStreams)
		SyncVertexStreams(0, 0);
}

bool D3D11Device9::TryPromoteDynamicDraw(D3DPRIMITIVETYPE Type, UINT StartVertex, UINT PrimitiveCount)
{
	if (PrimitiveCount == 0 || PrimitiveCount > 512u) return false;
	const auto &st = m_streams[0];
	D11VertexBuffer9 *vb = st.native;
	if (!vb || !vb->IsDynamic() || !vb->HasPendingUpload() || !vb->CpuData() || st.stride == 0)
		return false;
	D11VertexDecl9 *decl = m_useFvf ? GetOrCreateFvfDecl(m_fvf ? m_fvf : (D3DFVF_XYZ | D3DFVF_DIFFUSE))
	                                : m_vdeclNative;
	if (!decl || !decl->IsSingleStream0()) return false;

	const UINT vCnt = ComputePrimVerts(Type, PrimitiveCount);
	if (vCnt == 0) return false;
	const uint64_t byteBegin = (uint64_t)st.offset + (uint64_t)StartVertex * st.stride;
	const uint64_t vBytes64 = (uint64_t)vCnt * st.stride;
	if (vBytes64 == 0 || vBytes64 > kUpBatchMaxBytes || byteBegin + vBytes64 > vb->Length())
		return false;
	const UINT vBytes = (UINT)vBytes64;
	const uint8_t *vertSrc = vb->CpuData() + (size_t)byteBegin;

	if (Type == D3DPT_TRIANGLELIST) {
		if (m_upPrimCount > 0 && (m_upIndexed || m_upStride != st.stride || m_upVertBytes + vBytes > kUpBatchMaxBytes))
			FlushUpBatch();
		if (m_upPrimCount == 0) { m_upIndexed = false; m_upStride = st.stride; m_upVertBytes = 0; }
		memcpy(m_upVertBuf + m_upVertBytes, vertSrc, vBytes);
		m_upVertBytes += vBytes;
		m_upPrimCount += PrimitiveCount;
		return true;
	}

	FlushUpBatch();
	EnsureArenaRoom(vBytes + 64u, false);
	CommitDirtyStateBeforeDraw(true);
	uint32_t off = m_cmdBuf[m_writeSlot].AllocArena(vertSrc, vBytes);
	if (off == ~0u) return true;
	PayDrawUP p = { Type, PrimitiveCount, vCnt, st.stride, off };
	m_cmdBuf[m_writeSlot].Emit(CmdOp::DrawUP, p);
	return true;
}

bool D3D11Device9::TryPromoteDynamicDrawIndexed(D3DPRIMITIVETYPE Type, INT BaseVertexIndex, UINT startIndex, UINT primCount)
{
	if (primCount == 0 || primCount > 512u) return false;
	if (Type != D3DPT_TRIANGLELIST && Type != D3DPT_TRIANGLESTRIP && Type != D3DPT_TRIANGLEFAN)
		return false;
	const auto &st = m_streams[0];
	D11VertexBuffer9 *vb = st.native;
	D11IndexBuffer9  *ib = m_ibNative;
	if (!vb || !vb->IsDynamic() || !vb->HasPendingUpload() || !vb->CpuData() || st.stride == 0)
		return false;
	if (!ib || !ib->CpuData()) return false;
	D11VertexDecl9 *decl = m_useFvf ? GetOrCreateFvfDecl(m_fvf ? m_fvf : (D3DFVF_XYZ | D3DFVF_DIFFUSE))
	                                : m_vdeclNative;
	if (!decl || !decl->IsSingleStream0()) return false;

	const UINT iCnt = ComputePrimVerts(Type, primCount);
	const bool is32 = ib->IsIndex32();
	const UINT elemSz = is32 ? 4u : 2u;
	if (iCnt == 0 || ((uint64_t)startIndex + iCnt) * elemSz > ib->Length())
		return false;

	const uint8_t *idxRaw = ib->CpuData() + (size_t)startIndex * elemSz;
	uint32_t minIdx = UINT_MAX, maxIdx = 0;
	if (is32) {
		const uint32_t *src = reinterpret_cast<const uint32_t *>(idxRaw);
		for (UINT k = 0; k < iCnt; ++k) {
			const uint32_t v = src[k];
			if (v < minIdx) minIdx = v;
			if (v > maxIdx) maxIdx = v;
		}
	} else {
		const uint16_t *src = reinterpret_cast<const uint16_t *>(idxRaw);
		for (UINT k = 0; k < iCnt; ++k) {
			const uint32_t v = src[k];
			if (v < minIdx) minIdx = v;
			if (v > maxIdx) maxIdx = v;
		}
	}
	if (minIdx > maxIdx) return false;

	const int64_t firstVert = (int64_t)BaseVertexIndex + (int64_t)minIdx;
	const uint64_t vertCount64 = (uint64_t)(maxIdx - minIdx) + 1ull;
	if (firstVert < 0 || vertCount64 == 0 || vertCount64 > 65535ull) return false;
	const UINT vertCount = (UINT)vertCount64;
	const uint64_t byteBegin = (uint64_t)st.offset + (uint64_t)firstVert * st.stride;
	const uint64_t vBytes64 = (uint64_t)vertCount * st.stride;
	if (vBytes64 == 0 || vBytes64 > kUpBatchMaxBytes || byteBegin + vBytes64 > vb->Length())
		return false;
	const UINT vBytes = (UINT)vBytes64;
	const uint8_t *vertSrc = vb->CpuData() + (size_t)byteBegin;

	// Fast coalescing path for TRIANGLELIST (d3dx9_25 ID3DXSprite SA-MP chat / 3D texts / nametags / dialogs!)
	if (Type == D3DPT_TRIANGLELIST && iCnt <= kUpBatchMaxIndices) {
		if (m_upPrimCount > 0 && (!m_upIndexed || m_upStride != st.stride ||
		    m_upVertBytes + vBytes > kUpBatchMaxBytes || m_upVertCount + vertCount > 65535u ||
		    m_upIdxCount + iCnt > kUpBatchMaxIndices))
			FlushUpBatch();
		if (m_upPrimCount == 0) {
			m_upIndexed = true; m_upStride = st.stride;
			m_upVertBytes = 0; m_upVertCount = 0; m_upIdxCount = 0;
		}
		const uint16_t baseV = (uint16_t)m_upVertCount;
		memcpy(m_upVertBuf + m_upVertBytes, vertSrc, vBytes);
		m_upVertBytes += vBytes;
		uint16_t *dstI = m_upIdxBuf + m_upIdxCount;
		if (is32) {
			const uint32_t *src = reinterpret_cast<const uint32_t *>(idxRaw);
			for (UINT k = 0; k < iCnt; ++k) dstI[k] = (uint16_t)(baseV + (src[k] - minIdx));
		} else {
			const uint16_t *src = reinterpret_cast<const uint16_t *>(idxRaw);
			for (UINT k = 0; k < iCnt; ++k) dstI[k] = (uint16_t)(baseV + (src[k] - minIdx));
		}
		m_upIdxCount  += iCnt;
		m_upVertCount += vertCount;
		m_upPrimCount += primCount;
		return true;
	}

	FlushUpBatch();
	const UINT iBytes = iCnt * 2u;
	EnsureArenaRoom(vBytes + iBytes + 64u, false);
	CommitDirtyStateBeforeDraw(true);
	FrameCmdBuffer &cb = m_cmdBuf[m_writeSlot];
	const uint32_t vOff = cb.AllocArena(vertSrc, vBytes);
	const uint32_t iOff = (vOff != ~0u) ? cb.AllocArena(nullptr, iBytes) : ~0u;
	uint16_t *dstI = (iOff != ~0u) ? reinterpret_cast<uint16_t *>(cb.ArenaMut(iOff)) : nullptr;
	if (!dstI) return false;
	if (is32) {
		const uint32_t *src = reinterpret_cast<const uint32_t *>(idxRaw);
		for (UINT k = 0; k < iCnt; ++k) dstI[k] = (uint16_t)(src[k] - minIdx);
	} else {
		const uint16_t *src = reinterpret_cast<const uint16_t *>(idxRaw);
		for (UINT k = 0; k < iCnt; ++k) dstI[k] = (uint16_t)(src[k] - minIdx);
	}
	PayDrawIndexedUP p = { Type, vertCount, primCount, iCnt, st.stride, vOff, iOff, 0, {} };
	cb.Emit(CmdOp::DrawIndexedUP, p);
	return true;
}

void D3D11Device9::CaptureMainSceneCameraOnDraw(bool isRhw)
{
	if (m_hasSceneDrawMats || m_captured3dThisFrame || m_frontEndFrame || isRhw)
		return;
	if (!m_rt0IsBackBuffer || m_curDS == nullptr)
		return;
	if (m_rs[D3DRS_ZENABLE] == D3DZB_FALSE || m_rs[D3DRS_ZWRITEENABLE] == 0)
		return;
	const UINT minW = (m_pp.BackBufferWidth  * 3u) / 4u;
	const UINT minH = (m_pp.BackBufferHeight * 3u) / 4u;
	if (m_curVp.Width < minW || m_curVp.Height < minH)
		return;
	if (!IsRigidSceneView(m_transforms[0]) || !IsSceneProjection(m_transforms[1]))
		return;
	const float bbAspect = (m_pp.BackBufferHeight > 0)
	                     ? ((float)m_pp.BackBufferWidth / (float)m_pp.BackBufferHeight) : 1.0f;
	const float projAspect = (fabsf(m_transforms[1]._11) > 1e-4f)
	                       ? fabsf(m_transforms[1]._22 / m_transforms[1]._11) : 1.0f;
	if (bbAspect > 1.15f && fabsf(projAspect - 1.0f) <= 0.05f)
		return;
	const bool changed = !m_hasSceneMats ||
	                     memcmp(&m_sceneViewMat, &m_transforms[0], sizeof(D3DMATRIX)) != 0 ||
	                     memcmp(&m_sceneProjMat, &m_transforms[1], sizeof(D3DMATRIX)) != 0;
	m_sceneViewMat = m_transforms[0];
	m_sceneProjMat = m_transforms[1];
	m_hasSceneViewThisFrame = true;
	m_hasSceneProjThisFrame = true;
	m_hasSceneMats = true;
	m_hasSceneDrawMats = true;
	if (g_cfg.hizCull && (!m_hizBegunThisFrame || changed)) {
		m_hizBegunThisFrame = true;
		bool inInt = false;
		if (IsGtaSaUs10()) { __try { inInt = (*(const int *)0x00B72914 != 0); } __except (EXCEPTION_EXECUTE_HANDLER) {} }
		HiZBeginFrame(m_curFrameId, &m_sceneViewMat._11, &m_sceneProjMat._11, inInt, m_frontEndFrame);
		HiZSetMainCameraActive(true);
	}
}

HRESULT STDMETHODCALLTYPE D3D11Device9::DrawPrimitive(D3DPRIMITIVETYPE Type, UINT StartVertex, UINT PrimitiveCount)
{
	if (PrimitiveCount == 0) return S_OK;
	ApiLockGuard apiLock(this);
	if (!m_hasSceneDrawMats && !m_captured3dThisFrame && m_rt0IsBackBuffer) {
		const bool isRhw = m_useFvf ? ((m_fvf & D3DFVF_XYZRHW) != 0) : (m_vdeclNative && m_vdeclNative->IsRhw());
		CaptureMainSceneCameraOnDraw(isRhw);
	}
	if (ProfIsActive()) {
		auto &ps = ProfSlot(m_writeSlot);
		++ps.d9Dp;
		if (m_captured3dThisFrame) { ++ps.d9Draws2d; ps.d9Prims2d += PrimitiveCount; }
		else                       { ++ps.d9Draws3d; ps.d9Prims3d += PrimitiveCount; }
	}
	if (TryPromoteDynamicDraw(Type, StartVertex, PrimitiveCount))
		return S_OK;
	FlushUpBatch();
	if (m_deferredStreams)
		SyncVertexStreams(StartVertex, PrimitiveCount <= (UINT_MAX - 2) / 3 ? ComputePrimVerts(Type, PrimitiveCount) : 0);
	CommitDirtyStateBeforeDraw(false);
	PayDrawPrim p = { Type, StartVertex, PrimitiveCount };
	m_cmdBuf[m_writeSlot].Emit(CmdOp::DrawPrim, p);
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::DrawIndexedPrimitive(D3DPRIMITIVETYPE Type, INT BaseVertexIndex, UINT MinVertexIndex,
                                                             UINT NumVertices, UINT startIndex, UINT primCount)
{
	if (primCount == 0) return S_OK;
	ApiLockGuard apiLock(this);
	if (!m_captured3dThisFrame && m_rt0IsBackBuffer) {
		++m_scene3dDrawsThisFrame;
		if (m_curDS != nullptr) ++m_scene3dDrawsOnCurDs;
		if (!m_hasSceneDrawMats) {
			const bool isRhw = m_useFvf ? ((m_fvf & D3DFVF_XYZRHW) != 0) : (m_vdeclNative && m_vdeclNative->IsRhw());
			CaptureMainSceneCameraOnDraw(isRhw);
		}
	}
	if (ProfIsActive()) {
		auto &ps = ProfSlot(m_writeSlot);
		++ps.d9Dip;
		if (m_captured3dThisFrame) { ++ps.d9Draws2d; ps.d9Prims2d += primCount; }
		else                       { ++ps.d9Draws3d; ps.d9Prims3d += primCount; }
	}
	if (TryPromoteDynamicDrawIndexed(Type, BaseVertexIndex, startIndex, primCount))
		return S_OK;
	FlushUpBatch();
	SyncIndexedVertexStreams(Type, BaseVertexIndex, startIndex, primCount);
	if (m_ibNative && m_ibNative->HasPendingUpload())
		m_ibNative->SyncPendingUpload();

	// Snapshot D3DPT_TRIANGLEFAN indices on the main thread into FrameCmdBuffer arena so async replay
	// never races against subsequent dynamic IB Lock() overwrites or reads out of bounds!
	uint32_t fanArenaOff = 0;
	uint8_t  fanIs32 = 0;
	uint8_t  fanHasSnap = 0;
	if (Type == D3DPT_TRIANGLEFAN) {
		D11IndexBuffer9 *ib = m_ibNative;
		if (!ib || !ib->CpuData()) return S_OK;
		const bool is32 = (ib->DxgiFormat() == DXGI_FORMAT_R32_UINT);
		const uint32_t elemSz = is32 ? 4u : 2u;
		const uint64_t needIdx = (uint64_t)startIndex + (uint64_t)primCount + 2ull;
		if (needIdx * elemSz > (uint64_t)ib->Length()) return S_OK;
		const uint32_t snapBytes = (primCount + 2u) * elemSz;
		EnsureArenaRoom(snapBytes + 64u, false);
		fanArenaOff = m_cmdBuf[m_writeSlot].AllocArena(ib->CpuData() + (size_t)startIndex * elemSz, snapBytes);
		if (fanArenaOff == ~0u) return S_OK;
		fanIs32 = is32 ? 1u : 0u;
		fanHasSnap = 1u;
	}

	CommitDirtyStateBeforeDraw(false);
	PayDrawIndexed p = { Type, BaseVertexIndex, MinVertexIndex, NumVertices, startIndex, primCount,
	                     fanArenaOff, fanIs32, fanHasSnap, {} };
	m_cmdBuf[m_writeSlot].Emit(CmdOp::DrawIndexed, p);
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::DrawPrimitiveUP(D3DPRIMITIVETYPE Type, UINT PrimitiveCount,
                                                        CONST void *pData, UINT Stride)
{
	if (PrimitiveCount == 0 || !pData || Stride == 0) return S_OK;
	ApiLockGuard apiLock(this);
	if (ProfIsActive()) {
		auto &ps = ProfSlot(m_writeSlot);
		++ps.d9Dpup;
		if (m_captured3dThisFrame) { ++ps.d9Draws2d; ps.d9Prims2d += PrimitiveCount; }
		else                       { ++ps.d9Draws3d; ps.d9Prims3d += PrimitiveCount; }
	}
	if (Type == D3DPT_TRIANGLELIST && PrimitiveCount <= 512u) {
		const UINT vCnt = PrimitiveCount * 3u;
		if (Stride <= kUpBatchMaxBytes / vCnt) {
			const UINT vBytes = vCnt * Stride;
			if (m_upPrimCount > 0 && (m_upIndexed || m_upStride != Stride || m_upVertBytes + vBytes > kUpBatchMaxBytes))
				FlushUpBatch();
			if (m_upPrimCount == 0) { m_upIndexed = false; m_upStride = Stride; m_upVertBytes = 0; }
			memcpy(m_upVertBuf + m_upVertBytes, pData, vBytes);
			m_upVertBytes += vBytes;
			m_upPrimCount += PrimitiveCount;
			if (m_streams[0].native) { m_streams[0].native->ReleasePrivate(); m_streams[0].native = nullptr; }
			else if (m_streams[0].vb) m_streams[0].vb->Release();
			m_streams[0] = {}; m_deferredStreams &= ~1u; m_dirtyStream |= 1u; m_dirtyAny |= kDirtyStream;
			return S_OK;
		}
	}
	FlushUpBatch();
	const UINT vCnt = ComputePrimVerts(Type, PrimitiveCount);
	if (vCnt == 0) return S_OK;
	EnsureArenaRoom(vCnt * Stride + 64u, false);
	CommitDirtyStateBeforeDraw(true);
	uint32_t off = m_cmdBuf[m_writeSlot].AllocArena(pData, vCnt * Stride);
	if (off != ~0u) {
		PayDrawUP p = { Type, PrimitiveCount, vCnt, Stride, off };
		m_cmdBuf[m_writeSlot].Emit(CmdOp::DrawUP, p);
	}
	if (m_streams[0].native) { m_streams[0].native->ReleasePrivate(); m_streams[0].native = nullptr; }
	else if (m_streams[0].vb) m_streams[0].vb->Release();
	m_streams[0] = {}; m_deferredStreams &= ~1u; m_dirtyStream |= 1u; m_dirtyAny |= kDirtyStream;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::DrawIndexedPrimitiveUP(D3DPRIMITIVETYPE Type, UINT MinVertexIndex, UINT NumVertices,
                                                               UINT PrimitiveCount, CONST void *pIndexData, D3DFORMAT IndexFmt,
                                                               CONST void *pVertData, UINT Stride)
{
	if (PrimitiveCount == 0 || !pIndexData || !pVertData || Stride == 0 || NumVertices == 0) return S_OK;
	ApiLockGuard apiLock(this);
	if (ProfIsActive()) {
		auto &ps = ProfSlot(m_writeSlot);
		++ps.d9Dpup;
		if (m_captured3dThisFrame) { ++ps.d9Draws2d; ps.d9Prims2d += PrimitiveCount; }
		else                       { ++ps.d9Draws3d; ps.d9Prims3d += PrimitiveCount; }
	}
	const bool is32 = (IndexFmt == D3DFMT_INDEX32);
	const UINT iCnt = ComputePrimVerts(Type, PrimitiveCount);
	if (iCnt == 0) return S_OK;

	if (Type == D3DPT_TRIANGLELIST && !is32 && MinVertexIndex == 0 && PrimitiveCount <= 512u) {
		if (Stride <= kUpBatchMaxBytes / NumVertices && iCnt <= kUpBatchMaxIndices) {
			const UINT vBytes = NumVertices * Stride;
			if (m_upPrimCount > 0 && (!m_upIndexed || m_upStride != Stride ||
			    m_upVertBytes + vBytes > kUpBatchMaxBytes || m_upVertCount + NumVertices > 65535u ||
			    m_upIdxCount + iCnt > kUpBatchMaxIndices))
				FlushUpBatch();
			if (m_upPrimCount == 0) {
				m_upIndexed = true; m_upStride = Stride; m_upVertBytes = 0; m_upVertCount = 0; m_upIdxCount = 0;
			}
			const uint16_t baseV = (uint16_t)m_upVertCount;
			memcpy(m_upVertBuf + m_upVertBytes, pVertData, vBytes);
			m_upVertBytes += vBytes;
			const auto *srcI = (const uint16_t *)pIndexData;
			uint16_t *dstI = m_upIdxBuf + m_upIdxCount;
			if (baseV == 0) memcpy(dstI, srcI, (size_t)iCnt * 2u);
			else for (UINT k = 0; k < iCnt; ++k) dstI[k] = (uint16_t)(srcI[k] + baseV);
			m_upIdxCount  += iCnt;
			m_upVertCount += NumVertices;
			m_upPrimCount += PrimitiveCount;
			if (m_streams[0].native) { m_streams[0].native->ReleasePrivate(); m_streams[0].native = nullptr; }
			else if (m_streams[0].vb) m_streams[0].vb->Release();
			m_streams[0] = {}; m_deferredStreams &= ~1u; m_dirtyStream |= 1u; m_dirtyAny |= kDirtyStream;
			if (m_ibNative) { m_ibNative->ReleasePrivate(); m_ibNative = nullptr; }
			else if (m_ib)  m_ib->Release();
			m_ib = nullptr; m_dirtyIB = true; m_dirtyAny |= kDirtyIB;
			return S_OK;
		}
	}

	FlushUpBatch();
	const UINT totalVerts = MinVertexIndex + NumVertices;
	const UINT vBytes = totalVerts * Stride;
	const UINT iBytes = iCnt * (is32 ? 4u : 2u);
	EnsureArenaRoom(vBytes + iBytes + 64u, false);
	CommitDirtyStateBeforeDraw(true);
	uint32_t vOff = m_cmdBuf[m_writeSlot].AllocArena(pVertData, vBytes);
	uint32_t iOff = (vOff != ~0u) ? m_cmdBuf[m_writeSlot].AllocArena(pIndexData, iBytes) : ~0u;
	if (vOff != ~0u && iOff != ~0u) {
		PayDrawIndexedUP p = { Type, totalVerts, PrimitiveCount, iCnt, Stride, vOff, iOff, (uint8_t)(is32 ? 1 : 0), {} };
		m_cmdBuf[m_writeSlot].Emit(CmdOp::DrawIndexedUP, p);
	}
	if (m_streams[0].native) { m_streams[0].native->ReleasePrivate(); m_streams[0].native = nullptr; }
	else if (m_streams[0].vb) m_streams[0].vb->Release();
	m_streams[0] = {}; m_deferredStreams &= ~1u; m_dirtyStream |= 1u; m_dirtyAny |= kDirtyStream;
	if (m_ibNative) { m_ibNative->ReleasePrivate(); m_ibNative = nullptr; }
	else if (m_ib)  m_ib->Release();
	m_ib = nullptr; m_dirtyIB = true; m_dirtyAny |= kDirtyIB;
	return S_OK;
}

// ============================================================================
// 3D/2D Boundary, Player Reflection, Camera Read, Present & Reset
// ============================================================================

void D3D11Device9::After3DCallback(void *user, int slot, ID3D11DeviceContext *ctx, const ExecuteResult &execRes)
{
	auto *self = static_cast<D3D11Device9 *>(user);
	if (!self || !ctx || slot < 0 || slot >= 2 || !self->m_execCam) return;
	self->m_trilogy.Execute(ctx,
	                        self->m_colorTex[slot],
	                        self->m_colorRtv[slot],
	                        self->m_depthDirectSrv[slot],
	                        self->m_matMaskSrv[slot],
	                        self->m_pp.BackBufferWidth,
	                        self->m_pp.BackBufferHeight,
	                        *self->m_execCam,
	                        execRes);
}

PrePresentResult D3D11Device9::ExecuteFrameCallback(void *user, int slot, ID3D11DeviceContext *ctx, const FrameCameraParams &cam)
{
	auto *self = static_cast<D3D11Device9 *>(user);
	if (!self || slot < 0 || slot >= 2) return PrePresentResult{};
	const bool trilogyOn = g_cfg.trilogyEnabled;
	const bool isNight = (cam.clockHours < 4.9f || cam.clockHours >= 21.0f);
	CsmCameraInput csmIn = {};
	csmIn.quality       = (trilogyOn && !g_cfg.aoDebug && !self->m_frontEndFrame) ? g_cfg.shadowsQuality : 0;
	csmIn.hasViewProj   = cam.hasViewProj;
	csmIn.inInterior    = cam.inInterior;
	csmIn.frontEnd      = self->m_frontEndFrame;
	csmIn.isMoonLight   = isNight;
	csmIn.rain           = cam.rain;
	csmIn.wind           = cam.wind;
	csmIn.timeSec        = cam.timeSec;
	csmIn.clockHours     = cam.clockHours;
	csmIn.fogStart       = cam.fogStart;
	csmIn.farZ           = cam.farZ;
	csmIn.renderW        = self->m_pp.BackBufferWidth;
	csmIn.renderH        = self->m_pp.BackBufferHeight;
	csmIn.planarEnabled  = false;
	csmIn.envCubeEnabled = trilogyOn && g_cfg.envCubemap && !g_cfg.aoDebug && !self->m_frontEndFrame && !cam.inInterior;
	csmIn.jitterPhases   = (trilogyOn && g_cfg.taaQuality > 0 && !g_cfg.aoDebug) ? 4 : 0;
	memcpy(csmIn.skyTop, cam.skyTop, sizeof(csmIn.skyTop));
	memcpy(csmIn.skyBot, cam.skyBot, sizeof(csmIn.skyBot));
	if (cam.hasPlayerPos) {
		csmIn.probePos[0] = cam.playerPos[0];
		csmIn.probePos[1] = cam.playerPos[1];
		csmIn.probePos[2] = cam.playerPos[2] + 1.30f;
	} else {
		csmIn.probePos[0] = cam.camPos[0];
		csmIn.probePos[1] = cam.camPos[1];
		csmIn.probePos[2] = cam.camPos[2];
	}
	if (isNight) {
		csmIn.sunDirWorld[0] = -0.35f; csmIn.sunDirWorld[1] = 0.55f; csmIn.sunDirWorld[2] = 0.76f;
	} else {
		csmIn.sunDirWorld[0] = cam.sunDir[0]; csmIn.sunDirWorld[1] = cam.sunDir[1]; csmIn.sunDirWorld[2] = cam.sunDir[2];
	}
	memcpy(csmIn.viewMat, cam.viewMat, sizeof(csmIn.viewMat));
	memcpy(csmIn.projMat, cam.projMat, sizeof(csmIn.projMat));
	memcpy(csmIn.viewProj, cam.viewProj, sizeof(csmIn.viewProj));

	self->m_execCam = &cam;
	const ExecuteResult r = self->m_executor.Execute(ctx, self->m_cmdBuf[slot], slot, &csmIn);
	self->m_execCam = nullptr;
	self->m_cmdBuf[slot].ReleaseRetained();
	PrePresentResult res = {};
	res.useDirectDepth = r.useDirectDepth;
	return res;
}

double D3D11Device9::ComputeTargetFps() const
{
	const bool background = g_cfg.bgFpsLimit > 0 &&
	    (IsIconic(m_gameHwnd) || (m_everActivated && !IsPresentationForeground(m_gameHwnd)));
	return PresentationFpsLimit(m_refreshHz, background);
}

void D3D11Device9::MarkInputSampled()
{
	if (m_inputSampledThisFrame) return;
	m_inputSampledThisFrame = true;
	FlushDeferredMouseMove();
	const bool prof = ProfIsActive();
	if (prof) ProfStackFrameEnd();
	const bool extSubtick = (QueryExternalSubtickState() & 2) != 0;
	m_presenter.Reflex().SetExternalSubtickPause(extSubtick);
	if (extSubtick) {
		// External 1ms subtick driver (ModernTick) owns render pacing: never stall the main thread
		// with NvAPI_D3D_Sleep() or FramePacer::PaceInput() while subticks are active.
		m_curTargetFps = 0.0;
		m_curTargetPresentQpc = 0;
	} else {
		if (!g_cfg.asyncPresent && m_presenter.Reflex().Active() && !m_isMinimized && m_hasPresented)
			m_presenter.WaitSubmitIdle();
		// Run NvAPI_D3D_Sleep() FIRST, then high-res FramePacer SECOND so FramePacer automatically
		// accounts for any Reflex sleep time and the two pacers never double-sleep on the same frame!
		const int64_t t0 = prof ? ProfQpcNow() : 0;
		if (prof && m_profLastPresentExitQpc > 0 && t0 > m_profLastPresentExitQpc)
			ProfSlot(m_writeSlot).preInputMs = ProfTicksToMs(t0 - m_profLastPresentExitQpc);
		m_presenter.Reflex().PreInputSync(!m_isMinimized && m_hasPresented);
		const int64_t t1 = prof ? ProfQpcNow() : 0;
		m_curTargetFps = ComputeTargetFps();
		m_curTargetPresentQpc = m_presenter.Pacer().PaceInput(m_curTargetFps);
		const int64_t t2 = prof ? ProfQpcNow() : 0;
		if (prof) {
			auto &ps = ProfSlot(m_writeSlot);
			ps.reflexMs += ProfTicksToMs(t1 - t0);
			ps.paceMs   += ProfTicksToMs(t2 - t1);
		}
	}
	LARGE_INTEGER qpcNow = {};
	QueryPerformanceCounter(&qpcNow);
	m_curInputQpc = qpcNow.QuadPart;
	m_profFrameStartQpc = qpcNow.QuadPart;
	m_profBefore2dQpc = 0;
	m_curFrameId = m_presenter.Reflex().NextFrameId();
	m_presenter.Reflex().MarkFrame(m_curFrameId, RM_INPUT_SAMPLE);
	if (prof) ProfStackFrameBegin(m_curFrameId, qpcNow.QuadPart, kProfPhaseWorld3D);
}

struct GtaGunshotFlash {
	float    pos[3];
	float    dir[3];
	uint32_t startMs;
	uint32_t active;
};
static constexpr int kMaxGunFlashes = 16;
static GtaGunshotFlash g_gunFlashes[kMaxGunFlashes] = {};
static volatile LONG   g_gunFlashIdx = 0;

void NotifyGtaGunshot(float x, float y, float z, float dx, float dy, float dz)
{
	const uint32_t nowMs = GetTickCount();
	const int slot = (int)(InterlockedIncrement(&g_gunFlashIdx) & (kMaxGunFlashes - 1));
	GtaGunshotFlash &gf = g_gunFlashes[slot];
	gf.pos[0] = x; gf.pos[1] = y; gf.pos[2] = z;
	gf.dir[0] = dx; gf.dir[1] = dy; gf.dir[2] = dz;
	gf.startMs = nowMs;
	gf.active = 1u;
}

static void CollectGtaGunshotLights(const float camPos[3], GtaPointLight *outLights, int &outCnt, int maxLights)
{
	const uint32_t nowMs = GetTickCount();
	static constexpr uint32_t kFlashLifeMs = 95u;
	for (int i = 0; i < kMaxGunFlashes && outCnt < maxLights; ++i) {
		GtaGunshotFlash &gf = g_gunFlashes[i];
		if (!gf.active) continue;
		const uint32_t age = nowMs - gf.startMs;
		if (age >= kFlashLifeMs) {
			gf.active = 0u;
			continue;
		}
		const float dx = gf.pos[0] - camPos[0];
		const float dy = gf.pos[1] - camPos[1];
		const float dz = gf.pos[2] - camPos[2];
		if (dx * dx + dy * dy + dz * dz > 95.0f * 95.0f) continue;
		const float t = 1.0f - (float)age / (float)kFlashLifeMs;
		const float decay = t * t;
		GtaPointLight &dst = outLights[outCnt++];
		dst.pos[0] = gf.pos[0]; dst.pos[1] = gf.pos[1]; dst.pos[2] = gf.pos[2];
		dst.dir[0] = gf.dir[0]; dst.dir[1] = gf.dir[1]; dst.dir[2] = gf.dir[2];
		dst.radius = 14.5f;
		dst.type   = 0.0f;
		dst.color[0] = 1.00f; dst.color[1] = 0.62f; dst.color[2] = 0.20f;
		dst.intensity = 3.10f * decay;
	}
	// Supplement with CPedPool (0xB74490, stride 0x7C4) m_nGunFlashBlendAmount (+0x504) for rifles / drive-by
	const BYTE *pedPool = *reinterpret_cast<const BYTE *const *>(0x00B74490);
	if (pedPool && reinterpret_cast<uintptr_t>(pedPool) >= 0x00100000u) {
		const BYTE *objs = *reinterpret_cast<const BYTE *const *>(pedPool + 0x00u);
		const uint8_t *bmap = *reinterpret_cast<const uint8_t *const *>(pedPool + 0x04u);
		const int32_t sz = *reinterpret_cast<const int32_t *>(pedPool + 0x08u);
		if (objs && bmap && sz > 0 && sz <= 4096) {
			for (int32_t i = 0; i < sz && outCnt < maxLights; ++i) {
				if ((bmap[i] & 0x80u) != 0u) continue;
				const BYTE *ped = objs + (size_t)i * 0x7C4u;
				const int16_t blend1 = *reinterpret_cast<const int16_t *>(ped + 0x504u);
				const int16_t blend2 = *reinterpret_cast<const int16_t *>(ped + 0x508u);
				const int16_t bMax = (blend1 > blend2) ? blend1 : blend2;
				if (bMax <= 1200) continue;
				const BYTE *matPtr = *reinterpret_cast<const BYTE *const *>(ped + 0x14u);
				if (!matPtr || reinterpret_cast<uintptr_t>(matPtr) < 0x00100000u) continue;
				const float *m = reinterpret_cast<const float *>(matPtr);
				const float px = m[12] + m[4] * 0.65f;
				const float py = m[13] + m[5] * 0.65f;
				const float pz = m[14] + m[6] * 0.65f + 0.42f;
				const float dx = px - camPos[0], dy = py - camPos[1], dz = pz - camPos[2];
				if (dx * dx + dy * dy + dz * dz > 85.0f * 85.0f) continue;
				bool dup = false;
				for (int j = 0; j < outCnt; ++j) {
					const float ex = px - outLights[j].pos[0];
					const float ey = py - outLights[j].pos[1];
					const float ez = pz - outLights[j].pos[2];
					if (ex * ex + ey * ey + ez * ez < 4.0f) { dup = true; break; }
				}
				if (dup) continue;
				const float norm = (float)bMax * (1.0f / 10000.0f);
				GtaPointLight &dst = outLights[outCnt++];
				dst.pos[0] = px; dst.pos[1] = py; dst.pos[2] = pz;
				dst.dir[0] = m[4]; dst.dir[1] = m[5]; dst.dir[2] = m[6];
				dst.radius = 13.5f;
				dst.type   = 0.0f;
				dst.color[0] = 1.00f; dst.color[1] = 0.62f; dst.color[2] = 0.20f;
				dst.intensity = 2.85f * norm * norm;
			}
		}
	}
}

static bool HasSubstrCi(const char *hay, const char *needle)
{
	if (!hay || !needle || !*needle) return false;
	const size_t nlen = strlen(needle);
	for (const char *p = hay; *p; ++p) {
		size_t k = 0;
		while (k < nlen && p[k]) {
			char a = p[k]; if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
			char b = needle[k];
			if (a != b) break;
			++k;
		}
		if (k == nlen) return true;
	}
	return false;
}

static void ClassifyRwTextureName(const char *rawName, uint8_t &outMatClass, bool &outAllowAutoNormal)
{
	outMatClass = 0u;
	outAllowAutoNormal = true;
	if (!rawName || !rawName[0]) return;

	// Never generate normal maps on UI, HUD, fonts, particles, shadows, sky, water, or vehicle envmaps!
	if (HasSubstrCi(rawName, "font") || HasSubstrCi(rawName, "radar") || HasSubstrCi(rawName, "hud") ||
	    HasSubstrCi(rawName, "mouse") || HasSubstrCi(rawName, "cursor") || HasSubstrCi(rawName, "shad_") ||
	    HasSubstrCi(rawName, "corona") || HasSubstrCi(rawName, "cloud") || HasSubstrCi(rawName, "smoke") ||
	    HasSubstrCi(rawName, "blood") || HasSubstrCi(rawName, "water") || HasSubstrCi(rawName, "envmap") ||
	    HasSubstrCi(rawName, "vehiclegeneric") || HasSubstrCi(rawName, "vehiclegrunge") ||
	    HasSubstrCi(rawName, "remap") || HasSubstrCi(rawName, "plate") || HasSubstrCi(rawName, "particle") ||
	    HasSubstrCi(rawName, "crosshair") || HasSubstrCi(rawName, "siteM16") || HasSubstrCi(rawName, "fist")) {
		outAllowAutoNormal = false;
	}

	// 1) Emissive Neon, Lit Windows, Traffic Lights, Casino Signs & Headlight/Taillight lenses (tag 8)
	if (HasSubstrCi(rawName, "neon") || HasSubstrCi(rawName, "_lit") || HasSubstrCi(rawName, "lit_") ||
	    HasSubstrCi(rawName, "lamp") || HasSubstrCi(rawName, "bulb") || HasSubstrCi(rawName, "glow") ||
	    HasSubstrCi(rawName, "traffic") || HasSubstrCi(rawName, "vegaslight") || HasSubstrCi(rawName, "casinolight") ||
	    HasSubstrCi(rawName, "signlight") || HasSubstrCi(rawName, "winlight") || HasSubstrCi(rawName, "nightwin") ||
	    HasSubstrCi(rawName, "vehiclelights")) {
		outMatClass = 8u;
		outAllowAutoNormal = false;
		return;
	}

	// 2) Asphalt, Roads, Freeways, Sidewalks & Curbs (tag 5 -> crisp wet puddles & tarmac sheen!)
	if (HasSubstrCi(rawName, "road") || HasSubstrCi(rawName, "asphalt") || HasSubstrCi(rawName, "freeway") ||
	    HasSubstrCi(rawName, "highway") || HasSubstrCi(rawName, "tarmac") || HasSubstrCi(rawName, "tar_") ||
	    HasSubstrCi(rawName, "street") || HasSubstrCi(rawName, "pave") || HasSubstrCi(rawName, "sidewalk") ||
	    HasSubstrCi(rawName, "curb") || HasSubstrCi(rawName, "crossing") || HasSubstrCi(rawName, "zebra") ||
	    HasSubstrCi(rawName, "runway") || HasSubstrCi(rawName, "cobble") || HasSubstrCi(rawName, "snpedtest") ||
	    HasSubstrCi(rawName, "parking") || HasSubstrCi(rawName, "sfjunction") || HasSubstrCi(rawName, "lajunction")) {
		outMatClass = 5u;
		return;
	}

	// 3) Building Glass, Shopfronts & Mirrors (tag 7 -> live 360 cubemap + SSR reflections!)
	if (HasSubstrCi(rawName, "glass") || HasSubstrCi(rawName, "shopfront") || HasSubstrCi(rawName, "mirror") ||
	    HasSubstrCi(rawName, "skylight") || HasSubstrCi(rawName, "officewin") || HasSubstrCi(rawName, "window") ||
	    HasSubstrCi(rawName, "win_") || HasSubstrCi(rawName, "_win")) {
		outMatClass = 7u;
		outAllowAutoNormal = false;
		return;
	}

	// 4) True Chrome & Firearm Textures (tag 6 -> metallic PBR; painted/brushed architectural metal/steel/iron doors
	//    stay tag 0 with GPU auto-normal + roughness so elevator doors, frames & walls never turn into shiny tin foil!)
	if (HasSubstrCi(rawName, "chrome") ||
	    HasSubstrCi(rawName, "deagle") || HasSubstrCi(rawName, "desert_eagle") ||
	    HasSubstrCi(rawName, "ak47") || HasSubstrCi(rawName, "shotg") || HasSubstrCi(rawName, "sniper") ||
	    HasSubstrCi(rawName, "mp5") || HasSubstrCi(rawName, "uzi") || HasSubstrCi(rawName, "tec9") ||
	    HasSubstrCi(rawName, "colt") || HasSubstrCi(rawName, "knife") || HasSubstrCi(rawName, "katana")) {
		outMatClass = 6u;
		return;
	}

	// 5) Matte Vehicle Trim / Rubber Tires / Interiors (tag 10 -> forced matte tag 0 on CVehicle so tires never shine!)
	if (HasSubstrCi(rawName, "tyre") || HasSubstrCi(rawName, "tire") || HasSubstrCi(rawName, "rubber") ||
	    HasSubstrCi(rawName, "interior") || HasSubstrCi(rawName, "seat") || HasSubstrCi(rawName, "carpet") ||
	    HasSubstrCi(rawName, "dash") || HasSubstrCi(rawName, "chassis")) {
		outMatClass = 10u;
		return;
	}

	// 6) Foliage, Palm Leaves, Bushes & Hedges (tag 9 -> authentic backlit sunlight SSS strictly on foliage!)
	if (HasSubstrCi(rawName, "leaf") || HasSubstrCi(rawName, "leaves") || HasSubstrCi(rawName, "palm") ||
	    HasSubstrCi(rawName, "pine") || HasSubstrCi(rawName, "bush") || HasSubstrCi(rawName, "hedge") ||
	    HasSubstrCi(rawName, "foliage") || HasSubstrCi(rawName, "fern") || HasSubstrCi(rawName, "ivy") ||
	    HasSubstrCi(rawName, "shrub") || HasSubstrCi(rawName, "veg_") || HasSubstrCi(rawName, "newtree") ||
	    HasSubstrCi(rawName, "elm_") || HasSubstrCi(rawName, "cypress") || HasSubstrCi(rawName, "cedar")) {
		outMatClass = 9u;
		outAllowAutoNormal = false;
		return;
	}
}

void TagD11TextureByName(void *d3d9Tex, const char *rwName)
{
	if (!d3d9Tex || !rwName || !rwName[0] || !D11Texture9::s_vtbl) return;
	__try {
		if (*reinterpret_cast<const void *const *>(d3d9Tex) != D11Texture9::s_vtbl) return;
		D11Texture9 *t = static_cast<D11Texture9 *>(d3d9Tex);
		if (t->IsTexClassified()) return;
		uint8_t cls = 0u;
		bool allowNorm = true;
		ClassifyRwTextureName(rwName, cls, allowNorm);
		t->SetTexClassification(cls, allowNorm);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
	}
}

void D3D11Device9::ReadGtaCameraParams(FrameCameraParams &out) const
{
	out = {};
	if (m_pp.BackBufferWidth > 0 && m_pp.BackBufferHeight > 0) {
		float aspect = (float)m_pp.BackBufferWidth / (float)m_pp.BackBufferHeight;
		out.projScaleY = 1.428f;
		out.projScaleX = out.projScaleY / aspect;
	}
	if (m_hasSceneMats) {
		const float *v = &m_sceneViewMat._11;
		const float *p = &m_sceneProjMat._11;
		out.projScaleX = fabsf(m_sceneProjMat._11);
		out.projScaleY = fabsf(m_sceneProjMat._22);
		out.projA      = m_sceneProjMat._33;
		out.projB      = m_sceneProjMat._43;
		memcpy(out.viewMat, v, 64);
		memcpy(out.projMat, p, 64);
		out.camPos[0]  = -(v[0] * v[12] + v[1] * v[13] + v[2] * v[14]);
		out.camPos[1]  = -(v[4] * v[12] + v[5] * v[13] + v[6] * v[14]);
		out.camPos[2]  = -(v[8] * v[12] + v[9] * v[13] + v[10] * v[14]);
		for (int r = 0; r < 4; ++r)
			for (int c = 0; c < 4; ++c) {
				double s = 0.0;
				for (int k = 0; k < 4; ++k) s += (double)v[r * 4 + k] * (double)p[k * 4 + c];
				out.viewProj[r * 4 + c] = (float)s;
			}
		out.hasViewProj = true;

		// Build exact camera-relative inv(V_rot * P) in double precision (V_rot has zero translation!).
		// Eliminates 11-bit float32 catastrophic cancellation in ReconstructWorldPos at large GTA:SA world coordinates
		// (e.g. Las Colinas x=2473, Casino x=2000), which caused diagonal stripes on every sloped wall/stairs/ramp!
		double vRot[16] = {
			(double)v[0], (double)v[1], (double)v[2], 0.0,
			(double)v[4], (double)v[5], (double)v[6], 0.0,
			(double)v[8], (double)v[9], (double)v[10], 0.0,
			0.0,          0.0,          0.0,           1.0
		};
		double vpRel[16];
		for (int r = 0; r < 4; ++r)
			for (int c = 0; c < 4; ++c) {
				double s = 0.0;
				for (int k = 0; k < 4; ++k) s += vRot[r * 4 + k] * (double)p[k * 4 + c];
				vpRel[r * 4 + c] = s;
			}
		double inv[16];
		inv[0]  =  vpRel[5]*vpRel[10]*vpRel[15] - vpRel[5]*vpRel[11]*vpRel[14] - vpRel[9]*vpRel[6]*vpRel[15] + vpRel[9]*vpRel[7]*vpRel[14] + vpRel[13]*vpRel[6]*vpRel[11] - vpRel[13]*vpRel[7]*vpRel[10];
		inv[4]  = -vpRel[4]*vpRel[10]*vpRel[15] + vpRel[4]*vpRel[11]*vpRel[14] + vpRel[8]*vpRel[6]*vpRel[15] - vpRel[8]*vpRel[7]*vpRel[14] - vpRel[12]*vpRel[6]*vpRel[11] + vpRel[12]*vpRel[7]*vpRel[10];
		inv[8]  =  vpRel[4]*vpRel[9]*vpRel[15]  - vpRel[4]*vpRel[11]*vpRel[13] - vpRel[8]*vpRel[5]*vpRel[15] + vpRel[8]*vpRel[7]*vpRel[13] + vpRel[12]*vpRel[5]*vpRel[11] - vpRel[12]*vpRel[7]*vpRel[9];
		inv[12] = -vpRel[4]*vpRel[9]*vpRel[14]  + vpRel[4]*vpRel[10]*vpRel[13] + vpRel[8]*vpRel[5]*vpRel[14] - vpRel[8]*vpRel[6]*vpRel[13] - vpRel[12]*vpRel[5]*vpRel[10] + vpRel[12]*vpRel[6]*vpRel[9];
		inv[1]  = -vpRel[1]*vpRel[10]*vpRel[15] + vpRel[1]*vpRel[11]*vpRel[14] + vpRel[9]*vpRel[2]*vpRel[15] - vpRel[9]*vpRel[3]*vpRel[14] - vpRel[13]*vpRel[2]*vpRel[11] + vpRel[13]*vpRel[3]*vpRel[10];
		inv[5]  =  vpRel[0]*vpRel[10]*vpRel[15] - vpRel[0]*vpRel[11]*vpRel[14] - vpRel[8]*vpRel[2]*vpRel[15] + vpRel[8]*vpRel[3]*vpRel[14] + vpRel[12]*vpRel[2]*vpRel[11] - vpRel[12]*vpRel[3]*vpRel[10];
		inv[9]  = -vpRel[0]*vpRel[9]*vpRel[15]  + vpRel[0]*vpRel[11]*vpRel[13] + vpRel[8]*vpRel[1]*vpRel[15] - vpRel[8]*vpRel[3]*vpRel[13] - vpRel[12]*vpRel[1]*vpRel[11] + vpRel[12]*vpRel[3]*vpRel[9];
		inv[13] =  vpRel[0]*vpRel[9]*vpRel[14]  - vpRel[0]*vpRel[10]*vpRel[13] - vpRel[8]*vpRel[1]*vpRel[14] + vpRel[8]*vpRel[2]*vpRel[13] + vpRel[12]*vpRel[1]*vpRel[10] - vpRel[12]*vpRel[2]*vpRel[9];
		inv[2]  =  vpRel[1]*vpRel[6]*vpRel[15]  - vpRel[1]*vpRel[7]*vpRel[14]  - vpRel[5]*vpRel[2]*vpRel[15] + vpRel[5]*vpRel[3]*vpRel[14] + vpRel[13]*vpRel[2]*vpRel[7]  - vpRel[13]*vpRel[3]*vpRel[6];
		inv[6]  = -vpRel[0]*vpRel[6]*vpRel[15]  + vpRel[0]*vpRel[7]*vpRel[14]  + vpRel[4]*vpRel[2]*vpRel[15] - vpRel[4]*vpRel[3]*vpRel[14] - vpRel[12]*vpRel[2]*vpRel[7]  + vpRel[12]*vpRel[3]*vpRel[6];
		inv[10] =  vpRel[0]*vpRel[5]*vpRel[15]  - vpRel[0]*vpRel[7]*vpRel[13]  - vpRel[4]*vpRel[1]*vpRel[15] + vpRel[4]*vpRel[3]*vpRel[13] + vpRel[12]*vpRel[1]*vpRel[7]  - vpRel[12]*vpRel[3]*vpRel[5];
		inv[14] = -vpRel[0]*vpRel[5]*vpRel[14]  + vpRel[0]*vpRel[6]*vpRel[13]  + vpRel[4]*vpRel[1]*vpRel[14] - vpRel[4]*vpRel[2]*vpRel[13] - vpRel[12]*vpRel[1]*vpRel[6]  + vpRel[12]*vpRel[2]*vpRel[5];
		inv[3]  = -vpRel[1]*vpRel[6]*vpRel[11]  + vpRel[1]*vpRel[7]*vpRel[10]  + vpRel[5]*vpRel[2]*vpRel[11] - vpRel[5]*vpRel[3]*vpRel[10] - vpRel[9]*vpRel[2]*vpRel[7]   + vpRel[9]*vpRel[3]*vpRel[6];
		inv[7]  =  vpRel[0]*vpRel[6]*vpRel[11]  - vpRel[0]*vpRel[7]*vpRel[10]  - vpRel[4]*vpRel[2]*vpRel[11] + vpRel[4]*vpRel[3]*vpRel[10] + vpRel[8]*vpRel[2]*vpRel[7]   - vpRel[8]*vpRel[3]*vpRel[6];
		inv[11] = -vpRel[0]*vpRel[5]*vpRel[11]  + vpRel[0]*vpRel[7]*vpRel[9]   + vpRel[4]*vpRel[1]*vpRel[11] - vpRel[4]*vpRel[3]*vpRel[9]  - vpRel[8]*vpRel[1]*vpRel[7]   + vpRel[8]*vpRel[3]*vpRel[5];
		inv[15] =  vpRel[0]*vpRel[5]*vpRel[10]  - vpRel[0]*vpRel[6]*vpRel[9]   - vpRel[4]*vpRel[1]*vpRel[10] + vpRel[4]*vpRel[2]*vpRel[9]  + vpRel[8]*vpRel[1]*vpRel[6]   - vpRel[8]*vpRel[2]*vpRel[5];
		double det = vpRel[0]*inv[0] + vpRel[1]*inv[4] + vpRel[2]*inv[8] + vpRel[3]*inv[12];
		if (fabs(det) > 1e-12) {
			double invDet = 1.0 / det;
			for (int i = 0; i < 16; ++i) out.invViewProjRel[i] = (float)(inv[i] * invDet);
			out.hasInvViewProjRel = true;
		}
	}
	out.timeSec = (float)((double)GetTickCount64() * 0.001);

	if (!IsGtaSaUs10()) return;
	__try {
		const BYTE *cam = *(const BYTE *const *)0x00C1703C;
		if (!cam) return;
		if (!m_hasSceneMats) {
			float rvx = *(const float *)(cam + 0x70), rvy = *(const float *)(cam + 0x74);
			if (rvx > 0.1f && rvx < 50.0f && rvy > 0.1f && rvy < 50.0f) {
				out.projScaleX = rvx;
				out.projScaleY = rvy;
			}
		}
		float nearZ = *(const float *)(cam + 0x80), farZ = *(const float *)(cam + 0x84);
		if (nearZ > 0.05f && nearZ < 20.0f && farZ > nearZ + 10.0f && farZ < 20000.0f) {
			out.nearZ = nearZ;
			out.farZ = farZ;
		}
		int area = *(const int *)0x00B72914;
		// Classify SA-MP custom sky-interiors (Z > 600m) as indoor ONLY when on foot (never while flying Hydra/aircraft!)
		bool playerInVeh = (*(void *const *)0x00BA18FC != nullptr);
		out.inInterior = (area != 0) || (!playerInVeh && out.camPos[2] > 600.0f);
		// Exact GTA:SA CCullZones::CamNoRain() (0x0072DDB0: mov al, [0x00C87ABC]; shr al, 3; and al, 1)
		// Used strictly for rain/wetness culling — never for vehicle reflections or CSM shadows!
		out.sheltered  = out.inInterior || (((*(const uint8_t *)0x00C87ABC) >> 3) & 1u) != 0u;

		// Live GTA:SA clock, weather, rain, wetness, underwater & sun direction
		auto safeF01 = [](float v) -> float {
			return (v == v && v > -1e20f && v < 1e20f) ? (v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v)) : 0.0f;
		};
		const uint8_t hr  = *(const uint8_t *)0x00B70153;
		const uint8_t mn  = *(const uint8_t *)0x00B70152;
		out.clockHours    = (float)(hr % 24u) + (float)(mn % 60u) / 60.0f;
		const int oldW    = (int)(*(const int16_t *)0x00C81320);
		const int newW    = (int)(*(const int16_t *)0x00C8131C);
		out.customWeather = (oldW < 0 || oldW >= 23);
		out.oldWeather    = (oldW >= 0 && oldW < 23) ? oldW : 15; // Neutral overcast instead of bright blue ExtraSunnyLA
		out.newWeather    = (newW >= 0 && newW < 23) ? newW : out.oldWeather;
		out.weatherInterp = safeF01(*(const float *)0x00C8130C);
		// Live GTA:SA CTimeCycle::m_CurrentColours skyTop (0x00B7C4C4) & skyBot (0x00B7C4CA) for SA-MP custom weathers (>= 23)
		{
			const uint16_t *st = reinterpret_cast<const uint16_t *>(0x00B7C4C4u);
			const uint16_t *sb = reinterpret_cast<const uint16_t *>(0x00B7C4CAu);
			out.skyTop[0] = safeF01((float)st[0] / 255.0f);
			out.skyTop[1] = safeF01((float)st[1] / 255.0f);
			out.skyTop[2] = safeF01((float)st[2] / 255.0f);
			out.skyBot[0] = safeF01((float)sb[0] / 255.0f);
			out.skyBot[1] = safeF01((float)sb[1] / 255.0f);
			out.skyBot[2] = safeF01((float)sb[2] / 255.0f);
		}
		out.rain          = safeF01(*(const float *)0x00C81324);
		out.wetRoads      = safeF01(*(const float *)0x00C81308);
		out.wind          = safeF01(*(const float *)0x00C812F0); // CWeather::Wind
		out.heatHaze      = 0.0f; // 0x00C81314 is int16 CWeather::WeatherRegion, not a float
		out.underWater    = safeF01(*(const float *)0x00C8132C);
		out.waterLevel    = 0.0f;

		const int sunIdx = *(const int *)0x00B79FD0;
		if (sunIdx >= 0 && sunIdx < 16) {
			const float *sv = reinterpret_cast<const float *>(0x00B7CA50u + (uintptr_t)sunIdx * 12u);
			if (sv[0] == sv[0] && sv[1] == sv[1] && sv[2] == sv[2]) {
				float l2 = sv[0]*sv[0] + sv[1]*sv[1] + sv[2]*sv[2];
				if (l2 > 0.01f && l2 < 100.0f) {
					float inv = 1.0f / sqrtf(l2);
					out.sunDir[0] = sv[0] * inv;
					out.sunDir[1] = sv[1] * inv;
					out.sunDir[2] = sv[2] * inv;
				}
			}
		}

		// CTimeCycle::m_CurrentColours.m_fFogStart (0x00B7C4A0 + 0x54 = 0x00B7C4F4)
		const float fStart = *(const float *)0x00B7C4F4;
		if (fStart == fStart && fStart > 0.0f && fStart < 5000.0f) out.fogStart = fStart;

		// Live local player / vehicle position for centering the 360 HDR dynamic cubemap probe
		{
			const BYTE *localPed = *reinterpret_cast<const BYTE *const *>(0x00B6F5F0);
			if (localPed && reinterpret_cast<uintptr_t>(localPed) >= 0x00100000u && reinterpret_cast<uintptr_t>(localPed) < 0x7FFF0000u) {
				const BYTE *pMat = *reinterpret_cast<const BYTE *const *>(localPed + 0x14u);
				if (pMat && reinterpret_cast<uintptr_t>(pMat) >= 0x00100000u && reinterpret_cast<uintptr_t>(pMat) < 0x7FFF0000u) {
					const float *m = reinterpret_cast<const float *>(pMat);
					if (m[12] == m[12] && m[13] == m[13] && m[14] == m[14]) {
						out.playerPos[0] = m[12];
						out.playerPos[1] = m[13];
						out.playerPos[2] = m[14];
						out.hasPlayerPos = true;
					}
				}
			}
		}

		// Live Dynamic Lights:
		//   1) Weapon muzzle flashes (Fx_c::TriggerGunshot hook + CPedPool gunflash fallback)
		//   2) Live CVehicle pool (dual IES headlights, brake/tail lights, rotating red/blue police sirens)
		//   3) CPointLights (0x00C3F0E0, stride 0x30)
		//   4) CCoronas::aCoronas (0x00C3E058, 64 x 0x3C)
		int outCnt = 0;

		if (g_cfg.trilogyEnabled && g_cfg.vehicleLights) {
			// 1) Active weapon muzzle flash bursts (95ms hot orange-gold HDR flash on local & SA-MP remote shots!)
			CollectGtaGunshotLights(out.camPos, out.lights, outCnt, FrameCameraParams::kMaxLights);

			// 2) Live CVehicle pool (0xB74494, stride 0xA18, exact gtasa-pc-matching offsets!)
			const BYTE *vehPool = *reinterpret_cast<const BYTE *const *>(0x00B74494);
			const BYTE *const *miPtrs = reinterpret_cast<const BYTE *const *>(0x00A9B0C8);
			const bool forceOff = (*(const uint8_t *)0x00C1CC18) != 0u;
			const uint32_t gameMs = *(const uint32_t *)0x00B7CB84;
			if (vehPool && reinterpret_cast<uintptr_t>(vehPool) >= 0x00100000u) {
				const BYTE *objs = *reinterpret_cast<const BYTE *const *>(vehPool + 0x00u);
				const uint8_t *bmap = *reinterpret_cast<const uint8_t *const *>(vehPool + 0x04u);
				const int32_t sz = *reinterpret_cast<const int32_t *>(vehPool + 0x08u);
				if (objs && bmap && sz > 0 && sz <= 4096) {
					struct VehCand {
						float dist2;
						const BYTE *veh;
					};
					VehCand vcands[32];
					int vcnt = 0;
					for (int32_t i = 0; i < sz; ++i) {
						if ((bmap[i] & 0x80u) != 0u) continue;
						const BYTE *v = objs + (size_t)i * 0xA18u;
						const uint8_t status = (v[0x36u] >> 3u) & 0x1Fu;
						if (status == 5u) continue; // STATUS_WRECKED
						const BYTE *matPtr = *reinterpret_cast<const BYTE *const *>(v + 0x14u);
						if (!matPtr || reinterpret_cast<uintptr_t>(matPtr) < 0x00100000u) continue;
						const float *m = reinterpret_cast<const float *>(matPtr);
						const float dx = m[12] - out.camPos[0];
						const float dy = m[13] - out.camPos[1];
						const float dz = m[14] - out.camPos[2];
						const float d2 = dx * dx + dy * dy + dz * dz;
						if (!(d2 >= 0.0f && d2 < 95.0f * 95.0f)) continue;
						const uint8_t vf0 = v[0x428u];
						const uint8_t vf5 = v[0x42Du];
						const uint8_t ovr = (v[0x4A8u] >> 3u) & 3u;
						const bool lightsOn = !forceOff && ovr != 1u && (((vf0 & 0x40u) != 0u) || ovr == 2u);
						const bool sirenOn = (vf5 & 0x80u) != 0u;
						const float brake = *reinterpret_cast<const float *>(v + 0x4A0u);
						const bool driverPresent = (*reinterpret_cast<const uintptr_t *>(v + 0x460u)) != 0u;
						const bool braking = driverPresent && (brake > 0.05f) && ((vf0 & 0x20u) == 0u);
						if (!lightsOn && !sirenOn && !braking) continue;
						if (vcnt < 32) {
							vcands[vcnt++] = { d2, v };
						} else {
							int worst = 0;
							for (int k = 1; k < 32; ++k) if (vcands[k].dist2 > vcands[worst].dist2) worst = k;
							if (d2 < vcands[worst].dist2) vcands[worst] = { d2, v };
						}
					}
					// Sort nearest vehicles first (up to 10 vehicles -> headlights, brake lights, sirens!)
					const int takeV = (vcnt < 10) ? vcnt : 10;
					for (int k = 0; k < takeV && outCnt < FrameCameraParams::kMaxLights - 8; ++k) {
						int best = k;
						for (int j = k + 1; j < vcnt; ++j) if (vcands[j].dist2 < vcands[best].dist2) best = j;
						if (best != k) std::swap(vcands[k], vcands[best]);

						const BYTE *v = vcands[k].veh;
						const float *m = *reinterpret_cast<const float *const *>(v + 0x14u);
						const int16_t modelId = *reinterpret_cast<const int16_t *>(v + 0x22u);
						const uint8_t vf0 = v[0x428u];
						const uint8_t vf5 = v[0x42Du];
						const uint8_t ovr = (v[0x4A8u] >> 3u) & 3u;
						const bool lightsOn = !forceOff && ovr != 1u && (((vf0 & 0x40u) != 0u) || ovr == 2u);
						const bool sirenOn = (vf5 & 0x80u) != 0u;
						const float brake = *reinterpret_cast<const float *>(v + 0x4A0u);
						const bool driverPresent = (*reinterpret_cast<const uintptr_t *>(v + 0x460u)) != 0u;
						const bool braking = driverPresent && (brake > 0.05f) && ((vf0 & 0x20u) == 0u);
						const int32_t vType = *reinterpret_cast<const int32_t *>(v + 0x594u);
						const bool isBike = (vType == 9 || vType == 10);

						// Fetch exact headlight & taillight dummy positions from CVehicleModelInfo::m_pStructure (+0x5C)
						float hlLocal[3] = { isBike ? 0.0f : 0.72f, 2.05f, 0.05f };
						float tlLocal[3] = { isBike ? 0.0f : 0.72f, -2.05f, 0.12f };
						if (modelId >= 400 && modelId < 20000) {
							const BYTE *vmi = miPtrs[modelId];
							if (vmi && reinterpret_cast<uintptr_t>(vmi) >= 0x00100000u) {
								const float *vs = *reinterpret_cast<const float *const *>(vmi + 0x5Cu);
								if (vs && reinterpret_cast<uintptr_t>(vs) >= 0x00100000u) {
									if (fabsf(vs[1]) > 0.2f && fabsf(vs[1]) < 15.0f) {
										hlLocal[0] = fabsf(vs[0]); hlLocal[1] = vs[1]; hlLocal[2] = vs[2];
									}
									if (fabsf(vs[4]) > 0.2f && fabsf(vs[4]) < 15.0f) {
										tlLocal[0] = fabsf(vs[3]); tlLocal[1] = vs[4]; tlLocal[2] = vs[5];
									}
								}
							}
						}
						auto xform = [m](float lx, float ly, float lz, float outP[3]) {
							outP[0] = m[0] * lx + m[4] * ly + m[8]  * lz + m[12];
							outP[1] = m[1] * lx + m[5] * ly + m[9]  * lz + m[13];
							outP[2] = m[2] * lx + m[6] * ly + m[10] * lz + m[14];
						};

						// Check HF_HALOGEN_LIGHTS (0x400000) in tHandlingData (+0x384 -> +0xCC handlingFlags)
						bool halogen = false;
						const BYTE *hand = *reinterpret_cast<const BYTE *const *>(v + 0x384u);
						if (hand && reinterpret_cast<uintptr_t>(hand) >= 0x00100000u) {
							const uint32_t hFlags = *reinterpret_cast<const uint32_t *>(hand + 0xCCu);
							halogen = (hFlags & 0x00400000u) != 0u;
						}

						// Headlights: calibrated NVE/ECE low-beam dual spotlights (crisp road pool, zero blinding whiteout!)
						if (lightsOn && outCnt + 2 <= FrameCameraParams::kMaxLights) {
							float fx = m[4] - m[8]  * 0.17f;
							float fy = m[5] - m[9]  * 0.17f;
							float fz = m[6] - m[10] * 0.17f;
							float fl = sqrtf(fx * fx + fy * fy + fz * fz);
							if (fl > 1e-4f) { fx /= fl; fy /= fl; fz /= fl; }
							const int sides = (isBike || hlLocal[0] < 0.15f) ? 1 : 2;
							for (int s = 0; s < sides && outCnt < FrameCameraParams::kMaxLights; ++s) {
								const float sx = (sides == 1) ? 0.0f : (s == 0 ? hlLocal[0] : -hlLocal[0]);
								GtaPointLight &dst = out.lights[outCnt++];
								xform(sx, hlLocal[1] + 0.12f, hlLocal[2], dst.pos);
								dst.dir[0] = fx; dst.dir[1] = fy; dst.dir[2] = fz;
								dst.radius = 26.0f;
								dst.type   = 1.0f; // IES directional spotlight!
								if (halogen) {
									dst.color[0] = 0.84f; dst.color[1] = 0.93f; dst.color[2] = 1.00f;
								} else {
									dst.color[0] = 1.00f; dst.color[1] = 0.86f; dst.color[2] = 0.64f;
								}
								dst.intensity = (sides == 1) ? 0.95f : 0.68f;
							}
						}

						// Brake & tail lights: directional crimson glow behind rear bumper reflecting on wet asphalt!
						if ((braking || lightsOn) && outCnt < FrameCameraParams::kMaxLights) {
							GtaPointLight &dst = out.lights[outCnt++];
							xform(0.0f, tlLocal[1] - 0.18f, tlLocal[2], dst.pos);
							dst.dir[0] = -m[4]; dst.dir[1] = -m[5]; dst.dir[2] = -m[6];
							dst.radius = braking ? 8.5f : 5.0f;
							dst.type   = 2.0f; // directional rear pool light (no duplicate orb)
							dst.color[0] = 1.00f; dst.color[1] = 0.04f; dst.color[2] = 0.02f;
							dst.intensity = braking ? 0.95f : 0.42f;
						}

						// Rotating emergency sirens (crisp GTA V double-flash red/blue strobes!)
						if (sirenOn && outCnt < FrameCameraParams::kMaxLights) {
							const bool bluePhase = ((gameMs & 511u) >= 256u);
							const float pulse = ((gameMs & 127u) < 48u) ? 1.0f : 0.25f;
							GtaPointLight &dst = out.lights[outCnt++];
							xform(bluePhase ? -0.35f : 0.35f, 0.10f, 1.15f, dst.pos);
							dst.dir[0] = 0.0f; dst.dir[1] = 0.0f; dst.dir[2] = -0.35f;
							dst.radius = 18.0f;
							dst.type   = 0.0f; // omni siren strobe
							if (bluePhase) {
								dst.color[0] = 0.06f; dst.color[1] = 0.28f; dst.color[2] = 1.00f;
							} else {
								dst.color[0] = 1.00f; dst.color[1] = 0.06f; dst.color[2] = 0.04f;
							}
							dst.intensity = 1.25f * pulse;
						}
					}
				}
			}
		}

		// 3) Live CPointLights (0x00C3F0E0, stride 0x30) + 4) CCoronas::aCoronas (0x00C3E058, 64 x 0x3C)
		const int totalLights = *(const int *)0x00C3F0D0;
		if (totalLights > 0 && totalLights <= 64) {
			struct RawPointLight {
				float px, py, pz;        // +0x00
				float dx, dy, dz;        // +0x0C
				float radius;            // +0x18
				float r, g, b;           // +0x1C
				uint32_t entityAffected; // +0x28 (CEntity*)
				uint8_t type;            // +0x2C (0=point, 1=directional spot, 2=dark, 3=fog)
				uint8_t fogType;         // +0x2D
				uint8_t genShadows;      // +0x2E
				uint8_t pad;             // +0x2F
			};
			static_assert(sizeof(RawPointLight) == 0x30, "GTA:SA CPointLight must be 48 bytes");
			const auto *arr = reinterpret_cast<const RawPointLight *>(0x00C3F0E0);
			const int lim = (totalLights < 32) ? totalLights : 32;
			for (int i = 0; i < lim && outCnt < FrameCameraParams::kMaxLights; ++i) {
				const RawPointLight &pl = arr[i];
				if (pl.type >= 2u || !(pl.radius >= 0.5f && pl.radius <= 200.0f)) continue;
				if (!(pl.px == pl.px && pl.py == pl.py && pl.pz == pl.pz)) continue;
				if (!(pl.r == pl.r && pl.g == pl.g && pl.b == pl.b)) continue;
				const float cMax = (pl.r > pl.g ? (pl.r > pl.b ? pl.r : pl.b) : (pl.g > pl.b ? pl.g : pl.b));
				if (cMax < 0.04f || cMax > 20.0f) continue;
				const float dx = pl.px - out.camPos[0];
				const float dy = pl.py - out.camPos[1];
				const float dz = pl.pz - out.camPos[2];
				if (dx*dx + dy*dy + dz*dz > 145.0f * 145.0f) continue;
				// Deduplicate against already-emitted CVehicle headlights/sirens (prevents 3x stacked headlight blowouts!)
				bool dupVeh = false;
				for (int j = 0; j < outCnt; ++j) {
					const float ex = pl.px - out.lights[j].pos[0];
					const float ey = pl.py - out.lights[j].pos[1];
					const float ez = pl.pz - out.lights[j].pos[2];
					if (ex * ex + ey * ey + ez * ez < 6.76f) { dupVeh = true; break; }
				}
				if (dupVeh) continue;
				GtaPointLight &dst = out.lights[outCnt++];
				dst.pos[0] = pl.px; dst.pos[1] = pl.py; dst.pos[2] = pl.pz;
				dst.radius = pl.radius;
				dst.dir[0] = pl.dx; dst.dir[1] = pl.dy; dst.dir[2] = pl.dz;
				dst.type   = (pl.type == 1u) ? 1.0f : 0.0f;
				if (pl.type == 1u) {
					dst.color[0] = pl.r * 1.00f;
					dst.color[1] = pl.g * 0.90f;
					dst.color[2] = pl.b * 0.72f;
					dst.intensity = 0.72f;
				} else {
					dst.color[0] = pl.r;
					dst.color[1] = pl.g;
					dst.color[2] = pl.b;
					dst.intensity = 0.68f;
				}
			}
		}

		// Harvest active CCoronas::aCoronas (streetlamps, traffic lights, car headlights/taillights, neon!)
		// Gives authentic Trilogy PBR light pools & wet-asphalt reflections under every streetlamp & vehicle!
		if (outCnt < FrameCameraParams::kMaxLights) {
			struct RawCorona {
				float    x, y, z;               // +0x00
				uint32_t id;                    // +0x0C (0=empty, 1=sun core, 2=sun corona)
				uint32_t pTex;                  // +0x10
				float    size;                  // +0x14
				float    normalAngle;           // +0x18
				float    range;                 // +0x1C
				float    pullTowardsCam;        // +0x20
				float    heightAboveGround;     // +0x24
				float    fadeSpeed;             // +0x28
				uint8_t  r, g, b;               // +0x2C..0x2E
				uint8_t  intensity;             // +0x2F
				uint8_t  fadedIntensity;        // +0x30
				uint8_t  registeredThisFrame;   // +0x31
				uint8_t  flareType;             // +0x32 (0=none, 1=sun, 2=headlights)
				uint8_t  reflType;              // +0x33
				uint8_t  flags0;                // +0x34 (LOSCheck:1, OffScreen:1)
				uint8_t  justCreated;           // +0x35
				uint8_t  flags1;                // +0x36 (NeonFade:1, OnlyFromBelow:1, ValidHeight:1, WhiteCore:1, Attached:1)
				uint8_t  pad37;                 // +0x37
				uint32_t pEntityAttached;       // +0x38 (CEntity*)
			};
			static_assert(sizeof(RawCorona) == 0x3C, "GTA:SA CRegisteredCorona must be 60 bytes");

			struct CandLight {
				float dist2;
				GtaPointLight light;
			};
			CandLight cands[64];
			int candCnt = 0;

			const auto *coronas = reinterpret_cast<const RawCorona *>(0x00C3E058);
			for (int i = 0; i < 64; ++i) {
				const RawCorona &co = coronas[i];
				if (co.id <= 2u || co.flareType == 1u) continue; // skip empty slots & sun
				if (g_cfg.vehicleLights && co.flareType == 2u) continue; // skip duplicate headlight flare coronas!
				const uint8_t effInt = co.fadedIntensity ? co.fadedIntensity : co.intensity;
				if (effInt < 18u || !(co.size >= 0.08f && co.size <= 30.0f)) continue;
				const int cSum = (int)co.r + (int)co.g + (int)co.b;
				if (cSum < 36) continue;

				float wx = co.x, wy = co.y, wz = co.z;
				const bool attached = (co.pEntityAttached >= 0x00100000u && co.pEntityAttached < 0x7FFF0000u);
				if (attached) {
					const uintptr_t matPtr = *reinterpret_cast<const uintptr_t *>(co.pEntityAttached + 0x14u);
					if (matPtr < 0x00100000u || matPtr >= 0x7FFF0000u) continue;
					const float *m = reinterpret_cast<const float *>(matPtr);
					// CMatrix layout: right(0..2), up(4..6), at(8..10), pos(12..14)
					wx = m[0] * co.x + m[4] * co.y + m[8]  * co.z + m[12];
					wy = m[1] * co.x + m[5] * co.y + m[9]  * co.z + m[13];
					wz = m[2] * co.x + m[6] * co.y + m[10] * co.z + m[14];
				}
				if (!(wx == wx && wy == wy && wz == wz)) continue;

				const float dx = wx - out.camPos[0];
				const float dy = wy - out.camPos[1];
				const float dz = wz - out.camPos[2];
				const float d2 = dx * dx + dy * dy + dz * dz;
				if (d2 > 115.0f * 115.0f) continue;

				// Deduplicate against existing CVehicle / CPointLights (within 2.4m)
				bool dup = false;
				for (int j = 0; j < outCnt; ++j) {
					const float ex = wx - out.lights[j].pos[0];
					const float ey = wy - out.lights[j].pos[1];
					const float ez = wz - out.lights[j].pos[2];
					if (ex * ex + ey * ey + ez * ez < 5.76f) { dup = true; break; }
				}
				if (dup) continue;

				// Deduplicate closely spaced twin coronas (e.g. dual streetlamp bulbs within 1.2m)
				for (int j = 0; j < candCnt; ++j) {
					const float ex = wx - cands[j].light.pos[0];
					const float ey = wy - cands[j].light.pos[1];
					const float ez = wz - cands[j].light.pos[2];
					if (ex * ex + ey * ey + ez * ez < 1.44f) { dup = true; break; }
				}
				if (dup) continue;

				CandLight &cl = cands[candCnt++];
				cl.dist2 = d2;
				cl.light.pos[0] = wx;
				cl.light.pos[1] = wy;
				cl.light.pos[2] = wz;
				// World streetlamps cast refined pools (10-17.5m); attached vehicle coronas stay tight (4.5-8.5m)
				float rad = attached ? (co.size * 5.0f + 4.5f) : (co.size * 9.5f + 8.5f);
				if (rad < (attached ? 4.5f : 7.0f)) rad = attached ? 4.5f : 7.0f;
				if (rad > (attached ? 8.5f : 17.5f)) rad = attached ? 8.5f : 17.5f;
				cl.light.radius = rad;
				cl.light.dir[0] = 0.0f;
				cl.light.dir[1] = 0.0f;
				cl.light.dir[2] = (!attached && co.size >= 0.45f) ? -1.0f : 0.0f;
				cl.light.type   = 2.0f; // CCorona light pool (no redundant analytical orb)
				cl.light.color[0] = (float)co.r * (1.0f / 255.0f);
				cl.light.color[1] = (float)co.g * (1.0f / 255.0f);
				cl.light.color[2] = (float)co.b * (1.0f / 255.0f);
				const float normInt = (float)effInt * (1.0f / 255.0f);
				cl.light.intensity = normInt * (attached ? 0.45f : 0.85f);
			}

			// Pick closest active coronas first (partial selection sort — max 32 slots, ~0.002 ms CPU!)
			const int need = FrameCameraParams::kMaxLights - outCnt;
			const int take = (candCnt < need) ? candCnt : need;
			for (int k = 0; k < take; ++k) {
				int best = k;
				for (int j = k + 1; j < candCnt; ++j) {
					if (cands[j].dist2 < cands[best].dist2) best = j;
				}
				if (best != k) std::swap(cands[k], cands[best]);
				out.lights[outCnt++] = cands[k].light;
			}
		}
		out.numLights = outCnt;
	} __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static uint32_t CountGtaPoolActive(uintptr_t poolPtrAddr)
{
	const BYTE *pool = *reinterpret_cast<const BYTE *const *>(poolPtrAddr);
	if (!pool) return 0;
	const uint8_t *bmap = *reinterpret_cast<const uint8_t *const *>(pool + 4);
	const int32_t sz = *reinterpret_cast<const int32_t *>(pool + 8);
	if (!bmap || sz <= 0 || sz > 200000) return 0;
	uint32_t cnt = 0;
	for (int32_t i = 0; i < sz; ++i)
		cnt += ((bmap[i] & 0x80u) == 0u) ? 1u : 0u;
	return cnt;
}

static void SampleGtaScenePools(FrameProfSample &ps)
{
	__try {
		const int32_t ve = *reinterpret_cast<const int32_t *>(0x00B76844);
		const int32_t vl = *reinterpret_cast<const int32_t *>(0x00B76840);
		const int32_t ie = *reinterpret_cast<const int32_t *>(0x00B76838);
		ps.sceneVisEnt = (ve > 0) ? (uint32_t)ve : 0u;
		ps.sceneVisLod = (vl > 0) ? (uint32_t)vl : 0u;
		ps.sceneInvis  = (ie > 0) ? (uint32_t)ie : 0u;
		ps.scenePeds   = CountGtaPoolActive(0x00B74490);
		ps.sceneVehs   = CountGtaPoolActive(0x00B74494);
		ps.sceneObjs   = CountGtaPoolActive(0x00B7449C);
	} __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void D3D11Device9::OnBefore2dStuff()
{
	ApiLockGuard apiLock(this);
	FlushUpBatch();
	if (m_frontEndFrame || m_captured3dThisFrame) return;
	m_captured3dThisFrame = true;
	HiZSetPaused(true);
	if (ProfIsActive()) {
		m_profBefore2dQpc = ProfQpcNow();
		ProfStackSetPhase(kProfPhaseUi2D);
		if (IsGtaSaUs10())
			SampleGtaScenePools(ProfSlot(m_writeSlot));
	}
	if (!m_hasSceneDrawMats && !m_hasSceneMats && IsRigidSceneView(m_transforms[0]) && IsSceneProjection(m_transforms[1])) {
		m_sceneViewMat = m_transforms[0];
		m_sceneProjMat = m_transforms[1];
		m_hasSceneViewThisFrame = true;
		m_hasSceneProjThisFrame = true;
		m_hasSceneMats = true;
	}
	ReadGtaCameraParams(m_curCamParams);
	m_hasCameraParamsThisFrame = true;

	const bool wantHiz     = g_cfg.hizCull;
	const bool wantTrilogy = g_cfg.trilogyEnabled;
	const bool wantMsaa    = (m_activeMsaaSamples > 1u);
	if (wantHiz || wantTrilogy || wantMsaa) {
		PaySnapshot3D ps = { m_writeSlot, 0, (uint8_t)(wantHiz ? 1 : 0), 0, 0 };
		m_cmdBuf[m_writeSlot].Emit(CmdOp::Snapshot3D, ps);
		m_hasDepthThisFrame = wantHiz;
	}
}

HRESULT STDMETHODCALLTYPE D3D11Device9::Present(CONST RECT *pSrc, CONST RECT *pDst, HWND hWnd, CONST RGNDATA *pDirty)
{
	if (g_detourPresent && !m_inPresent && !IsObsGameCaptureAttached()) {
		m_inPresent = true;
		HRESULT hr = g_detourPresent(this, pSrc, pDst, hWnd, pDirty);
		m_inPresent = false;
		return hr;
	}
	return FinishPresent();
}

HRESULT D3D11Device9::FinishPresent()
{
	ApiLockGuard apiLock(this);
	const bool prof = ProfIsActive();
	const int64_t tPresStart = prof ? ProfQpcNow() : 0;
	if (prof) ProfStackFrameEnd();
	FlushUpBatch();
	FlushDeferredTexUploads();

	DWORD nowTick = GetTickCount();
	if (m_startupFrames < 30 || (nowTick - m_lastWinSyncTick) >= 250) {
		m_lastWinSyncTick = nowTick;
		if (m_startupFrames >= 10)
			TrilogyPipeline::SyncTimeCycleOverride(g_cfg.trilogyEnabled && g_cfg.classicLighting);
		const bool wasMinimized = m_isMinimized;
		m_isMinimized = (IsIconic(m_gameHwnd) != FALSE);
		m_isForeground = (GetForegroundWindow() == m_gameHwnd);
		if (wasMinimized && !m_isMinimized) {
			m_deactivating = false;
			m_pendingActivateRefresh = true;
			m_presenter.NotifyWindowRestored();
		}
		if (!m_isMinimized) {
			if (m_borderless && !m_closing) {
				LONG st = GetWindowLongA(m_gameHwnd, GWL_STYLE);
				RECT wr = {}, monRc = {};
				UINT hz = m_refreshHz;
				QueryMonitorRect(m_gameHwnd, monRc, hz);
				if (GetWindowRect(m_gameHwnd, &wr) &&
				    ((st & (WS_CAPTION | WS_THICKFRAME | WS_BORDER | WS_DLGFRAME)) != 0 ||
				     wr.left != monRc.left || wr.top != monRc.top ||
				     (wr.right - wr.left) != (monRc.right - monRc.left) ||
				     (wr.bottom - wr.top) != (monRc.bottom - monRc.top))) {
					m_presenter.DrainAsync();
					ApplyBorderless(false);
				}
			}
			RECT rc = {};
			if (GetRealClientRect(m_gameHwnd, &rc)) {
				m_cachedClientW = (UINT)(rc.right - rc.left);
				m_cachedClientH = (UINT)(rc.bottom - rc.top);
			}
		}
		RecoverTaskbarPresence(!wasMinimized && m_isMinimized);
	}
	if (m_deactivating && !m_isMinimized && m_isForeground) m_deactivating = false;
	if (m_pendingActivateRefresh) {
		m_pendingActivateRefresh = false;
		m_presenter.NotifyWindowRestored();
		if (m_borderless) {
			m_presenter.DrainAsync();
			if (IsIconic(m_gameHwnd)) {
				m_inOwnResize = true;
				ShowWindow(m_gameHwnd, SW_RESTORE);
				m_inOwnResize = false;
			}
			if (!IsIconic(m_gameHwnd)) {
				ApplyBorderless(false);
				InvalidateRect(m_gameHwnd, nullptr, FALSE);
			}
		}
	}
	if (m_startupFrames < 30) {
		++m_startupFrames;
		if (m_borderless && (m_startupFrames == 1 || m_startupFrames == 10 || m_startupFrames == 25)) {
			m_presenter.DrainAsync();
			ApplyBorderless(m_startupFrames == 1);
		}
		if (!m_everActivated && m_isForeground) m_everActivated = true;
	}

	if (!m_isMinimized && !m_borderless && m_hasWantWinRect && (m_cachedClientW < 200 || m_cachedClientH < 120)) {
		int wantW = m_wantWinRect.right - m_wantWinRect.left;
		int wantH = m_wantWinRect.bottom - m_wantWinRect.top;
		Log("Window: recovered collapsed client %ux%u -> %dx%d", m_cachedClientW, m_cachedClientH, wantW, wantH);
		m_presenter.DrainAsync();
		m_inOwnResize = true;
		SetWindowPos(m_gameHwnd, HWND_NOTOPMOST, m_wantWinRect.left, m_wantWinRect.top,
		             wantW, wantH, SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_NOACTIVATE);
		m_inOwnResize = false;
		RECT rc = {};
		if (GetRealClientRect(m_gameHwnd, &rc)) {
			m_cachedClientW = (UINT)(rc.right - rc.left);
			m_cachedClientH = (UINT)(rc.bottom - rc.top);
		}
	}

	const bool outputSizeChanged = !m_isMinimized && m_cachedClientW > 0 && m_cachedClientH > 0 &&
	    (m_cachedClientW != m_presenter.SwapWidth() || m_cachedClientH != m_presenter.SwapHeight());
	if (outputSizeChanged) {
		m_presenter.ResizeSwapChain(m_cachedClientW, m_cachedClientH);
	}

	// Detect live native-resolution / graphics toggle changes (defer target rebuild until AFTER current frame presents!)
	bool pendingScaleResize = false;
	UINT pendingScaleW = m_pp.BackBufferWidth, pendingScaleH = m_pp.BackBufferHeight;
	LONG cfgSeq = InterlockedCompareExchange(&g_cfgSeq, 0, 0);
	const UINT reqMsaaNow = ResolveDesiredMsaaSamples(m_pp);
	const int wantMsaaCfg = (reqMsaaNow >= 2u) ? (int)reqMsaaNow : 0;
	const bool needMsaaMatRebuild = (wantMsaaCfg >= 2) && (g_cfg.trilogyEnabled != (m_msaaMatMaskTex[0] != nullptr));
	if (cfgSeq != m_cfgSeq || wantMsaaCfg != m_appliedMsaaCfg || needMsaaMatRebuild || (outputSizeChanged && m_borderless && g_cfg.nativeResolution)) {
		if (cfgSeq != m_cfgSeq)
			TrilogyPipeline::SyncTimeCycleOverride(g_cfg.trilogyEnabled && g_cfg.classicLighting);
		m_cfgSeq = cfgSeq;
		UINT wantW = m_logicalBaseW ? m_logicalBaseW : m_pp.BackBufferWidth;
		UINT wantH = m_logicalBaseH ? m_logicalBaseH : m_pp.BackBufferHeight;
		UseNativeOutputSize(m_borderless, m_presenter.SwapWidth(), m_presenter.SwapHeight(), wantW, wantH);
		if (((wantW != m_pp.BackBufferWidth || wantH != m_pp.BackBufferHeight) || wantMsaaCfg != m_appliedMsaaCfg || needMsaaMatRebuild) &&
		    wantW >= 320 && wantH >= 240) {
			pendingScaleResize = true;
			pendingScaleW = wantW;
			pendingScaleH = wantH;
		}
	}

	const int slot = m_writeSlot;
	if (!m_hasCameraParamsThisFrame)
		m_curCamParams = {};

	// Submit current slot's command buffer + post-processing to D3D11 Render Thread!
	if (!m_inputSampledThisFrame) {
		MarkInputSampled();
		if (prof) ProfStackFrameEnd();
	}
	if (!m_renderStartedThisFrame) {
		m_renderStartedThisFrame = true;
		m_presenter.Reflex().MarkFrame(m_curFrameId, RM_SIMULATION_END);
	}
	m_frontSlot = slot;
	m_hasPresented = true;
	if (prof) {
		auto &ps = ProfSlot(slot);
		ps.betweenPresentsMs = m_profLastPresentExitQpc > 0 && tPresStart >= m_profLastPresentExitQpc
			? ProfTicksToMs(tPresStart - m_profLastPresentExitQpc) : -1.0f;
		if (m_profFrameStartQpc > 0 && tPresStart > m_profFrameStartQpc) {
			ps.gameMs = ProfTicksToMs(tPresStart - m_profFrameStartQpc);
			if (m_profBefore2dQpc > m_profFrameStartQpc && tPresStart >= m_profBefore2dQpc) {
				ps.world3dMs = ProfTicksToMs(m_profBefore2dQpc - m_profFrameStartQpc);
				ps.ui2dMs    = ProfTicksToMs(tPresStart - m_profBefore2dQpc);
			} else {
				ps.world3dMs = ps.gameMs;
				ps.ui2dMs    = 0.0f;
			}
		}
		ps.waitSlotMs = m_profLastWaitSlotMs;
		ps.presentMiscMs = ProfTicksToMs(ProfQpcNow() - tPresStart);
	}
	const int64_t tSubStart = prof ? ProfQpcNow() : 0;
	{
		// Pin currently bound native textures BEFORE handing m_cmdBuf[slot] to the async Render Thread!
		// Otherwise the Render Thread can finish replaying slot and call m_cmdBuf[slot].ReleaseRetained(),
		// freeing a bound texture whose app refcount already hit 0, before we flip to nextSlot and retain it.
		// ~BoundTexPin() calls RetainBoundTextures(m_cmdBuf[m_writeSlot]) before releasing the pin refs.
		BoundTexPin boundPin(this);
		// Single-device D3D11 context is strictly GPU FIFO-ordered -> needGpuSlotFence=false avoids redundant CPU GPU-wait.
		// When OBS graphics-hook32.dll is attached, present synchronously on the main window thread so OBS's
		// DXGI Present/ResizeBuffers hooks never race or deadlock across threads during window/mode switches.
		const bool useAsyncPresent = g_cfg.asyncPresent && !IsObsGameCaptureAttached();
		m_presenter.SubmitFrame(slot, m_curFrameId, useAsyncPresent,
		                        m_isMinimized || (m_deactivating && !m_startupBorderlessInvert), m_curInputQpc,
		                        m_hasDepthThisFrame, &m_curCamParams, m_frontEndFrame,
		                        ExecuteFrameCallback, this, false, m_curTargetFps, m_curTargetPresentQpc);
		const float subMs = prof ? ProfTicksToMs(ProfQpcNow() - tSubStart) : 0.0f;
		if (prof && !useAsyncPresent)
			ProfSlot(slot).submitMs = subMs;

		// Apply deferred force_windowed / live renderScale / native windowed resize AFTER presenting current frame (0 black-frame flash!)
		bool rebuiltTargets = false;
		if (m_pendingForceWindowed) {
			m_pendingForceWindowed = false;
			m_borderless = false;
			m_pp.Windowed = TRUE;
			ApplyWindowed(m_fullscreenW, m_fullscreenH, true);
			UINT cw = m_cachedClientW, ch = m_cachedClientH;
			if (cw >= 320 && ch >= 240) {
				m_logicalBaseW = cw; m_logicalBaseH = ch;
				UINT gw = cw, gh = ch; ComputeScaledGameSize(cw, ch, gw, gh);
				m_presenter.DrainAsync();
				m_presenter.ResizeSwapChain(cw, ch);
				if (gw != m_pp.BackBufferWidth || gh != m_pp.BackBufferHeight) {
					m_pp.BackBufferWidth = gw; m_pp.BackBufferHeight = gh;
					if (CreateGameTargets(gw, gh)) rebuiltTargets = true;
				}
				SyncGtaRenderResolution(gw, gh, true);
			}
		} else if (pendingScaleResize) {
			m_presenter.DrainAsync();
			m_pp.BackBufferWidth = pendingScaleW; m_pp.BackBufferHeight = pendingScaleH;
			if (CreateGameTargets(pendingScaleW, pendingScaleH)) {
				SyncGtaRenderResolution(pendingScaleW, pendingScaleH, !m_borderless);
				rebuiltTargets = true;
			}
		} else if (!m_borderless && !m_isMinimized && !m_inSizeMove && m_pendingWinResizeTick != 0 &&
		           (nowTick - m_pendingWinResizeTick) >= 120) {
			m_pendingWinResizeTick = 0;
			UINT cw = m_cachedClientW, ch = m_cachedClientH;
			if (cw >= 200 && ch >= 120 && (cw != m_logicalBaseW || ch != m_logicalBaseH)) {
				m_logicalBaseW = cw; m_logicalBaseH = ch;
				UINT gw = cw, gh = ch; ComputeScaledGameSize(cw, ch, gw, gh);
				m_presenter.DrainAsync();
				m_pp.BackBufferWidth = gw; m_pp.BackBufferHeight = gh;
				m_presenter.ResizeSwapChain(cw, ch);
				if (CreateGameTargets(gw, gh)) {
					SyncGtaRenderResolution(gw, gh, true);
					rebuiltTargets = true;
				}
			}
		}

		if (rebuiltTargets) {
			m_cmdBuf[0].Reset(++m_frameSeq);
			m_cmdBuf[1].Reset(++m_frameSeq);
			m_writeSlot = 0;
			m_frontSlot = 0;
			if (m_rt0IsBackBuffer) {
				m_curVp = { 0, 0, m_pp.BackBufferWidth, m_pp.BackBufferHeight, 0.0f, 1.0f };
				m_curScissor = { 0, 0, (LONG)m_pp.BackBufferWidth, (LONG)m_pp.BackBufferHeight };
				m_dirtyVp = true;
				m_dirtyScissor = true;
				m_dirtyAny |= kDirtyVp | kDirtyScissor;
			}
		} else {
			// Flip to next ping-pong slot and ensure CPU replay of nextSlot finished before resetting its cmd buffer
			const int nextSlot = slot ^ 1;
			const int64_t tWait0 = prof ? ProfQpcNow() : 0;
			m_presenter.WaitForSlotCpu(nextSlot);
			m_profLastWaitSlotMs = prof ? ((useAsyncPresent ? subMs : 0.0f) + ProfTicksToMs(ProfQpcNow() - tWait0)) : 0.0f;
			if (prof) ProfResetSlotMain(nextSlot);
			m_writeSlot = nextSlot;
			m_cmdBuf[nextSlot].Reset(++m_frameSeq);

			if (m_mainBBSurf) m_mainBBSurf->UpdateMainTargets(m_colorTex[nextSlot], m_colorRtv[nextSlot], nullptr, m_colorSrv[nextSlot], m_pp.BackBufferWidth, m_pp.BackBufferHeight);
			if (m_mainDSSurf) m_mainDSSurf->UpdateMainTargets(m_depthTex[nextSlot], nullptr, m_depthDsv[nextSlot], nullptr, m_pp.BackBufferWidth, m_pp.BackBufferHeight);
			m_dirtyTargets = true;
			m_dirtyVp = true;
			m_dirtyScissor = true;
			m_dirtyAny |= kDirtyTargets | kDirtyVp | kDirtyScissor;
		}
	}

	SampTick();
	ConfigPollHotReload();

	m_renderStartedThisFrame = false;
	m_inputSampledThisFrame = false;
	m_captured3dThisFrame = false;
	m_scene3dDrawsThisFrame = 0;
	m_scene3dDrawsOnCurDs = 0;
	m_curMatTag = 0;
	m_has3dMaskThisFrame = false;
	m_hasDepthThisFrame = false;
	m_hasCameraParamsThisFrame = false;
	m_hasSceneMats = false;
	m_hasSceneViewThisFrame = false;
	m_hasSceneProjThisFrame = false;
	m_hasSceneDrawMats = false;
	m_hizBegunThisFrame = false;
	HiZEndFrame();
	m_curInputQpc = 0;
	m_curTargetFps = 0.0;
	m_curTargetPresentQpc = 0;
	m_profBefore2dQpc = 0;
	m_profLastPresentExitQpc = prof ? ProfQpcNow() : 0;
	if (prof) ProfStackFrameBegin(m_curFrameId + 1, m_profLastPresentExitQpc, kProfPhasePreInput);
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D3D11Device9::Reset(D3DPRESENT_PARAMETERS *pPP)
{
	if (!pPP) return D3DERR_INVALIDCALL;
	if (g_detourReset && !m_inReset && !IsObsGameCaptureAttached()) {
		m_inReset = true;
		HRESULT hr = g_detourReset(this, pPP);
		m_inReset = false;
		return hr;
	}
	return ResetInternal(pPP);
}

HRESULT D3D11Device9::ResetInternal(D3DPRESENT_PARAMETERS *pPP)
{
	if (!pPP) return D3DERR_INVALIDCALL;
	ApiLockGuard apiLock(this);
	m_profLastPresentExitQpc = 0;
	FlushUpBatch();
	m_presenter.DrainAsync();
	// Commit any pending D3DPOOL_MANAGED texture / buffer uploads (e.g. GTA:SA fonts.txd, hud.txd,
	// loaded before Present() and before SA-MP's startup Reset()) to VRAM before resetting command buffers!
	FlushPendingCmdsSync(false);
	for (int i = 0; i < 16; ++i) {
		if (!m_texNative2D[i] && !m_texNativeCube[i] && m_tex[i]) m_tex[i]->Release();
		m_texNative2D[i] = nullptr;
		m_texNativeCube[i] = nullptr;
		m_tex[i] = nullptr;
	}
	m_boundTexMask = 0;
	m_cmdBuf[0].Reset(++m_frameSeq);
	m_cmdBuf[1].Reset(++m_frameSeq);

	RECT monRc = {};
	QueryMonitorRect(m_gameHwnd, monRc, m_refreshHz);
	UINT monW = (UINT)(monRc.right - monRc.left);
	UINT monH = (UINT)(monRc.bottom - monRc.top);

	UINT reqW = pPP->BackBufferWidth;
	UINT reqH = pPP->BackBufferHeight;
	// Prevent double SSAA multiplication when SA-MP/GTA passes back our already-scaled dimensions.
	if (m_logicalBaseW > 0 && m_logicalBaseH > 0 &&
	    reqW == m_pp.BackBufferWidth && reqH == m_pp.BackBufferHeight &&
	    (m_pp.BackBufferWidth != m_logicalBaseW || m_pp.BackBufferHeight != m_logicalBaseH)) {
		reqW = m_logicalBaseW;
		reqH = m_logicalBaseH;
	}

	bool wasBorderless = m_borderless;
	bool callerWin = (pPP->Windowed != FALSE);
	const DWORD nowTick = GetTickCount();
	const bool altEnterDown = ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0) &&
	                          ((GetAsyncKeyState(VK_RETURN) & 0x8000) != 0);
	const bool altEnterDebounceOk = (m_lastAltEnterFlipTick == 0u) || ((nowTick - m_lastAltEnterFlipTick) >= 350u);
	const bool recentAltEnter = altEnterDebounceOk &&
	                            (altEnterDown || (m_lastAltEnterTick != 0u && (nowTick - m_lastAltEnterTick) < 1500u));
	bool borderlessWindowedReset = false;
	if (recentAltEnter) {
		// Explicit user Alt+Enter toggle between borderless fullscreen and bordered window.
		m_borderless = !m_borderless;
		m_pendingForceWindowed = false;
		m_lastAltEnterTick = 0;
		m_lastAltEnterFlipTick = nowTick | 1u;
	} else if (m_forceWinInverted && m_pendingForceWindowed) {
		m_pendingForceWindowed = false;
		m_borderless = false;
	} else if (wasBorderless) {
		// Non-Alt+Enter Reset (GTA Display Setup, SA-MP init, Arizona "Полноэкранный в окне",
		// AIR Launcher "Window" / "Old Window" delayed Reset): stay borderless fullscreen!
		m_borderless = true;
		if (callerWin) {
			m_startupBorderlessInvert = true;
			borderlessWindowedReset = true;
		}
	}
	m_lastCallerWindowed = callerWin;

	UINT baseW = reqW ? reqW : (m_fullscreenW ? m_fullscreenW : monW);
	UINT baseH = reqH ? reqH : (m_fullscreenH ? m_fullscreenH : monH);
	if (m_borderless) {
		if (!wasBorderless && m_fullscreenW > 0 && m_fullscreenH > 0 &&
		    (reqW == 0 || (reqW == m_cachedClientW && reqH == m_cachedClientH))) {
			baseW = m_fullscreenW; baseH = m_fullscreenH;
		} else if (reqW > 0 && reqH > 0) {
			m_fullscreenW = reqW; m_fullscreenH = reqH;
		}
	}
	const bool windowedResChanged = !m_borderless && !wasBorderless && reqW >= 320 && reqH >= 240 &&
	                                (reqW != m_logicalBaseW || reqH != m_logicalBaseH);
	if (windowedResChanged) {
		m_hasUserWinRect = false;
	}
	m_logicalBaseW = baseW; m_logicalBaseH = baseH;

	// Update m_pp dimensions BEFORE ApplyBorderless/ApplyWindowed so synchronous WM_SIZE sees new resolution
	m_pp = *pPP;
	m_pp.Windowed = m_borderless ? FALSE : TRUE;
	m_pp.BackBufferWidth = baseW;
	m_pp.BackBufferHeight = baseH;

	const bool startupBorderlessReset = m_borderless && !IsIconic(m_gameHwnd) &&
	                                    (!m_hasPresented || (GetTickCount() - m_initTick) < 15000u);
	if (m_borderless) ApplyBorderless(!wasBorderless || borderlessWindowedReset || startupBorderlessReset);
	else              ApplyWindowed(windowedResChanged ? baseW : (m_fullscreenW ? m_fullscreenW : baseW),
	                                windowedResChanged ? baseH : (m_fullscreenH ? m_fullscreenH : baseH),
	                                wasBorderless || windowedResChanged || m_forceWinInverted);
	m_deactivating = false;
	m_isMinimized = (IsIconic(m_gameHwnd) != FALSE);

	RECT cr = {};
	UINT swapW = monW, swapH = monH;
	if (GetRealClientRect(m_gameHwnd, &cr) && cr.right > cr.left && cr.bottom > cr.top) {
		swapW = (UINT)(cr.right - cr.left);
		swapH = (UINT)(cr.bottom - cr.top);
	}
	m_cachedClientW = swapW; m_cachedClientH = swapH;
	if (!m_borderless && swapW >= 200 && swapH >= 120) {
		baseW = swapW; baseH = swapH;
		m_logicalBaseW = baseW; m_logicalBaseH = baseH;
	}

	UINT gameW = baseW, gameH = baseH;
	UseNativeOutputSize(m_borderless, swapW, swapH, gameW, gameH);
	ComputeScaledGameSize(gameW, gameH, gameW, gameH);
	m_pp.BackBufferWidth = gameW;
	m_pp.BackBufferHeight = gameH;
	pPP->Windowed = m_pp.Windowed;
	if (!m_borderless) pPP->FullScreen_RefreshRateInHz = 0;
	pPP->BackBufferWidth = gameW;
	pPP->BackBufferHeight = gameH;
	m_hasPresented = false;
	HiZInvalidate();
	TryInstallD3dxSurfaceHook();
	m_inputSampledThisFrame = false;
	m_renderStartedThisFrame = false;
	m_curTargetFps = 0.0;
	m_curTargetPresentQpc = 0;
	m_presenter.Pacer().Reset();

	m_presenter.ResizeSwapChain(swapW, swapH, true);
	CreateGameTargets(gameW, gameH);
	SyncGtaRenderResolution(gameW, gameH, !m_borderless);

	// Reset D3D9 logical state to defaults & unbind all device resource bindings (matches native D3D9 Reset)
	InitDefaultState();
	memset(m_lights, 0, sizeof(m_lights));
	memset(m_lightOn, 0, sizeof(m_lightOn));
	for (int i = 0; i < 4; ++i) SafePrivRel(m_curRT[i]);
	SafePrivRel(m_curDS);
	for (int i = 0; i < 16; ++i) {
		if (!m_texNative2D[i] && !m_texNativeCube[i] && m_tex[i]) m_tex[i]->Release();
		m_texNative2D[i] = nullptr;
		m_texNativeCube[i] = nullptr;
		m_tex[i] = nullptr;
		if (m_streams[i].native) { m_streams[i].native->ReleasePrivate(); m_streams[i].native = nullptr; }
		else if (m_streams[i].vb) m_streams[i].vb->Release();
		m_streams[i] = {};
	}
	m_boundTexMask = 0;
	m_deferredStreams = 0;
	if (m_vsNative) { m_vsNative->ReleasePrivate(); m_vsNative = nullptr; }
	else if (m_vs) m_vs->Release();
	m_vs = nullptr;
	if (m_psNative) { m_psNative->ReleasePrivate(); m_psNative = nullptr; }
	else if (m_ps) m_ps->Release();
	m_ps = nullptr;
	if (m_vdeclNative) { m_vdeclNative->ReleasePrivate(); m_vdeclNative = nullptr; }
	else if (m_vdecl) m_vdecl->Release();
	m_vdecl = nullptr;
	if (m_ibNative) { m_ibNative->ReleasePrivate(); m_ibNative = nullptr; }
	else if (m_ib) m_ib->Release();
	m_ib = nullptr;
	m_useFvf = true;
	m_fvf = 0;
	SetRenderTarget(0, m_mainBBSurf);
	SetDepthStencilSurface(m_mainDSSurf);
	m_curVp = { 0, 0, gameW, gameH, 0.0f, 1.0f };
	m_curScissor = { 0, 0, (LONG)gameW, (LONG)gameH };
	for (int i = 0; i < 4; ++i) m_dirtyRs[i] = ~0ULL;
	for (int s = 0; s < 8; ++s) m_dirtyTss[s] = (1ULL << 36) - 1ULL;
	for (int s = 0; s < 16; ++s) m_dirtySs[s] = 0xFFFFu;
	m_dirtyRsMask = 0x0Fu;
	m_dirtyTssMask = 0xFFu;
	m_dirtySsMask = 0xFFFFu;
	m_dirtyTex = 0xFFFFu; m_dirtyTransform = 0x7Fu;
	m_dirtyLight = 0xFFFFFFFFu; m_dirtyLightEn = 0xFFFFFFFFu;
	m_dirtyMat = m_dirtyVS = m_dirtyPS = m_dirtyVDecl = m_dirtyIB = m_dirtyTargets = m_dirtyVp = m_dirtyScissor = true;
	m_dirtyStream = 0xFFFFu;
	m_dirtyAny |= kDirtyTargets | kDirtyVp | kDirtyScissor | kDirtyRS | kDirtyTSS | kDirtySS |
	              kDirtyTex | kDirtyTransform | kDirtyMat | kDirtyLight | kDirtyLightEn |
	              kDirtyVS | kDirtyPS | kDirtyVDecl | kDirtyStream | kDirtyIB;
	m_hasSceneMats = false;
	m_hasSceneViewThisFrame = false;
	m_hasSceneProjThisFrame = false;
	m_hasSceneDrawMats = false;
	memset(&m_sceneProjMat, 0, sizeof(m_sceneProjMat));
	m_d3dCursorVisible = false;
	ApplyD3DCursor(false);
	Log("D3D11Backend: Reset (%ux%u game -> %ux%u swap, borderless=%d, req=%ux%u, callerWin=%d, altEnter=%d, inv=%d)",
	    gameW, gameH, swapW, swapH, m_borderless ? 1 : 0, reqW, reqH, callerWin ? 1 : 0, recentAltEnter ? 1 : 0, m_startupBorderlessInvert ? 1 : 0);
	return S_OK;
}

// ============================================================================
// Windowing, Virtual Mouse Projection & Borderless WndProc
// ============================================================================

void D3D11Device9::SyncGtaRenderResolution(UINT w, UINT h, bool windowed)
{
	if (w == 0 || h == 0 || !IsGtaSaUs10()) return;
	struct RwMode { UINT width, height, refreshRate; D3DFORMAT format; DWORD flags; };
	__try {
		int curMode = *(const int *)0x00C97C18, numModes = *(const int *)0x00C97C40;
		auto *modes = *(RwMode **)0x00C97C48;
		if (modes && curMode >= 0 && curMode < numModes) {
			if (!m_hasSavedRwMode || m_savedRwModeIdx != curMode) {
				m_savedRwModeIdx = curMode; m_savedRwModeFlags = modes[curMode].flags; m_hasSavedRwMode = true;
			}
			bool nonExcl = windowed || (modes[curMode].width != w || modes[curMode].height != h);
			modes[curMode].flags = nonExcl ? (m_savedRwModeFlags & ~1u) : m_savedRwModeFlags;
		}
		*(UINT *)0x00C9C040 = w; *(UINT *)0x00C9C044 = h;
		*(BOOL *)0x00C9C060 = windowed ? TRUE : FALSE;
		*(UINT *)0x00C9BEE4 = w; *(UINT *)0x00C9BEE8 = h;
		if (*(void **)0x00C1703C != nullptr) {
			RECT rc = { 0, 0, (LONG)w, (LONG)h };
			((int(__cdecl *)(int, void *))0x00619B60)(0, &rc);
		}
		*(int *)0x00C17044 = (int)w; *(int *)0x00C17048 = (int)h;
	} __except (EXCEPTION_EXECUTE_HANDLER) {}
}

bool D3D11Device9::NeedsVirtualMapping() const
{
	if (!g_cfg.windowUiFix || m_pp.BackBufferWidth == 0 || m_pp.BackBufferHeight == 0 ||
	    m_cachedClientW == 0 || m_cachedClientH == 0)
		return false;
	return m_cachedClientW != m_pp.BackBufferWidth || m_cachedClientH != m_pp.BackBufferHeight;
}

void D3D11Device9::MapClientToGame(LONG &x, LONG &y) const
{
	if (!NeedsVirtualMapping()) return;
	float vpX = 0, vpY = 0, vpW = (float)m_cachedClientW, vpH = (float)m_cachedClientH;
	ComputeDisplayViewport(m_pp.BackBufferWidth, m_pp.BackBufferHeight, m_cachedClientW, m_cachedClientH,
	                       g_cfg.scaling, vpX, vpY, vpW, vpH);
	if (vpW > 0.5f && vpH > 0.5f) {
		LONG gx = (LONG)floorf((((float)x + 0.5f) - vpX) * (float)m_pp.BackBufferWidth  / vpW);
		LONG gy = (LONG)floorf((((float)y + 0.5f) - vpY) * (float)m_pp.BackBufferHeight / vpH);
		if (gx < 0) gx = 0; else if (gx >= (LONG)m_pp.BackBufferWidth)  gx = (LONG)m_pp.BackBufferWidth - 1;
		if (gy < 0) gy = 0; else if (gy >= (LONG)m_pp.BackBufferHeight) gy = (LONG)m_pp.BackBufferHeight - 1;
		x = gx; y = gy;
	}
}

void D3D11Device9::MapGameToClient(LONG &x, LONG &y) const
{
	if (!NeedsVirtualMapping()) return;
	float vpX = 0, vpY = 0, vpW = (float)m_cachedClientW, vpH = (float)m_cachedClientH;
	ComputeDisplayViewport(m_pp.BackBufferWidth, m_pp.BackBufferHeight, m_cachedClientW, m_cachedClientH,
	                       g_cfg.scaling, vpX, vpY, vpW, vpH);
	if (m_pp.BackBufferWidth > 0 && m_pp.BackBufferHeight > 0) {
		x = (LONG)lroundf(vpX + (float)x * vpW / (float)m_pp.BackBufferWidth);
		y = (LONG)lroundf(vpY + (float)y * vpH / (float)m_pp.BackBufferHeight);
	}
}

void D3D11Device9::ApplyBorderless(bool force)
{
	if (!m_borderless || !IsWindow(m_gameHwnd)) return;
	if (!force && IsIconic(m_gameHwnd)) return;
	RECT monRc = {};
	QueryMonitorRect(m_gameHwnd, monRc, m_refreshHz);
	int monW = monRc.right - monRc.left, monH = monRc.bottom - monRc.top;
	LONG style = GetWindowLongA(m_gameHwnd, GWL_STYLE);
	LONG wantStyle = (style & ~(WS_CAPTION | WS_THICKFRAME | WS_MAXIMIZEBOX | WS_BORDER | WS_DLGFRAME | WS_MAXIMIZE | WS_MINIMIZE))
	                 | WS_POPUP | WS_VISIBLE | WS_MINIMIZEBOX | WS_SYSMENU;
	LONG exStyle = GetWindowLongA(m_gameHwnd, GWL_EXSTYLE);
	LONG wantEx = (exStyle & ~(WS_EX_DLGMODALFRAME | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE | WS_EX_WINDOWEDGE | WS_EX_TOPMOST | WS_EX_TOOLWINDOW))
	              | WS_EX_APPWINDOW;
	RECT curRc = {}; GetWindowRect(m_gameHwnd, &curRc);
	if (force || IsZoomed(m_gameHwnd) || IsIconic(m_gameHwnd) || style != wantStyle || exStyle != wantEx ||
	    curRc.left != monRc.left || curRc.top != monRc.top || (curRc.right - curRc.left) != monW || (curRc.bottom - curRc.top) != monH) {
		m_inOwnResize = true;
		SetClassLongPtrA(m_gameHwnd, GCLP_HBRBACKGROUND, (LONG_PTR)GetStockObject(BLACK_BRUSH));
		if (IsZoomed(m_gameHwnd) || IsIconic(m_gameHwnd)) ShowWindow(m_gameHwnd, SW_SHOWNORMAL);
		SetWindowLongA(m_gameHwnd, GWL_STYLE, wantStyle);
		SetWindowLongA(m_gameHwnd, GWL_EXSTYLE, wantEx);
		m_appliedBorderlessStyle = true;
		SetWindowPos(m_gameHwnd, force ? HWND_TOP : HWND_NOTOPMOST, monRc.left, monRc.top, monW, monH,
		             SWP_FRAMECHANGED | SWP_SHOWWINDOW | (force ? 0u : SWP_NOACTIVATE));
		m_inOwnResize = false;
	}
	if (force) {
		m_modeGuardUntil = GetTickCount() + 400;
		m_inOwnResize = true;
		ShowWindow(m_gameHwnd, SW_SHOW);
		BringGameWindowToFront(m_gameHwnd);
		EnsureTaskbarTab(m_gameHwnd);
		m_inOwnResize = false;
	}
	RECT cr = {};
	if (GetRealClientRect(m_gameHwnd, &cr) && cr.right > cr.left && cr.bottom > cr.top) {
		m_cachedClientW = (UINT)(cr.right - cr.left);
		m_cachedClientH = (UINT)(cr.bottom - cr.top);
	}
}

void D3D11Device9::ApplyWindowed(UINT gameW, UINT gameH, bool forceStyle)
{
	if (m_borderless || !IsWindow(m_gameHwnd)) return;
	RECT monRc = {}, workRc = {};
	QueryMonitorRect(m_gameHwnd, monRc, m_refreshHz, &workRc);
	if (forceStyle || m_appliedBorderlessStyle) {
		m_appliedBorderlessStyle = false;
		m_modeGuardUntil = GetTickCount() + 450;
		m_inOwnResize = true;
		if (IsZoomed(m_gameHwnd) || IsIconic(m_gameHwnd)) ShowWindow(m_gameHwnd, SW_RESTORE);
		LONG wantStyle = (GetWindowLongA(m_gameHwnd, GWL_STYLE) & ~(WS_POPUP | WS_MINIMIZE | WS_MAXIMIZE)) | WS_OVERLAPPEDWINDOW | WS_VISIBLE;
		LONG wantEx = (GetWindowLongA(m_gameHwnd, GWL_EXSTYLE) & ~(WS_EX_TOPMOST | WS_EX_TOOLWINDOW)) | WS_EX_APPWINDOW;
		SetWindowLongA(m_gameHwnd, GWL_STYLE, wantStyle);
		SetWindowLongA(m_gameHwnd, GWL_EXSTYLE, wantEx);
		RECT wr = {};
		if (m_hasUserWinRect && (m_userWinRect.right - m_userWinRect.left) >= 320 && (m_userWinRect.bottom - m_userWinRect.top) >= 240) {
			wr = m_userWinRect;
		} else {
			int workW = workRc.right - workRc.left, workH = workRc.bottom - workRc.top;
			int cw = (int)(gameW ? gameW : 1280), ch = (int)(gameH ? gameH : 720);
			RECT adj = { 0, 0, cw, ch };
			AdjustWindowRectEx(&adj, wantStyle, FALSE, wantEx);
			int borderW = (adj.right - adj.left) - cw;
			int borderH = (adj.bottom - adj.top) - ch;
			int maxW = std::max(320, workW - 32), maxH = std::max(240, workH - 32);
			int winW = cw + borderW, winH = ch + borderH;
			if (winW > maxW || winH > maxH) {
				double s = std::min((double)(maxW - borderW) / (double)std::max(1, cw),
				                    (double)(maxH - borderH) / (double)std::max(1, ch));
				cw = std::max(320, (int)floor(cw * s));
				ch = std::max(240, (int)floor(ch * s));
				winW = cw + borderW; winH = ch + borderH;
			}
			int x = workRc.left + std::max(0, (workW - winW) / 2);
			int y = workRc.top  + std::max(0, (workH - winH) / 2);
			wr = { x, y, x + winW, y + winH };
		}
		m_wantWinRect = wr; m_hasWantWinRect = true;
		WINDOWPLACEMENT wp = {}; wp.length = sizeof(wp); wp.showCmd = SW_SHOWNORMAL; wp.rcNormalPosition = wr;
		SetWindowPlacement(m_gameHwnd, &wp);
		SetWindowPos(m_gameHwnd, HWND_NOTOPMOST, wr.left, wr.top, wr.right - wr.left, wr.bottom - wr.top,
		             SWP_FRAMECHANGED | SWP_SHOWWINDOW);
		ShowWindow(m_gameHwnd, SW_SHOW);
		BringGameWindowToFront(m_gameHwnd);
		EnsureTaskbarTab(m_gameHwnd);
		m_inOwnResize = false;
	} else {
		// Even when third-party launchers (e.g. Arizona RP) manage Windowed/borderless mode themselves,
		// ensure WS_EX_APPWINDOW + taskbar tab are present so minimizing never orphans the game window.
		RecoverTaskbarPresence(true);
	}
	RECT cr = {};
	if (GetRealClientRect(m_gameHwnd, &cr) && cr.right > cr.left && cr.bottom > cr.top) {
		m_cachedClientW = (UINT)(cr.right - cr.left);
		m_cachedClientH = (UINT)(cr.bottom - cr.top);
	}
}

void D3D11Device9::RecoverTaskbarPresence(bool forceAddTab)
{
	if (m_closing || !IsWindow(m_gameHwnd)) return;
	LONG st = GetWindowLongA(m_gameHwnd, GWL_STYLE);
	LONG ex = GetWindowLongA(m_gameHwnd, GWL_EXSTYLE);
	// Never force ShowWindow on a hidden startup window before the first Present — GTA/Arizona
	// creates its window hidden during CreateDevice and exits if forcibly minimized before init finishes!
	const bool lostVis    = m_hasPresented && ((st & WS_VISIBLE) == 0);
	const bool badEx      = ((ex & WS_EX_TOOLWINDOW) != 0) || ((ex & WS_EX_APPWINDOW) == 0);
	const bool popupNoMin = ((st & WS_POPUP) != 0) &&
	                        ((st & (WS_MINIMIZEBOX | WS_SYSMENU)) != (WS_MINIMIZEBOX | WS_SYSMENU));
	if (lostVis || badEx || popupNoMin) {
		if (m_presenter.IsPresentInFlight()) return;
		const bool iconic = (IsIconic(m_gameHwnd) != FALSE);
		const bool fg     = (GetForegroundWindow() == m_gameHwnd);
		m_inOwnResize = true;
		if (popupNoMin)
			SetWindowLongA(m_gameHwnd, GWL_STYLE, st | WS_MINIMIZEBOX | WS_SYSMENU);
		if (badEx)
			SetWindowLongA(m_gameHwnd, GWL_EXSTYLE, (ex & ~WS_EX_TOOLWINDOW) | WS_EX_APPWINDOW);
		if (badEx || popupNoMin) {
			SetWindowPos(m_gameHwnd, nullptr, 0, 0, 0, 0,
			             SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
		}
		if (lostVis)
			ShowWindow(m_gameHwnd, iconic ? SW_SHOWMINNOACTIVE : SW_SHOWNA);
		m_inOwnResize = false;
		EnsureTaskbarTab(m_gameHwnd);
		Log("Window: recovered missing taskbar state (lostVis=%d, badEx=%d, popupNoMin=%d, min=%d, fg=%d, st=0x%08lX, ex=0x%08lX)",
		    lostVis ? 1 : 0, badEx ? 1 : 0, popupNoMin ? 1 : 0, iconic ? 1 : 0, fg ? 1 : 0,
		    (unsigned long)st, (unsigned long)ex);
	}
	(void)forceAddTab;
}

LRESULT CALLBACK D3D11Device9::BorderlessWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	D3D11Device9 *self = g_activeD11;
	WNDPROC prev = self ? self->m_prevWndProc : g_savedWndProc;
	bool isUnicode = self ? self->m_isUnicodeWnd : g_savedWndUnicode;
	auto callPrev = [&](HWND h, UINT m, WPARAM w, LPARAM l) -> LRESULT {
		if (!isUnicode) return prev ? CallWindowProcA(prev, h, m, w, l) : DefWindowProcA(h, m, w, l);
		return prev ? CallWindowProcW(prev, h, m, w, l) : DefWindowProcW(h, m, w, l);
	};

	static bool s_swallowSysMenu = false;
	if (self && hwnd == self->m_gameHwnd) {
		if (msg == WM_CLOSE || msg == WM_DESTROY) self->m_closing = true;
		if (msg == kMsgDeferMinimize) {
			if (!self->m_closing && self->m_borderless && !self->m_startupBorderlessInvert &&
			    !self->m_isForeground && !IsIconic(hwnd) && !ShouldSkipAutoMinimize(hwnd)) {
				// Never call ShowWindow(SW_SHOWMINNOACTIVE) while RenderThread is inside IDXGISwapChain::Present():
				// concurrent DXGI FLIP_DISCARD Present + Win32k minimize can deadlock DWM/HWND locks.
				if (self->m_presenter.IsPresentInFlight() && wp < 40) {
					Sleep(1);
					PostMessageA(hwnd, kMsgDeferMinimize, wp + 1, 0);
					return 0;
				}
				self->m_inOwnResize = true;
				ShowWindow(hwnd, SW_SHOWMINNOACTIVE);
				self->m_inOwnResize = false;
				self->m_isMinimized = true;
				self->RecoverTaskbarPresence(false);
				ClipCursor(nullptr);
			} else {
				self->m_deactivating = false;
			}
			return 0;
		}
		if (msg == kMsgRecoverTaskbar) {
			if (!self->m_closing)
				self->RecoverTaskbarPresence(wp != 0);
			return 0;
		}
		if (msg == WM_SHOWWINDOW && wp == FALSE && !self->m_closing && !self->m_inOwnResize) {
			PostMessageA(hwnd, kMsgRecoverTaskbar, 1, 0);
		}
		if (g_msgTaskbarCreated != 0 && msg == g_msgTaskbarCreated && !self->m_closing) EnsureTaskbarTab(hwnd);
		if (msg == WM_SYSCHAR && s_swallowSysMenu) { s_swallowSysMenu = false; return 0; }
		if (msg == WM_SYSCOMMAND) {
			UINT sc = (UINT)(wp & 0xFFF0);
			if (sc == SC_KEYMENU) { s_swallowSysMenu = false; return 0; }
			if (sc == SC_MAXIMIZE || sc == SC_MINIMIZE || sc == SC_SIZE || sc == SC_MOVE || sc == SC_RESTORE)
				self->m_modeGuardUntil = 0;
		}
		if (msg == WM_GETMINMAXINFO && !self->m_borderless && lp) {
			LRESULT res = callPrev(hwnd, msg, wp, lp);
			auto *mmi = (MINMAXINFO *)lp;
			if (mmi->ptMinTrackSize.x < 320) mmi->ptMinTrackSize.x = 320;
			if (mmi->ptMinTrackSize.y < 240) mmi->ptMinTrackSize.y = 240;
			return res;
		}
		if (msg == WM_STYLECHANGING && !self->m_inOwnResize && !self->m_closing && lp) {
			auto *ss = (STYLESTRUCT *)lp;
			if (wp == (WPARAM)GWL_EXSTYLE) {
				ss->styleNew = (ss->styleNew & ~WS_EX_TOOLWINDOW) | WS_EX_APPWINDOW;
			} else if (wp == (WPARAM)GWL_STYLE) {
				bool inGuard = (self->m_modeGuardUntil != 0 && (int)(self->m_modeGuardUntil - GetTickCount()) > 0);
				if (self->m_borderless) {
					ss->styleNew = (ss->styleNew & ~(WS_CAPTION | WS_THICKFRAME | WS_MAXIMIZEBOX | WS_BORDER | WS_DLGFRAME | WS_MAXIMIZE))
					               | WS_POPUP | WS_MINIMIZEBOX | WS_SYSMENU;
					if (self->m_hasPresented || inGuard)
						ss->styleNew |= WS_VISIBLE;
				} else if (inGuard) {
					ss->styleNew = (ss->styleNew & ~(WS_POPUP | WS_MINIMIZE | WS_MAXIMIZE)) | WS_OVERLAPPEDWINDOW | WS_VISIBLE;
				} else {
					if (self->m_hasPresented)
						ss->styleNew |= WS_VISIBLE;
					if (ss->styleNew & WS_POPUP)
						ss->styleNew |= (WS_MINIMIZEBOX | WS_SYSMENU);
				}
			}
		}
		if (msg == WM_WINDOWPOSCHANGING && !self->m_inOwnResize && lp) {
			auto *pos = (WINDOWPOS *)lp;
			if (self->m_hasPresented && !self->m_closing && (pos->flags & SWP_HIDEWINDOW)) {
				pos->flags &= ~SWP_HIDEWINDOW;
				Log("Window: blocked SWP_HIDEWINDOW on active game window (flags=0x%X)", pos->flags);
			}
			bool iconic = (IsIconic(hwnd) != FALSE) || ((GetWindowLongA(hwnd, GWL_STYLE) & WS_MINIMIZE) != 0);
			bool isMinMove = (pos->x <= -10000 || pos->y <= -10000);
			bool inGuard = (self->m_modeGuardUntil != 0 && (int)(self->m_modeGuardUntil - GetTickCount()) > 0);
			if (!iconic && !isMinMove && !(pos->flags & SWP_HIDEWINDOW) && !(pos->flags & SWP_NOSIZE)) {
				if (!self->m_borderless && self->m_hasWantWinRect && ((pos->cx < 320 || pos->cy < 240) || inGuard)) {
					int wantW = self->m_wantWinRect.right - self->m_wantWinRect.left;
					int wantH = self->m_wantWinRect.bottom - self->m_wantWinRect.top;
					pos->x = self->m_wantWinRect.left; pos->y = self->m_wantWinRect.top;
					pos->cx = wantW; pos->cy = wantH;
					pos->flags &= ~(SWP_NOMOVE | SWP_NOSIZE);
				} else if (self->m_borderless && inGuard) {
					RECT monRc = {}; UINT hz = 60; QueryMonitorRect(hwnd, monRc, hz);
					pos->x = monRc.left; pos->y = monRc.top;
					pos->cx = monRc.right - monRc.left; pos->cy = monRc.bottom - monRc.top;
					pos->flags &= ~(SWP_NOMOVE | SWP_NOSIZE);
				}
			}
		}
		if (msg == WM_ENTERSIZEMOVE) self->m_inSizeMove = true;
		if (msg == WM_EXITSIZEMOVE) {
			self->m_inSizeMove = false;
			if (!self->m_borderless && !IsIconic(hwnd)) {
				if (!IsZoomed(hwnd)) {
					RECT wr = {};
					if (GetWindowRect(hwnd, &wr) && (wr.right - wr.left) >= 320 && (wr.bottom - wr.top) >= 240) {
						self->m_userWinRect = wr; self->m_hasUserWinRect = true;
						self->m_wantWinRect = wr; self->m_hasWantWinRect = true;
					}
				}
				RECT cr = {};
				if (GetRealClientRect(hwnd, &cr) && cr.right > cr.left && cr.bottom > cr.top) {
					self->m_cachedClientW = (UINT)(cr.right - cr.left);
					self->m_cachedClientH = (UINT)(cr.bottom - cr.top);
					if (self->m_cachedClientW != self->m_logicalBaseW || self->m_cachedClientH != self->m_logicalBaseH)
						self->m_pendingWinResizeTick = GetTickCount() | 1u;
				}
			}
		}
		if (msg == WM_SIZE) {
			if (wp == SIZE_MINIMIZED) {
				self->m_isMinimized = true;
				if (!self->m_closing)
					PostMessageA(hwnd, kMsgRecoverTaskbar, 1, 0);
			} else {
				self->m_isMinimized = false;
				self->m_cachedClientW = LOWORD(lp);
				self->m_cachedClientH = HIWORD(lp);
				if (self->m_borderless) {
					if (self->NeedsVirtualMapping())
						lp = MAKELPARAM((WORD)self->m_pp.BackBufferWidth, (WORD)self->m_pp.BackBufferHeight);
				} else if (!self->m_inSizeMove && !self->m_inOwnResize &&
				           self->m_cachedClientW >= 200 && self->m_cachedClientH >= 120 &&
				           (self->m_cachedClientW != self->m_logicalBaseW || self->m_cachedClientH != self->m_logicalBaseH)) {
					self->m_pendingWinResizeTick = GetTickCount() | 1u;
				}
			}
		}
		if (msg == WM_SYSKEYDOWN && wp == VK_F10 && !(lp & 0x40000000)) {
			s_swallowSysMenu = true;
			g_cfg.overlay = !g_cfg.overlay;
			ConfigNotifyChanged();
			ConfigSave();
			return 0;
		}
		if (MenuHandleWndProc(hwnd, msg, wp, lp))
			return (msg == WM_SETCURSOR) ? TRUE : 0;
		if (msg == WM_SYSKEYUP && wp == VK_RETURN) {
			self->m_lastAltEnterTick = GetTickCount() | 1u;
		}
		if (msg == WM_SYSKEYDOWN && wp == VK_RETURN && !(lp & 0x40000000)) {
			self->m_lastAltEnterTick = GetTickCount() | 1u;
			s_swallowSysMenu = true;
			if (!GetModuleHandleA("samp.dll")) {
				// Drain render thread & commit pending uploads BEFORE any SetWindowLong/SetWindowPos:
				// concurrent DXGI FLIP_DISCARD Present + Win32k style/size changes deadlock DWM!
				ApiLockGuard apiLock(self);
				self->FlushUpBatch();
				self->m_presenter.DrainAsync();
				self->FlushPendingCmdsSync(false);
				self->m_borderless = !self->m_borderless;
				self->m_pp.Windowed = self->m_borderless ? FALSE : TRUE;
				if (self->m_borderless) {
					self->ApplyBorderless(true);
					UINT baseW = self->m_fullscreenW ? self->m_fullscreenW : self->m_cachedClientW;
					UINT baseH = self->m_fullscreenH ? self->m_fullscreenH : self->m_cachedClientH;
					self->m_logicalBaseW = baseW; self->m_logicalBaseH = baseH;
					UINT gw = baseW, gh = baseH;
					UseNativeOutputSize(true, self->m_cachedClientW, self->m_cachedClientH, gw, gh);
					ComputeScaledGameSize(gw, gh, gw, gh);
					self->m_pp.BackBufferWidth = gw; self->m_pp.BackBufferHeight = gh;
					self->m_presenter.ResizeSwapChain(self->m_cachedClientW, self->m_cachedClientH);
					if (self->CreateGameTargets(gw, gh)) {
						BoundTexPin pin(self);
						self->m_cmdBuf[0].Reset(++self->m_frameSeq);
						self->m_cmdBuf[1].Reset(++self->m_frameSeq);
						self->m_writeSlot = 0; self->m_frontSlot = 0;
						self->m_curVp = { 0, 0, gw, gh, 0.0f, 1.0f };
						self->m_curScissor = { 0, 0, (LONG)gw, (LONG)gh };
						self->m_dirtyVp = self->m_dirtyScissor = true;
						self->m_dirtyAny |= kDirtyVp | kDirtyScissor;
						self->SyncGtaRenderResolution(gw, gh, false);
					}
				} else {
					self->ApplyWindowed(self->m_fullscreenW, self->m_fullscreenH, true);
					UINT cw = self->m_cachedClientW, ch = self->m_cachedClientH;
					if (cw >= 320 && ch >= 240) {
						self->m_logicalBaseW = cw; self->m_logicalBaseH = ch;
						UINT gw = cw, gh = ch; ComputeScaledGameSize(cw, ch, gw, gh);
						self->m_pp.BackBufferWidth = gw; self->m_pp.BackBufferHeight = gh;
						self->m_presenter.ResizeSwapChain(cw, ch);
						if (self->CreateGameTargets(gw, gh)) {
							BoundTexPin pin(self);
							self->m_cmdBuf[0].Reset(++self->m_frameSeq);
							self->m_cmdBuf[1].Reset(++self->m_frameSeq);
							self->m_writeSlot = 0; self->m_frontSlot = 0;
							self->m_curVp = { 0, 0, gw, gh, 0.0f, 1.0f };
							self->m_curScissor = { 0, 0, (LONG)gw, (LONG)gh };
							self->m_dirtyVp = self->m_dirtyScissor = true;
							self->m_dirtyAny |= kDirtyVp | kDirtyScissor;
							self->SyncGtaRenderResolution(gw, gh, true);
						}
					}
				}
				return 0;
			}
			// SA-MP handles Alt+Enter on WM_SYSKEYUP (0x105); swallow WM_SYSKEYDOWN so DXGI/DefWindowProc
			// can never hijack Alt+Enter into exclusive fullscreen or beep!
			return 0;
		}
		if (msg == WM_SETCURSOR && LOWORD(lp) == HTCLIENT && !self->m_isMinimized && !self->m_deactivating &&
		    (self->m_isForeground || GetForegroundWindow() == hwnd)) {
			static HCURSOR s_arrowCursor = LoadCursorA(nullptr, IDC_ARROW);
			HCURSOR want = self->m_d3dCursorVisible ? (self->m_hD3dCursor ? self->m_hD3dCursor : s_arrowCursor) : nullptr;
			if (::GetCursor() != want)
				::SetCursor(want);
			return TRUE;
		}
		if (msg == WM_SETFOCUS) {
			self->m_isForeground = true; self->m_isMinimized = false; self->m_deactivating = false;
			self->m_presenter.Pacer().Reset();
			self->ApplyD3DCursor(false);
		}
		if (msg == WM_ACTIVATEAPP) {
			static bool s_inActivate = false;
			if (!s_inActivate) {
				s_inActivate = true;
				self->m_isForeground = (wp != 0);
				if (!wp) {
					self->m_deactivating = true;
					LRESULT res = callPrev(hwnd, msg, wp, lp);
					ClipCursor(nullptr);
					if (self->m_borderless) {
						if (!self->m_closing && !self->m_startupBorderlessInvert)
							PostMessageA(hwnd, kMsgDeferMinimize, 0, 0);
						POINT after = {}; RECT monRc = {}; UINT hz = 60;
						QueryMonitorRect(hwnd, monRc, hz);
						if (GetCursorPos(&after) && after.x <= monRc.left + 4 && after.y <= monRc.top + 4) {
							int tx = self->m_hasDesktopCursor ? self->m_desktopCursor.x : (monRc.left + (monRc.right - monRc.left) / 2);
							int ty = self->m_hasDesktopCursor ? self->m_desktopCursor.y : (monRc.top  + (monRc.bottom - monRc.top) / 2);
							if (g_rawSetCursorPos) g_rawSetCursorPos(tx, ty);
							else SetCursorPos(tx, ty);
						}
					}
					s_inActivate = false;
					return res;
				} else {
					self->m_everActivated = true; self->m_isMinimized = false; self->m_deactivating = false;
					POINT cur = {}; RECT monRc = {}; UINT hz = 60;
					QueryMonitorRect(hwnd, monRc, hz);
					if (GetCursorPos(&cur) && (cur.x > monRc.left + 4 || cur.y > monRc.top + 4)) {
						self->m_desktopCursor = cur; self->m_hasDesktopCursor = true;
					}
					self->m_presenter.Pacer().Reset();
					self->m_presenter.NotifyWindowRestored();
					if (self->m_borderless) {
						// Never call DrainAsync() synchronously inside WM_ACTIVATEAPP: on Win10,
						// DXGI Present() on the async RenderThread can wait on Win32k activation
						// locks held by this WndProc, causing a permanent deadlock. Defer to FinishPresent().
						self->m_pendingActivateRefresh = true;
						if (IsIconic(hwnd) && !self->m_presenter.IsPresentInFlight()) {
							self->m_inOwnResize = true; ShowWindow(hwnd, SW_RESTORE); self->m_inOwnResize = false;
						}
					}
					LRESULT res = callPrev(hwnd, msg, wp, lp);
					self->ApplyD3DCursor(false);
					s_inActivate = false;
					return res;
				}
			}
		}
	}
	return callPrev(hwnd, msg, wp, lp);
}

void D3D11Device9::HookWindowProc()
{
	if (m_prevWndProc || !IsWindow(m_gameHwnd)) return;
	if (g_msgTaskbarCreated == 0) g_msgTaskbarCreated = RegisterWindowMessageA("TaskbarCreated");
	m_isUnicodeWnd = (IsWindowUnicode(m_gameHwnd) != FALSE);
	m_prevWndProc = m_isUnicodeWnd
		? (WNDPROC)SetWindowLongPtrW(m_gameHwnd, GWLP_WNDPROC, (LONG_PTR)BorderlessWndProc)
		: (WNDPROC)SetWindowLongPtrA(m_gameHwnd, GWLP_WNDPROC, (LONG_PTR)BorderlessWndProc);
	g_savedWndProc = m_prevWndProc;
	g_savedWndUnicode = m_isUnicodeWnd;
}

void D3D11Device9::UnhookWindowProc()
{
	if (m_prevWndProc && IsWindow(m_gameHwnd)) {
		WNDPROC cur = m_isUnicodeWnd ? (WNDPROC)GetWindowLongPtrW(m_gameHwnd, GWLP_WNDPROC)
		                             : (WNDPROC)GetWindowLongPtrA(m_gameHwnd, GWLP_WNDPROC);
		if (cur == BorderlessWndProc) {
			if (m_isUnicodeWnd) SetWindowLongPtrW(m_gameHwnd, GWLP_WNDPROC, (LONG_PTR)m_prevWndProc);
			else                SetWindowLongPtrA(m_gameHwnd, GWLP_WNDPROC, (LONG_PTR)m_prevWndProc);
		}
		m_prevWndProc = nullptr;
	}
}

// ============================================================================
// Factory & Bridge Accessors
// ============================================================================

void D3D11Device9::SetEntityMaterialTag(uint8_t tag)
{
	ApiLockGuard apiLock(this);
	if (m_curMatTag == tag) return;
	FlushUpBatch();
	m_curMatTag = tag;
	PaySetMaterialTag p = {};
	p.tag = tag;
	m_cmdBuf[m_writeSlot].Emit(CmdOp::SetMaterialTag, p);
}

D3D11Device9 *GetActiveD3D11Device() { return g_activeD11; }

void SetD11EntityMaterialTag(uint8_t tag)
{
	if (g_activeD11) g_activeD11->SetEntityMaterialTag(tag);
}

uint8_t GetD11EntityMaterialTag()
{
	return g_activeD11 ? g_activeD11->EntityMaterialTag() : 0u;
}

IDirect3DDevice9 *CreateNativeD3D11Device9(IDirect3D9 *parentD3D, HWND gameHwnd,
                                           D3DPRESENT_PARAMETERS *pPP, UINT adapter,
                                           D3DDEVTYPE devType, DWORD behaviorFlags,
                                           LUID luid, bool hasLuid)
{
	if (!pPP || !gameHwnd) return nullptr;
	auto *dev = new D3D11Device9(parentD3D, gameHwnd, *pPP, adapter, devType, behaviorFlags, luid, hasLuid);
	if (!dev->Initialize()) {
		dev->Release();
		return nullptr;
	}
	UINT effW = 0, effH = 0;
	if (dev->GetGameSize(effW, effH) && effW > 0 && effH > 0) {
		pPP->BackBufferWidth  = effW;
		pPP->BackBufferHeight = effH;
	}
	return dev;
}

void SetD3D11RawWindowFns(SetCursorPos_t setCur, GetClientRect_t getCr,
                          ScreenToClient_t stc, ClientToScreen_t cts)
{
	g_rawSetCursorPos = setCur;
	g_rawGetClientRect = getCr;
	g_rawScreenToClient = stc;
	g_rawClientToScreen = cts;
}

void SetD3D11DetourEntries(void *presentEntry, void *resetEntry, void *endSceneEntry)
{
	g_detourPresent  = reinterpret_cast<D11PresentEntry_t>(presentEntry);
	g_detourReset    = reinterpret_cast<D11ResetEntry_t>(resetEntry);
	g_detourEndScene = reinterpret_cast<D11EndSceneEntry_t>(endSceneEntry);
}

} // namespace d11
