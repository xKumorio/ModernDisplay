// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
#pragma once

#include <windows.h>
#include <d3d9.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <stdint.h>
#include <string>

#include "nvapi_reflex.h"
#include "road_surface.h"
#include "hiz_culler.h"
#include "../core/config.h"
#include "../core/frame_pacer.h"

void ComputeDisplayViewport(UINT gameW, UINT gameH, UINT swapW, UINT swapH, ScalingMode mode,
                            float &vpX, float &vpY, float &vpW, float &vpH,
                            bool *usePointOut = nullptr, bool *needBarsOut = nullptr);

struct WorldPointLight {
	float posRad[4] = {}; // xyz = world position, w = range
	float colInt[4] = {}; // rgb = color, w = intensity/type
};

struct FrameCameraParams {
	float nearZ         = 0.9f;
	float farZ          = 1000.0f;
	float projScaleX    = 1.428f; // 1 / tan(fovX / 2)
	float projScaleY    = 2.539f; // 1 / tan(fovY / 2)
	float projSignX     = 1.0f;   // Sign of D3DTS_PROJECTION._11 (-1 in RenderWare/GTA SA)
	float viewMat[16]   = {};     // Row-major D3D9 View matrix
	float viewProj[16]  = {};     // Row-major D3D9 View * Projection matrix
	bool  hasViewProj   = false;
	// Live GTA:SA world atmosphere & weather (read safely in OnBefore2dStuff)
	float rain          = 0.0f;   // CWeather::Rain (0..1)
	float wetRoads      = 0.0f;   // CWeather::WetRoads (0..1)
	float weatherFog    = 0.0f;   // CWeather::Foggyness (0..1)
	float clockHours    = 12.0f;
	float cloudCoverage = 0.35f;  // CWeather::CloudCoverage (0..1)
	float fogStart      = 10.0f;  // CTimeCycle::m_CurrentColours.m_fFogStart
	float skyTop[3]     = { 0.45f, 0.65f, 0.90f };
	float skyBot[3]     = { 0.72f, 0.84f, 0.95f };
	float sunColor[3]   = { 1.00f, 0.94f, 0.84f };
	float sunDirWorld[3]= { 0.3f, 0.5f, 0.8f };
	float camPitchZ     = 0.0f;   // Camera forward world Z (-1=down, 0=horizon, +1=up)
	bool  inInterior    = false;  // CGame::currArea != 0
	bool  hasRoadGrid   = false;
	bool  hasPlanarGround = false;
	float planarGroundZ   = 0.0f;
	float actorCrop[4] = {}; // screen UV origin and extent of reflected player
	float actorGround[4] = {}; // player XYZ and reflecting plane Z
	float radarBounds[4] = {};
	uint32_t        rawPointLightCount = 0; // Live GTA CPointLights::NumLights (0..32)
	uint32_t        pointLightCount = 0;
	WorldPointLight pointLights[16] = {};
};

struct CsmShadowData {
	ID3D11ShaderResourceView *srv = nullptr;
	float lightVP[2][16] = {};
	float worldTexel[2]  = {};
	float invRes         = 0.0f;
	float splitDist[2]   = { 26.0f, 128.0f };
	bool  valid          = false;
};

struct PrePresentResult {
	bool          hudCoverage    = false;
	bool          useDirectDepth = false;
	bool          hasHudDraws    = true;
	bool          msaaActive     = false;
	bool          jitterActive   = false;
	float         jitterX        = 0.0f;
	float         jitterY        = 0.0f;
	CsmShadowData csm            = {};
	ID3D11ShaderResourceView *planarSrv = nullptr;
	float         planarGroundZ  = 0.0f;
	bool          planarValid    = false;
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
	                        const HANDLE world3dHandles[kNumSlots],
	                        const HANDLE depthHandles[kNumSlots], const HANDLE actorHandles[kNumSlots],
	                        UINT gameW, UINT gameH);
	bool BindNativeTextures(ID3D11Texture2D *const colorTex[kNumSlots],
	                        ID3D11ShaderResourceView *const colorSrv[kNumSlots],
	                        ID3D11Texture2D *const world3dTex[kNumSlots],
	                        ID3D11ShaderResourceView *const world3dSrv[kNumSlots],
	                        ID3D11Texture2D *const depthTex[kNumSlots],
	                        ID3D11ShaderResourceView *const depthSrv[kNumSlots],
	                        ID3D11Texture2D *const actorTex[kNumSlots],
	                        ID3D11ShaderResourceView *const actorSrv[kNumSlots],
	                        ID3D11ShaderResourceView *const hudWeightSrv[kNumSlots],
	                        UINT gameW, UINT gameH,
	                        ID3D11ShaderResourceView *const depthDirectSrv[kNumSlots] = nullptr,
	                        ID3D11ShaderResourceView *const matMaskSrv[kNumSlots] = nullptr);
	void UnbindSharedTextures();
	bool ResizeSwapChain(UINT swapW, UINT swapH);
	void UpdateSwapFormatIfChanged();

	// Thread-safe ping-pong submission (async when g_cfg.asyncPresent is enabled)
	void WaitForSlot(int slot);
	void WaitForSlotCpu(int slot);
	void WaitSubmitIdle();
	bool IsPresentInFlight() const { return InterlockedCompareExchange(&m_presentInFlight, 0, 0) != 0; }
	bool CanShareRenderTargets() const;
	RoadSurfaceGrid &RoadGridForSlot(int slot) { return m_roadGrids[slot]; }
	void SubmitFrame(int slot, uint64_t frameId, bool async, bool isMinimized = false,
	                 int64_t inputSampleQpc = 0, bool has3dMask = false, bool hasDepth = false,
	                 const FrameCameraParams *cam = nullptr, bool frontEnd = false,
	                 PrePresentFn prePresent = nullptr, void *prePresentUser = nullptr,
	                 bool needGpuSlotFence = true,
	                 double targetFps = 0.0, int64_t targetPresentQpc = 0);
	void RunOnRenderThread(RenderThreadFn fn, void *user);
	void DrainAsync();

	void SetGammaRamp(const D3DGAMMARAMP &ramp);
	DisplayTelemetry SnapshotTelemetry(bool realBB, UINT refreshHz) const;

	NvReflex &Reflex() { return m_reflex; }
	FramePacer &Pacer() { return m_pacer; }
	UINT SwapWidth() const { return m_swapW; }
	UINT SwapHeight() const { return m_swapH; }

private:
	struct QueuedFrame {
		int               slot = -1;
		uint64_t          frameId = 0;
		int64_t           inputQpc = 0;
		double            targetFps = 0.0;
		int64_t           targetPresentQpc = 0;
		bool              has3dMask = false;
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

	bool CreatePostPipeline();
	bool CreateAoPipeline();
	bool EnsureDepthPyramid(UINT w, UINT h);
	void ReleaseDepthPyramid();
	bool EnsureAoTargets(UINT w, UINT h, float baseMip);
	void ReleaseAoTargets();
	bool BuildDepthPyramid(int slot, const FrameCameraParams &cam);
	void RenderXeGtao(int slot, int quality, float strength, const float reProj[16], bool useHist, const FrameCameraParams &cam);
	bool CreateSsrPipeline();
	bool EnsureSsrTargets(UINT w, UINT h);
	bool EnsurePuddleTarget();
	void ReleaseSsrTargets();
	ID3D11ShaderResourceView *RenderSsr(int slot, int quality, bool use3dTex, bool rainFx, const FrameCameraParams &cam,
	                                    const double *sharedInvVpD, const float *sharedCamPosW,
	                                    ID3D11ShaderResourceView *planarSrv = nullptr, float planarGroundZ = 0.0f, bool planarValid = false);
	bool CreateSsgiPipeline();
	bool EnsureSsgiTargets(UINT w, UINT h, float depthMip);
	void ReleaseSsgiTargets();
	void RenderSsgi(int slot, bool use3dTex, const float reProj[16], bool useHist, const FrameCameraParams &cam);
	bool CreateBloomPipeline();
	bool EnsureBloomTargets(UINT w, UINT h);
	void ReleaseBloomTargets();
	void RenderBloom(int slot, bool use3dTex, bool flareOn);
	bool CreateTaaPipeline();
	bool EnsureTaaTargets(UINT w, UINT h);
	void ReleaseTaaTargets();
	void RenderTaa(int slot, bool use3dTex, bool hasSmaa, const float reProj[16], bool useHist, const FrameCameraParams &cam,
	               float jitterX, float jitterY, bool msaaActive);
	bool CreateSmaaPipeline();
	bool EnsureSmaaTargets(UINT w, UINT h);
	void ReleaseSmaaTargets();
	void RenderSmaa(int slot, int quality, bool use3dTex, bool hasDepth, ID3D11ShaderResourceView *aoSrv, const FrameCameraParams &cam);
	bool CreateWorldLightingPipeline();
	bool EnsureWorldLightingTargets(UINT w, UINT h);
	void ReleaseWorldLightingTargets();
	bool RenderWorldLighting(int slot, bool use3dTex, bool skipFullOut, float sunShadowStr, float pbrStr, float carPbrStr,
	                         float winReflStr, float skyCloudStr, float dynLightStr, float compareSplitNorm, const FrameCameraParams &cam,
	                         const double *sharedInvVpD, const float *sharedCamPosW, const CsmShadowData *csm = nullptr);
	bool CreateVolNeonPipeline();
	bool EnsureVolNeonTargets(UINT w, UINT h);
	void ReleaseVolNeonTargets();
	bool RenderVolumetricAndNeon(int slot, float sunShaftsStr, float neonGlowStr, float compareSplitNorm,
	                             const FrameCameraParams &cam, const double *sharedInvVpD, const float *sharedCamPosW,
	                             const CsmShadowData *csm = nullptr);
	void UpdateLutIfChanged();
	bool CreateHiZPipeline();
	void ReleaseHiZPipeline();
	void DispatchHiZCapture(uint64_t frameId, const FrameCameraParams &cam);
	bool CreateHudPipeline();
	bool AcquireBackBuffer();
	void ReleaseBackBuffer();
	bool UploadGammaIfDirty();
	void RenderHudOverlay(bool showTelemetry, float compareSplitPx);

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
	ID3D11Texture2D          *m_shared3dTex[kNumSlots] = {};
	ID3D11ShaderResourceView *m_shared3dSrv[kNumSlots] = {};
	ID3D11ShaderResourceView *m_hudWeightSrv[kNumSlots] = {};
	ID3D11ShaderResourceView *m_matMaskSrv[kNumSlots] = {};
	ID3D11Texture2D          *m_actorTex[kNumSlots] = {};
	ID3D11ShaderResourceView *m_actorSrv[kNumSlots] = {};
	ID3D11Texture2D          *m_sharedDepthTex[kNumSlots] = {};
	ID3D11ShaderResourceView *m_sharedDepthSrv[kNumSlots] = {};
	ID3D11ShaderResourceView *m_directDepthSrv[kNumSlots] = {};
	ID3D11ShaderResourceView *m_activeFullSrv = nullptr;
	ID3D11ShaderResourceView *m_active3dSrv = nullptr;
	ID3D11ShaderResourceView *m_activeRaw3dSrv = nullptr;
	ID3D11ShaderResourceView *m_activeDepthSrv = nullptr;
	ID3D11ShaderResourceView *m_activeMatMaskSrv = nullptr;

	// World Lighting & Atmosphere pass (Screen-Space Sun Shadows + Procedural PBR + Physical Sky/Clouds + Deferred Point Lights)
	ID3D11PixelShader        *m_worldLightPS = nullptr;
	ID3D11ShaderResourceView *m_skyLayersSrv = nullptr;
	ID3D11Buffer             *m_worldLightCB = nullptr;
	ID3D11Texture2D          *m_litFullTex = nullptr;
	ID3D11RenderTargetView   *m_litFullRtv = nullptr;
	ID3D11ShaderResourceView *m_litFullSrv = nullptr;
	ID3D11Texture2D          *m_lit3dTex = nullptr;
	ID3D11RenderTargetView   *m_lit3dRtv = nullptr;
	ID3D11ShaderResourceView *m_lit3dSrv = nullptr;
	UINT                      m_litW = 0;
	UINT                      m_litH = 0;

	// Volumetric Sun Shafts (3D CSM God-Rays) + Night Neon Emissive Glow / Radiance Bounce
	ID3D11PixelShader        *m_volShaftsPS = nullptr;
	ID3D11PixelShader        *m_volBlurPS = nullptr;
	ID3D11PixelShader        *m_neonExtractPS = nullptr;
	ID3D11PixelShader        *m_neonBlurPS = nullptr;
	ID3D11PixelShader        *m_volCompositePS = nullptr;
	ID3D11Buffer             *m_volNeonCB = nullptr;
	ID3D11Texture2D          *m_volTex[2] = {};
	ID3D11RenderTargetView   *m_volRtv[2] = {};
	ID3D11ShaderResourceView *m_volSrv[2] = {};
	ID3D11Texture2D          *m_neonTex[2] = {};
	ID3D11RenderTargetView   *m_neonRtv[2] = {};
	ID3D11ShaderResourceView *m_neonSrv[2] = {};
	ID3D11Texture2D          *m_volOut3dTex = nullptr;
	ID3D11RenderTargetView   *m_volOut3dRtv = nullptr;
	ID3D11ShaderResourceView *m_volOut3dSrv = nullptr;
	UINT                      m_volW = 0;
	UINT                      m_volH = 0;

	// Post-processing pipeline (Catmull-Rom SSAA + XeGTAO + 3D-Aware CAS + 3D LUT + Deband + Vibrance + Gamma LUT)
	ID3D11VertexShader       *m_blitVS = nullptr;
	ID3D11PixelShader        *m_simpleBlitPS = nullptr;
	ID3D11PixelShader        *m_postPS = nullptr;
	ID3D11PixelShader        *m_hudRestorePS = nullptr;
	ID3D11PixelShader        *m_hudCoveragePS = nullptr;
	bool                      m_loggedHudCoverage = false;
	UINT                      m_lastSyncInterval = UINT_MAX;
	ID3D11Buffer             *m_postCB = nullptr;
	ID3D11SamplerState       *m_smpLinear = nullptr;
	ID3D11SamplerState       *m_smpPoint = nullptr;
	ID3D11SamplerState       *m_smpPointMipLin = nullptr;
	ID3D11SamplerState       *m_smpShadowCmp = nullptr;
	ID3D11SamplerState       *m_smpEnvWrapU = nullptr;
	ID3D11RasterizerState    *m_rsNoCull = nullptr;
	ID3D11BlendState         *m_bsOpaque = nullptr;
	ID3D11BlendState         *m_bsAlpha = nullptr;
	ID3D11BlendState         *m_bsHudCoverage = nullptr;
	ID3D11DepthStencilState  *m_dsOff = nullptr;
	ID3D11Texture1D          *m_gammaTex = nullptr;
	ID3D11ShaderResourceView *m_gammaSrv = nullptr;

	// Native D3D11 XeGTAO pipeline (5-Mip Prefiltered Linear Depth Pyramid + Horizon AO + Plane-Aware Denoiser)
	static constexpr UINT     kAoDepthMips = 5;
	ID3D11PixelShader        *m_aoDepthLinPS = nullptr;
	ID3D11PixelShader        *m_aoDepthMipPS = nullptr;
	ID3D11ComputeShader      *m_depthPyrCS = nullptr;
	ID3D11Buffer             *m_depthPyrCsCB = nullptr;
	uint32_t                  m_lastDepthCsWords[4] = {};
	bool                      m_hasLastDepthCs = false;
	ID3D11UnorderedAccessView *m_aoDepthMipUav[kAoDepthMips] = {};
	ID3D11PixelShader        *m_aoPS = nullptr;
	ID3D11PixelShader        *m_aoReusePS = nullptr;
	ID3D11DepthStencilState  *m_markReused = nullptr;
	ID3D11DepthStencilState  *m_traceMissing = nullptr;
	ID3D11DepthStencilView   *m_aoStencil = nullptr;
	ID3D11Texture2D          *m_prevRawTex = nullptr;
	ID3D11RenderTargetView   *m_prevRawRtv = nullptr;
	ID3D11ShaderResourceView *m_prevRawSrv = nullptr;
	int                       m_prevRawQuality = 0;
	float                     m_prevRawStrength = 0.0f;
	ID3D11PixelShader        *m_aoDenoise2dPS = nullptr;
	ID3D11PixelShader        *m_aoBlurPS = nullptr;
	ID3D11PixelShader        *m_aoTemporalPS = nullptr;
	ID3D11PixelShader        *m_aoPedFilterPS = nullptr;
	ID3D11Buffer             *m_aoDepthCB = nullptr;
	ID3D11Buffer             *m_aoDepthMipCB[kAoDepthMips - 1] = {};
	float                     m_lastDepthLinParams[4] = {};
	bool                      m_hasLastDepthLin = false;
	ID3D11Buffer             *m_aoCB = nullptr;
	ID3D11Buffer             *m_aoBlurCB = nullptr;
	ID3D11Buffer             *m_aoBlur2dCB = nullptr;
	ID3D11Buffer             *m_aoBlurHCB = nullptr;
	ID3D11Buffer             *m_aoBlurVCB = nullptr;
	float                     m_aoBlurBaseMip = -1.0f;
	ID3D11Buffer             *m_aoTemporalCB = nullptr;
	ID3D11Texture2D          *m_aoDepthTex = nullptr;
	ID3D11ShaderResourceView *m_aoDepthSrv = nullptr;
	ID3D11RenderTargetView   *m_aoDepthMipRtv[kAoDepthMips] = {};
	ID3D11ShaderResourceView *m_aoDepthMipSrv[kAoDepthMips] = {};
	ID3D11Texture2D          *m_aoPrevDepthTex = nullptr;
	ID3D11ShaderResourceView *m_aoPrevDepthSrv = nullptr;
	UINT                      m_aoDepthW = 0;
	UINT                      m_aoDepthH = 0;
	ID3D11Texture2D          *m_aoRawTex = nullptr;
	ID3D11RenderTargetView   *m_aoRawRtv = nullptr;
	ID3D11ShaderResourceView *m_aoRawSrv = nullptr;
	ID3D11Texture2D          *m_aoTmpTex = nullptr;
	ID3D11RenderTargetView   *m_aoTmpRtv = nullptr;
	ID3D11ShaderResourceView *m_aoTmpSrv = nullptr;
	ID3D11Texture2D          *m_aoFinalTex = nullptr;
	ID3D11RenderTargetView   *m_aoFinalRtv = nullptr;
	ID3D11ShaderResourceView *m_aoFinalSrv = nullptr;
	ID3D11Texture2D          *m_aoHistTex[2] = {};
	ID3D11RenderTargetView   *m_aoHistRtv[2] = {};
	ID3D11ShaderResourceView *m_aoHistSrv[2] = {};
	ID3D11ShaderResourceView *m_aoOutputSrv = nullptr; // Points to latest temporal (or spatial) AO SRV
	double                    m_prevViewProj[16] = {};
	float                     m_prevNearZ = 0.3f;
	float                     m_prevFarZ = 1500.0f;
	bool                      m_hasPrevViewProj = false;
	int                       m_aoHistIdx = 0;
	uint32_t                  m_aoFrameIdx = 0;
	UINT                      m_aoW = 0;
	UINT                      m_aoH = 0;

	// 3D-Only SMAA 1x pipeline (Color + Depth + AO Edge Detection -> Analytical Span Area Weights)
	ID3D11PixelShader        *m_smaaEdgePS = nullptr;
	ID3D11PixelShader        *m_smaaWeightPS = nullptr;
	ID3D11Buffer             *m_smaaCB = nullptr;
	uint32_t                  m_lastSmaaWords[8] = {};
	bool                      m_hasLastSmaa = false;
	ID3D11Texture2D          *m_smaaEdgeTex = nullptr;
	ID3D11RenderTargetView   *m_smaaEdgeRtv = nullptr;
	ID3D11ShaderResourceView *m_smaaEdgeSrv = nullptr;
	ID3D11Texture2D          *m_smaaWeightTex = nullptr;
	ID3D11RenderTargetView   *m_smaaWeightRtv = nullptr;
	ID3D11ShaderResourceView *m_smaaWeightSrv = nullptr;
	UINT                      m_smaaW = 0;
	UINT                      m_smaaH = 0;

	// Screen-Space Reflections (SSR) — half-res water & rain-wet puddles + bilateral roughness blur
	ID3D11PixelShader        *m_ssrPS = nullptr;
	ID3D11PixelShader        *m_roadPuddlesPS = nullptr;
	ID3D11Texture2D          *m_roadGridTexture = nullptr;
	ID3D11ShaderResourceView *m_roadGridSrv = nullptr;
	RoadSurfaceGrid          m_roadGrids[kNumSlots];
	unsigned                 m_uploadedRoadGridRev = 0;
	ID3D11PixelShader        *m_ssrBlurPS = nullptr;
	ID3D11Buffer             *m_ssrCB = nullptr;
	ID3D11Buffer             *m_ssrBlurHCB = nullptr;
	ID3D11Buffer             *m_ssrBlurVCB = nullptr;
	ID3D11Texture2D          *m_ssrTex = nullptr;
	ID3D11RenderTargetView   *m_ssrRtv = nullptr;
	ID3D11ShaderResourceView *m_ssrSrv = nullptr;
	ID3D11Texture2D          *m_ssrTmpTex = nullptr;
	ID3D11RenderTargetView   *m_ssrTmpRtv = nullptr;
	ID3D11ShaderResourceView *m_ssrTmpSrv = nullptr;
	UINT                      m_ssrW = 0;
	UINT                      m_ssrH = 0;
	ID3D11RenderTargetView   *m_puddleRtv = nullptr;
	ID3D11ShaderResourceView *m_puddleSrv = nullptr;
	UINT                      m_puddleW = 0, m_puddleH = 0;

	// 360-degree Upper-Hemisphere Temporal World Environment Probe (512x256 ping-pong)
	ID3D11PixelShader        *m_envProbePS = nullptr;
	ID3D11Buffer             *m_envProbeCB = nullptr;
	ID3D11Texture2D          *m_envTex[2] = {};
	ID3D11RenderTargetView   *m_envRtv[2] = {};
	ID3D11ShaderResourceView *m_envSrv[2] = {};
	int                       m_envIdx = 0;
	bool                      m_envHasHist = false;
	float                     m_envLastCam[3] = {};

	// Temporal Screen-Space Global Illumination (SSGI — half-res 3D color bounce + bilateral blur + temporal reprojection)
	ID3D11PixelShader        *m_ssgiPS = nullptr;
	ID3D11PixelShader        *m_ssgiBlurPS = nullptr;
	ID3D11PixelShader        *m_ssgiTemporalPS = nullptr;
	ID3D11PixelShader        *m_ssgiPedFilterPS = nullptr;
	ID3D11Buffer             *m_ssgiBlurHCB = nullptr;
	ID3D11Buffer             *m_ssgiBlurVCB = nullptr;
	float                     m_ssgiBlurDepthMip = -1.0f;
	ID3D11Texture2D          *m_ssgiRawTex = nullptr;
	ID3D11RenderTargetView   *m_ssgiRawRtv = nullptr;
	ID3D11ShaderResourceView *m_ssgiRawSrv = nullptr;
	ID3D11Texture2D          *m_ssgiTmpTex = nullptr;
	ID3D11RenderTargetView   *m_ssgiTmpRtv = nullptr;
	ID3D11ShaderResourceView *m_ssgiTmpSrv = nullptr;
	ID3D11Texture2D          *m_ssgiHistTex[2] = {};
	ID3D11RenderTargetView   *m_ssgiHistRtv[2] = {};
	ID3D11ShaderResourceView *m_ssgiHistSrv[2] = {};
	ID3D11ShaderResourceView *m_ssgiOutputSrv = nullptr;
	int                       m_ssgiHistIdx = 0;
	bool                      m_ssgiHasHist = false;
	uint32_t                  m_ssgiFrameIdx = 0;
	UINT                      m_ssgiW = 0;
	UINT                      m_ssgiH = 0;

	// 5-Level 3D-Only Dual-Kawase HDR Bloom + Anamorphic Flares (R11G11B10_FLOAT)
	static constexpr UINT     kBloomMips = 5;
	ID3D11PixelShader        *m_bloomPrePS = nullptr;
	ID3D11PixelShader        *m_bloomDownPS = nullptr;
	ID3D11PixelShader        *m_bloomUpPS = nullptr;
	ID3D11Buffer             *m_bloomCB = nullptr;
	ID3D11Buffer             *m_bloomPreCB[2] = {};
	ID3D11Buffer             *m_bloomDownCB[kBloomMips - 1] = {};
	ID3D11Buffer             *m_bloomUpCB[2][kBloomMips - 1] = {};
	ID3D11Texture2D          *m_bloomDownTex[kBloomMips] = {};
	ID3D11RenderTargetView   *m_bloomDownRtv[kBloomMips] = {};
	ID3D11ShaderResourceView *m_bloomDownSrv[kBloomMips] = {};
	ID3D11Texture2D          *m_bloomUpTex[kBloomMips - 1] = {};
	ID3D11RenderTargetView   *m_bloomUpRtv[kBloomMips - 1] = {};
	ID3D11ShaderResourceView *m_bloomUpSrv[kBloomMips - 1] = {};
	UINT                      m_bloomW = 0;
	UINT                      m_bloomH = 0;

	// 3D-Only SMAA T2x (Temporal Anti-Aliasing with Catmull-Rom + YCoCg Variance Clip)
	ID3D11PixelShader        *m_taaPS = nullptr;
	ID3D11Buffer             *m_taaCB = nullptr;
	ID3D11Texture2D          *m_taaHistTex[2] = {};
	ID3D11RenderTargetView   *m_taaHistRtv[2] = {};
	ID3D11ShaderResourceView *m_taaHistSrv[2] = {};
	ID3D11ShaderResourceView *m_taaOutputSrv = nullptr;
	int                       m_taaHistIdx = 0;
	bool                      m_taaHasHist = false;
	UINT                      m_taaW = 0;
	UINT                      m_taaH = 0;

	// 3D .cube LUT color grading
	ID3D11Texture3D          *m_lutTex = nullptr;
	ID3D11ShaderResourceView *m_lutSrv = nullptr;
	float                     m_lutSize = 0.0f;
	std::string               m_loadedLutName;
	int                       m_loadedBrightness = 100;

	// Minimal bare-typography telemetry overlay (zero box/card chrome)
	ID3D11VertexShader       *m_hudVS = nullptr;
	ID3D11PixelShader        *m_hudPS = nullptr;
	ID3D11InputLayout        *m_hudLayout = nullptr;

	// Autonomous GPU->CPU Hi-Z Occlusion Culling (128x72 max-Z CS + 3-slot async staging ring)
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
	ID3D11Buffer             *m_hudCB = nullptr;
	ID3D11Buffer             *m_hudVB = nullptr;
	ID3D11Texture2D          *m_fontTex = nullptr;
	ID3D11ShaderResourceView *m_fontSrv = nullptr;
	char                      m_hudLine[96] = {};
	DWORD                     m_lastHudUpdateTick = 0;

	// Gamma state (protected by m_gammaCs)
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

	// Timing & telemetry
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
};
