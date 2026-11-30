// ModernDisplay (Trilogy Branch) — Unified GTA:SA Definitive Edition Graphics Pipeline
// Runs strictly at ReplayKind::Snapshot3D (3D->2D boundary) with 0% impact on SA-MP HUD/chat/ImGui.
#pragma once

#include <d3d11.h>
#include <stdint.h>

#include "../trilogy_ao.h"

struct FrameCameraParams;
namespace d11 { struct ExecuteResult; }

class TrilogyPipeline {
public:
	bool Init(ID3D11Device *dev);
	void Shutdown();
	void ResetHistory();

	// Main-thread GTA:SA CTimeCycle priority override:
	// When active (trilogy=1 && classic_lighting=1), enforces clean Trilogy-calibrated 23x8 ambient,
	// object-ambient, directional-mult (fixing 51-col uninitialized stack bug!) and neutral PostFx alpha
	// over any modloader custom timecyc.dat; restores the user's exact original tables on /md off!
	static void SyncTimeCycleOverride(bool active);

	// Executes full 3D-only Trilogy pipeline:
	//   Depth Pyramid + UE4 GTAO -> World Lighting / 3-Cascade CSM / Classic Lighting / Sky & VGD Clouds /
	//   Height Fog / Water / Wet Roads & Ground Rain Ripples / Car ClearCoat / Dynamic Lights & Coronas ->
	//   Half-Res Temporal SSR -> UE4 TAA (4-sample Halton) -> 5-Mip HDR Gaussian Bloom ->
	//   Analytical UE4 ACES Filmic Tonemapper + 6250K White Balance + Post-TAA Sharpen + Grain Dither.
	void Execute(ID3D11DeviceContext *ctx,
	             ID3D11Texture2D *colorTex,
	             ID3D11RenderTargetView *colorRtv,
	             ID3D11ShaderResourceView *depthDirectSrv,
	             ID3D11ShaderResourceView *matMaskSrv,
	             UINT w, UINT h,
	             const FrameCameraParams &cam,
	             const d11::ExecuteResult &execRes);

private:
	bool EnsureSize(UINT w, UINT h);
	void ReleaseTargets();

	ID3D11Device *m_dev = nullptr;
	TrilogyAO     m_ao;

	// Compute & pixel shaders
	ID3D11ComputeShader    *m_csWorld          = nullptr;
	ID3D11ComputeShader    *m_csFx             = nullptr;
	ID3D11ComputeShader    *m_csSsgiTrace      = nullptr;
	ID3D11ComputeShader    *m_csSsgiTemporal   = nullptr;
	ID3D11ComputeShader    *m_csSsgiComposite  = nullptr;
	ID3D11ComputeShader    *m_csSsrTrace       = nullptr;
	ID3D11ComputeShader    *m_csSsrTemporal    = nullptr;
	ID3D11ComputeShader    *m_csSsrComposite   = nullptr;
	ID3D11ComputeShader    *m_csTaa            = nullptr;
	ID3D11ComputeShader    *m_csBloomPrefilter = nullptr;
	ID3D11ComputeShader    *m_csBloomDown      = nullptr;
	ID3D11ComputeShader    *m_csBloomUp        = nullptr;
	ID3D11ComputeShader    *m_csTonemap        = nullptr;
	ID3D11VertexShader     *m_vsFullscreen     = nullptr;
	ID3D11PixelShader      *m_psEdgeAa         = nullptr;

	// Constant buffers & fixed pipeline states
	ID3D11Buffer           *m_cbWorld          = nullptr;
	ID3D11Buffer           *m_cbSsgi           = nullptr;
	ID3D11Buffer           *m_cbSsr            = nullptr;
	ID3D11Buffer           *m_cbPost           = nullptr;
	ID3D11SamplerState     *m_smpPoint         = nullptr;
	ID3D11SamplerState     *m_smpLinear        = nullptr;
	ID3D11SamplerState     *m_smpCmp           = nullptr;
	ID3D11RasterizerState  *m_rsNoCull         = nullptr;
	ID3D11BlendState       *m_bsOpaque         = nullptr;
	ID3D11DepthStencilState*m_dsOff            = nullptr;

	// 1x1 fallback textures (white AO, neutral normal/matMask, 1x1x3 CSM dummy)
	ID3D11Texture2D          *m_whiteTex       = nullptr;
	ID3D11ShaderResourceView *m_whiteSrv       = nullptr;
	ID3D11Texture2D          *m_neutralMatTex  = nullptr;
	ID3D11ShaderResourceView *m_neutralMatSrv  = nullptr;
	ID3D11Texture2D          *m_dummyCsmTex    = nullptr;
	ID3D11ShaderResourceView *m_dummyCsmSrv    = nullptr;
	ID3D11Texture2D          *m_dummyCubeTex   = nullptr;
	ID3D11ShaderResourceView *m_dummyCubeSrv   = nullptr;

	// Resolution-dependent HDR targets (lazily allocated when trilogy=1)
	UINT m_w = 0, m_h = 0;
	UINT m_halfW = 0, m_halfH = 0;

	ID3D11Texture2D           *m_colorCopyTex  = nullptr;
	ID3D11ShaderResourceView  *m_colorCopySrv  = nullptr;

	// Full-res Linear HDR buffers (R16G16B16A16_FLOAT): World out + SSR-composited + TAA ping-pong
	ID3D11Texture2D           *m_hdrTex[2]     = {};
	ID3D11ShaderResourceView  *m_hdrSrv[2]     = {};
	ID3D11UnorderedAccessView *m_hdrUav[2]     = {};

	ID3D11Texture2D           *m_taaTex[2]     = {};
	ID3D11ShaderResourceView  *m_taaSrv[2]     = {};
	ID3D11UnorderedAccessView *m_taaUav[2]     = {};

	// Half-res Temporal SSGI indirect color bounce ping-pong
	ID3D11Texture2D           *m_ssgiRawTex     = nullptr;
	ID3D11ShaderResourceView  *m_ssgiRawSrv     = nullptr;
	ID3D11UnorderedAccessView *m_ssgiRawUav     = nullptr;
	ID3D11Texture2D           *m_ssgiHistTex[2] = {};
	ID3D11ShaderResourceView  *m_ssgiHistSrv[2] = {};
	ID3D11UnorderedAccessView *m_ssgiHistUav[2] = {};

	// Half-res SSR trace & temporal history ping-pong
	ID3D11Texture2D           *m_ssrRawTex     = nullptr;
	ID3D11ShaderResourceView  *m_ssrRawSrv     = nullptr;
	ID3D11UnorderedAccessView *m_ssrRawUav     = nullptr;
	ID3D11Texture2D           *m_ssrHistTex[2] = {};
	ID3D11ShaderResourceView  *m_ssrHistSrv[2] = {};
	ID3D11UnorderedAccessView *m_ssrHistUav[2] = {};

	// 5-Mip UE4 Gaussian Bloom pyramid (down & up ping-pong)
	static constexpr int kBloomMips = 5;
	UINT                       m_bloomW[kBloomMips] = {};
	UINT                       m_bloomH[kBloomMips] = {};
	ID3D11Texture2D           *m_bloomDownTex[kBloomMips] = {};
	ID3D11ShaderResourceView  *m_bloomDownSrv[kBloomMips] = {};
	ID3D11UnorderedAccessView *m_bloomDownUav[kBloomMips] = {};
	ID3D11Texture2D           *m_bloomUpTex[kBloomMips]   = {};
	ID3D11ShaderResourceView  *m_bloomUpSrv[kBloomMips]   = {};
	ID3D11UnorderedAccessView *m_bloomUpUav[kBloomMips]   = {};

	int      m_taaIdx    = 0;
	int      m_ssrIdx    = 0;
	int      m_ssgiIdx   = 0;
	uint32_t m_frameIdx  = 0;
	bool     m_hasPrevVP = false;
	bool     m_ssrWasEnabled  = false;
	bool     m_ssgiWasEnabled = false;
	bool     m_taaWasEnabled  = false;
	float    m_prevVP[16] = {};
	float    m_prevCamPos[3] = {};
};
