// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
#pragma once

#include <windows.h>
#include <d3d9.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <stdint.h>

#include "nvapi_reflex.h"
#include "hiz_culler.h"
#include "../core/config.h"
#include "../core/frame_pacer.h"

void ComputeDisplayViewport(UINT gameW, UINT gameH, UINT swapW, UINT swapH, ScalingMode mode,
                            float &vpX, float &vpY, float &vpW, float &vpH,
                            bool *usePointOut = nullptr, bool *needBarsOut = nullptr);

struct GtaPointLight {
	float pos[3]    = {};
	float radius    = 0.0f;
	float dir[3]    = {};
	float type      = 0.0f; // 0=CPointLight omni, 1=CPointLight spot, 2=CCorona streetlamp/headlight/taillight
	float color[3]  = {};
	float intensity = 0.0f;
};

struct FrameCameraParams {
	static constexpr int kMaxLights = 64;

	float nearZ         = 0.9f;
	float farZ          = 1000.0f;
	float projScaleX    = 0.0f;
	float projScaleY    = 1.428f;
	float projA         = 0.0f;
	float projB         = 0.0f;
	float viewMat[16]        = {};
	float projMat[16]        = {};
	float viewProj[16]       = {};
	float invViewProjRel[16] = {}; // Camera-relative inv(V_rot * P) in double -> ZERO float32 cancellation stripes!
	float camPos[3]          = {};
	float playerPos[3]       = {}; // Live local player/vehicle world position for 360 HDR cubemap probe!
	float sunDir[3]          = { 0.3f, 0.5f, 0.8f };
	float skyTop[3]          = { 0.35f, 0.55f, 0.85f };
	float skyBot[3]          = { 0.65f, 0.78f, 0.92f };
	float clockHours         = 12.0f;
	int   oldWeather         = 0;
	int   newWeather         = 0;
	float weatherInterp      = 0.0f;
	float rain               = 0.0f;
	float wetRoads           = 0.0f;
	float wind               = 0.0f;
	float heatHaze           = 0.0f;
	float fogStart           = 10.0f;
	float waterLevel         = 0.0f;
	float underWater         = 0.0f;
	float timeSec            = 0.0f;
	int   numLights          = 0;
	GtaPointLight lights[kMaxLights] = {};
	bool  hasViewProj        = false;
	bool  hasInvViewProjRel  = false;
	bool  hasPlayerPos       = false;
	bool  customWeather      = false; // True when SA-MP weather ID >= 23 (use live CColourSet sky/fog)
	bool  inInterior         = false;
	bool  sheltered          = false; // GTA:SA CCullZones::CamNoRain() (roofs, bridges, tunnels, overpasses)
};

struct PrePresentResult {
	bool useDirectDepth = false;
};

class D3D11Presenter {
public:
	static constexpr int kNumSlots = 2;
	using PrePresentFn   = PrePresentResult (*)(void *user, int slot, ID3D11DeviceContext *ctx, const FrameCameraParams &cam);
	using RenderThreadFn = void (*)(void *user, ID3D11DeviceContext *ctx);

	bool Init(HWND hwnd, UINT swapW, UINT swapH, LUID adapterLuid, bool hasLuid);
	void Shutdown();

	ID3D11Device *Device() const { return m_dev; }

	bool BindSharedTextures(const HANDLE colorHandles[kNumSlots],
	                        const HANDLE depthHandles[kNumSlots],
	                        UINT gameW, UINT gameH);
	bool BindNativeTextures(ID3D11Texture2D *const colorTex[kNumSlots],
	                        ID3D11ShaderResourceView *const colorSrv[kNumSlots],
	                        ID3D11Texture2D *const depthTex[kNumSlots],
	                        ID3D11ShaderResourceView *const depthSrv[kNumSlots],
	                        UINT gameW, UINT gameH,
	                        ID3D11ShaderResourceView *const depthDirectSrv[kNumSlots] = nullptr);
	void UnbindSharedTextures();
	bool ResizeSwapChain(UINT swapW, UINT swapH, bool forceResize = false);

	void WaitForSlot(int slot);
	void WaitForSlotCpu(int slot);
	void WaitSubmitIdle();
	bool IsPresentInFlight() const { return InterlockedCompareExchange(&m_presentInFlight, 0, 0) != 0; }
	bool CanShareRenderTargets() const;
	void SubmitFrame(int slot, uint64_t frameId, bool async, bool isMinimized = false,
	                 int64_t inputSampleQpc = 0, bool hasDepth = false,
	                 const FrameCameraParams *cam = nullptr, bool frontEnd = false,
	                 PrePresentFn prePresent = nullptr, void *prePresentUser = nullptr,
	                 bool needGpuSlotFence = true,
	                 double targetFps = 0.0, int64_t targetPresentQpc = 0);
	void RunOnRenderThread(RenderThreadFn fn, void *user);
	void DrainAsync();
	void NotifyWindowRestored() { InterlockedExchange(&m_noTearFrames, 3); }

	void SetGammaRamp(const D3DGAMMARAMP &ramp);
	DisplayTelemetry SnapshotTelemetry(bool realBB, UINT refreshHz) const;

	NvReflex   &Reflex() { return m_reflex; }
	FramePacer &Pacer()  { return m_pacer; }
	UINT SwapWidth() const  { return m_swapW; }
	UINT SwapHeight() const { return m_swapH; }

private:
	struct QueuedFrame {
		int               slot = -1;
		uint64_t          frameId = 0;
		int64_t           inputQpc = 0;
		double            targetFps = 0.0;
		int64_t           targetPresentQpc = 0;
		bool              hasDepth = false;
		bool              frontEnd = false;
		bool              skipPresent = false;
		bool              needGpuSlotFence = true;
		PrePresentFn      prePresent = nullptr;
		void             *prePresentUser = nullptr;
		FrameCameraParams cam = {};
	};

	static DWORD WINAPI PresentThreadProc(LPVOID param);
	void ThreadLoop();
	void PresentSlotOnD3D11(const QueuedFrame &qf, const PrePresentResult &pre);

	bool CreateBlitPipeline();
	bool CreateHiZPipeline();
	void ReleaseHiZPipeline();
	void DispatchHiZCapture(uint64_t frameId, const FrameCameraParams &cam);
	bool CreateHudPipeline();
	bool AcquireBackBuffer();
	void ReleaseBackBuffer();
	bool UploadGammaIfDirty();
	void RenderHudOverlay();

	HWND                      m_hwnd = nullptr;
	mutable volatile LONG     m_presentInFlight = 0;
	ID3D11Device             *m_dev = nullptr;
	ID3D11DeviceContext      *m_ctx = nullptr;
	IDXGIFactory5            *m_factory = nullptr;
	IDXGISwapChain1          *m_swapChain = nullptr;
	DXGI_FORMAT               m_swapFormat = DXGI_FORMAT_B8G8R8A8_UNORM;

	ID3D11Texture2D          *m_backBuffer = nullptr;
	ID3D11RenderTargetView   *m_backBufferRtv = nullptr;

	ID3D11Texture2D          *m_sharedTex[kNumSlots] = {};
	ID3D11ShaderResourceView *m_sharedSrv[kNumSlots] = {};
	ID3D11Texture2D          *m_sharedDepthTex[kNumSlots] = {};
	ID3D11ShaderResourceView *m_sharedDepthSrv[kNumSlots] = {};
	ID3D11ShaderResourceView *m_directDepthSrv[kNumSlots] = {};
	ID3D11ShaderResourceView *m_activeDepthSrv = nullptr;

	ID3D11VertexShader       *m_blitVS = nullptr;
	ID3D11PixelShader        *m_simpleBlitPS = nullptr;
	ID3D11PixelShader        *m_blitGammaPS = nullptr;
	ID3D11SamplerState       *m_smpLinear = nullptr;
	ID3D11SamplerState       *m_smpPoint = nullptr;
	ID3D11RasterizerState    *m_rsNoCull = nullptr;
	ID3D11BlendState         *m_bsOpaque = nullptr;
	ID3D11BlendState         *m_bsAlpha = nullptr;
	ID3D11DepthStencilState  *m_dsOff = nullptr;
	ID3D11Texture1D          *m_gammaTex = nullptr;
	ID3D11ShaderResourceView *m_gammaSrv = nullptr;
	UINT                      m_lastSyncInterval = UINT_MAX;

	// Autonomous GPU->CPU Hi-Z Occlusion Culling
	static constexpr UINT     kHiZRing = 3;
	ID3D11ComputeShader      *m_hizCS = nullptr;
	ID3D11Buffer             *m_hizCB = nullptr;
	ID3D11Texture2D          *m_hizTex = nullptr;
	ID3D11UnorderedAccessView *m_hizUav = nullptr;
	ID3D11Texture2D          *m_hizStaging[kHiZRing] = {};
	HiZFrameMeta              m_hizMeta[kHiZRing] = {};
	UINT                      m_hizWriteIdx = 0;
	UINT                      m_lastHizW = 0;
	UINT                      m_lastHizH = 0;

	// Minimal telemetry HUD overlay
	ID3D11VertexShader       *m_hudVS = nullptr;
	ID3D11PixelShader        *m_hudPS = nullptr;
	ID3D11InputLayout        *m_hudLayout = nullptr;
	ID3D11Buffer             *m_hudCB = nullptr;
	ID3D11Buffer             *m_hudVB = nullptr;
	ID3D11Texture2D          *m_fontTex = nullptr;
	ID3D11ShaderResourceView *m_fontSrv = nullptr;
	char                      m_hudLine[96] = {};
	DWORD                     m_lastHudUpdateTick = 0;

	// Gamma state (for GTA:SA native brightness slider in windowed/borderless)
	CRITICAL_SECTION          m_gammaCs = {};
	bool                      m_gammaCsInit = false;
	D3DGAMMARAMP              m_gammaRamp = {};
	bool                      m_gammaDirty = true;
	bool                      m_gammaIsIdentity = true;

	// Async presenter thread synchronization
	CRITICAL_SECTION          m_asyncCs = {};
	CONDITION_VARIABLE        m_cvWork = {};
	CONDITION_VARIABLE        m_cvDone = {};
	bool                      m_asyncCsInit = false;
	HANDLE                    m_thread = nullptr;
	bool                      m_stopThread = false;
	bool                      m_slotBusy[kNumSlots] = {};
	ID3D11Query              *m_slotQuery[kNumSlots] = {};
	IDXGIDevice2             *m_queueDevice = nullptr;
	HANDLE                    m_slotReady[kNumSlots] = {};
	QueuedFrame               m_queued = {};
	bool                      m_inFlight = false;
	RenderThreadFn            m_syncFn = nullptr;
	void                     *m_syncUser = nullptr;
	bool                      m_syncPending = false;

	static constexpr int      kFrameHistCap = 256;
	NvReflex                  m_reflex;
	FramePacer                m_pacer;
	LARGE_INTEGER             m_qpcFreq = {};
	LARGE_INTEGER             m_lastPresentQpc = {};
	volatile LONG             m_emaFrameMsBits = 0;
	float                     m_frameTimesMs[kFrameHistCap] = {};
	int                       m_frameTimeIdx = 0;
	int                       m_frameTimeCount = 0;
	LONG                      m_appliedCfgSeq = 0;
	UINT                      m_swapW = 0;
	UINT                      m_swapH = 0;
	UINT                      m_gameW = 0;
	UINT                      m_gameH = 0;
	bool                      m_tearingSupported = false;
	bool                      m_deviceLostLogged = false;
	volatile LONG             m_noTearFrames = 2;
};
