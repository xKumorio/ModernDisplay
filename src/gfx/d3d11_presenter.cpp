// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
#include "d3d11_presenter.h"
#include "blit_vs_bc.h"
#include "blit_gamma_ps_bc.h"
#include "simple_blit_ps_bc.h"
#include "hud_vs_bc.h"
#include "hud_ps_bc.h"
#include "hiz_cull_cs_bc.h"
#include "../core/log.h"
#include "../core/profiler.h"
#include "../core/scheduler.h"
#include "../ui/settings_menu.h"

#include <algorithm>
#include <d3d11_4.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <string>

template <typename T>
static inline void SafeRelease(T *&p)
{
	if (p) { p->Release(); p = nullptr; }
}

static std::string WideToUtf8(const wchar_t *ws)
{
	if (!ws || !ws[0]) return "";
	int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
	if (n <= 1) return "";
	std::string s((size_t)(n - 1), '\0');
	WideCharToMultiByte(CP_UTF8, 0, ws, -1, s.data(), n, nullptr, nullptr);
	return s;
}

namespace {

struct HudCBData {
	float invSwapW;
	float invSwapH;
	float pad[2];
};

struct HudVertex {
	float x, y;
	float u, v;
	float r, g, b, a;
};

constexpr int kHudMaxChars = 128;
constexpr int kHudMaxVerts = kHudMaxChars * 5 * 6;

static const uint8_t kFont5x7[64][5] = {
	{0x00,0x00,0x00,0x00,0x00}, // ' '
	{0x00,0x00,0x5F,0x00,0x00}, // '!'
	{0x00,0x07,0x00,0x07,0x00}, // '"'
	{0x14,0x7F,0x14,0x7F,0x14}, // '#'
	{0x24,0x2A,0x7F,0x2A,0x12}, // '$'
	{0x23,0x13,0x08,0x64,0x62}, // '%'
	{0x36,0x49,0x55,0x22,0x50}, // '&'
	{0x00,0x05,0x03,0x00,0x00}, // '\''
	{0x00,0x1C,0x22,0x41,0x00}, // '('
	{0x00,0x41,0x22,0x1C,0x00}, // ')'
	{0x14,0x08,0x3E,0x08,0x14}, // '*'
	{0x08,0x08,0x3E,0x08,0x08}, // '+'
	{0x00,0x50,0x30,0x00,0x00}, // ','
	{0x08,0x08,0x08,0x08,0x08}, // '-'
	{0x00,0x60,0x60,0x00,0x00}, // '.'
	{0x20,0x10,0x08,0x04,0x02}, // '/'
	{0x3E,0x51,0x49,0x45,0x3E}, // '0'
	{0x00,0x42,0x7F,0x40,0x00}, // '1'
	{0x42,0x61,0x51,0x49,0x46}, // '2'
	{0x21,0x41,0x45,0x4B,0x31}, // '3'
	{0x18,0x14,0x12,0x7F,0x10}, // '4'
	{0x27,0x45,0x45,0x45,0x39}, // '5'
	{0x3C,0x4A,0x49,0x49,0x30}, // '6'
	{0x01,0x71,0x09,0x05,0x03}, // '7'
	{0x36,0x49,0x49,0x49,0x36}, // '8'
	{0x06,0x49,0x49,0x29,0x1E}, // '9'
	{0x00,0x36,0x36,0x00,0x00}, // ':'
	{0x00,0x56,0x36,0x00,0x00}, // ';'
	{0x08,0x14,0x22,0x41,0x00}, // '<'
	{0x14,0x14,0x14,0x14,0x14}, // '='
	{0x00,0x41,0x22,0x14,0x08}, // '>'
	{0x02,0x01,0x51,0x09,0x06}, // '?'
	{0x32,0x49,0x79,0x41,0x3E}, // '@'
	{0x7E,0x11,0x11,0x11,0x7E}, // 'A'
	{0x7F,0x49,0x49,0x49,0x36}, // 'B'
	{0x3E,0x41,0x41,0x41,0x22}, // 'C'
	{0x7F,0x41,0x41,0x22,0x1C}, // 'D'
	{0x7F,0x49,0x49,0x49,0x41}, // 'E'
	{0x7F,0x09,0x09,0x09,0x01}, // 'F'
	{0x3E,0x41,0x49,0x49,0x7A}, // 'G'
	{0x7F,0x08,0x08,0x08,0x7F}, // 'H'
	{0x00,0x41,0x7F,0x41,0x00}, // 'I'
	{0x20,0x40,0x41,0x3F,0x01}, // 'J'
	{0x7F,0x08,0x14,0x22,0x41}, // 'K'
	{0x7F,0x40,0x40,0x40,0x40}, // 'L'
	{0x7F,0x02,0x0C,0x02,0x7F}, // 'M'
	{0x7F,0x04,0x08,0x10,0x7F}, // 'N'
	{0x3E,0x41,0x41,0x41,0x3E}, // 'O'
	{0x7F,0x09,0x09,0x09,0x06}, // 'P'
	{0x3E,0x41,0x51,0x21,0x5E}, // 'Q'
	{0x7F,0x09,0x19,0x29,0x46}, // 'R'
	{0x46,0x49,0x49,0x49,0x31}, // 'S'
	{0x01,0x01,0x7F,0x01,0x01}, // 'T'
	{0x3F,0x40,0x40,0x40,0x3F}, // 'U'
	{0x1F,0x20,0x40,0x20,0x1F}, // 'V'
	{0x3F,0x40,0x38,0x40,0x3F}, // 'W'
	{0x63,0x14,0x08,0x14,0x63}, // 'X'
	{0x07,0x08,0x70,0x08,0x07}, // 'Y'
	{0x61,0x51,0x49,0x45,0x43}, // 'Z'
	{0x00,0x7F,0x41,0x41,0x00}, // '['
	{0x02,0x04,0x08,0x10,0x20}, // '\'
	{0x00,0x41,0x41,0x7F,0x00}, // ']'
	{0x04,0x02,0x01,0x02,0x04}, // '^'
	{0x40,0x40,0x40,0x40,0x40}, // '_'
};

static float LoadAtomicFloat(const volatile LONG *bits)
{
	LONG b = InterlockedCompareExchange(const_cast<volatile LONG *>(bits), 0, 0);
	float f = 0.0f;
	memcpy(&f, &b, sizeof(f));
	return f;
}

static void StoreAtomicFloat(volatile LONG *bits, float f)
{
	LONG b = 0;
	memcpy(&b, &f, sizeof(b));
	InterlockedExchange(bits, b);
}

} // namespace

void ComputeDisplayViewport(UINT gameW, UINT gameH, UINT swapW, UINT swapH, ScalingMode mode,
                            float &vpX, float &vpY, float &vpW, float &vpH,
                            bool *usePointOut, bool *needBarsOut)
{
	vpX = 0.0f;
	vpY = 0.0f;
	vpW = (float)swapW;
	vpH = (float)swapH;
	bool usePoint = false;
	bool needBars = false;

	if (mode == ScalingMode::Integer && gameW > 0 && gameH > 0 && swapW >= gameW && swapH >= gameH) {
		UINT kx = swapW / gameW;
		UINT ky = swapH / gameH;
		UINT k = (kx < ky) ? kx : ky;
		if (k < 1) k = 1;
		UINT dstW = gameW * k;
		UINT dstH = gameH * k;
		vpX = (float)((swapW - dstW) / 2);
		vpY = (float)((swapH - dstH) / 2);
		vpW = (float)dstW;
		vpH = (float)dstH;
		usePoint = true;
		needBars = (dstW != swapW || dstH != swapH);
	} else if ((mode == ScalingMode::Aspect || mode == ScalingMode::Integer) && gameW > 0 && gameH > 0 && swapW > 0 && swapH > 0) {
		double srcAspect = (double)gameW / (double)gameH;
		double dstAspect = (double)swapW / (double)swapH;
		if (fabs(srcAspect - dstAspect) > 0.005) {
			double dstW = (double)swapW, dstH = (double)swapH;
			if (dstAspect > srcAspect) dstW = dstH * srcAspect;
			else                       dstH = dstW / srcAspect;
			vpX = (float)((swapW - dstW) * 0.5);
			vpY = (float)((swapH - dstH) * 0.5);
			vpW = (float)dstW;
			vpH = (float)dstH;
			needBars = true;
		}
	}

	if (usePointOut) *usePointOut = usePoint;
	if (needBarsOut) *needBarsOut = needBars;
}

bool D3D11Presenter::Init(HWND hwnd, UINT swapW, UINT swapH, LUID adapterLuid, bool hasLuid)
{
	m_hwnd = hwnd;
	m_swapW = swapW ? swapW : 1280;
	m_swapH = swapH ? swapH : 720;
	QueryPerformanceFrequency(&m_qpcFreq);
	m_lastPresentQpc.QuadPart = 0;

	if (!m_gammaCsInit) {
		InitializeCriticalSection(&m_gammaCs);
		m_gammaCsInit = true;
	}
	if (!m_asyncCsInit) {
		InitializeCriticalSection(&m_asyncCs);
		InitializeConditionVariable(&m_cvWork);
		InitializeConditionVariable(&m_cvDone);
		m_asyncCsInit = true;
	}

	for (int i = 0; i < 256; ++i) {
		WORD v = (WORD)(i << 8);
		m_gammaRamp.red[i] = m_gammaRamp.green[i] = m_gammaRamp.blue[i] = v;
	}
	m_gammaDirty = true;
	m_gammaIsIdentity = true;

	HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory5), (void **)&m_factory);
	if (FAILED(hr) || !m_factory) {
		Log("DXGI: CreateDXGIFactory1(IDXGIFactory5) failed (0x%08lX)", hr);
		Shutdown();
		return false;
	}

	IDXGIAdapter1 *matchedAdapter = nullptr;
	if (hasLuid) {
		IDXGIAdapter1 *cand = nullptr;
		for (UINT i = 0; m_factory->EnumAdapters1(i, &cand) != DXGI_ERROR_NOT_FOUND; ++i) {
			DXGI_ADAPTER_DESC1 desc = {};
			if (SUCCEEDED(cand->GetDesc1(&desc)) &&
			    desc.AdapterLuid.LowPart == adapterLuid.LowPart &&
			    desc.AdapterLuid.HighPart == adapterLuid.HighPart) {
				matchedAdapter = cand;
				break;
			}
			cand->Release();
		}
	}

	const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1 };
	D3D_FEATURE_LEVEL actualFl = D3D_FEATURE_LEVEL_11_0;
	hr = D3D11CreateDevice(
		matchedAdapter,
		matchedAdapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
		nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
		levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
		&m_dev, &actualFl, &m_ctx);
	SafeRelease(matchedAdapter);
	if (FAILED(hr) || !m_dev || !m_ctx) {
		Log("D3D11: D3D11CreateDevice failed (0x%08lX)", hr);
		Shutdown();
		return false;
	}

	ID3D11Multithread *mt = nullptr;
	if (SUCCEEDED(m_ctx->QueryInterface(__uuidof(ID3D11Multithread), (void **)&mt)) && mt) {
		mt->SetMultithreadProtected(TRUE);
		mt->Release();
	}

	std::string gpuName;
	UINT vendorId = 0;
	IDXGIDevice1 *dxgiDev = nullptr;
	IDXGIAdapter *adapter = nullptr;
	if (SUCCEEDED(m_dev->QueryInterface(__uuidof(IDXGIDevice1), (void **)&dxgiDev)) && dxgiDev) {
		if (SUCCEEDED(dxgiDev->GetAdapter(&adapter)) && adapter) {
			DXGI_ADAPTER_DESC desc = {};
			if (SUCCEEDED(adapter->GetDesc(&desc))) {
				gpuName = WideToUtf8(desc.Description);
				vendorId = desc.VendorId;
			}
			adapter->Release();
		}
		dxgiDev->Release();
	}
	// Keep DXGI MaxFrameLatency=3 + 5 swapchain buffers so FLIP_DISCARD|ALLOW_TEARING never hits a
	// 1.5x refresh VBlank ceiling (e.g. 90 FPS on 60 Hz) when ShadowPlay Instant Replay / OBS Desktop Capture
	// forces DWM Composed Flip and holds 1 buffer across VBlank. Native Reflex / PreInputSync() fences
	// already bound actual PC latency cleanly to <1 frame without VBlank coupling.
	const UINT initMaxLat = 3u;

	BOOL tear = FALSE;
	if (SUCCEEDED(m_factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tear, sizeof(tear))))
		m_tearingSupported = (tear != FALSE);

	DXGI_SWAP_CHAIN_DESC1 scd = {};
	scd.Width = m_swapW;
	scd.Height = m_swapH;
	scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	scd.SampleDesc.Count = 1;
	scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	scd.BufferCount = 5;
	scd.Scaling = DXGI_SCALING_STRETCH;
	scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	scd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
	scd.Flags = m_tearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;
	hr = m_factory->CreateSwapChainForHwnd(m_dev, m_hwnd, &scd, nullptr, nullptr, &m_swapChain);
	if (FAILED(hr) || !m_swapChain) {
		Log("DXGI: CreateSwapChainForHwnd(FLIP_DISCARD) failed (0x%08lX)", hr);
		Shutdown();
		return false;
	}
	// MakeWindowAssociation MUST be called AFTER CreateSwapChainForHwnd on the swapchain's parent factory;
	// calling it before CreateSwapChainForHwnd is ignored by DXGI, causing DXGI to hijack Alt+Enter into
	// exclusive fullscreen on a FLIP_DISCARD|ALLOW_TEARING swapchain (black screen / frozen frame on SA-MP/Arizona!).
	m_factory->MakeWindowAssociation(m_hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
	IDXGIFactory *scFactory = nullptr;
	if (SUCCEEDED(m_swapChain->GetParent(__uuidof(IDXGIFactory), (void **)&scFactory)) && scFactory) {
		scFactory->MakeWindowAssociation(m_hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
		scFactory->Release();
	}
	m_swapFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
	InterlockedExchange(&m_noTearFrames, 2);

	if (SUCCEEDED(m_dev->QueryInterface(__uuidof(IDXGIDevice1), (void **)&dxgiDev)) && dxgiDev) {
		dxgiDev->SetMaximumFrameLatency(initMaxLat);
		dxgiDev->Release();
	}

	if (!AcquireBackBuffer() || !CreateBlitPipeline()) {
		Shutdown();
		return false;
	}
	bool hudReady = CreateHudPipeline();
	(void)CreateHiZPipeline();

	D3D11_QUERY_DESC qd = {};
	qd.Query = D3D11_QUERY_EVENT;
	for (int i = 0; i < kNumSlots; ++i)
		m_dev->CreateQuery(&qd, &m_slotQuery[i]);
	if (m_slotQuery[0] && m_slotQuery[1] && SUCCEEDED(m_dev->QueryInterface(IID_PPV_ARGS(&m_queueDevice)))) {
		for (HANDLE &event : m_slotReady)
			event = CreateEventW(nullptr, TRUE, TRUE, nullptr);
		if (!m_slotReady[0] || !m_slotReady[1]) SafeRelease(m_queueDevice);
	}

	m_reflex.Init(m_dev, m_ctx, vendorId, g_cfg.reflex);
	m_appliedCfgSeq = InterlockedCompareExchange(&g_cfgSeq, 0, 0);

	MenuInitD3D11(m_hwnd, m_dev, m_ctx);

	m_stopThread = false;
	m_queued = {};
	m_inFlight = false;
	m_slotBusy[0] = m_slotBusy[1] = false;
	m_thread = CreateThread(nullptr, 0, PresentThreadProc, this, 0, nullptr);
	if (m_thread)
		SetThreadPriority(m_thread, THREAD_PRIORITY_ABOVE_NORMAL);

	Log("D3D11: Clean Presenter ready on %s (vendor 0x%04X, FL 0x%X, %ux%u, FLIP_DISCARD, tearing=%d, async=%d, hud=%d)",
		gpuName.c_str(), vendorId, (unsigned)actualFl, m_swapW, m_swapH,
		m_tearingSupported ? 1 : 0, m_thread ? 1 : 0, hudReady ? 1 : 0);
	return true;
}

void D3D11Presenter::Shutdown()
{
	DrainAsync();
	if (m_thread) {
		EnterCriticalSection(&m_asyncCs);
		m_stopThread = true;
		WakeAllConditionVariable(&m_cvWork);
		LeaveCriticalSection(&m_asyncCs);
		WaitForSingleObject(m_thread, 3000);
		CloseHandle(m_thread);
		m_thread = nullptr;
	}

	m_reflex.Disable();
	MenuShutdownD3D11();
	UnbindSharedTextures();
	ReleaseHiZPipeline();
	ReleaseBackBuffer();

	SafeRelease(m_queueDevice);
	for (int i = 0; i < kNumSlots; ++i) {
		SafeRelease(m_slotQuery[i]);
		if (m_slotReady[i]) CloseHandle(m_slotReady[i]);
		m_slotReady[i] = nullptr;
	}

	SafeRelease(m_fontSrv);
	SafeRelease(m_fontTex);
	SafeRelease(m_hudVB);
	SafeRelease(m_hudCB);
	SafeRelease(m_hudLayout);
	SafeRelease(m_hudPS);
	SafeRelease(m_hudVS);

	SafeRelease(m_gammaSrv);
	SafeRelease(m_gammaTex);
	SafeRelease(m_dsOff);
	SafeRelease(m_bsAlpha);
	SafeRelease(m_bsOpaque);
	SafeRelease(m_rsNoCull);
	SafeRelease(m_smpPoint);
	SafeRelease(m_smpLinear);
	SafeRelease(m_blitGammaPS);
	SafeRelease(m_simpleBlitPS);
	SafeRelease(m_blitVS);
	SafeRelease(m_swapChain);
	SafeRelease(m_factory);
	SafeRelease(m_ctx);
	SafeRelease(m_dev);
	m_reflex.Shutdown();

	if (m_asyncCsInit) { DeleteCriticalSection(&m_asyncCs); m_asyncCsInit = false; }
	if (m_gammaCsInit) { DeleteCriticalSection(&m_gammaCs); m_gammaCsInit = false; }
}

bool D3D11Presenter::CreateBlitPipeline()
{
	if (FAILED(m_dev->CreateVertexShader(kBlitVS, sizeof(kBlitVS), nullptr, &m_blitVS))) return false;
	if (FAILED(m_dev->CreatePixelShader(kSimpleBlitPS, sizeof(kSimpleBlitPS), nullptr, &m_simpleBlitPS))) return false;
	m_dev->CreatePixelShader(kBlitGammaPS, sizeof(kBlitGammaPS), nullptr, &m_blitGammaPS);

	D3D11_SAMPLER_DESC sd = {};
	sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	sd.MaxLOD = D3D11_FLOAT32_MAX;
	if (FAILED(m_dev->CreateSamplerState(&sd, &m_smpLinear))) return false;

	sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
	if (FAILED(m_dev->CreateSamplerState(&sd, &m_smpPoint))) return false;

	D3D11_RASTERIZER_DESC rd = {};
	rd.FillMode = D3D11_FILL_SOLID;
	rd.CullMode = D3D11_CULL_NONE;
	rd.DepthClipEnable = FALSE;
	if (FAILED(m_dev->CreateRasterizerState(&rd, &m_rsNoCull))) return false;

	D3D11_BLEND_DESC bd = {};
	bd.RenderTarget[0].BlendEnable = FALSE;
	bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
	if (FAILED(m_dev->CreateBlendState(&bd, &m_bsOpaque))) return false;

	bd.RenderTarget[0].BlendEnable = TRUE;
	bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
	bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
	bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
	bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
	bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
	bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
	if (FAILED(m_dev->CreateBlendState(&bd, &m_bsAlpha))) return false;

	D3D11_DEPTH_STENCIL_DESC dsd = {};
	dsd.DepthEnable = FALSE;
	dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
	if (FAILED(m_dev->CreateDepthStencilState(&dsd, &m_dsOff))) return false;

	D3D11_TEXTURE1D_DESC td = {};
	td.Width = 256;
	td.MipLevels = 1;
	td.ArraySize = 1;
	td.Format = DXGI_FORMAT_R16G16B16A16_UNORM;
	td.Usage = D3D11_USAGE_DYNAMIC;
	td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	if (SUCCEEDED(m_dev->CreateTexture1D(&td, nullptr, &m_gammaTex)) && m_gammaTex)
		m_dev->CreateShaderResourceView(m_gammaTex, nullptr, &m_gammaSrv);

	return true;
}

bool D3D11Presenter::CreateHiZPipeline()
{
	if (!m_dev || m_dev->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) return false;
	if (FAILED(m_dev->CreateComputeShader(kHiZCullCS, sizeof(kHiZCullCS), nullptr, &m_hizCS)) || !m_hizCS)
		return false;

	D3D11_BUFFER_DESC cbd = {};
	cbd.ByteWidth = 16u;
	cbd.Usage = D3D11_USAGE_DYNAMIC;
	cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	if (FAILED(m_dev->CreateBuffer(&cbd, nullptr, &m_hizCB)) || !m_hizCB) {
		ReleaseHiZPipeline();
		return false;
	}

	D3D11_TEXTURE2D_DESC td = {};
	td.Width = kHiZBaseW;
	td.Height = kHiZBaseH;
	td.MipLevels = 1;
	td.ArraySize = 1;
	td.Format = DXGI_FORMAT_R32_FLOAT;
	td.SampleDesc.Count = 1;
	td.Usage = D3D11_USAGE_DEFAULT;
	td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
	if (FAILED(m_dev->CreateTexture2D(&td, nullptr, &m_hizTex)) || !m_hizTex ||
	    FAILED(m_dev->CreateUnorderedAccessView(m_hizTex, nullptr, &m_hizUav)) || !m_hizUav) {
		ReleaseHiZPipeline();
		return false;
	}

	D3D11_TEXTURE2D_DESC sd = td;
	sd.Usage = D3D11_USAGE_STAGING;
	sd.BindFlags = 0;
	sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	for (UINT i = 0; i < kHiZRing; ++i) {
		if (FAILED(m_dev->CreateTexture2D(&sd, nullptr, &m_hizStaging[i])) || !m_hizStaging[i]) {
			ReleaseHiZPipeline();
			return false;
		}
		m_hizMeta[i] = {};
	}
	m_hizWriteIdx = 0;
	m_lastHizW = m_lastHizH = 0;
	return true;
}

void D3D11Presenter::ReleaseHiZPipeline()
{
	HiZInvalidate();
	for (UINT i = 0; i < kHiZRing; ++i) {
		SafeRelease(m_hizStaging[i]);
		m_hizMeta[i] = {};
	}
	SafeRelease(m_hizUav);
	SafeRelease(m_hizTex);
	SafeRelease(m_hizCB);
	SafeRelease(m_hizCS);
	m_hizWriteIdx = 0;
	m_lastHizW = m_lastHizH = 0;
}

void D3D11Presenter::DispatchHiZCapture(uint64_t frameId, const FrameCameraParams &cam)
{
	if (!m_hizCS || !m_hizCB || !m_hizTex || !m_hizUav || !m_activeDepthSrv || m_gameW == 0 || m_gameH == 0)
		return;

	const UINT readIdx = (m_hizWriteIdx + 1u) % kHiZRing;
	if (m_hizMeta[readIdx].valid && m_hizStaging[readIdx]) {
		D3D11_MAPPED_SUBRESOURCE ms = {};
		HRESULT hr = m_ctx->Map(m_hizStaging[readIdx], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &ms);
		if (SUCCEEDED(hr) && ms.pData) {
			HiZPublishBase(reinterpret_cast<const float *>(ms.pData), ms.RowPitch, m_hizMeta[readIdx]);
			m_ctx->Unmap(m_hizStaging[readIdx], 0);
			m_hizMeta[readIdx].valid = false;
		}
	}

	if (m_lastHizW != m_gameW || m_lastHizH != m_gameH) {
		D3D11_MAPPED_SUBRESOURCE ms = {};
		if (SUCCEEDED(m_ctx->Map(m_hizCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
			uint32_t words[4] = { m_gameW, m_gameH, kHiZBaseW, kHiZBaseH };
			memcpy(ms.pData, words, sizeof(words));
			m_ctx->Unmap(m_hizCB, 0);
			m_lastHizW = m_gameW;
			m_lastHizH = m_gameH;
		}
	}

	ID3D11RenderTargetView *nullRtv = nullptr;
	m_ctx->OMSetRenderTargets(1, &nullRtv, nullptr);
	m_ctx->CSSetShader(m_hizCS, nullptr, 0);
	m_ctx->CSSetConstantBuffers(0, 1, &m_hizCB);
	m_ctx->CSSetShaderResources(0, 1, &m_activeDepthSrv);
	m_ctx->CSSetUnorderedAccessViews(0, 1, &m_hizUav, nullptr);
	m_ctx->Dispatch((kHiZBaseW + 7u) / 8u, (kHiZBaseH + 7u) / 8u, 1u);

	ID3D11UnorderedAccessView *nullUav = nullptr;
	ID3D11ShaderResourceView  *nullSrv = nullptr;
	m_ctx->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
	m_ctx->CSSetShaderResources(0, 1, &nullSrv);
	m_ctx->CSSetShader(nullptr, nullptr, 0);

	if (m_hizStaging[m_hizWriteIdx]) {
		m_ctx->CopyResource(m_hizStaging[m_hizWriteIdx], m_hizTex);
		HiZFrameMeta &meta = m_hizMeta[m_hizWriteIdx];
		meta.frameId = frameId;
		memcpy(meta.viewProj, cam.viewProj, sizeof(meta.viewProj));
		const float *vm = cam.viewMat;
		meta.camPos[0] = -(vm[0] * vm[12] + vm[1] * vm[13] + vm[2] * vm[14]);
		meta.camPos[1] = -(vm[4] * vm[12] + vm[5] * vm[13] + vm[6] * vm[14]);
		meta.camPos[2] = -(vm[8] * vm[12] + vm[9] * vm[13] + vm[10] * vm[14]);
		meta.camFwd[0] = vm[2];
		meta.camFwd[1] = vm[6];
		meta.camFwd[2] = vm[10];
		meta.camRight[0] = vm[0];
		meta.camRight[1] = vm[4];
		meta.camRight[2] = vm[8];
		meta.nearZ = cam.nearZ;
		meta.farZ  = cam.farZ;
		meta.projScaleX = cam.projScaleX;
		meta.projScaleY = cam.projScaleY;
		meta.inInterior = cam.inInterior;
		meta.valid = true;
		m_hizWriteIdx = (m_hizWriteIdx + 1u) % kHiZRing;
	}
}

bool D3D11Presenter::CreateHudPipeline()
{
	if (FAILED(m_dev->CreateVertexShader(kHudVS, sizeof(kHudVS), nullptr, &m_hudVS))) return false;
	if (FAILED(m_dev->CreatePixelShader(kHudPS, sizeof(kHudPS), nullptr, &m_hudPS))) return false;

	const D3D11_INPUT_ELEMENT_DESC elems[] = {
		{ "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT,       0, 0,  D3D11_INPUT_PER_VERTEX_DATA, 0 },
		{ "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,       0, 8,  D3D11_INPUT_PER_VERTEX_DATA, 0 },
		{ "COLOR",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0 },
	};
	if (FAILED(m_dev->CreateInputLayout(elems, ARRAYSIZE(elems), kHudVS, sizeof(kHudVS), &m_hudLayout))) return false;

	D3D11_BUFFER_DESC cbd = {};
	cbd.ByteWidth = sizeof(HudCBData);
	cbd.Usage = D3D11_USAGE_DYNAMIC;
	cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	if (FAILED(m_dev->CreateBuffer(&cbd, nullptr, &m_hudCB))) return false;

	D3D11_BUFFER_DESC vbd = {};
	vbd.ByteWidth = sizeof(HudVertex) * kHudMaxVerts;
	vbd.Usage = D3D11_USAGE_DYNAMIC;
	vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
	vbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	if (FAILED(m_dev->CreateBuffer(&vbd, nullptr, &m_hudVB))) return false;

	constexpr UINT kAtlasW = 64 * 6;
	constexpr UINT kAtlasH = 8;
	uint8_t atlas[kAtlasW * kAtlasH] = {};
	for (int g = 0; g < 64; ++g) {
		for (int col = 0; col < 5; ++col) {
			uint8_t bits = kFont5x7[g][col];
			for (int row = 0; row < 7; ++row) {
				if (bits & (1u << row))
					atlas[row * kAtlasW + g * 6 + col] = 255;
			}
		}
	}
	D3D11_TEXTURE2D_DESC ftd = {};
	ftd.Width = kAtlasW;
	ftd.Height = kAtlasH;
	ftd.MipLevels = 1;
	ftd.ArraySize = 1;
	ftd.Format = DXGI_FORMAT_R8_UNORM;
	ftd.SampleDesc.Count = 1;
	ftd.Usage = D3D11_USAGE_IMMUTABLE;
	ftd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	D3D11_SUBRESOURCE_DATA initData = { atlas, kAtlasW, 0 };
	if (FAILED(m_dev->CreateTexture2D(&ftd, &initData, &m_fontTex))) return false;
	if (FAILED(m_dev->CreateShaderResourceView(m_fontTex, nullptr, &m_fontSrv))) return false;
	return true;
}

bool D3D11Presenter::AcquireBackBuffer()
{
	if (!m_swapChain || !m_dev) return false;
	HRESULT hr = m_swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&m_backBuffer);
	if (FAILED(hr) || !m_backBuffer) return false;
	hr = m_dev->CreateRenderTargetView(m_backBuffer, nullptr, &m_backBufferRtv);
	if (FAILED(hr) || !m_backBufferRtv) {
		SafeRelease(m_backBuffer);
		return false;
	}
	return true;
}

void D3D11Presenter::ReleaseBackBuffer()
{
	if (m_ctx) m_ctx->OMSetRenderTargets(0, nullptr, nullptr);
	SafeRelease(m_backBufferRtv);
	SafeRelease(m_backBuffer);
	// Flush deferred destruction of swapchain backbuffer views before ResizeBuffers()
	// (prevents DXGI_ERROR_INVALID_CALL / permanent black screen on Alt+Enter and AMD RDNA1).
	if (m_ctx) {
		m_ctx->ClearState();
		m_ctx->Flush();
	}
}

void D3D11Presenter::UnbindSharedTextures()
{
	DrainAsync();
	if (m_ctx) {
		ID3D11ShaderResourceView *nullSrvs[4] = {};
		m_ctx->PSSetShaderResources(0, ARRAYSIZE(nullSrvs), nullSrvs);
		m_ctx->Flush();
	}
	for (int i = 0; i < kNumSlots; ++i) {
		SafeRelease(m_sharedSrv[i]);
		SafeRelease(m_sharedTex[i]);
		SafeRelease(m_sharedDepthSrv[i]);
		SafeRelease(m_directDepthSrv[i]);
		SafeRelease(m_sharedDepthTex[i]);
	}
	m_activeDepthSrv = nullptr;
}

bool D3D11Presenter::BindSharedTextures(const HANDLE colorHandles[kNumSlots],
                                        const HANDLE depthHandles[kNumSlots],
                                        UINT gameW, UINT gameH)
{
	UnbindSharedTextures();
	m_gameW = gameW;
	m_gameH = gameH;
	if (!m_dev || !colorHandles || !colorHandles[0]) return false;

	auto openSlot = [&](HANDLE h, ID3D11Texture2D *&tex, ID3D11ShaderResourceView *&srv) -> bool {
		if (!h) return true;
		HRESULT hr = m_dev->OpenSharedResource(h, __uuidof(ID3D11Texture2D), (void **)&tex);
		if (FAILED(hr) || !tex) return false;
		hr = m_dev->CreateShaderResourceView(tex, nullptr, &srv);
		if (FAILED(hr) || !srv) {
			SafeRelease(tex);
			return false;
		}
		return true;
	};

	for (int i = 0; i < kNumSlots; ++i) {
		if (!openSlot(colorHandles[i], m_sharedTex[i], m_sharedSrv[i])) {
			Log("D3D11: OpenSharedResource(color[%d]) failed", i);
			return false;
		}
		if (depthHandles && depthHandles[i])
			openSlot(depthHandles[i], m_sharedDepthTex[i], m_sharedDepthSrv[i]);
	}
	return true;
}

bool D3D11Presenter::BindNativeTextures(ID3D11Texture2D *const colorTex[kNumSlots],
                                        ID3D11ShaderResourceView *const colorSrv[kNumSlots],
                                        ID3D11Texture2D *const depthTex[kNumSlots],
                                        ID3D11ShaderResourceView *const depthSrv[kNumSlots],
                                        UINT gameW, UINT gameH,
                                        ID3D11ShaderResourceView *const depthDirectSrv[kNumSlots])
{
	UnbindSharedTextures();
	m_gameW = gameW;
	m_gameH = gameH;
	if (!m_dev || !colorTex || !colorSrv || !colorTex[0] || !colorSrv[0]) return false;

	auto bindSlot = [](ID3D11Texture2D *inTex, ID3D11ShaderResourceView *inSrv,
	                   ID3D11Texture2D *&outTex, ID3D11ShaderResourceView *&outSrv) {
		if (!inTex || !inSrv) return;
		inTex->AddRef();
		inSrv->AddRef();
		outTex = inTex;
		outSrv = inSrv;
	};

	for (int i = 0; i < kNumSlots; ++i) {
		bindSlot(colorTex[i], colorSrv[i], m_sharedTex[i], m_sharedSrv[i]);
		if (depthTex && depthSrv)
			bindSlot(depthTex[i], depthSrv[i], m_sharedDepthTex[i], m_sharedDepthSrv[i]);
		if (depthDirectSrv && depthDirectSrv[i]) {
			m_directDepthSrv[i] = depthDirectSrv[i];
			m_directDepthSrv[i]->AddRef();
		}
	}
	return true;
}

bool D3D11Presenter::ResizeSwapChain(UINT swapW, UINT swapH, bool forceResize)
{
	if (!m_swapChain || swapW == 0 || swapH == 0) return false;
	if (!forceResize && swapW == m_swapW && swapH == m_swapH && m_backBuffer && m_backBufferRtv) return true;

	DrainAsync();
	ReleaseBackBuffer();
	BOOL isFs = FALSE;
	if (SUCCEEDED(m_swapChain->GetFullscreenState(&isFs, nullptr)) && isFs) {
		m_swapChain->SetFullscreenState(FALSE, nullptr);
	}
	UINT flags = m_tearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;
	HRESULT hr = m_swapChain->ResizeBuffers(0, swapW, swapH, DXGI_FORMAT_UNKNOWN, flags);
	if (FAILED(hr)) {
		hr = m_swapChain->ResizeBuffers(5, swapW, swapH, m_swapFormat, flags);
	}
	if (FAILED(hr) && flags != 0) {
		hr = m_swapChain->ResizeBuffers(0, swapW, swapH, DXGI_FORMAT_UNKNOWN, 0u);
	}
	if (FAILED(hr)) {
		Log("DXGI: ResizeBuffers(%ux%u) failed (0x%08lX)", swapW, swapH, hr);
		AcquireBackBuffer();
		m_lastPresentQpc.QuadPart = 0;
		return false;
	}
	m_swapW = swapW;
	m_swapH = swapH;
	InterlockedExchange(&m_noTearFrames, 2);
	m_lastPresentQpc.QuadPart = 0;
	bool ok = AcquireBackBuffer();
	if (ok) MenuOnResize(m_swapW, m_swapH);
	return ok;
}

void D3D11Presenter::SetGammaRamp(const D3DGAMMARAMP &ramp)
{
	bool identity = true;
	for (int i = 0; i < 256; ++i) {
		int expected = (i << 8) | i;
		if (abs((int)ramp.red[i] - expected) > 384 ||
		    abs((int)ramp.green[i] - expected) > 384 ||
		    abs((int)ramp.blue[i] - expected) > 384) {
			identity = false;
			break;
		}
	}
	EnterCriticalSection(&m_gammaCs);
	m_gammaRamp = ramp;
	m_gammaIsIdentity = identity;
	m_gammaDirty = true;
	LeaveCriticalSection(&m_gammaCs);
}

bool D3D11Presenter::UploadGammaIfDirty()
{
	if (!m_gammaTex || !m_ctx) return false;
	D3DGAMMARAMP local = {};
	bool dirty = false;
	bool identity = true;
	EnterCriticalSection(&m_gammaCs);
	identity = m_gammaIsIdentity;
	if (!identity && m_gammaDirty) {
		local = m_gammaRamp;
		m_gammaDirty = false;
		dirty = true;
	}
	LeaveCriticalSection(&m_gammaCs);

	if (dirty) {
		D3D11_MAPPED_SUBRESOURCE ms = {};
		if (SUCCEEDED(m_ctx->Map(m_gammaTex, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
			uint16_t *dst = (uint16_t *)ms.pData;
			for (int i = 0; i < 256; ++i) {
				dst[i * 4 + 0] = local.red[i];
				dst[i * 4 + 1] = local.green[i];
				dst[i * 4 + 2] = local.blue[i];
				dst[i * 4 + 3] = 0xFFFF;
			}
			m_ctx->Unmap(m_gammaTex, 0);
		}
	}
	return !identity;
}

static inline void PumpSentMessagesIfOwner(HWND hwnd)
{
	if (hwnd && GetWindowThreadProcessId(hwnd, nullptr) == GetCurrentThreadId()) {
		MSG msg;
		// Deliver incoming cross-thread SendMessage() calls (e.g. DXGI Present() on Win10)
		// without removing queued input or re-entering the game's message loop.
		PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
	}
}

static inline void WaitCvPumpSent(CONDITION_VARIABLE *cv, CRITICAL_SECTION *cs, HWND hwnd)
{
	if (!SleepConditionVariableCS(cv, cs, 2)) {
		if (hwnd && GetWindowThreadProcessId(hwnd, nullptr) == GetCurrentThreadId()) {
			LeaveCriticalSection(cs);
			MSG msg;
			PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
			EnterCriticalSection(cs);
		}
	}
}

void D3D11Presenter::WaitForSlot(int slot)
{
	if (!m_asyncCsInit || slot < 0 || slot >= kNumSlots) return;
	EnterCriticalSection(&m_asyncCs);
	while (m_slotBusy[slot] && !m_stopThread)
		WaitCvPumpSent(&m_cvDone, &m_asyncCs, m_hwnd);
	LeaveCriticalSection(&m_asyncCs);
	if (m_queueDevice) {
		while (WaitForSingleObject(m_slotReady[slot], 10) == WAIT_TIMEOUT) {
			PumpSentMessagesIfOwner(m_hwnd);
			if (FAILED(m_dev->GetDeviceRemovedReason())) break;
		}
	}
}

void D3D11Presenter::WaitForSlotCpu(int slot)
{
	if (!m_asyncCsInit || slot < 0 || slot >= kNumSlots) return;
	EnterCriticalSection(&m_asyncCs);
	while (m_slotBusy[slot] && !m_stopThread)
		WaitCvPumpSent(&m_cvDone, &m_asyncCs, m_hwnd);
	LeaveCriticalSection(&m_asyncCs);
}

bool D3D11Presenter::CanShareRenderTargets() const
{
	return m_thread && m_slotQuery[0] && m_slotQuery[1];
}

void D3D11Presenter::WaitSubmitIdle()
{
	if (!m_asyncCsInit || !m_thread) return;
	EnterCriticalSection(&m_asyncCs);
	while ((m_queued.slot >= 0 || m_inFlight || m_syncPending) && !m_stopThread)
		WaitCvPumpSent(&m_cvDone, &m_asyncCs, m_hwnd);
	LeaveCriticalSection(&m_asyncCs);
}

void D3D11Presenter::DrainAsync()
{
	if (!m_asyncCsInit) return;
	EnterCriticalSection(&m_asyncCs);
	while ((m_queued.slot >= 0 || m_inFlight || m_syncPending) && !m_stopThread)
		WaitCvPumpSent(&m_cvDone, &m_asyncCs, m_hwnd);
	LeaveCriticalSection(&m_asyncCs);
	if (m_queueDevice)
		for (int slot = 0; slot < kNumSlots; ++slot) WaitForSlot(slot);
}

void D3D11Presenter::RunOnRenderThread(RenderThreadFn fn, void *user)
{
	if (!fn || !m_ctx) return;
	if (!m_thread || !m_asyncCsInit) {
		fn(user, m_ctx);
		return;
	}
	EnterCriticalSection(&m_asyncCs);
	while ((m_queued.slot >= 0 || m_inFlight || m_syncPending) && !m_stopThread)
		WaitCvPumpSent(&m_cvDone, &m_asyncCs, m_hwnd);
	if (m_stopThread) {
		LeaveCriticalSection(&m_asyncCs);
		return;
	}
	m_syncFn = fn;
	m_syncUser = user;
	m_syncPending = true;
	WakeConditionVariable(&m_cvWork);
	while (m_syncPending && !m_stopThread)
		WaitCvPumpSent(&m_cvDone, &m_asyncCs, m_hwnd);
	LeaveCriticalSection(&m_asyncCs);
}

void D3D11Presenter::SubmitFrame(int slot, uint64_t frameId, bool async, bool isMinimized,
                                 int64_t inputSampleQpc, bool hasDepth,
                                 const FrameCameraParams *cam, bool frontEnd,
                                 PrePresentFn prePresent, void *prePresentUser,
                                 bool needGpuSlotFence,
                                 double targetFps, int64_t targetPresentQpc)
{
	if (!m_swapChain || slot < 0 || slot >= kNumSlots || !m_sharedTex[slot])
		return;
	const bool skipPresent = isMinimized || !m_backBuffer || !m_backBufferRtv;
	if (skipPresent) {
		m_lastPresentQpc.QuadPart = 0;
		InterlockedExchange(&m_noTearFrames, 3);
	}

	if (skipPresent && !prePresent) {
		if (isMinimized && g_cfg.bgFpsLimit <= 0)
			Sleep(16);
		return;
	}

	QueuedFrame qf = {};
	qf.frontEnd         = frontEnd;
	qf.slot             = slot;
	qf.frameId          = frameId;
	qf.inputQpc         = inputSampleQpc;
	qf.targetFps        = targetFps;
	qf.targetPresentQpc = targetPresentQpc;
	qf.hasDepth         = hasDepth;
	qf.skipPresent      = skipPresent;
	qf.needGpuSlotFence = needGpuSlotFence;
	qf.prePresent       = prePresent;
	qf.prePresentUser   = prePresentUser;
	if (cam) qf.cam = *cam;

	if (async && m_thread) {
		EnterCriticalSection(&m_asyncCs);
		while ((m_queued.slot >= 0 || m_syncPending) && !m_stopThread)
			WaitCvPumpSent(&m_cvDone, &m_asyncCs, m_hwnd);
		if (m_stopThread) {
			LeaveCriticalSection(&m_asyncCs);
			return;
		}
		m_slotBusy[slot] = true;
		if (needGpuSlotFence && m_queueDevice && !skipPresent) ResetEvent(m_slotReady[slot]);
		m_queued = qf;
		WakeConditionVariable(&m_cvWork);
		LeaveCriticalSection(&m_asyncCs);
	} else {
		WaitSubmitIdle();
		if (needGpuSlotFence && m_queueDevice && !skipPresent) ResetEvent(m_slotReady[slot]);
		if (!qf.skipPresent) {
			m_reflex.BeginGpuWork(qf.frameId, qf.inputQpc);
			if (qf.prePresent)
				m_reflex.MarkFrame(qf.frameId, RM_RENDERSUBMIT_START);
		}
		const PrePresentResult pre = qf.prePresent ? qf.prePresent(qf.prePresentUser, qf.slot, m_ctx, qf.cam) : PrePresentResult{};
		if (!qf.skipPresent)
			PresentSlotOnD3D11(qf, pre);
	}
	if (isMinimized && g_cfg.bgFpsLimit <= 0)
		Sleep(16);
}

static void RunSyncFnCpp(D3D11Presenter::RenderThreadFn fn, void *user, ID3D11DeviceContext *ctx)
{
	try {
		fn(user, ctx);
	} catch (const std::exception &e) {
		Log("D3D11: RenderThread sync C++ exception: %s", e.what());
	} catch (...) {
		Log("D3D11: RenderThread sync unknown C++ exception");
	}
}

static void RunSyncFnGuarded(D3D11Presenter::RenderThreadFn fn, void *user, ID3D11DeviceContext *ctx)
{
	DWORD excCode = 0;
	void *excAddr = nullptr;
	__try {
		RunSyncFnCpp(fn, user, ctx);
	} __except (excCode = GetExceptionCode(),
	            excAddr = GetExceptionInformation()->ExceptionRecord->ExceptionAddress,
	            EXCEPTION_EXECUTE_HANDLER) {
		Log("D3D11: RenderThread sync SEH exception 0x%08lX at %p", excCode, excAddr);
	}
}

struct FrameRunArgs {
	D3D11Presenter::PrePresentFn prePresent;
	void                        *prePresentUser;
	int                          slot;
	uint64_t                     frameId;
	ID3D11DeviceContext         *ctx;
	const FrameCameraParams     *cam;
	PrePresentResult             pre;
};

static void RunFramePrePresentCpp(FrameRunArgs *a)
{
	try {
		if (a->prePresent)
			a->pre = a->prePresent(a->prePresentUser, a->slot, a->ctx, *a->cam);
	} catch (const std::exception &e) {
		Log("D3D11: RenderThread frame C++ exception (slot=%d, frame=%llu): %s",
		    a->slot, (unsigned long long)a->frameId, e.what());
	} catch (...) {
		Log("D3D11: RenderThread frame unknown C++ exception (slot=%d, frame=%llu)",
		    a->slot, (unsigned long long)a->frameId);
	}
}

static void RunFramePrePresentGuarded(FrameRunArgs *a)
{
	DWORD excCode = 0;
	void *excAddr = nullptr;
	__try {
		RunFramePrePresentCpp(a);
	} __except (excCode = GetExceptionCode(),
	            excAddr = GetExceptionInformation()->ExceptionRecord->ExceptionAddress,
	            EXCEPTION_EXECUTE_HANDLER) {
		Log("D3D11: RenderThread frame SEH exception 0x%08lX at %p (slot=%d, frame=%llu)",
		    excCode, excAddr, a->slot, (unsigned long long)a->frameId);
	}
}

DWORD WINAPI D3D11Presenter::PresentThreadProc(LPVOID param)
{
	static_cast<D3D11Presenter *>(param)->ThreadLoop();
	return 0;
}

void D3D11Presenter::ThreadLoop()
{
	HANDLE mmcss = SchedulerRegisterGamesThread();
	for (;;) {
		QueuedFrame qf;
		RenderThreadFn syncFn = nullptr;
		void *syncUser = nullptr;

		EnterCriticalSection(&m_asyncCs);
		while (m_queued.slot < 0 && !m_syncPending && !m_stopThread)
			SleepConditionVariableCS(&m_cvWork, &m_asyncCs, INFINITE);
		if (m_stopThread) {
			LeaveCriticalSection(&m_asyncCs);
			SchedulerUnregisterGamesThread(mmcss);
			return;
		}
		if (m_syncPending) {
			syncFn = m_syncFn;
			syncUser = m_syncUser;
		} else {
			qf = m_queued;
			m_queued.slot = -1;
			m_inFlight = true;
		}
		LeaveCriticalSection(&m_asyncCs);

		if (syncFn) {
			RunSyncFnGuarded(syncFn, syncUser, m_ctx);
			EnterCriticalSection(&m_asyncCs);
			m_syncFn = nullptr;
			m_syncUser = nullptr;
			m_syncPending = false;
			WakeAllConditionVariable(&m_cvDone);
			LeaveCriticalSection(&m_asyncCs);
			continue;
		}

		if (!qf.skipPresent) {
			m_reflex.BeginGpuWork(qf.frameId, qf.inputQpc);
			if (qf.prePresent)
				m_reflex.MarkFrame(qf.frameId, RM_RENDERSUBMIT_START);
		}
		FrameRunArgs fra = { qf.prePresent, qf.prePresentUser, qf.slot, qf.frameId, m_ctx, &qf.cam, {} };
		RunFramePrePresentGuarded(&fra);
		if (!qf.skipPresent)
			PresentSlotOnD3D11(qf, fra.pre);

		EnterCriticalSection(&m_asyncCs);
		m_slotBusy[qf.slot] = false;
		m_inFlight = false;
		WakeAllConditionVariable(&m_cvDone);
		LeaveCriticalSection(&m_asyncCs);
	}
}

void D3D11Presenter::RenderHudOverlay()
{
	if (!m_hudVS || !m_hudPS || !m_hudLayout || !m_hudCB || !m_hudVB || !m_fontSrv)
		return;

	DWORD now = GetTickCount();
	if (!m_hudLine[0] || (now - m_lastHudUpdateTick) >= 250) {
		m_lastHudUpdateTick = now;
		ReflexStats rs = m_reflex.GetStats();
		float emaMs = LoadAtomicFloat(&m_emaFrameMsBits);
		float fps = (emaMs > 0.01f) ? (1000.0f / emaMs) : 0.0f;
		float low1Fps = fps;
		if (m_frameTimeCount >= 4) {
			const int n = m_frameTimeCount;
			float sorted[kFrameHistCap];
			memcpy(sorted, m_frameTimesMs, (size_t)n * sizeof(float));
			std::sort(sorted, sorted + n, [](float a, float b) { return a > b; });
			const int k = (n + 99) / 100;
			float sumSlow = 0.0f;
			for (int i = 0; i < k; ++i) sumSlow += sorted[i];
			float avgSlowMs = sumSlow / (float)k;
			if (avgSlowMs > 0.01f) {
				low1Fps = 1000.0f / avgSlowMs;
				if (low1Fps > fps && fps > 0.0f) low1Fps = fps;
			}
		}
		const char *tag = m_reflex.ShortHudTag();
		if (rs.valid && rs.pcLatMs > 0.05f) {
			snprintf(m_hudLine, sizeof(m_hudLine), "%.0f FPS  1%% LOW %.0f  %.1fMS  LAT %.1fMS  %s",
				fps, low1Fps, emaMs, rs.pcLatMs, tag);
		} else {
			snprintf(m_hudLine, sizeof(m_hudLine), "%.0f FPS  1%% LOW %.0f  %.1fMS  %s",
				fps, low1Fps, emaMs, tag);
		}
	}
	int len = (int)strlen(m_hudLine);
	if (len <= 0) return;
	if (len > 90) len = 90;

	D3D11_MAPPED_SUBRESOURCE ms = {};
	if (FAILED(m_ctx->Map(m_hudVB, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms)))
		return;

	auto *verts = (HudVertex *)ms.pData;
	int vCount = 0;
	const float scale = ((float)len * 12.0f > (float)m_swapW - 16.0f) ? 1.0f : 2.0f;
	const float cellW = 6.0f * scale;
	const float glyphW = 5.0f * scale;
	const float glyphH = 7.0f * scale;
	constexpr float invAtlasW = 1.0f / (64.0f * 6.0f);
	constexpr float invAtlasH = 1.0f / 8.0f;

	auto emitQuad = [&](float x, float y, int glyphIdx, float r, float g, float b, float a) {
		if (vCount + 6 > kHudMaxVerts) return;
		float u0 = (glyphIdx * 6.0f) * invAtlasW;
		float u1 = (glyphIdx * 6.0f + 5.0f) * invAtlasW;
		verts[vCount++] = { x,          y,          u0, 0.0f,           r, g, b, a };
		verts[vCount++] = { x + glyphW, y,          u1, 0.0f,           r, g, b, a };
		verts[vCount++] = { x,          y + glyphH, u0, 7.0f * invAtlasH, r, g, b, a };
		verts[vCount++] = { x + glyphW, y,          u1, 0.0f,           r, g, b, a };
		verts[vCount++] = { x + glyphW, y + glyphH, u1, 7.0f * invAtlasH, r, g, b, a };
		verts[vCount++] = { x,          y + glyphH, u0, 7.0f * invAtlasH, r, g, b, a };
	};

	const float kOutOff[4][2] = { { -1.0f, 0.0f }, { 1.0f, 0.0f }, { 0.0f, -1.0f }, { 0.0f, 1.0f } };
	const float totalW = len * cellW - scale;
	const float startX = floorf(((float)m_swapW - totalW) * 0.5f);
	const float startY = floorf((float)m_swapH - glyphH - 12.0f);

	for (int o = 0; o < 4; ++o) {
		for (int i = 0; i < len; ++i) {
			unsigned char c = (unsigned char)m_hudLine[i];
			if (c >= 'a' && c <= 'z') c = (unsigned char)(c - 32);
			if (c <= 32 || c > 95) continue;
			emitQuad(startX + i * cellW + kOutOff[o][0], startY + kOutOff[o][1], c - 32, 0.0f, 0.0f, 0.0f, 0.88f);
		}
	}
	for (int i = 0; i < len; ++i) {
		unsigned char c = (unsigned char)m_hudLine[i];
		if (c >= 'a' && c <= 'z') c = (unsigned char)(c - 32);
		if (c <= 32 || c > 95) continue;
		float r = 0.76f, g = 0.80f, b = 0.84f;
		const bool isPctPrefix = (c == '1' && (i + 1) < len && m_hudLine[i + 1] == '%');
		if (!isPctPrefix && ((c >= '0' && c <= '9') || c == '.')) {
			r = 0.96f; g = 0.97f; b = 0.98f;
		}
		emitQuad(startX + i * cellW, startY, c - 32, r, g, b, 0.98f);
	}

	m_ctx->Unmap(m_hudVB, 0);
	if (vCount == 0) return;

	if (SUCCEEDED(m_ctx->Map(m_hudCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
		auto *cb = (HudCBData *)ms.pData;
		cb->invSwapW = 1.0f / (float)m_swapW;
		cb->invSwapH = 1.0f / (float)m_swapH;
		cb->pad[0] = cb->pad[1] = 0.0f;
		m_ctx->Unmap(m_hudCB, 0);
	}

	D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)m_swapW, (float)m_swapH, 0.0f, 1.0f };
	UINT stride = sizeof(HudVertex), offset = 0;
	m_ctx->OMSetRenderTargets(1, &m_backBufferRtv, nullptr);
	m_ctx->RSSetViewports(1, &vp);
	m_ctx->RSSetState(m_rsNoCull);
	m_ctx->OMSetBlendState(m_bsAlpha, nullptr, 0xFFFFFFFF);
	m_ctx->OMSetDepthStencilState(m_dsOff, 0);
	m_ctx->IASetInputLayout(m_hudLayout);
	m_ctx->IASetVertexBuffers(0, 1, &m_hudVB, &stride, &offset);
	m_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	m_ctx->VSSetShader(m_hudVS, nullptr, 0);
	m_ctx->VSSetConstantBuffers(0, 1, &m_hudCB);
	m_ctx->PSSetShader(m_hudPS, nullptr, 0);
	m_ctx->PSSetSamplers(0, 1, &m_smpPoint);
	m_ctx->PSSetShaderResources(0, 1, &m_fontSrv);
	m_ctx->Draw((UINT)vCount, 0);

	ID3D11ShaderResourceView *nullSrv = nullptr;
	m_ctx->PSSetShaderResources(0, 1, &nullSrv);
}

void D3D11Presenter::PresentSlotOnD3D11(const QueuedFrame &qf, const PrePresentResult &pre)
{
	const int slot = qf.slot;
	if (!m_swapChain || !m_backBuffer || slot < 0 || slot >= kNumSlots || !m_sharedTex[slot]) {
		m_reflex.EndGpuWork();
		if (qf.needGpuSlotFence && m_queueDevice && slot >= 0 && slot < kNumSlots && m_slotReady[slot])
			SetEvent(m_slotReady[slot]);
		return;
	}
	const bool prof = ProfIsActive();
	const int64_t tPostStart = prof ? ProfQpcNow() : 0;

	LONG seq = InterlockedCompareExchange(&g_cfgSeq, 0, 0);
	if (seq != m_appliedCfgSeq) {
		m_appliedCfgSeq = seq;
		m_reflex.ApplyMode(g_cfg.reflex);
	}

	m_activeDepthSrv = (pre.useDirectDepth && m_directDepthSrv[slot]) ? m_directDepthSrv[slot] : m_sharedDepthSrv[slot];
	if (g_cfg.hizCull && qf.hasDepth && qf.cam.hasViewProj && !qf.cam.inInterior && !qf.frontEnd && m_hizCS && m_activeDepthSrv) {
		DispatchHiZCapture(qf.frameId, qf.cam);
	} else {
		HiZInvalidate();
	}

	const bool gammaActive = UploadGammaIfDirty();
	const bool needScale   = (m_gameW != m_swapW || m_gameH != m_swapH);

	if (!gammaActive && !needScale) {
		m_ctx->CopyResource(m_backBuffer, m_sharedTex[slot]);
	} else {
		D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)m_swapW, (float)m_swapH, 0.0f, 1.0f };
		bool usePoint = false;
		bool needBars = false;
		ComputeDisplayViewport(m_gameW, m_gameH, m_swapW, m_swapH, g_cfg.scaling,
		                       vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height,
		                       &usePoint, &needBars);
		if (needBars) {
			const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
			m_ctx->ClearRenderTargetView(m_backBufferRtv, black);
		}
		ID3D11SamplerState *smps[2] = { usePoint ? m_smpPoint : m_smpLinear, m_smpLinear };
		ID3D11ShaderResourceView *srvs[2] = { m_sharedSrv[slot], m_gammaSrv };
		m_ctx->OMSetRenderTargets(1, &m_backBufferRtv, nullptr);
		m_ctx->RSSetViewports(1, &vp);
		m_ctx->RSSetState(m_rsNoCull);
		m_ctx->OMSetBlendState(m_bsOpaque, nullptr, 0xFFFFFFFF);
		m_ctx->OMSetDepthStencilState(m_dsOff, 0);
		m_ctx->IASetInputLayout(nullptr);
		m_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		m_ctx->VSSetShader(m_blitVS, nullptr, 0);
		m_ctx->PSSetShader((gammaActive && m_blitGammaPS && m_gammaSrv) ? m_blitGammaPS : m_simpleBlitPS, nullptr, 0);
		m_ctx->PSSetSamplers(0, 2, smps);
		m_ctx->PSSetShaderResources(0, 2, srvs);
		m_ctx->Draw(3, 0);
		ID3D11ShaderResourceView *nullSrvs[2] = {};
		m_ctx->PSSetShaderResources(0, 2, nullSrvs);
	}

	if (qf.needGpuSlotFence && m_slotQuery[slot])
		m_ctx->End(m_slotQuery[slot]);
	const bool signaledByGpu = !qf.needGpuSlotFence ||
	                           (m_queueDevice && SUCCEEDED(m_queueDevice->EnqueueSetEvent(m_slotReady[slot])));

	if (g_cfg.overlay)
		RenderHudOverlay();

	{
		float emaMs = LoadAtomicFloat(&m_emaFrameMsBits);
		float fps = (emaMs > 0.01f) ? (1000.0f / emaMs) : 0.0f;
		MenuRenderD3D11(m_ctx, m_backBufferRtv, m_swapW, m_swapH, fps, emaMs);
	}

	m_reflex.EndGpuWork();
	m_reflex.MarkFrame(qf.frameId, RM_RENDERSUBMIT_END);

	const int64_t tPostEnd = prof ? ProfQpcNow() : 0;
	if (qf.targetPresentQpc > 0 && qf.targetFps > 0.5)
		m_pacer.PacePresent(qf.targetPresentQpc, qf.inputQpc, qf.targetFps);
	const int64_t tPres0 = prof ? ProfQpcNow() : 0;
	if (prof && tPres0 > tPostEnd)
		ProfSlot(slot).paceMs += ProfTicksToMs(tPres0 - tPostEnd);

	const UINT syncInterval = g_cfg.vsync ? 1u : 0u;
	// On the first 2-3 frames after swapchain creation, ResizeBuffers, or Alt+Tab restore from
	// minimize/occlusion, present without ALLOW_TEARING so DWM/MPO completes flip-surface handoff
	// cleanly (fixes black screen after Alt+Tab on NVIDIA/AMD).
	LONG noTear = InterlockedCompareExchange(&m_noTearFrames, 0, 0);
	const bool suppressTear = (noTear > 0);
	if (noTear > 0) InterlockedCompareExchange(&m_noTearFrames, noTear - 1, noTear);
	UINT flags = (!syncInterval && m_tearingSupported && !suppressTear) ? DXGI_PRESENT_ALLOW_TEARING : 0u;
	m_reflex.MarkFrame(qf.frameId, RM_PRESENT_START);
	InterlockedExchange(&m_presentInFlight, 1);
	HRESULT hr = m_swapChain->Present(syncInterval, flags);
	if (hr == DXGI_ERROR_INVALID_CALL && flags != 0) {
		flags = 0;
		hr = m_swapChain->Present(0, 0);
	}
	InterlockedExchange(&m_presentInFlight, 0);
	m_reflex.MarkFrame(qf.frameId, RM_PRESENT_END);
	LARGE_INTEGER nowQpc = {};
	QueryPerformanceCounter(&nowQpc);
	const int64_t tPres1 = prof ? nowQpc.QuadPart : 0;
	m_ctx->ClearState();
	if (hr == DXGI_STATUS_OCCLUDED) {
		InterlockedExchange(&m_noTearFrames, 3);
		if (!g_cfg.vsync) Sleep(16);
	}
	if (hr == S_OK && !suppressTear && m_lastSyncInterval != syncInterval) {
		m_lastSyncInterval = syncInterval;
		Log("DXGI: Present sync interval=%u tearing=%d", syncInterval, flags != 0 ? 1 : 0);
	}
	m_reflex.OnPresentFinished();
	if (qf.needGpuSlotFence && !signaledByGpu) {
		if (m_slotQuery[slot]) {
			BOOL done = FALSE;
			while (m_ctx->GetData(m_slotQuery[slot], &done, sizeof(done), 0) == S_FALSE)
				SwitchToThread();
		}
		if (m_queueDevice && m_slotReady[slot]) SetEvent(m_slotReady[slot]);
	}

	if ((hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) && !m_deviceLostLogged) {
		m_deviceLostLogged = true;
		const HRESULT reason = m_dev ? m_dev->GetDeviceRemovedReason() : E_FAIL;
		Log("DXGI: Present device removed (hr=0x%08lX, reason=0x%08lX)", hr, reason);
	}

	float lastDtMs = 0.0f;
	if (m_lastPresentQpc.QuadPart > 0 && m_qpcFreq.QuadPart > 0) {
		float dtMs = (float)((double)(nowQpc.QuadPart - m_lastPresentQpc.QuadPart) * 1000.0 / (double)m_qpcFreq.QuadPart);
		if (dtMs > 0.05f && dtMs < 500.0f) {
			lastDtMs = dtMs;
			float prev = LoadAtomicFloat(&m_emaFrameMsBits);
			float next = (prev <= 0.01f) ? dtMs : (prev * 0.92f + dtMs * 0.08f);
			StoreAtomicFloat(&m_emaFrameMsBits, next);
			m_frameTimesMs[m_frameTimeIdx] = dtMs;
			m_frameTimeIdx = (m_frameTimeIdx + 1) % kFrameHistCap;
			if (m_frameTimeCount < kFrameHistCap) ++m_frameTimeCount;
		}
	}
	m_lastPresentQpc = nowQpc;
	if (prof) {
		auto &ps = ProfSlot(slot);
		ps.postMs = ProfTicksToMs(tPostEnd - tPostStart);
		ps.presMs = ProfTicksToMs(tPres1 - tPres0);
		ReflexStats rs = m_reflex.GetStats();
		ps.gpuMs   = rs.gpuMs;
		ps.pcLatMs = rs.pcLatMs;
		DXGI_FRAME_STATISTICS statistics = {};
		if (hr == S_OK && SUCCEEDED(m_swapChain->GetFrameStatistics(&statistics))) {
			ps.displayPresentCount = statistics.PresentCount;
			ps.displayRefreshCount = statistics.PresentRefreshCount;
		}
		if (lastDtMs > 0.0f)
			ProfOnFrameComplete(slot, qf.frameId, lastDtMs);
		ProfResetSlotRender(slot);
	}

	m_reflex.PollTelemetry();
}

DisplayTelemetry D3D11Presenter::SnapshotTelemetry(bool realBB, UINT refreshHz) const
{
	DisplayTelemetry t = {};
	ReflexStats rs = m_reflex.GetStats();
	float emaMs = LoadAtomicFloat(&m_emaFrameMsBits);
	t.frameTimeMs   = emaMs;
	t.fps           = (emaMs > 0.01f) ? (1000.0f / emaMs) : 0.0f;
	t.pcLatMs       = rs.pcLatMs;
	t.gpuMs         = rs.gpuMs;
	t.osQueueMs     = rs.osQueueMs;
	t.reflexOn      = m_reflex.Active();
	t.gameSleep     = rs.gameSleep;
	t.iFlip         = rs.iFlip;
	t.vrr           = rs.vrr;
	t.tearing       = m_tearingSupported;
	t.asyncOn       = g_cfg.asyncPresent && (m_thread != nullptr);
	t.realBB        = realBB;
	t.lowLatBackend = m_reflex.BackendName();
	t.gameW         = m_gameW;
	t.gameH         = m_gameH;
	t.swapW         = m_swapW;
	t.swapH         = m_swapH;
	t.refreshHz     = refreshHz;
	return t;
}
