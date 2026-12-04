// ModernDisplay (Trilogy Branch) — UE4-style Ground Truth Ambient Occlusion (GTAO)
#include "trilogy_ao.h"
#include "d3d11_presenter.h"
#include "../core/config.h"
#include "../core/log.h"

#include "blit_vs_bc.h"
#include "trilogy_ao_prefilter_cs_bc.h"
#include "trilogy_ao_down_cs_bc.h"
#include "trilogy_ao_main_cs_bc.h"
#include "trilogy_ao_denoise_cs_bc.h"
#include "trilogy_ao_temporal_cs_bc.h"
#include "trilogy_ao_apply_ps_bc.h"

#include <math.h>
#include <string.h>

namespace {

template <typename T>
static inline void SafeRel(T *&p) { if (p) { p->Release(); p = nullptr; } }

struct alignas(16) GtaoCBData {
	float sizeInv[4];
	float aoSizeInv[4];
	float projInfo[4];
	float depthParams[4];
	float aoParams[4];
	float aoParams2[4];
	float flags[4];
	float passDir[4];
	float reprojMat[16];
};

static bool InvertMat4(const float m[16], float out[16])
{
	double inv[16];
	inv[0]  =  (double)m[5]*m[10]*m[15] - (double)m[5]*m[11]*m[14] - (double)m[9]*m[6]*m[15] + (double)m[9]*m[7]*m[14] + (double)m[13]*m[6]*m[11] - (double)m[13]*m[7]*m[10];
	inv[4]  = -(double)m[4]*m[10]*m[15] + (double)m[4]*m[11]*m[14] + (double)m[8]*m[6]*m[15] - (double)m[8]*m[7]*m[14] - (double)m[12]*m[6]*m[11] + (double)m[12]*m[7]*m[10];
	inv[8]  =  (double)m[4]*m[9]*m[15]  - (double)m[4]*m[11]*m[13] - (double)m[8]*m[5]*m[15] + (double)m[8]*m[7]*m[13] + (double)m[12]*m[5]*m[11] - (double)m[12]*m[7]*m[9];
	inv[12] = -(double)m[4]*m[9]*m[14]  + (double)m[4]*m[10]*m[13] + (double)m[8]*m[5]*m[14] - (double)m[8]*m[6]*m[13] - (double)m[12]*m[5]*m[10] + (double)m[12]*m[6]*m[9];
	inv[1]  = -(double)m[1]*m[10]*m[15] + (double)m[1]*m[11]*m[14] + (double)m[9]*m[2]*m[15] - (double)m[9]*m[3]*m[14] - (double)m[13]*m[2]*m[11] + (double)m[13]*m[3]*m[10];
	inv[5]  =  (double)m[0]*m[10]*m[15] - (double)m[0]*m[11]*m[14] - (double)m[8]*m[2]*m[15] + (double)m[8]*m[3]*m[14] + (double)m[12]*m[2]*m[11] - (double)m[12]*m[3]*m[10];
	inv[9]  = -(double)m[0]*m[9]*m[15]  + (double)m[0]*m[11]*m[13] + (double)m[8]*m[1]*m[15] - (double)m[8]*m[3]*m[13] - (double)m[12]*m[1]*m[11] + (double)m[12]*m[3]*m[9];
	inv[13] =  (double)m[0]*m[9]*m[14]  - (double)m[0]*m[10]*m[13] - (double)m[8]*m[1]*m[14] + (double)m[8]*m[2]*m[13] + (double)m[12]*m[1]*m[10] - (double)m[12]*m[2]*m[9];
	inv[2]  =  (double)m[1]*m[6]*m[15]  - (double)m[1]*m[7]*m[14]  - (double)m[5]*m[2]*m[15] + (double)m[5]*m[3]*m[14] + (double)m[13]*m[2]*m[7]  - (double)m[13]*m[3]*m[6];
	inv[6]  = -(double)m[0]*m[6]*m[15]  + (double)m[0]*m[7]*m[14]  + (double)m[4]*m[2]*m[15] - (double)m[4]*m[3]*m[14] - (double)m[12]*m[2]*m[7]  + (double)m[12]*m[3]*m[6];
	inv[10] =  (double)m[0]*m[5]*m[15]  - (double)m[0]*m[7]*m[13]  - (double)m[4]*m[1]*m[15] + (double)m[4]*m[3]*m[13] + (double)m[12]*m[1]*m[7]  - (double)m[12]*m[3]*m[5];
	inv[14] = -(double)m[0]*m[5]*m[14]  + (double)m[0]*m[6]*m[13]  + (double)m[4]*m[1]*m[14] - (double)m[4]*m[2]*m[13] - (double)m[12]*m[1]*m[6]  + (double)m[12]*m[2]*m[5];
	inv[3]  = -(double)m[1]*m[6]*m[11]  + (double)m[1]*m[7]*m[10]  + (double)m[5]*m[2]*m[11] - (double)m[5]*m[3]*m[10] - (double)m[9]*m[2]*m[7]   + (double)m[9]*m[3]*m[6];
	inv[7]  =  (double)m[0]*m[6]*m[11]  - (double)m[0]*m[7]*m[10]  - (double)m[4]*m[2]*m[11] + (double)m[4]*m[3]*m[10] + (double)m[8]*m[2]*m[7]   - (double)m[8]*m[3]*m[6];
	inv[11] = -(double)m[0]*m[5]*m[11]  + (double)m[0]*m[7]*m[9]   + (double)m[4]*m[1]*m[11] - (double)m[4]*m[3]*m[9]  - (double)m[8]*m[1]*m[7]   + (double)m[8]*m[3]*m[5];
	inv[15] =  (double)m[0]*m[5]*m[10]  - (double)m[0]*m[6]*m[9]   - (double)m[4]*m[1]*m[10] + (double)m[4]*m[2]*m[9]  + (double)m[8]*m[1]*m[6]   - (double)m[8]*m[2]*m[5];
	double det = (double)m[0]*inv[0] + (double)m[1]*inv[4] + (double)m[2]*inv[8] + (double)m[3]*inv[12];
	if (fabs(det) < 1e-12) return false;
	double invDet = 1.0 / det;
	for (int i = 0; i < 16; ++i) out[i] = (float)(inv[i] * invDet);
	return true;
}

static void MulMat4(const float a[16], const float b[16], float out[16])
{
	for (int r = 0; r < 4; ++r) {
		for (int c = 0; c < 4; ++c) {
			double s = 0.0;
			for (int k = 0; k < 4; ++k) s += (double)a[r * 4 + k] * (double)b[k * 4 + c];
			out[r * 4 + c] = (float)s;
		}
	}
}

static void WriteCB(ID3D11DeviceContext *ctx, ID3D11Buffer *cb, const GtaoCBData &data)
{
	D3D11_MAPPED_SUBRESOURCE ms = {};
	if (SUCCEEDED(ctx->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
		memcpy(ms.pData, &data, sizeof(data));
		ctx->Unmap(cb, 0);
	}
}

} // namespace

bool TrilogyAO::Init(ID3D11Device *dev)
{
	Shutdown();
	if (!dev || dev->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) return false;
	m_dev = dev;

	if (FAILED(dev->CreateComputeShader(kTrilogyAoPrefilterCS, sizeof(kTrilogyAoPrefilterCS), nullptr, &m_csPrefilter)) ||
	    FAILED(dev->CreateComputeShader(kTrilogyAoDownCS,      sizeof(kTrilogyAoDownCS),      nullptr, &m_csDownsample)) ||
	    FAILED(dev->CreateComputeShader(kTrilogyAoMainCS,      sizeof(kTrilogyAoMainCS),      nullptr, &m_csGtao)) ||
	    FAILED(dev->CreateComputeShader(kTrilogyAoDenoiseCS,   sizeof(kTrilogyAoDenoiseCS),   nullptr, &m_csDenoise)) ||
	    FAILED(dev->CreateComputeShader(kTrilogyAoTemporalCS,  sizeof(kTrilogyAoTemporalCS),  nullptr, &m_csTemporal)) ||
	    FAILED(dev->CreateVertexShader(kBlitVS,                sizeof(kBlitVS),               nullptr, &m_vsFullscreen)) ||
	    FAILED(dev->CreatePixelShader(kTrilogyAoApplyPS,       sizeof(kTrilogyAoApplyPS),     nullptr, &m_psApply))) {
		Shutdown();
		return false;
	}

	D3D11_BUFFER_DESC cbd = {};
	cbd.ByteWidth = sizeof(GtaoCBData);
	cbd.Usage = D3D11_USAGE_DYNAMIC;
	cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	if (FAILED(dev->CreateBuffer(&cbd, nullptr, &m_cb))) { Shutdown(); return false; }

	D3D11_SAMPLER_DESC sd = {};
	sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
	sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	sd.MaxLOD = D3D11_FLOAT32_MAX;
	if (FAILED(dev->CreateSamplerState(&sd, &m_smpPoint))) { Shutdown(); return false; }

	sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	if (FAILED(dev->CreateSamplerState(&sd, &m_smpLinear))) { Shutdown(); return false; }

	D3D11_RASTERIZER_DESC rd = {};
	rd.FillMode = D3D11_FILL_SOLID;
	rd.CullMode = D3D11_CULL_NONE;
	rd.DepthClipEnable = FALSE;
	if (FAILED(dev->CreateRasterizerState(&rd, &m_rsNoCull))) { Shutdown(); return false; }

	D3D11_BLEND_DESC bd = {};
	bd.RenderTarget[0].BlendEnable = FALSE;
	bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
	if (FAILED(dev->CreateBlendState(&bd, &m_bsOpaque))) { Shutdown(); return false; }

	D3D11_DEPTH_STENCIL_DESC dsd = {};
	dsd.DepthEnable = FALSE;
	dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
	if (FAILED(dev->CreateDepthStencilState(&dsd, &m_dsOff))) { Shutdown(); return false; }

	Log("TrilogyAO: UE4 GTAO compute pipeline ready (SM5)");
	return true;
}

void TrilogyAO::ReleaseTargets()
{
	for (int i = 0; i < kDepthMips; ++i) {
		SafeRel(m_linDepthMipUav[i]);
		SafeRel(m_linDepthMipSrv[i]);
	}
	SafeRel(m_linDepthSrv);
	SafeRel(m_linDepthTex);

	SafeRel(m_rawAoUav); SafeRel(m_rawAoSrv); SafeRel(m_rawAoTex);
	for (int i = 0; i < 2; ++i) {
		SafeRel(m_denoiseUav[i]); SafeRel(m_denoiseSrv[i]); SafeRel(m_denoiseTex[i]);
		SafeRel(m_histAoUav[i]);  SafeRel(m_histAoSrv[i]);  SafeRel(m_histAoTex[i]);
	}
	SafeRel(m_prevDepthSrv); SafeRel(m_prevDepthTex);
	SafeRel(m_colorCopySrv); SafeRel(m_colorCopyTex);

	m_w = m_h = m_aoW = m_aoH = 0;
	m_hasPrevVP = false;
}

void TrilogyAO::Shutdown()
{
	ReleaseTargets();
	SafeRel(m_dsOff);
	SafeRel(m_bsOpaque);
	SafeRel(m_rsNoCull);
	SafeRel(m_smpLinear);
	SafeRel(m_smpPoint);
	SafeRel(m_cb);
	SafeRel(m_psApply);
	SafeRel(m_vsFullscreen);
	SafeRel(m_csTemporal);
	SafeRel(m_csDenoise);
	SafeRel(m_csGtao);
	SafeRel(m_csDownsample);
	SafeRel(m_csPrefilter);
	m_dev = nullptr;
}

void TrilogyAO::ResetHistory()
{
	m_hasPrevVP = false;
}

bool TrilogyAO::EnsureSize(UINT w, UINT h, bool halfRes)
{
	if (!m_dev || w == 0 || h == 0) return false;
	const UINT aoW = halfRes ? ((w + 1u) / 2u) : w;
	const UINT aoH = halfRes ? ((h + 1u) / 2u) : h;
	if (m_w == w && m_h == h && m_aoW == aoW && m_aoH == aoH && m_linDepthTex) return true;

	ReleaseTargets();

	// 1. Linear depth pyramid (4 mips, R32_FLOAT)
	D3D11_TEXTURE2D_DESC td = {};
	td.Width = w;
	td.Height = h;
	td.MipLevels = kDepthMips;
	td.ArraySize = 1;
	td.Format = DXGI_FORMAT_R32_FLOAT;
	td.SampleDesc.Count = 1;
	td.Usage = D3D11_USAGE_DEFAULT;
	td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	if (FAILED(m_dev->CreateTexture2D(&td, nullptr, &m_linDepthTex)) ||
	    FAILED(m_dev->CreateShaderResourceView(m_linDepthTex, nullptr, &m_linDepthSrv))) {
		ReleaseTargets();
		return false;
	}
	for (int m = 0; m < kDepthMips; ++m) {
		D3D11_SHADER_RESOURCE_VIEW_DESC srvd = {};
		srvd.Format = DXGI_FORMAT_R32_FLOAT;
		srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvd.Texture2D.MostDetailedMip = (UINT)m;
		srvd.Texture2D.MipLevels = 1;
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavd = {};
		uavd.Format = DXGI_FORMAT_R32_FLOAT;
		uavd.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
		uavd.Texture2D.MipSlice = (UINT)m;
		if (FAILED(m_dev->CreateShaderResourceView(m_linDepthTex, &srvd, &m_linDepthMipSrv[m])) ||
		    FAILED(m_dev->CreateUnorderedAccessView(m_linDepthTex, &uavd, &m_linDepthMipUav[m]))) {
			ReleaseTargets();
			return false;
		}
	}

	auto makeR8 = [&](UINT tw, UINT th, ID3D11Texture2D *&tex, ID3D11ShaderResourceView *&srv, ID3D11UnorderedAccessView *&uav) -> bool {
		D3D11_TEXTURE2D_DESC d = {};
		d.Width = tw; d.Height = th; d.MipLevels = 1; d.ArraySize = 1;
		d.Format = DXGI_FORMAT_R8_UNORM;
		d.SampleDesc.Count = 1;
		d.Usage = D3D11_USAGE_DEFAULT;
		d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		return SUCCEEDED(m_dev->CreateTexture2D(&d, nullptr, &tex)) &&
		       SUCCEEDED(m_dev->CreateShaderResourceView(tex, nullptr, &srv)) &&
		       SUCCEEDED(m_dev->CreateUnorderedAccessView(tex, nullptr, &uav));
	};

	if (!makeR8(aoW, aoH, m_rawAoTex, m_rawAoSrv, m_rawAoUav) ||
	    !makeR8(w, h, m_denoiseTex[0], m_denoiseSrv[0], m_denoiseUav[0]) ||
	    !makeR8(w, h, m_denoiseTex[1], m_denoiseSrv[1], m_denoiseUav[1]) ||
	    !makeR8(w, h, m_histAoTex[0], m_histAoSrv[0], m_histAoUav[0]) ||
	    !makeR8(w, h, m_histAoTex[1], m_histAoSrv[1], m_histAoUav[1])) {
		ReleaseTargets();
		return false;
	}

	D3D11_TEXTURE2D_DESC pd = {};
	pd.Width = w; pd.Height = h; pd.MipLevels = 1; pd.ArraySize = 1;
	pd.Format = DXGI_FORMAT_R32_FLOAT;
	pd.SampleDesc.Count = 1;
	pd.Usage = D3D11_USAGE_DEFAULT;
	pd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	if (FAILED(m_dev->CreateTexture2D(&pd, nullptr, &m_prevDepthTex)) ||
	    FAILED(m_dev->CreateShaderResourceView(m_prevDepthTex, nullptr, &m_prevDepthSrv))) {
		ReleaseTargets();
		return false;
	}

	D3D11_TEXTURE2D_DESC cd = {};
	cd.Width = w; cd.Height = h; cd.MipLevels = 1; cd.ArraySize = 1;
	cd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	cd.SampleDesc.Count = 1;
	cd.Usage = D3D11_USAGE_DEFAULT;
	cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	if (FAILED(m_dev->CreateTexture2D(&cd, nullptr, &m_colorCopyTex)) ||
	    FAILED(m_dev->CreateShaderResourceView(m_colorCopyTex, nullptr, &m_colorCopySrv))) {
		ReleaseTargets();
		return false;
	}

	m_w = w; m_h = h; m_aoW = aoW; m_aoH = aoH; m_halfRes = halfRes;
	m_hasPrevVP = false;
	m_hasPrevCamPos = false;
	return true;
}

ID3D11ShaderResourceView *TrilogyAO::ComputeDepthAndAO(ID3D11DeviceContext *ctx,
                                                       ID3D11ShaderResourceView *depthDirectSrv,
                                                       UINT w, UINT h,
                                                       const FrameCameraParams &cam,
                                                       bool autoCommitPrevDepth)
{
	if (!ctx || !m_csPrefilter || !m_csGtao || !depthDirectSrv || w < 64 || h < 64)
		return nullptr;

	const int quality = g_cfg.aoQuality;
	const bool runAo  = (quality > 0) && (g_cfg.aoDebug || g_cfg.aoStrength > 0.001f);
	const bool halfRes = (quality == 1);
	if (!EnsureSize(w, h, halfRes)) return nullptr;

	ID3D11RenderTargetView *nullRtvs[5] = {};
	ctx->OMSetRenderTargets(5, nullRtvs, nullptr);

	const float nearZ = (cam.nearZ > 0.05f && cam.nearZ < 50.0f) ? cam.nearZ : 0.9f;
	const float farZ  = (cam.farZ > nearZ + 5.0f && cam.farZ < 20000.0f) ? cam.farZ : 1000.0f;
	float pScaleX = fabsf(cam.projScaleX);
	float pScaleY = fabsf(cam.projScaleY);
	if (pScaleY < 0.1f || pScaleY > 50.0f) pScaleY = 1.428f;
	if (pScaleX < 0.1f || pScaleX > 50.0f) pScaleX = pScaleY * ((float)h / (float)w);
	float projA = (cam.projA > 0.95f && cam.projA < 1.5f) ? cam.projA : (farZ / (farZ - nearZ));
	float projB = (cam.projB < -0.01f && cam.projB > -200.0f) ? cam.projB : (-nearZ * farZ / (farZ - nearZ));

	const float effRadius = cam.inInterior ? (g_cfg.aoRadius * 1.12f) : g_cfg.aoRadius;
	// Clamp AO fade distance well inside farZ so GTAO never darkens the world boundary / fog horizon
	const float maxSafeFade = farZ * 0.70f;
	const float fadeEnd   = (g_cfg.aoFadeDist < maxSafeFade) ? g_cfg.aoFadeDist : maxSafeFade;
	const float fadeStart = fadeEnd * 0.55f;

	int numSlices = 2, stepsPerSide = 4;
	if (quality == 1)      { numSlices = 2; stepsPerSide = 3; }
	else if (quality == 2) { numSlices = 2; stepsPerSide = 4; }
	else                   { numSlices = 4; stepsPerSide = 5; }

	GtaoCBData cb = {};
	cb.sizeInv[0]     = (float)w;
	cb.sizeInv[1]     = (float)h;
	cb.sizeInv[2]     = 1.0f / (float)w;
	cb.sizeInv[3]     = 1.0f / (float)h;
	cb.aoSizeInv[0]   = (float)m_aoW;
	cb.aoSizeInv[1]   = (float)m_aoH;
	cb.aoSizeInv[2]   = 1.0f / (float)m_aoW;
	cb.aoSizeInv[3]   = 1.0f / (float)m_aoH;
	cb.projInfo[0]    = pScaleX;
	cb.projInfo[1]    = pScaleY;
	cb.projInfo[2]    = projA;
	cb.projInfo[3]    = projB;
	cb.depthParams[0] = nearZ;
	cb.depthParams[1] = farZ;
	cb.depthParams[2] = fadeStart;
	cb.depthParams[3] = fadeEnd;
	cb.aoParams[0]    = effRadius;
	cb.aoParams[1]    = g_cfg.aoBias;
	cb.aoParams[2]    = g_cfg.aoThickness;
	cb.aoParams[3]    = g_cfg.aoPower;
	cb.aoParams2[0]   = g_cfg.aoStrength;
	cb.aoParams2[1]   = (float)numSlices;
	cb.aoParams2[2]   = (float)stepsPerSide;
	// Freeze GTAO temporal IGN rotation when TAA=0 so disoccluded edges never boil/shimmer during camera pans!
	cb.aoParams2[3]   = (g_cfg.taaQuality > 0) ? (float)(m_frameIdx & 63u) : 0.0f;
	cb.flags[0]       = halfRes ? 1.0f : 0.0f;
	cb.flags[1]       = g_cfg.aoMultiBounce ? 1.0f : 0.0f;
	cb.flags[2]       = g_cfg.aoTemporal ? 1.0f : 0.0f;
	cb.flags[3]       = g_cfg.aoDebug ? 1.0f : 0.0f;

	bool canReproj = false;
	if (cam.hasViewProj && m_hasPrevVP) {
		bool teleported = false;
		if (m_hasPrevCamPos) {
			float dx = cam.camPos[0] - m_prevCamPos[0];
			float dy = cam.camPos[1] - m_prevCamPos[1];
			float dz = cam.camPos[2] - m_prevCamPos[2];
			if (dx * dx + dy * dy + dz * dz > 36.0f) teleported = true;
		}
		if (!teleported) {
			float invCurVP[16];
			if (InvertMat4(cam.viewProj, invCurVP)) {
				MulMat4(invCurVP, m_prevVP, cb.reprojMat);
				canReproj = true;
			}
		}
	}

	ID3D11SamplerState *smps[2] = { m_smpPoint, m_smpLinear };
	ctx->CSSetSamplers(0, 2, smps);
	ctx->CSSetConstantBuffers(0, 1, &m_cb);

	ID3D11ShaderResourceView  *nullSrvs[5] = {};
	ID3D11UnorderedAccessView *nullUavs[1] = {};

	// Pass 1A: Hardware Depth -> Linear Depth mip 0
	WriteCB(ctx, m_cb, cb);
	ctx->CSSetShader(m_csPrefilter, nullptr, 0);
	ctx->CSSetShaderResources(0, 1, &depthDirectSrv);
	ctx->CSSetUnorderedAccessViews(0, 1, &m_linDepthMipUav[0], nullptr);
	ctx->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);
	ctx->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
	ctx->CSSetShaderResources(0, 1, nullSrvs);

	// Pass 1B: Build Linear Depth Mip Pyramid (mips 1..3)
	ctx->CSSetShader(m_csDownsample, nullptr, 0);
	UINT srcW = w, srcH = h;
	for (int m = 1; m < kDepthMips; ++m) {
		UINT dstW = (srcW > 1u) ? (srcW / 2u) : 1u;
		UINT dstH = (srcH > 1u) ? (srcH / 2u) : 1u;
		cb.passDir[0] = (float)dstW;
		cb.passDir[1] = (float)dstH;
		cb.passDir[2] = (float)srcW;
		cb.passDir[3] = (float)srcH;
		WriteCB(ctx, m_cb, cb);
		ctx->CSSetShaderResources(0, 1, &m_linDepthMipSrv[m - 1]);
		ctx->CSSetUnorderedAccessViews(0, 1, &m_linDepthMipUav[m], nullptr);
		ctx->Dispatch((dstW + 7u) / 8u, (dstH + 7u) / 8u, 1u);
		ctx->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
		ctx->CSSetShaderResources(0, 1, nullSrvs);
		srcW = dstW; srcH = dstH;
	}

	ID3D11ShaderResourceView *finalAoSrv = nullptr;
	if (runAo) {
		// Pass 2: Main Horizon-Based GTAO
		WriteCB(ctx, m_cb, cb);
		ctx->CSSetShader(m_csGtao, nullptr, 0);
		ctx->CSSetShaderResources(0, 1, &m_linDepthSrv);
		ctx->CSSetUnorderedAccessViews(0, 1, &m_rawAoUav, nullptr);
		ctx->Dispatch((m_aoW + 7u) / 8u, (m_aoH + 7u) / 8u, 1u);
		ctx->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
		ctx->CSSetShaderResources(0, 1, nullSrvs);

		// Pass 3: Edge-Aware Bilateral Spatial Denoise (H then V)
		ctx->CSSetShader(m_csDenoise, nullptr, 0);
		cb.passDir[0] = 1.0f; cb.passDir[1] = 0.0f; cb.passDir[2] = halfRes ? 1.0f : 0.0f; cb.passDir[3] = 0.0f;
		WriteCB(ctx, m_cb, cb);
		{
			ID3D11ShaderResourceView *srvs[2] = { m_rawAoSrv, m_linDepthMipSrv[0] };
			ctx->CSSetShaderResources(0, 2, srvs);
			ctx->CSSetUnorderedAccessViews(0, 1, &m_denoiseUav[0], nullptr);
			ctx->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);
			ctx->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
			ctx->CSSetShaderResources(0, 2, nullSrvs);
		}
		cb.passDir[0] = 0.0f; cb.passDir[1] = 1.0f; cb.passDir[2] = 0.0f; cb.passDir[3] = 0.0f;
		WriteCB(ctx, m_cb, cb);
		{
			ID3D11ShaderResourceView *srvs[2] = { m_denoiseSrv[0], m_linDepthMipSrv[0] };
			ctx->CSSetShaderResources(0, 2, srvs);
			ctx->CSSetUnorderedAccessViews(0, 1, &m_denoiseUav[1], nullptr);
			ctx->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);
			ctx->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
			ctx->CSSetShaderResources(0, 2, nullSrvs);
		}

		finalAoSrv = m_denoiseSrv[1];
		if (g_cfg.aoTemporal) {
			const int prevIdx = m_histIdx;
			const int curIdx  = m_histIdx ^ 1;
			cb.passDir[0] = 0.0f; cb.passDir[1] = 0.0f; cb.passDir[2] = 0.0f;
			cb.passDir[3] = canReproj ? 1.0f : 0.0f;
			WriteCB(ctx, m_cb, cb);

			ID3D11ShaderResourceView *srvs[5] = {
				m_denoiseSrv[1], m_histAoSrv[prevIdx], depthDirectSrv, m_linDepthMipSrv[0], m_prevDepthSrv
			};
			ctx->CSSetShader(m_csTemporal, nullptr, 0);
			ctx->CSSetShaderResources(0, 5, srvs);
			ctx->CSSetUnorderedAccessViews(0, 1, &m_histAoUav[curIdx], nullptr);
			ctx->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);
			ctx->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
			ctx->CSSetShaderResources(0, 5, nullSrvs);

			finalAoSrv = m_histAoSrv[curIdx];
			m_histIdx = curIdx;
		}
	}
	ctx->CSSetShader(nullptr, nullptr, 0);

	if (autoCommitPrevDepth)
		CommitPrevDepth(ctx, cam);
	return finalAoSrv;
}

void TrilogyAO::CommitPrevDepth(ID3D11DeviceContext *ctx, const FrameCameraParams &cam)
{
	if (!ctx || !m_prevDepthTex || !m_linDepthTex) return;
	// Save linear depth mip 0 -> m_prevDepthTex AFTER all temporal passes (GTAO / SSR / TAA) have read previous depth!
	ctx->CopySubresourceRegion(m_prevDepthTex, 0, 0, 0, 0, m_linDepthTex, 0, nullptr);
	if (cam.hasViewProj) {
		memcpy(m_prevVP, cam.viewProj, sizeof(m_prevVP));
		m_prevCamPos[0] = cam.camPos[0];
		m_prevCamPos[1] = cam.camPos[1];
		m_prevCamPos[2] = cam.camPos[2];
		m_hasPrevVP = true;
		m_hasPrevCamPos = true;
	} else {
		m_hasPrevVP = false;
		m_hasPrevCamPos = false;
	}
	++m_frameIdx;
}

void TrilogyAO::Apply(ID3D11DeviceContext *ctx,
                      ID3D11Texture2D *colorTex,
                      ID3D11RenderTargetView *colorRtv,
                      ID3D11ShaderResourceView *depthDirectSrv,
                      UINT w, UINT h,
                      const FrameCameraParams &cam)
{
	if (!ctx || !m_csGtao || !colorTex || !colorRtv || !depthDirectSrv || w < 64 || h < 64)
		return;
	ID3D11ShaderResourceView *finalAoSrv = ComputeDepthAndAO(ctx, depthDirectSrv, w, h, cam, true);
	if (!finalAoSrv) return;

	ctx->CopyResource(m_colorCopyTex, colorTex);

	ID3D11ShaderResourceView *nullSrvs[2] = {};
	ID3D11RenderTargetView   *nullRtvs[1] = {};
	D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f };
	ctx->OMSetRenderTargets(1, &colorRtv, nullptr);
	ctx->RSSetViewports(1, &vp);
	ctx->RSSetState(m_rsNoCull);
	ctx->OMSetBlendState(m_bsOpaque, nullptr, 0xFFFFFFFFu);
	ctx->OMSetDepthStencilState(m_dsOff, 0);
	ctx->IASetInputLayout(nullptr);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx->VSSetShader(m_vsFullscreen, nullptr, 0);
	ctx->PSSetShader(m_psApply, nullptr, 0);
	ctx->PSSetConstantBuffers(0, 1, &m_cb);
	ID3D11ShaderResourceView *psSrvs[2] = { m_colorCopySrv, finalAoSrv };
	ctx->PSSetShaderResources(0, 2, psSrvs);
	ctx->Draw(3, 0);

	ctx->PSSetShaderResources(0, 2, nullSrvs);
	ctx->OMSetRenderTargets(1, nullRtvs, nullptr);
}
