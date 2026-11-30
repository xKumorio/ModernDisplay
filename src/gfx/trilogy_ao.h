// ModernDisplay (Trilogy Branch) — UE4-style Ground Truth Ambient Occlusion (GTAO)
#pragma once

#include <d3d11.h>
#include <stdint.h>

struct FrameCameraParams;

class TrilogyAO {
public:
	bool Init(ID3D11Device *dev);
	void Shutdown();
	void ResetHistory();

	// Runs strictly at the 3D->2D boundary (before SA-MP chat / HUD / radar / ImGui).
	// Unbinds all SRVs/UAVs/RTVs before returning so the caller can cleanly rebind 2D targets.
	void Apply(ID3D11DeviceContext *ctx,
	           ID3D11Texture2D *colorTex,
	           ID3D11RenderTargetView *colorRtv,
	           ID3D11ShaderResourceView *depthDirectSrv,
	           UINT w, UINT h,
	           const FrameCameraParams &cam);

	// Shared compute front-end used by TrilogyPipeline: builds the 4-mip linear depth pyramid
	// and (when ao > 0) computes temporally stabilized GTAO, returning the final AO SRV (or nullptr if AO off).
	// When autoCommitPrevDepth=false (default for TrilogyPipeline), caller MUST invoke CommitPrevDepth()
	// AFTER downstream temporal passes (SSR / TAA) finish reading PrevDepthSrv()!
	ID3D11ShaderResourceView *ComputeDepthAndAO(ID3D11DeviceContext *ctx,
	                                            ID3D11ShaderResourceView *depthDirectSrv,
	                                            UINT w, UINT h,
	                                            const FrameCameraParams &cam,
	                                            bool autoCommitPrevDepth = false);
	void CommitPrevDepth(ID3D11DeviceContext *ctx, const FrameCameraParams &cam);
	ID3D11ShaderResourceView *LinDepthSrv() const { return m_linDepthSrv; }
	ID3D11ShaderResourceView *LinDepthMip0Srv() const { return m_linDepthMipSrv[0]; }
	ID3D11ShaderResourceView *PrevDepthSrv() const { return m_prevDepthSrv; }

private:
	bool EnsureSize(UINT w, UINT h, bool halfRes);
	void ReleaseTargets();

	ID3D11Device *m_dev = nullptr;

	// Shaders & fixed states
	ID3D11ComputeShader    *m_csPrefilter  = nullptr;
	ID3D11ComputeShader    *m_csDownsample = nullptr;
	ID3D11ComputeShader    *m_csGtao       = nullptr;
	ID3D11ComputeShader    *m_csDenoise    = nullptr;
	ID3D11ComputeShader    *m_csTemporal   = nullptr;
	ID3D11VertexShader     *m_vsFullscreen = nullptr;
	ID3D11PixelShader      *m_psApply      = nullptr;
	ID3D11Buffer           *m_cb           = nullptr;
	ID3D11SamplerState     *m_smpPoint     = nullptr;
	ID3D11SamplerState     *m_smpLinear    = nullptr;
	ID3D11RasterizerState  *m_rsNoCull     = nullptr;
	ID3D11BlendState       *m_bsOpaque     = nullptr;
	ID3D11DepthStencilState*m_dsOff        = nullptr;

	// Resolution-dependent resources (lazily allocated only when ao > 0!)
	UINT m_w = 0;
	UINT m_h = 0;
	UINT m_aoW = 0;
	UINT m_aoH = 0;
	bool m_halfRes = false;

	static constexpr int kDepthMips = 4;
	ID3D11Texture2D           *m_linDepthTex = nullptr;
	ID3D11ShaderResourceView  *m_linDepthSrv = nullptr;
	ID3D11ShaderResourceView  *m_linDepthMipSrv[kDepthMips] = {};
	ID3D11UnorderedAccessView *m_linDepthMipUav[kDepthMips] = {};

	ID3D11Texture2D           *m_rawAoTex = nullptr;
	ID3D11ShaderResourceView  *m_rawAoSrv = nullptr;
	ID3D11UnorderedAccessView *m_rawAoUav = nullptr;

	ID3D11Texture2D           *m_denoiseTex[2] = {};
	ID3D11ShaderResourceView  *m_denoiseSrv[2] = {};
	ID3D11UnorderedAccessView *m_denoiseUav[2] = {};

	// Temporal history ping-pong (AO + previous linear depth)
	ID3D11Texture2D           *m_histAoTex[2] = {};
	ID3D11ShaderResourceView  *m_histAoSrv[2] = {};
	ID3D11UnorderedAccessView *m_histAoUav[2] = {};
	ID3D11Texture2D           *m_prevDepthTex = nullptr;
	ID3D11ShaderResourceView  *m_prevDepthSrv = nullptr;

	// 1x BGRA8 copy of 3D color buffer for linear-space multi-bounce composite
	ID3D11Texture2D           *m_colorCopyTex = nullptr;
	ID3D11ShaderResourceView  *m_colorCopySrv = nullptr;

	int      m_histIdx = 0;
	uint32_t m_frameIdx = 0;
	bool     m_hasPrevVP = false;
	float    m_prevVP[16] = {};
	float    m_prevCamPos[3] = {};
	bool     m_hasPrevCamPos = false;
};
