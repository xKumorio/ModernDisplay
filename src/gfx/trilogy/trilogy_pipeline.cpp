// ModernDisplay (Trilogy Branch) — Unified GTA:SA Definitive Edition Graphics Pipeline
#include "trilogy_pipeline.h"
#include "trilogy_curves_data.h"
#include "../d3d11_presenter.h"
#include "../d3d11_backend/d3d11_cmd_stream.h"
#include "../../core/config.h"
#include "../../core/log.h"

#include "blit_vs_bc.h"
#include "trilogy_world_cs_bc.h"
#include "trilogy_fx_cs_bc.h"
#include "trilogy_ssgi_trace_cs_bc.h"
#include "trilogy_ssgi_temporal_cs_bc.h"
#include "trilogy_ssgi_composite_cs_bc.h"
#include "trilogy_ssr_trace_cs_bc.h"
#include "trilogy_ssr_temporal_cs_bc.h"
#include "trilogy_ssr_composite_cs_bc.h"
#include "trilogy_taa_cs_bc.h"
#include "trilogy_bloom_pre_cs_bc.h"
#include "trilogy_bloom_down_cs_bc.h"
#include "trilogy_bloom_up_cs_bc.h"
#include "trilogy_tonemap_cs_bc.h"
#include "trilogy_edge_aa_ps_bc.h"

#include <math.h>
#include <string.h>

namespace {

template <typename T>
static inline void SafeRel(T *&p) { if (p) { p->Release(); p = nullptr; } }

static inline float ClampF(float v, float lo, float hi) { return (v < lo) ? lo : ((v > hi) ? hi : v); }
static inline float LerpF(float a, float b, float t) { return a + (b - a) * t; }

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

template <typename T>
static void WriteCB(ID3D11DeviceContext *ctx, ID3D11Buffer *cb, const T &data)
{
	D3D11_MAPPED_SUBRESOURCE ms = {};
	if (SUCCEEDED(ctx->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
		memcpy(ms.pData, &data, sizeof(data));
		ctx->Unmap(cb, 0);
	}
}

static void Lerp4(float out[4], const float a[4], const float b[4], float t)
{
	for (int i = 0; i < 4; ++i) out[i] = a[i] + (b[i] - a[i]) * t;
}

static void SampleWeatherHour(int weatherId, float clockHours, TrilogyHourSample &out)
{
	int w = (weatherId >= 0 && weatherId < kTrilogyWeatherCount) ? weatherId : 0;
	float h = fmodf(clockHours, 24.0f);
	if (h < 0.0f) h += 24.0f;
	int h0 = (int)floorf(h) % 24;
	int h1 = (h0 + 1) % 24;
	float f = h - floorf(h);

	const TrilogyHourSample &a = kTrilogyWeatherData[w][h0];
	const TrilogyHourSample &b = kTrilogyWeatherData[w][h1];
	Lerp4(out.sunColor,    a.sunColor,    b.sunColor,    f);
	Lerp4(out.skyUpper,    a.skyUpper,    b.skyUpper,    f);
	Lerp4(out.skyLower,    a.skyLower,    b.skyLower,    f);
	Lerp4(out.skylight,    a.skylight,    b.skylight,    f);
	Lerp4(out.skyRefl,     a.skyRefl,     b.skyRefl,     f);
	Lerp4(out.uplight,     a.uplight,     b.uplight,     f);
	Lerp4(out.fogColor,    a.fogColor,    b.fogColor,    f);
	Lerp4(out.fogParams,   a.fogParams,   b.fogParams,   f);
	Lerp4(out.cloudUpper,  a.cloudUpper,  b.cloudUpper,  f);
	Lerp4(out.cloudLower,  a.cloudLower,  b.cloudLower,  f);
	Lerp4(out.cloudParams, a.cloudParams, b.cloudParams, f);
	Lerp4(out.extras,      a.extras,      b.extras,      f);
}

static void SampleBlendedWeather(int oldW, int newW, float interp, float clockHours, TrilogyHourSample &out)
{
	TrilogyHourSample a = {}, b = {};
	SampleWeatherHour(oldW, clockHours, a);
	if (oldW == newW || interp <= 0.001f) {
		out = a;
		return;
	}
	SampleWeatherHour(newW, clockHours, b);
	float t = ClampF(interp, 0.0f, 1.0f);
	Lerp4(out.sunColor,    a.sunColor,    b.sunColor,    t);
	Lerp4(out.skyUpper,    a.skyUpper,    b.skyUpper,    t);
	Lerp4(out.skyLower,    a.skyLower,    b.skyLower,    t);
	Lerp4(out.skylight,    a.skylight,    b.skylight,    t);
	Lerp4(out.skyRefl,     a.skyRefl,     b.skyRefl,     t);
	Lerp4(out.uplight,     a.uplight,     b.uplight,     t);
	Lerp4(out.fogColor,    a.fogColor,    b.fogColor,    t);
	Lerp4(out.fogParams,   a.fogParams,   b.fogParams,   t);
	Lerp4(out.cloudUpper,  a.cloudUpper,  b.cloudUpper,  t);
	Lerp4(out.cloudLower,  a.cloudLower,  b.cloudLower,  t);
	Lerp4(out.cloudParams, a.cloudParams, b.cloudParams, t);
	Lerp4(out.extras,      a.extras,      b.extras,      t);
}

static void SamplePostSettings(float clockHours, float out[4])
{
	float h = fmodf(clockHours, 24.0f);
	if (h < 0.0f) h += 24.0f;
	int h0 = (int)floorf(h) % 24;
	int h1 = (h0 + 1) % 24;
	float f = h - floorf(h);
	Lerp4(out, kTrilogyPostSettings[h0], kTrilogyPostSettings[h1], f);
}

struct alignas(16) TrilogyWorldCBData {
	float sizeInv[4];
	float projInfo[4];
	float depthTime[4];
	float camPosW[4];
	float camFwdW[4];
	float sunDirW[4];
	float sunPosScreen[4];
	float sunColor[4];
	float skyUpper[4];
	float skyLower[4];
	float skylightCol[4];
	float skyReflCol[4];
	float uplightCol[4];
	float fogColor[4];
	float fogParams[4];
	float cloudUpper[4];
	float cloudLower[4];
	float weatherParams[4];
	float waterParams[4];
	float shadowParams[4];
	float csmSplitDist[4];
	float csmWorldTexel[4];
	float featureFlags[4];
	float featureFlags2[4];
	float ssrFlags[4];
	float mInvViewProj[16];
	float mViewProj[16];
	float mCsmVP[3][16];
	float lightPosRad[64][4];
	float lightDirType[64][4];
	float lightColInt[64][4];
	float lightMeta[4];
	float envCubeMeta[4];
};

struct alignas(16) TrilogySsgiCBData {
	float fullSizeInv[4];
	float halfSizeInv[4];
	float camPosW[4];
	float ssgiParams[4];
	float projInfo[4];
	float mViewProj[16];
	float mInvViewProj[16];
	float mReproj[16];
};

struct alignas(16) TrilogySsrCBData {
	float fullSizeInv[4];
	float halfSizeInv[4];
	float camPosW[4];
	float skyReflCol[4];
	float skyUpper[4];
	float skyLower[4];
	float sunDirRain[4];
	float ssrParams[4];
	float projInfo[4]; // projA, projB, nearZ, farZ
	float mViewProj[16];
	float mInvViewProj[16];
	float mReproj[16];
	float envCubeParams[4];
};

struct alignas(16) TrilogyPostCBData {
	float sizeInv[4];
	float mipSizeInv[4];
	float jitterParams[4];
	float taaParams[4];
	float bloomParams[4];
	float acesParams[4];
	float gradeParams[4];
	float whiteBal[4];
	float projInfo[4]; // projA, projB, nearZ, farZ
	float mReproj[16];
};

} // namespace

bool TrilogyPipeline::Init(ID3D11Device *dev)
{
	Shutdown();
	if (!dev || dev->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) return false;
	m_dev = dev;

	if (!m_ao.Init(dev)) {
		Shutdown();
		return false;
	}

	if (FAILED(dev->CreateComputeShader(kTrilogyWorldCS,         sizeof(kTrilogyWorldCS),         nullptr, &m_csWorld)) ||
	    FAILED(dev->CreateComputeShader(kTrilogyFxCS,            sizeof(kTrilogyFxCS),            nullptr, &m_csFx)) ||
	    FAILED(dev->CreateComputeShader(kTrilogySsgiTraceCS,     sizeof(kTrilogySsgiTraceCS),     nullptr, &m_csSsgiTrace)) ||
	    FAILED(dev->CreateComputeShader(kTrilogySsgiTemporalCS,  sizeof(kTrilogySsgiTemporalCS),  nullptr, &m_csSsgiTemporal)) ||
	    FAILED(dev->CreateComputeShader(kTrilogySsgiCompositeCS, sizeof(kTrilogySsgiCompositeCS), nullptr, &m_csSsgiComposite)) ||
	    FAILED(dev->CreateComputeShader(kTrilogySsrTraceCS,      sizeof(kTrilogySsrTraceCS),      nullptr, &m_csSsrTrace)) ||
	    FAILED(dev->CreateComputeShader(kTrilogySsrTemporalCS,   sizeof(kTrilogySsrTemporalCS),   nullptr, &m_csSsrTemporal)) ||
	    FAILED(dev->CreateComputeShader(kTrilogySsrCompositeCS,  sizeof(kTrilogySsrCompositeCS),  nullptr, &m_csSsrComposite)) ||
	    FAILED(dev->CreateComputeShader(kTrilogyTaaCS,           sizeof(kTrilogyTaaCS),           nullptr, &m_csTaa)) ||
	    FAILED(dev->CreateComputeShader(kTrilogyBloomPreCS,      sizeof(kTrilogyBloomPreCS),      nullptr, &m_csBloomPrefilter)) ||
	    FAILED(dev->CreateComputeShader(kTrilogyBloomDownCS,     sizeof(kTrilogyBloomDownCS),     nullptr, &m_csBloomDown)) ||
	    FAILED(dev->CreateComputeShader(kTrilogyBloomUpCS,       sizeof(kTrilogyBloomUpCS),       nullptr, &m_csBloomUp)) ||
	    FAILED(dev->CreateComputeShader(kTrilogyTonemapCS,       sizeof(kTrilogyTonemapCS),       nullptr, &m_csTonemap)) ||
	    FAILED(dev->CreateVertexShader(kBlitVS,                  sizeof(kBlitVS),                 nullptr, &m_vsFullscreen)) ||
	    FAILED(dev->CreatePixelShader(kTrilogyEdgeAaPS,          sizeof(kTrilogyEdgeAaPS),        nullptr, &m_psEdgeAa))) {
		Shutdown();
		return false;
	}

	auto makeCB = [&](UINT bytes, ID3D11Buffer *&out) -> bool {
		D3D11_BUFFER_DESC bd = {};
		bd.ByteWidth = (bytes + 15u) & ~15u;
		bd.Usage = D3D11_USAGE_DYNAMIC;
		bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		return SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &out));
	};
	if (!makeCB(sizeof(TrilogyWorldCBData), m_cbWorld) ||
	    !makeCB(sizeof(TrilogySsgiCBData),  m_cbSsgi) ||
	    !makeCB(sizeof(TrilogySsrCBData),   m_cbSsr) ||
	    !makeCB(sizeof(TrilogyPostCBData),  m_cbPost)) {
		Shutdown();
		return false;
	}

	D3D11_SAMPLER_DESC sd = {};
	sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
	sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	sd.MaxLOD = D3D11_FLOAT32_MAX;
	if (FAILED(dev->CreateSamplerState(&sd, &m_smpPoint))) { Shutdown(); return false; }

	sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	if (FAILED(dev->CreateSamplerState(&sd, &m_smpLinear))) { Shutdown(); return false; }

	D3D11_SAMPLER_DESC csd = {};
	csd.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
	csd.AddressU = csd.AddressV = csd.AddressW = D3D11_TEXTURE_ADDRESS_BORDER;
	csd.BorderColor[0] = csd.BorderColor[1] = csd.BorderColor[2] = csd.BorderColor[3] = 1.0f;
	csd.ComparisonFunc = D3D11_COMPARISON_LESS_EQUAL;
	csd.MaxLOD = D3D11_FLOAT32_MAX;
	if (FAILED(dev->CreateSamplerState(&csd, &m_smpCmp))) { Shutdown(); return false; }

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

	// 1x1 white fallback (for AO=off)
	{
		uint8_t px = 255;
		D3D11_TEXTURE2D_DESC td = {};
		td.Width = td.Height = td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
		td.Format = DXGI_FORMAT_R8_UNORM;
		td.Usage = D3D11_USAGE_IMMUTABLE;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		D3D11_SUBRESOURCE_DATA init = { &px, 1, 0 };
		if (FAILED(dev->CreateTexture2D(&td, &init, &m_whiteTex)) ||
		    FAILED(dev->CreateShaderResourceView(m_whiteTex, nullptr, &m_whiteSrv))) {
			Shutdown();
			return false;
		}
	}
	// 1x1 neutral MatMask fallback (zero normal -> shader falls back to depth normal, tag=0)
	{
		uint32_t px = 0x00808080u;
		D3D11_TEXTURE2D_DESC td = {};
		td.Width = td.Height = td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
		td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		td.Usage = D3D11_USAGE_IMMUTABLE;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		D3D11_SUBRESOURCE_DATA init = { &px, 4, 0 };
		if (FAILED(dev->CreateTexture2D(&td, &init, &m_neutralMatTex)) ||
		    FAILED(dev->CreateShaderResourceView(m_neutralMatTex, nullptr, &m_neutralMatSrv))) {
			Shutdown();
			return false;
		}
	}
	// 1x1x3 dummy CSM Texture2DArray fallback (depth=1.0 -> fully lit when shadows off)
	{
		float ones[3] = { 1.0f, 1.0f, 1.0f };
		D3D11_TEXTURE2D_DESC td = {};
		td.Width = td.Height = td.MipLevels = td.SampleDesc.Count = 1;
		td.ArraySize = 3;
		td.Format = DXGI_FORMAT_R32_FLOAT;
		td.Usage = D3D11_USAGE_IMMUTABLE;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		D3D11_SUBRESOURCE_DATA init[3] = { { &ones[0], 4, 0 }, { &ones[1], 4, 0 }, { &ones[2], 4, 0 } };
		if (FAILED(dev->CreateTexture2D(&td, init, &m_dummyCsmTex)) ||
		    FAILED(dev->CreateShaderResourceView(m_dummyCsmTex, nullptr, &m_dummyCsmSrv))) {
			Shutdown();
			return false;
		}
	}
	// 1x1x6 dummy HDR TextureCube fallback (used when envCubemap=0 or interior)
	{
		float zero4[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
		D3D11_TEXTURE2D_DESC td = {};
		td.Width = td.Height = td.MipLevels = td.SampleDesc.Count = 1;
		td.ArraySize = 6;
		td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
		td.Usage = D3D11_USAGE_IMMUTABLE;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		td.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE;
		D3D11_SUBRESOURCE_DATA init[6] = {
			{ zero4, 16, 0 }, { zero4, 16, 0 }, { zero4, 16, 0 },
			{ zero4, 16, 0 }, { zero4, 16, 0 }, { zero4, 16, 0 }
		};
		D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
		svd.Format = td.Format;
		svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
		svd.TextureCube.MostDetailedMip = 0;
		svd.TextureCube.MipLevels = 1;
		if (FAILED(dev->CreateTexture2D(&td, init, &m_dummyCubeTex)) ||
		    FAILED(dev->CreateShaderResourceView(m_dummyCubeTex, &svd, &m_dummyCubeSrv))) {
			Shutdown();
			return false;
		}
	}

	Log("TrilogyPipeline: Next-Gen D3D11 pipeline ready (Live 360 HDR Cubemap, GPU Auto-Normals, 10-Mat PBR, 64 DynLights, SSGI, 3-CSM, GTAO, SSR)");
	return true;
}

void TrilogyPipeline::ReleaseTargets()
{
	SafeRel(m_colorCopySrv); SafeRel(m_colorCopyTex);
	for (int i = 0; i < 2; ++i) {
		SafeRel(m_hdrUav[i]);      SafeRel(m_hdrSrv[i]);      SafeRel(m_hdrTex[i]);
		SafeRel(m_taaUav[i]);      SafeRel(m_taaSrv[i]);      SafeRel(m_taaTex[i]);
		SafeRel(m_ssgiHistUav[i]); SafeRel(m_ssgiHistSrv[i]); SafeRel(m_ssgiHistTex[i]);
		SafeRel(m_ssrHistUav[i]);  SafeRel(m_ssrHistSrv[i]);  SafeRel(m_ssrHistTex[i]);
	}
	SafeRel(m_ssgiRawUav); SafeRel(m_ssgiRawSrv); SafeRel(m_ssgiRawTex);
	SafeRel(m_ssrRawUav);  SafeRel(m_ssrRawSrv);  SafeRel(m_ssrRawTex);
	for (int m = 0; m < kBloomMips; ++m) {
		SafeRel(m_bloomDownUav[m]); SafeRel(m_bloomDownSrv[m]); SafeRel(m_bloomDownTex[m]);
		SafeRel(m_bloomUpUav[m]);   SafeRel(m_bloomUpSrv[m]);   SafeRel(m_bloomUpTex[m]);
		m_bloomW[m] = m_bloomH[m] = 0;
	}
	m_w = m_h = m_halfW = m_halfH = 0;
	m_hasPrevVP = false;
	m_ssrWasEnabled = false;
	m_ssgiWasEnabled = false;
	m_taaWasEnabled = false;
}

void TrilogyPipeline::Shutdown()
{
	ReleaseTargets();
	m_ao.Shutdown();
	SafeRel(m_dummyCubeSrv);  SafeRel(m_dummyCubeTex);
	SafeRel(m_dummyCsmSrv);   SafeRel(m_dummyCsmTex);
	SafeRel(m_neutralMatSrv); SafeRel(m_neutralMatTex);
	SafeRel(m_whiteSrv);      SafeRel(m_whiteTex);
	SafeRel(m_dsOff);
	SafeRel(m_bsOpaque);
	SafeRel(m_rsNoCull);
	SafeRel(m_smpCmp);
	SafeRel(m_smpLinear);
	SafeRel(m_smpPoint);
	SafeRel(m_cbPost);
	SafeRel(m_cbSsr);
	SafeRel(m_cbSsgi);
	SafeRel(m_cbWorld);
	SafeRel(m_psEdgeAa);
	SafeRel(m_vsFullscreen);
	SafeRel(m_csTonemap);
	SafeRel(m_csBloomUp);
	SafeRel(m_csBloomDown);
	SafeRel(m_csBloomPrefilter);
	SafeRel(m_csTaa);
	SafeRel(m_csSsrComposite);
	SafeRel(m_csSsrTemporal);
	SafeRel(m_csSsrTrace);
	SafeRel(m_csSsgiComposite);
	SafeRel(m_csSsgiTemporal);
	SafeRel(m_csSsgiTrace);
	SafeRel(m_csFx);
	SafeRel(m_csWorld);
	m_dev = nullptr;
}

void TrilogyPipeline::ResetHistory()
{
	m_ao.ResetHistory();
	m_hasPrevVP = false;
}

bool TrilogyPipeline::EnsureSize(UINT w, UINT h)
{
	if (!m_dev || w < 64 || h < 64) return false;
	if (m_w == w && m_h == h && m_hdrTex[0]) return true;

	ReleaseTargets();

	const UINT hw = (w + 1u) / 2u;
	const UINT hh = (h + 1u) / 2u;

	auto makeHdr = [&](UINT tw, UINT th, ID3D11Texture2D *&tex, ID3D11ShaderResourceView *&srv, ID3D11UnorderedAccessView *&uav) -> bool {
		D3D11_TEXTURE2D_DESC td = {};
		td.Width = tw; td.Height = th; td.MipLevels = 1; td.ArraySize = 1;
		td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		td.SampleDesc.Count = 1;
		td.Usage = D3D11_USAGE_DEFAULT;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		return SUCCEEDED(m_dev->CreateTexture2D(&td, nullptr, &tex)) &&
		       SUCCEEDED(m_dev->CreateShaderResourceView(tex, nullptr, &srv)) &&
		       SUCCEEDED(m_dev->CreateUnorderedAccessView(tex, nullptr, &uav));
	};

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

	for (int i = 0; i < 2; ++i) {
		if (!makeHdr(w, h, m_hdrTex[i], m_hdrSrv[i], m_hdrUav[i]) ||
		    !makeHdr(w, h, m_taaTex[i], m_taaSrv[i], m_taaUav[i]) ||
		    !makeHdr(hw, hh, m_ssgiHistTex[i], m_ssgiHistSrv[i], m_ssgiHistUav[i]) ||
		    !makeHdr(hw, hh, m_ssrHistTex[i],  m_ssrHistSrv[i],  m_ssrHistUav[i])) {
			ReleaseTargets();
			return false;
		}
	}
	if (!makeHdr(hw, hh, m_ssgiRawTex, m_ssgiRawSrv, m_ssgiRawUav) ||
	    !makeHdr(hw, hh, m_ssrRawTex,  m_ssrRawSrv,  m_ssrRawUav)) {
		ReleaseTargets();
		return false;
	}

	UINT bw = hw, bh = hh;
	for (int m = 0; m < kBloomMips; ++m) {
		m_bloomW[m] = bw;
		m_bloomH[m] = bh;
		if (!makeHdr(bw, bh, m_bloomDownTex[m], m_bloomDownSrv[m], m_bloomDownUav[m]) ||
		    !makeHdr(bw, bh, m_bloomUpTex[m],   m_bloomUpSrv[m],   m_bloomUpUav[m])) {
			ReleaseTargets();
			return false;
		}
		bw = (bw > 2u) ? (bw / 2u) : 1u;
		bh = (bh > 2u) ? (bh / 2u) : 1u;
	}

	m_w = w; m_h = h; m_halfW = hw; m_halfH = hh;
	m_hasPrevVP = false;
	return true;
}

void TrilogyPipeline::Execute(ID3D11DeviceContext *ctx,
                              ID3D11Texture2D *colorTex,
                              ID3D11RenderTargetView *colorRtv,
                              ID3D11ShaderResourceView *depthDirectSrv,
                              ID3D11ShaderResourceView *matMaskSrv,
                              UINT w, UINT h,
                              const FrameCameraParams &cam,
                              const d11::ExecuteResult &execRes)
{
	if (!ctx || !m_csWorld || !colorTex || !colorRtv || !depthDirectSrv || w < 64 || h < 64)
		return;
	if (!g_cfg.trilogyEnabled) {
		ResetHistory();
		return;
	}
	if (!EnsureSize(w, h)) return;

	// ---- Pass 1: Shared 4-Mip Linear Depth Pyramid + UE4 GTAO ----
	ID3D11ShaderResourceView *aoSrv = m_ao.ComputeDepthAndAO(ctx, depthDirectSrv, w, h, cam);
	ID3D11ShaderResourceView *linDepthSrv = m_ao.LinDepthSrv();
	ID3D11ShaderResourceView *prevDepthSrv = m_ao.PrevDepthSrv();
	if (!linDepthSrv || !prevDepthSrv) return;

	// Snapshot 3D color buffer cleanly
	ID3D11RenderTargetView *nullRtvs[5] = {};
	ctx->OMSetRenderTargets(5, nullRtvs, nullptr);
	ctx->CopyResource(m_colorCopyTex, colorTex);

	// Sample exact 23-weather x 24h Trilogy VGD Classic Lighting curves on CPU
	TrilogyHourSample env = {};
	SampleBlendedWeather(cam.oldWeather, cam.newWeather, cam.weatherInterp, cam.clockHours, env);
	float postS[4] = { 2.0f, 1.05f, 1.10f, 1.0f };
	SamplePostSettings(cam.clockHours, postS);

	// Detect camera cut / teleport (> 6m jump) -> reset temporal history cleanly!
	bool canReproj = false;
	float invCurVP[16] = {};
	float reprojMat[16] = {};
	bool hasInvVP = cam.hasViewProj && InvertMat4(cam.viewProj, invCurVP);
	// Camera-relative inverse projection-rotation inv(V_rot * P) -> ZERO float32 cancellation stripes at large coords!
	float invCurVPRel[16] = {};
	if (cam.hasInvViewProjRel) {
		memcpy(invCurVPRel, cam.invViewProjRel, 64);
	} else if (hasInvVP) {
		// Fallback: right-multiply invCurVP by T(-camPos) in double
		double tNeg[16] = {
			1, 0, 0, 0,
			0, 1, 0, 0,
			0, 0, 1, 0,
			-(double)cam.camPos[0], -(double)cam.camPos[1], -(double)cam.camPos[2], 1
		};
		for (int r = 0; r < 4; ++r)
			for (int c = 0; c < 4; ++c) {
				double s = 0.0;
				for (int k = 0; k < 4; ++k) s += (double)invCurVP[r * 4 + k] * tNeg[k * 4 + c];
				invCurVPRel[r * 4 + c] = (float)s;
			}
	}
	if (hasInvVP && m_hasPrevVP) {
		float dx = cam.camPos[0] - m_prevCamPos[0];
		float dy = cam.camPos[1] - m_prevCamPos[1];
		float dz = cam.camPos[2] - m_prevCamPos[2];
		if (dx*dx + dy*dy + dz*dz < 36.0f) {
			MulMat4(invCurVP, m_prevVP, reprojMat);
			canReproj = true;
		}
	}

	// Smooth twilight / night blend (ZERO hard sunset snap, ZERO stars during bright orange sunset!)
	auto smoothstepF = [](float e0, float e1, float x) -> float {
		float t = ClampF((x - e0) / (e1 - e0), 0.0f, 1.0f);
		return t * t * (3.0f - 2.0f * t);
	};
	float nightClock = (cam.clockHours < 12.0f)
	                 ? (1.0f - smoothstepF(4.4f, 5.9f, cam.clockHours))
	                 : smoothstepF(20.2f, 21.6f, cam.clockHours);
	const bool isNight = (nightClock >= 0.5f);
	const float handoffFade = smoothstepF(0.06f, 0.34f, fabsf(nightClock - 0.5f) * 2.0f);
	float sunDir[3] = { cam.sunDir[0], cam.sunDir[1], cam.sunDir[2] };
	if (isNight) {
		// Trilogy Moon light direction (elevated soft night directional light)
		sunDir[0] = -0.35f; sunDir[1] = 0.55f; sunDir[2] = 0.76f;
	} else if (sunDir[2] < 0.16f) {
		// Match RenderCsmShadowMaps elevation clamp (0.16) so world bias & CSM direction agree 100%!
		sunDir[2] = 0.16f;
	}
	float sLen = sqrtf(sunDir[0]*sunDir[0] + sunDir[1]*sunDir[1] + sunDir[2]*sunDir[2]);
	if (sLen > 1e-4f) { sunDir[0] /= sLen; sunDir[1] /= sLen; sunDir[2] /= sLen; }
	else { sunDir[0] = 0.3f; sunDir[1] = 0.5f; sunDir[2] = 0.8f; }

	// Camera forward from view matrix
	float camFwd[3] = { cam.viewMat[2], cam.viewMat[6], cam.viewMat[10] };
	float fLen = sqrtf(camFwd[0]*camFwd[0] + camFwd[1]*camFwd[1] + camFwd[2]*camFwd[2]);
	if (fLen > 1e-4f) { camFwd[0] /= fLen; camFwd[1] /= fLen; camFwd[2] /= fLen; }
	else { camFwd[0] = 0.0f; camFwd[1] = 1.0f; camFwd[2] = 0.0f; }

	// Project sun direction onto screen UV for Light Shafts
	float sunScreenU = 0.5f, sunScreenV = 0.5f, sunVis = 0.0f;
	float sunDotFwd = sunDir[0]*camFwd[0] + sunDir[1]*camFwd[1] + sunDir[2]*camFwd[2];
	if (cam.hasViewProj && sunDotFwd > 0.05f) {
		float farSun[3] = { cam.camPos[0] + sunDir[0]*500.0f, cam.camPos[1] + sunDir[1]*500.0f, cam.camPos[2] + sunDir[2]*500.0f };
		float cx = farSun[0]*cam.viewProj[0] + farSun[1]*cam.viewProj[4] + farSun[2]*cam.viewProj[8]  + cam.viewProj[12];
		float cy = farSun[0]*cam.viewProj[1] + farSun[1]*cam.viewProj[5] + farSun[2]*cam.viewProj[9]  + cam.viewProj[13];
		float cw = farSun[0]*cam.viewProj[3] + farSun[1]*cam.viewProj[7] + farSun[2]*cam.viewProj[11] + cam.viewProj[15];
		if (cw > 0.1f) {
			sunScreenU = (cx / cw) * 0.5f + 0.5f;
			sunScreenV = 0.5f - (cy / cw) * 0.5f;
			sunVis = 1.0f;
		}
	}

	// Sanitize skyLower & fogColor:
	// 1) At dusk/night when PAK curve encodes 0, fall back smoothly to fogColor / skyUpper
	// 2) Correct UE4 BP_SkySphere green/cyan curve anomalies (e.g. ExtraSunnyLA 6-10h where G=1.0 > B=0.33,
	//    and SunnyLA skyLower=(0.068, 1.0, 1.0)) into authentic Rayleigh California azure!
	auto sanitizeSkyColor = [](float c[3], float maxPeak) {
		if (c[1] > c[2] * 0.85f && c[0] < c[1] * 0.50f) {
			const float lum = c[1] * 0.65f + c[2] * 0.35f;
			const float blue = (c[2] > lum * 0.92f) ? c[2] : LerpF(c[2], lum * 0.95f, 0.80f);
			c[2] = blue;
			c[1] = LerpF(c[1], blue * 0.72f, 0.85f);
			c[0] = (c[0] > blue * 0.38f) ? c[0] : LerpF(c[0], blue * 0.38f, 0.78f);
		}
		float mx = (c[0] > c[1]) ? (c[0] > c[2] ? c[0] : c[2]) : (c[1] > c[2] ? c[1] : c[2]);
		if (mx > maxPeak && mx > 1e-4f) {
			float s = maxPeak / mx;
			c[0] *= s; c[1] *= s; c[2] *= s;
		}
	};
	// Smoothly weather-interpolated fog, rainstorm & sandstorm parameters (zero pop on weather change!)
	// Only actual fog (9=FOGGY_SF) & sandstorm (19) trigger dense fog — NEVER rain (8, 16)!
	auto isFogId = [](int wid) -> float {
		return (wid == 9 || wid == 19) ? 1.0f : 0.0f;
	};
	auto isRainId = [](int wid) -> float {
		return (wid == 8 || wid == 16) ? 1.0f : 0.0f;
	};
	const float wT = ClampF(cam.weatherInterp, 0.0f, 1.0f);
	const float foggyBlend = LerpF(isFogId(cam.oldWeather), isFogId(cam.newWeather), wT);
	const float rainyWBlend = LerpF(isRainId(cam.oldWeather), isRainId(cam.newWeather), wT);
	const float sandBlend  = LerpF(cam.oldWeather == 19 ? 1.0f : 0.0f, cam.newWeather == 19 ? 1.0f : 0.0f, wT);
	const float rainC      = ClampF(cam.rain, 0.0f, 1.0f);
	const float rainStorm  = (rainC > rainyWBlend * 0.78f) ? rainC : (rainyWBlend * 0.78f);
	// Instant SA-MP wetness responsiveness (CWeather::WetRoads ramps slowly over 20-30s after /setweather)
	const float effWet     = (ClampF(cam.wetRoads, 0.0f, 1.0f) > rainC * 0.85f) ? ClampF(cam.wetRoads, 0.0f, 1.0f) : (rainC * 0.85f);

	float skyUp[3]   = { env.skyUpper[0], env.skyUpper[1], env.skyUpper[2] };
	float skyLow[3]  = { env.skyLower[0], env.skyLower[1], env.skyLower[2] };
	float fogCol[3]  = { env.fogColor[0], env.fogColor[1], env.fogColor[2] };
	float skyRefl[3] = { env.skyRefl[0],  env.skyRefl[1],  env.skyRefl[2]  };
	float skylight[3]= { env.skylight[0], env.skylight[1], env.skylight[2] };
	if (skyLow[0] + skyLow[1] + skyLow[2] < 0.008f) {
		if (fogCol[0] + fogCol[1] + fogCol[2] > 0.012f) {
			skyLow[0] = fogCol[0]; skyLow[1] = fogCol[1]; skyLow[2] = fogCol[2];
		} else {
			skyLow[0] = skyUp[0] * 0.8f + 0.015f;
			skyLow[1] = skyUp[1] * 0.8f + 0.020f;
			skyLow[2] = skyUp[2] * 0.8f + 0.032f;
		}
	}
	sanitizeSkyColor(skyUp,    0.80f);
	sanitizeSkyColor(skyLow,   0.92f);
	sanitizeSkyColor(fogCol,   0.58f);
	sanitizeSkyColor(skyRefl,  0.72f);
	sanitizeSkyColor(skylight, 0.52f);

	// SA-MP custom weathers (>= 23, e.g. /sw 30, /sw 33, /sw 45): respect live CTimeCycle sky/fog colors
	// instead of forcing bright daytime blue ExtraSunnyLA reflections onto dark/orange/foggy custom weathers!
	if (cam.customWeather) {
		auto s2l = [](float c) -> float { return powf(ClampF(c, 0.0f, 1.0f), 2.2f); };
		for (int i = 0; i < 3; ++i) {
			const float lt = s2l(cam.skyTop[i]);
			const float lb = s2l(cam.skyBot[i]);
			skyUp[i]    = lt;
			skyLow[i]   = lb;
			fogCol[i]   = lb * 0.85f;
			skyRefl[i]  = LerpF(lb, lt, 0.35f);
			skylight[i] = LerpF(skylight[i], LerpF(lt, lb, 0.5f) + 0.04f, 0.72f);
		}
	}

	// Authentic Trilogy VGD BP_SA_Overrides.RainySettings (*_Rainy_SF_VGD, RepressSkyAmt=0.65):
	// Cool overcast storm slate sky/fog/skylight/clouds instead of legacy GSG mint-green / red-brown curves!
	if (rainStorm > 0.01f) {
		const float stormSkyUp[3]  = { LerpF(0.058f, 0.014f, nightClock), LerpF(0.070f, 0.018f, nightClock), LerpF(0.088f, 0.028f, nightClock) };
		const float stormSkyLow[3] = { LerpF(0.078f, 0.020f, nightClock), LerpF(0.092f, 0.025f, nightClock), LerpF(0.110f, 0.036f, nightClock) };
		const float stormFog[3]    = { LerpF(0.052f, 0.011f, nightClock), LerpF(0.062f, 0.015f, nightClock), LerpF(0.076f, 0.022f, nightClock) };
		const float stormLight[3]  = { LerpF(0.098f, 0.042f, nightClock), LerpF(0.135f, 0.054f, nightClock), LerpF(0.155f, 0.072f, nightClock) };
		const float rt = ClampF(rainStorm * 0.90f, 0.0f, 0.92f);
		for (int i = 0; i < 3; ++i) {
			skyUp[i]    = LerpF(skyUp[i],    stormSkyUp[i],  rt);
			skyLow[i]   = LerpF(skyLow[i],   stormSkyLow[i], rt);
			fogCol[i]   = LerpF(fogCol[i],   stormFog[i],    rt);
			skyRefl[i]  = LerpF(skyRefl[i],  stormSkyLow[i], rt);
			skylight[i] = LerpF(skylight[i], stormLight[i],  rt);
		}
	}

	// Smoothly crossfade Sun -> Moon color during twilight, and suppress direct yellow sun during rainstorm!
	float sunC[3] = { env.sunColor[0], env.sunColor[1], env.sunColor[2] };
	const bool curveHasSun = (env.sunColor[3] > 0.02f) || (rainStorm < 0.25f);
	if (curveHasSun && (sunC[0] + sunC[1] + sunC[2] < 0.15f)) {
		sunC[0] = 1.0f; sunC[1] = 0.88f; sunC[2] = 0.72f;
	}
	const float stormSunFade = (1.0f - ClampF(rainStorm * 0.92f, 0.0f, 0.92f)) * handoffFade;
	sunC[0] = LerpF(sunC[0], 0.42f, nightClock) * stormSunFade;
	sunC[1] = LerpF(sunC[1], 0.52f, nightClock) * stormSunFade;
	sunC[2] = LerpF(sunC[2], 0.72f, nightClock) * stormSunFade;

	// Clean, crisp rain visibility (NO grey fog wall in rain! Only weather 9/19 get dense fog)
	float fogDens   = LerpF(0.00080f + rainC * 0.00035f, 0.0028f, foggyBlend);
	float fogStart  = LerpF(LerpF(95.0f, 85.0f, rainC), 38.0f, foggyBlend);
	float fogMaxOp  = LerpF(0.28f + rainC * 0.06f, 0.56f, foggyBlend);
	float fogIntEff = g_cfg.fogIntensity;
	if (g_cfg.fogDistOverride) {
		fogStart = ClampF(g_cfg.fogDist, 0.0f, 3600.0f);
		if (fogStart >= 3500.0f) {
			fogMaxOp  = 0.0f;
			fogIntEff = 0.0f;
		} else {
			// Scale density & opacity smoothly with fogStart so low values (0..200m) produce unmistakable
			// thick atmospheric fog even on clear weather or when Trilogy Height Fog slider was 0.
			const float fogSpan    = fogStart * 2.2f + 120.0f;
			const float customDens = 2.4f / fogSpan;
			const float customOp   = ClampF(1.0f - (fogStart / 1400.0f), 0.25f, 0.94f);
			if (customDens > fogDens) fogDens  = customDens;
			if (customOp   > fogMaxOp) fogMaxOp = customOp;
			if (fogIntEff < 0.85f) fogIntEff = 0.85f;
		}
	}

	// Stars strictly gated by dark night sky & clear weather (never leak onto sunset or rain clouds!)
	const float skyUpLuma = skyUp[0] * 0.2126f + skyUp[1] * 0.7152f + skyUp[2] * 0.0722f;
	const float darkSkyMask = 1.0f - smoothstepF(0.04f, 0.14f, skyUpLuma);
	const float starsAmt = smoothstepF(0.45f, 0.90f, nightClock) * darkSkyMask * (1.0f - rainStorm) * ClampF(env.extras[3] * 0.75f + 0.25f, 0.0f, 1.0f);

	// ---- Pass 2: Unified Trilogy World Lighting, Shadows, Sky, Fog, Water, Wet/Ripples & Materials ----
	TrilogyWorldCBData wcb = {};
	wcb.sizeInv[0]       = (float)w;
	wcb.sizeInv[1]       = (float)h;
	wcb.sizeInv[2]       = 1.0f / (float)w;
	wcb.sizeInv[3]       = 1.0f / (float)h;
	wcb.projInfo[0]      = cam.projScaleX;
	wcb.projInfo[1]      = cam.projScaleY;
	wcb.projInfo[2]      = cam.projA;
	wcb.projInfo[3]      = cam.projB;
	wcb.depthTime[0]     = cam.nearZ;
	wcb.depthTime[1]     = cam.farZ;
	wcb.depthTime[2]     = cam.timeSec;
	wcb.depthTime[3]     = (float)(m_frameIdx & 255u);
	wcb.camPosW[0]       = cam.camPos[0];
	wcb.camPosW[1]       = cam.camPos[1];
	wcb.camPosW[2]       = cam.camPos[2];
	wcb.camPosW[3]       = cam.inInterior ? 1.0f : 0.0f;
	wcb.camFwdW[0]       = camFwd[0];
	wcb.camFwdW[1]       = camFwd[1];
	wcb.camFwdW[2]       = camFwd[2];
	wcb.camFwdW[3]       = ClampF(cam.underWater, 0.0f, 1.0f);
	wcb.sunDirW[0]       = sunDir[0];
	wcb.sunDirW[1]       = sunDir[1];
	wcb.sunDirW[2]       = sunDir[2];
	wcb.sunDirW[3]       = isNight ? 1.0f : 0.0f;
	wcb.sunPosScreen[0]  = sunScreenU;
	wcb.sunPosScreen[1]  = sunScreenV;
	wcb.sunPosScreen[2]  = sunVis;
	wcb.sunPosScreen[3]  = ClampF(sunDotFwd, 0.0f, 1.0f);
	wcb.sunColor[0]      = sunC[0];
	wcb.sunColor[1]      = sunC[1];
	wcb.sunColor[2]      = sunC[2];
	wcb.sunColor[3]      = ClampF(env.extras[0] * 0.45f, 0.25f, 1.5f) * stormSunFade;
	wcb.skyUpper[0]      = skyUp[0];
	wcb.skyUpper[1]      = skyUp[1];
	wcb.skyUpper[2]      = skyUp[2];
	wcb.skyUpper[3]      = starsAmt;
	wcb.skyLower[0]      = skyLow[0];
	wcb.skyLower[1]      = skyLow[1];
	wcb.skyLower[2]      = skyLow[2];
	wcb.skyLower[3]      = nightClock * ClampF(env.extras[1], 0.0f, 1.2f);
	wcb.skylightCol[0]   = skylight[0];
	wcb.skylightCol[1]   = skylight[1];
	wcb.skylightCol[2]   = skylight[2];
	wcb.skylightCol[3]   = g_cfg.atmosphere;
	wcb.skyReflCol[0]    = skyRefl[0] > 0.02f ? skyRefl[0] : skyLow[0];
	wcb.skyReflCol[1]    = skyRefl[1] > 0.02f ? skyRefl[1] : skyLow[1];
	wcb.skyReflCol[2]    = skyRefl[2] > 0.02f ? skyRefl[2] : skyLow[2];
	wcb.skyReflCol[3]    = g_cfg.classicLighting ? 1.0f : 0.0f;
	wcb.uplightCol[0]    = env.uplight[0];
	wcb.uplightCol[1]    = env.uplight[1];
	wcb.uplightCol[2]    = env.uplight[2];
	wcb.uplightCol[3]    = ClampF(env.extras[2] + foggyBlend * 0.35f, 0.0f, 1.0f);
	wcb.fogColor[0]      = fogCol[0] > 0.01f ? fogCol[0] : skyLow[0];
	wcb.fogColor[1]      = fogCol[1] > 0.01f ? fogCol[1] : skyLow[1];
	wcb.fogColor[2]      = fogCol[2] > 0.01f ? fogCol[2] : skyLow[2];
	wcb.fogColor[3]      = fogIntEff;
	wcb.fogParams[0]     = fogDens;
	wcb.fogParams[1]     = 0.55f;
	wcb.fogParams[2]     = fogStart;
	wcb.fogParams[3]     = fogMaxOp;
	const float dayCloudUp[3]   = { LerpF(0.84f, env.cloudUpper[0] * 1.35f, 0.35f), LerpF(0.82f, env.cloudUpper[1] * 1.35f, 0.35f), LerpF(0.78f, env.cloudUpper[2] * 1.35f, 0.35f) };
	const float nightCloudUp[3] = { env.cloudUpper[0] > 0.02f ? env.cloudUpper[0] : 0.09f, env.cloudUpper[1] > 0.02f ? env.cloudUpper[1] : 0.11f, env.cloudUpper[2] > 0.02f ? env.cloudUpper[2] : 0.15f };
	float cUp[3]  = { LerpF(dayCloudUp[0], nightCloudUp[0], nightClock), LerpF(dayCloudUp[1], nightCloudUp[1], nightClock), LerpF(dayCloudUp[2], nightCloudUp[2], nightClock) };
	float cLow[3] = { LerpF(LerpF(0.28f, env.cloudLower[0] * 1.45f, 0.35f), 0.035f, nightClock),
	                  LerpF(LerpF(0.30f, env.cloudLower[1] * 1.45f, 0.35f), 0.042f, nightClock),
	                  LerpF(LerpF(0.36f, env.cloudLower[2] * 1.45f, 0.35f), 0.058f, nightClock) };
	if (rainStorm > 0.01f) {
		// Cool overcast storm clouds (eliminates red-brown legacy RainySF CloudLowerColor!)
		const float scUp[3]  = { LerpF(0.22f, 0.055f, nightClock), LerpF(0.25f, 0.062f, nightClock), LerpF(0.29f, 0.078f, nightClock) };
		const float scLow[3] = { LerpF(0.08f, 0.022f, nightClock), LerpF(0.095f, 0.026f, nightClock), LerpF(0.115f, 0.036f, nightClock) };
		for (int i = 0; i < 3; ++i) {
			cUp[i]  = LerpF(cUp[i],  scUp[i],  rainStorm * 0.90f);
			cLow[i] = LerpF(cLow[i], scLow[i], rainStorm * 0.90f);
		}
	}
	wcb.cloudUpper[0]    = cUp[0];
	wcb.cloudUpper[1]    = cUp[1];
	wcb.cloudUpper[2]    = cUp[2];
	const float curveCloud = ClampF(env.cloudParams[0] * 0.45f + env.cloudParams[1] * 0.35f, 0.0f, 0.90f);
	wcb.cloudUpper[3]    = ClampF((curveCloud > 0.05f ? curveCloud : 0.32f) + rainStorm * 0.50f, 0.18f, 0.94f);
	wcb.cloudLower[0]    = cLow[0];
	wcb.cloudLower[1]    = cLow[1];
	wcb.cloudLower[2]    = cLow[2];
	wcb.cloudLower[3]    = g_cfg.skyClouds ? 1.0f : 0.0f;
	wcb.weatherParams[0] = rainC;
	wcb.weatherParams[1] = effWet;
	wcb.weatherParams[2] = execRes.msaaActive ? 1.0f : 0.0f; // enables exact 4x MSAA skyCov blending!
	wcb.weatherParams[3] = sandBlend * 0.85f;
	wcb.waterParams[0]   = cam.waterLevel;
	wcb.waterParams[1]   = g_cfg.waterEnabled ? 1.0f : 0.0f;
	wcb.waterParams[2]   = g_cfg.wetRoads ? 1.0f : 0.0f;
	wcb.waterParams[3]   = g_cfg.rainRipples ? 1.0f : 0.0f;
	const bool csmOk     = execRes.csmValid && execRes.csmSrv != nullptr && g_cfg.shadowsQuality > 0;
	wcb.shadowParams[0]  = csmOk ? 1.0f : 0.0f;
	wcb.shadowParams[1]  = g_cfg.shadowStrength;
	wcb.shadowParams[2]  = execRes.csmInvRes;
	wcb.shadowParams[3]  = (g_cfg.contactShadows && g_cfg.shadowsQuality > 0) ? 1.0f : 0.0f;
	wcb.csmSplitDist[0]  = execRes.csmSplitDist[0];
	wcb.csmSplitDist[1]  = execRes.csmSplitDist[1];
	wcb.csmSplitDist[2]  = execRes.csmSplitDist[2];
	wcb.csmSplitDist[3]  = (float)execRes.csmCascadeCount;
	wcb.csmWorldTexel[0] = execRes.csmWorldTexel[0];
	wcb.csmWorldTexel[1] = execRes.csmWorldTexel[1];
	wcb.csmWorldTexel[2] = execRes.csmWorldTexel[2];
	wcb.csmWorldTexel[3] = g_cfg.lightShafts;
	wcb.featureFlags[0]  = (aoSrv != nullptr) ? 1.0f : 0.0f;
	wcb.featureFlags[1]  = g_cfg.aoMultiBounce ? 1.0f : 0.0f;
	wcb.featureFlags[2]  = g_cfg.aoDebug ? 1.0f : 0.0f;
	wcb.featureFlags[3]  = g_cfg.aoStrength;
	wcb.featureFlags2[0] = g_cfg.carPbr ? 1.0f : 0.0f;
	wcb.featureFlags2[1] = g_cfg.dynLights;
	wcb.featureFlags2[2] = g_cfg.foliageSss ? 1.0f : 0.0f;
	wcb.featureFlags2[3] = g_cfg.weatherFx ? 1.0f : 0.0f;
	wcb.ssrFlags[0]      = g_cfg.ssrEnabled ? 1.0f : 0.0f;
	wcb.ssrFlags[1]      = cam.inInterior ? 0.58f : 0.85f;
	wcb.ssrFlags[2]      = cam.sheltered ? 1.0f : 0.0f; // GTA:SA CCullZones::CamNoRain() -> bUseRainCulling!
	wcb.ssrFlags[3]      = cam.clockHours;
	memcpy(wcb.mInvViewProj, invCurVPRel, 64);
	memcpy(wcb.mViewProj,    cam.viewProj, 64);
	for (int c = 0; c < 3; ++c) memcpy(wcb.mCsmVP[c], execRes.csmLightVP[c], 64);
	int nLights = (cam.numLights > FrameCameraParams::kMaxLights) ? FrameCameraParams::kMaxLights : cam.numLights;
	wcb.lightMeta[0] = (float)nLights;
	wcb.lightMeta[1] = g_cfg.aoPower;
	wcb.lightMeta[2] = (g_cfg.taaQuality > 0) ? 1.0f : 0.0f;
	wcb.lightMeta[3] = nightClock;
	for (int i = 0; i < nLights; ++i) {
		const auto &L = cam.lights[i];
		wcb.lightPosRad[i][0]  = L.pos[0];   wcb.lightPosRad[i][1]  = L.pos[1];   wcb.lightPosRad[i][2]  = L.pos[2];   wcb.lightPosRad[i][3]  = L.radius;
		wcb.lightDirType[i][0] = L.dir[0];   wcb.lightDirType[i][1] = L.dir[1];   wcb.lightDirType[i][2] = L.dir[2];   wcb.lightDirType[i][3] = L.type;
		wcb.lightColInt[i][0]  = L.color[0]; wcb.lightColInt[i][1]  = L.color[1]; wcb.lightColInt[i][2]  = L.color[2]; wcb.lightColInt[i][3]  = L.intensity;
	}

	const bool isIndoorOrSky = cam.inInterior;
	const bool envCubeOk = execRes.envCubeValid && execRes.envCubeSrv != nullptr && g_cfg.envCubemap && !isIndoorOrSky;
	wcb.envCubeMeta[0] = envCubeOk ? 1.0f : 0.0f;
	wcb.envCubeMeta[1] = g_cfg.ssgiEnabled ? g_cfg.ssgiStrength : 0.0f;
	wcb.envCubeMeta[2] = 0.0f;
	wcb.envCubeMeta[3] = 0.0f;

	ID3D11SamplerState *smps[3] = { m_smpPoint, m_smpLinear, m_smpCmp };
	ID3D11ShaderResourceView  *nullSrvs[7] = {};
	ID3D11UnorderedAccessView *nullUavs[1] = {};
	ID3D11ShaderResourceView *cubeSrv = envCubeOk ? execRes.envCubeSrv : m_dummyCubeSrv;

	WriteCB(ctx, m_cbWorld, wcb);
	ctx->CSSetSamplers(0, 3, smps);
	ctx->CSSetConstantBuffers(0, 1, &m_cbWorld);
	ctx->CSSetShader(m_csWorld, nullptr, 0);
	ID3D11ShaderResourceView *worldSrvs[7] = {
		m_colorCopySrv,
		depthDirectSrv,
		linDepthSrv,
		matMaskSrv ? matMaskSrv : m_neutralMatSrv,
		aoSrv ? aoSrv : m_whiteSrv,
		csmOk ? execRes.csmSrv : m_dummyCsmSrv,
		cubeSrv
	};
	ctx->CSSetShaderResources(0, 7, worldSrvs);
	ctx->CSSetUnorderedAccessViews(0, 1, &m_hdrUav[0], nullptr);
	ctx->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);
	ctx->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
	ctx->CSSetShaderResources(0, 7, nullSrvs);

	// ---- Pass 2B: Water, Wet Roads/Ripples, Dynamic Lights/Coronas, Height Fog, Light Shafts & Rain ----
	ctx->CSSetShader(m_csFx, nullptr, 0);
	ID3D11ShaderResourceView *fxSrvs[5] = {
		m_hdrSrv[0],
		m_colorCopySrv,
		depthDirectSrv,
		linDepthSrv,
		matMaskSrv ? matMaskSrv : m_neutralMatSrv
	};
	ctx->CSSetShaderResources(0, 5, fxSrvs);
	ctx->CSSetUnorderedAccessViews(0, 1, &m_hdrUav[1], nullptr);
	ctx->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);
	ctx->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
	ctx->CSSetShaderResources(0, 5, nullSrvs);

	int curHdrIdx = 1;
	ID3D11ShaderResourceView *curHdrSrv = m_hdrSrv[curHdrIdx];

	// ---- Pass 2C: Half-Res Temporal SSGI Indirect Color Bounce (sunlit facades, bricks, LV neon, headlights & sirens!) ----
	const bool runSsgi = g_cfg.ssgiEnabled && g_cfg.ssgiStrength > 0.01f && !g_cfg.aoDebug && hasInvVP &&
	                     m_csSsgiTrace && m_csSsgiTemporal && m_csSsgiComposite && m_ssgiRawUav;
	const bool canSsgiReproj = canReproj && m_ssgiWasEnabled;
	m_ssgiWasEnabled = runSsgi;
	if (runSsgi) {
		TrilogySsgiCBData gcb = {};
		gcb.fullSizeInv[0] = (float)w;              gcb.fullSizeInv[1] = (float)h;
		gcb.fullSizeInv[2] = 1.0f / (float)w;       gcb.fullSizeInv[3] = 1.0f / (float)h;
		gcb.halfSizeInv[0] = (float)m_halfW;        gcb.halfSizeInv[1] = (float)m_halfH;
		gcb.halfSizeInv[2] = 1.0f / (float)m_halfW; gcb.halfSizeInv[3] = 1.0f / (float)m_halfH;
		gcb.camPosW[0]     = cam.camPos[0]; gcb.camPosW[1] = cam.camPos[1]; gcb.camPosW[2] = cam.camPos[2]; gcb.camPosW[3] = cam.farZ;
		gcb.ssgiParams[0]  = canSsgiReproj ? 1.0f : 0.0f;
		gcb.ssgiParams[1]  = g_cfg.ssgiStrength;
		gcb.ssgiParams[2]  = (float)(m_frameIdx & 255u);
		gcb.ssgiParams[3]  = nightClock;
		gcb.projInfo[0]    = cam.projA;
		gcb.projInfo[1]    = cam.projB;
		gcb.projInfo[2]    = cam.nearZ;
		gcb.projInfo[3]    = cam.farZ;
		memcpy(gcb.mViewProj,    cam.viewProj, 64);
		memcpy(gcb.mInvViewProj, invCurVPRel,  64);
		memcpy(gcb.mReproj,      reprojMat,    64);
		WriteCB(ctx, m_cbSsgi, gcb);
		ctx->CSSetConstantBuffers(0, 1, &m_cbSsgi);

		// 2C-1: Half-res 4-ray hemisphere bounce trace
		ID3D11ShaderResourceView *giTraceSrvs[6] = {
			curHdrSrv, m_colorCopySrv, depthDirectSrv, linDepthSrv, matMaskSrv ? matMaskSrv : m_neutralMatSrv, prevDepthSrv
		};
		ctx->CSSetShader(m_csSsgiTrace, nullptr, 0);
		ctx->CSSetShaderResources(0, 6, giTraceSrvs);
		ctx->CSSetUnorderedAccessViews(0, 1, &m_ssgiRawUav, nullptr);
		ctx->Dispatch((m_halfW + 7u) / 8u, (m_halfH + 7u) / 8u, 1u);
		ctx->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
		ctx->CSSetShaderResources(0, 6, nullSrvs);

		// 2C-2: Spatial-temporal bilateral denoise
		const int prevGi = m_ssgiIdx;
		const int curGi  = m_ssgiIdx ^ 1;
		ID3D11ShaderResourceView *giTempSrvs[6] = {
			m_ssgiRawSrv, m_ssgiHistSrv[prevGi], depthDirectSrv, linDepthSrv, matMaskSrv ? matMaskSrv : m_neutralMatSrv, prevDepthSrv
		};
		ctx->CSSetShader(m_csSsgiTemporal, nullptr, 0);
		ctx->CSSetShaderResources(0, 6, giTempSrvs);
		ctx->CSSetUnorderedAccessViews(0, 1, &m_ssgiHistUav[curGi], nullptr);
		ctx->Dispatch((m_halfW + 7u) / 8u, (m_halfH + 7u) / 8u, 1u);
		ctx->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
		ctx->CSSetShaderResources(0, 6, nullSrvs);
		m_ssgiIdx = curGi;

		// 2C-3: Full-res bilateral upsample & surface-albedo indirect color bounce into alternate HDR buffer
		const int nextHdrIdx = curHdrIdx ^ 1;
		ID3D11ShaderResourceView *giCompSrvs[7] = {
			curHdrSrv, m_ssgiHistSrv[curGi], depthDirectSrv, linDepthSrv, matMaskSrv ? matMaskSrv : m_neutralMatSrv, nullptr, m_colorCopySrv
		};
		ctx->CSSetShader(m_csSsgiComposite, nullptr, 0);
		ctx->CSSetShaderResources(0, 7, giCompSrvs);
		ctx->CSSetUnorderedAccessViews(0, 1, &m_hdrUav[nextHdrIdx], nullptr);
		ctx->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);
		ctx->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
		ctx->CSSetShaderResources(0, 7, nullSrvs);
		curHdrIdx = nextHdrIdx;
		curHdrSrv = m_hdrSrv[curHdrIdx];
	}

	// ---- Pass 3: Half-Res Temporal SSR + Live 360 HDR Cubemap Composite ----
	const bool runSsr = g_cfg.ssrEnabled && !g_cfg.aoDebug && hasInvVP;
	const bool canSsrReproj = canReproj && m_ssrWasEnabled;
	m_ssrWasEnabled = runSsr;
	if (runSsr) {
		TrilogySsrCBData scb = {};
		scb.fullSizeInv[0] = (float)w;       scb.fullSizeInv[1] = (float)h;
		scb.fullSizeInv[2] = 1.0f / (float)w; scb.fullSizeInv[3] = 1.0f / (float)h;
		scb.halfSizeInv[0] = (float)m_halfW;       scb.halfSizeInv[1] = (float)m_halfH;
		scb.halfSizeInv[2] = 1.0f / (float)m_halfW; scb.halfSizeInv[3] = 1.0f / (float)m_halfH;
		scb.camPosW[0]     = cam.camPos[0]; scb.camPosW[1] = cam.camPos[1]; scb.camPosW[2] = cam.camPos[2]; scb.camPosW[3] = cam.farZ;
		scb.skyReflCol[0]  = wcb.skyReflCol[0]; scb.skyReflCol[1] = wcb.skyReflCol[1]; scb.skyReflCol[2] = wcb.skyReflCol[2];
		// Freeze SSR IGN jitter when TAA=0 so half-res reflections NEVER boil!
		scb.skyReflCol[3]  = (g_cfg.taaQuality > 0) ? (float)(m_frameIdx & 255u) : 0.0f;
		scb.skyUpper[0]    = wcb.skyUpper[0]; scb.skyUpper[1] = wcb.skyUpper[1]; scb.skyUpper[2] = wcb.skyUpper[2]; scb.skyUpper[3] = nightClock;
		scb.skyLower[0]    = wcb.skyLower[0]; scb.skyLower[1] = wcb.skyLower[1]; scb.skyLower[2] = wcb.skyLower[2]; scb.skyLower[3] = wcb.skyLower[3];
		scb.sunDirRain[0]  = wcb.sunDirW[0];  scb.sunDirRain[1] = wcb.sunDirW[1]; scb.sunDirRain[2] = wcb.sunDirW[2]; scb.sunDirRain[3] = rainC;
		scb.ssrParams[0]   = canSsrReproj ? 1.0f : 0.0f;
		scb.ssrParams[1]   = isIndoorOrSky ? 1.0f : 0.0f;
		scb.ssrParams[2]   = (g_cfg.rainRipples && !cam.sheltered && !isIndoorOrSky && rainC > 0.04f) ? rainC : 0.0f;
		scb.ssrParams[3]   = cam.timeSec;
		scb.projInfo[0]    = cam.projA;
		scb.projInfo[1]    = cam.projB;
		scb.projInfo[2]    = cam.nearZ;
		scb.projInfo[3]    = cam.farZ;
		memcpy(scb.mViewProj,    cam.viewProj, 64);
		memcpy(scb.mInvViewProj, invCurVPRel,  64);
		memcpy(scb.mReproj,      reprojMat,    64);
		scb.envCubeParams[0] = envCubeOk ? 1.0f : 0.0f;
		WriteCB(ctx, m_cbSsr, scb);
		ctx->CSSetConstantBuffers(0, 1, &m_cbSsr);

		// 3A: Half-res raymarch (reads curHdrSrv with GI already composited!)
		ID3D11ShaderResourceView *traceSrvs[6] = {
			curHdrSrv, nullptr, depthDirectSrv, linDepthSrv, matMaskSrv ? matMaskSrv : m_neutralMatSrv, prevDepthSrv
		};
		ctx->CSSetShader(m_csSsrTrace, nullptr, 0);
		ctx->CSSetShaderResources(0, 6, traceSrvs);
		ctx->CSSetUnorderedAccessViews(0, 1, &m_ssrRawUav, nullptr);
		ctx->Dispatch((m_halfW + 7u) / 8u, (m_halfH + 7u) / 8u, 1u);
		ctx->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
		ctx->CSSetShaderResources(0, 6, nullSrvs);

		// 3B: Temporal stabilization
		const int prevSsr = m_ssrIdx;
		const int curSsr  = m_ssrIdx ^ 1;
		ID3D11ShaderResourceView *tempSrvs[6] = {
			m_ssrRawSrv, m_ssrHistSrv[prevSsr], depthDirectSrv, linDepthSrv, nullptr, prevDepthSrv
		};
		ctx->CSSetShader(m_csSsrTemporal, nullptr, 0);
		ctx->CSSetShaderResources(0, 6, tempSrvs);
		ctx->CSSetUnorderedAccessViews(0, 1, &m_ssrHistUav[curSsr], nullptr);
		ctx->Dispatch((m_halfW + 7u) / 8u, (m_halfH + 7u) / 8u, 1u);
		ctx->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
		ctx->CSSetShaderResources(0, 6, nullSrvs);
		m_ssrIdx = curSsr;

		// 3C: 3x3 Gaussian Bilateral SSR + Live 360 HDR Cubemap composite into alternate HDR buffer
		const int nextHdrIdx = curHdrIdx ^ 1;
		ID3D11ShaderResourceView *compSrvs[7] = {
			curHdrSrv, m_ssrHistSrv[curSsr], depthDirectSrv, linDepthSrv, matMaskSrv ? matMaskSrv : m_neutralMatSrv, nullptr, cubeSrv
		};
		ctx->CSSetShader(m_csSsrComposite, nullptr, 0);
		ctx->CSSetShaderResources(0, 7, compSrvs);
		ctx->CSSetUnorderedAccessViews(0, 1, &m_hdrUav[nextHdrIdx], nullptr);
		ctx->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);
		ctx->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
		ctx->CSSetShaderResources(0, 7, nullSrvs);
		curHdrIdx = nextHdrIdx;
		curHdrSrv = m_hdrSrv[curHdrIdx];
	}

	// ---- Pass 4: Optional UE4 TAA (ONLY when taa=1; zero camera-only ghosting when taa=0 + 4x MSAA + FXAA Q39!) ----
	const bool runFullTaa = (g_cfg.taaQuality > 0 && !g_cfg.aoDebug);
	const bool runTaa = runFullTaa;
	const bool canTaaReproj = canReproj && m_taaWasEnabled;
	m_taaWasEnabled = runTaa;
	const bool runBloom = (g_cfg.bloomIntensity > 0.005f && !g_cfg.aoDebug);

	TrilogyPostCBData pcb = {};
	pcb.sizeInv[0]      = (float)w;       pcb.sizeInv[1]      = (float)h;
	pcb.sizeInv[2]      = 1.0f / (float)w; pcb.sizeInv[3]     = 1.0f / (float)h;
	pcb.jitterParams[0] = execRes.jitterActive ? execRes.jitterX : 0.0f;
	pcb.jitterParams[1] = execRes.jitterActive ? execRes.jitterY : 0.0f;
	pcb.jitterParams[2] = canTaaReproj ? 1.0f : 0.0f;
	pcb.jitterParams[3] = runFullTaa ? 1.0f : 0.0f;
	pcb.taaParams[0]    = 0.14f;
	pcb.taaParams[1]    = g_cfg.taaSharpen;
	pcb.taaParams[2]    = (float)(m_frameIdx & 255u);
	pcb.taaParams[3]    = cam.farZ;
	// Soft-knee Bloom threshold: ONLY true HDR peaks bloom (starts at ~0.85-0.95 linear, ZERO road haze!)
	const float nightBloomMod = ClampF(postS[0] * 0.22f, 0.65f, 1.05f);
	pcb.bloomParams[0]  = LerpF(1.25f, 1.15f, nightClock);
	pcb.bloomParams[1]  = 0.30f;
	pcb.bloomParams[2]  = runBloom ? (g_cfg.bloomIntensity * nightBloomMod) : 0.0f;
	pcb.bloomParams[3]  = 0.62f;
	pcb.acesParams[0]   = 0.85f;
	pcb.acesParams[1]   = 0.58f;
	pcb.acesParams[2]   = 0.35f;
	pcb.acesParams[3]   = 0.002f;
	// Calibrated fixed exposure for shadow-preserving ACES AP1 filmic curve (readable interiors + crisp day/night!)
	// When ACES tonemapper is OFF (e.g. user enabled only a single effect from Standard), keep exposure & white-balance neutral.
	const float baseExp = g_cfg.tonemapEnabled ? (isIndoorOrSky ? 1.04f : LerpF(1.02f, 0.98f, nightClock)) : 1.0f;
	pcb.gradeParams[0]  = g_cfg.exposure * baseExp;
	pcb.gradeParams[1]  = g_cfg.tonemapEnabled ? (g_cfg.saturation * ClampF(postS[1] * 0.95f, 0.95f, 1.07f)) : g_cfg.saturation;
	pcb.gradeParams[2]  = 1.00f;
	pcb.gradeParams[3]  = g_cfg.tonemapEnabled ? 1.0f : 0.0f;
	// Trilogy 6250K warm-neutral white balance (neutral 1.0 when tonemapper is OFF)
	pcb.whiteBal[0]     = g_cfg.tonemapEnabled ? 1.016f : 1.0f;
	pcb.whiteBal[1]     = 1.000f;
	pcb.whiteBal[2]     = g_cfg.tonemapEnabled ? 0.980f : 1.0f;
	pcb.whiteBal[3]     = g_cfg.aoDebug ? 1.0f : 0.0f;
	pcb.projInfo[0]     = cam.projA;
	pcb.projInfo[1]     = cam.projB;
	pcb.projInfo[2]     = cam.nearZ;
	pcb.projInfo[3]     = cam.farZ;
	memcpy(pcb.mReproj, reprojMat, 64);

	ID3D11ShaderResourceView *postSrcSrv = curHdrSrv;
	if (runTaa) {
		const int prevTaa = m_taaIdx;
		const int curTaa  = m_taaIdx ^ 1;
		WriteCB(ctx, m_cbPost, pcb);
		ctx->CSSetConstantBuffers(0, 1, &m_cbPost);
		ctx->CSSetShader(m_csTaa, nullptr, 0);
		ID3D11ShaderResourceView *taaSrvs[5] = { curHdrSrv, m_taaSrv[prevTaa], depthDirectSrv, linDepthSrv, prevDepthSrv };
		ctx->CSSetShaderResources(0, 5, taaSrvs);
		ctx->CSSetUnorderedAccessViews(0, 1, &m_taaUav[curTaa], nullptr);
		ctx->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);
		ctx->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
		ctx->CSSetShaderResources(0, 5, nullSrvs);
		postSrcSrv = m_taaSrv[curTaa];
		m_taaIdx = curTaa;
	}

	// ---- Pass 5: 5-Mip UE4 Gaussian HDR Bloom ----
	ID3D11ShaderResourceView *bloomFinalSrv = m_whiteSrv;
	if (runBloom) {
		ctx->CSSetConstantBuffers(0, 1, &m_cbPost);
		// Mip 0 prefilter from full-res HDR
		pcb.mipSizeInv[0] = (float)m_bloomW[0]; pcb.mipSizeInv[1] = (float)m_bloomH[0];
		pcb.mipSizeInv[2] = 1.0f / (float)w;    pcb.mipSizeInv[3] = 1.0f / (float)h;
		WriteCB(ctx, m_cbPost, pcb);
		ctx->CSSetShader(m_csBloomPrefilter, nullptr, 0);
		ctx->CSSetShaderResources(0, 1, &postSrcSrv);
		ctx->CSSetUnorderedAccessViews(0, 1, &m_bloomDownUav[0], nullptr);
		ctx->Dispatch((m_bloomW[0] + 7u) / 8u, (m_bloomH[0] + 7u) / 8u, 1u);
		ctx->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
		ctx->CSSetShaderResources(0, 1, nullSrvs);

		// Downsample mips 1..4
		ctx->CSSetShader(m_csBloomDown, nullptr, 0);
		for (int m = 1; m < kBloomMips; ++m) {
			pcb.mipSizeInv[0] = (float)m_bloomW[m];           pcb.mipSizeInv[1] = (float)m_bloomH[m];
			pcb.mipSizeInv[2] = 1.0f / (float)m_bloomW[m - 1]; pcb.mipSizeInv[3] = 1.0f / (float)m_bloomH[m - 1];
			WriteCB(ctx, m_cbPost, pcb);
			ctx->CSSetShaderResources(0, 1, &m_bloomDownSrv[m - 1]);
			ctx->CSSetUnorderedAccessViews(0, 1, &m_bloomDownUav[m], nullptr);
			ctx->Dispatch((m_bloomW[m] + 7u) / 8u, (m_bloomH[m] + 7u) / 8u, 1u);
			ctx->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
			ctx->CSSetShaderResources(0, 1, nullSrvs);
		}

		// Upsample & accumulate 4 -> 3 -> 2 -> 1 -> 0
		ctx->CSSetShader(m_csBloomUp, nullptr, 0);
		ID3D11ShaderResourceView *prevUpSrv = m_bloomDownSrv[kBloomMips - 1];
		for (int m = kBloomMips - 2; m >= 0; --m) {
			pcb.mipSizeInv[0] = (float)m_bloomW[m];           pcb.mipSizeInv[1] = (float)m_bloomH[m];
			pcb.mipSizeInv[2] = 1.0f / (float)m_bloomW[m + 1]; pcb.mipSizeInv[3] = 1.0f / (float)m_bloomH[m + 1];
			WriteCB(ctx, m_cbPost, pcb);
			ID3D11ShaderResourceView *upSrvs[2] = { prevUpSrv, m_bloomDownSrv[m] };
			ctx->CSSetShaderResources(0, 2, upSrvs);
			ctx->CSSetUnorderedAccessViews(0, 1, &m_bloomUpUav[m], nullptr);
			ctx->Dispatch((m_bloomW[m] + 7u) / 8u, (m_bloomH[m] + 7u) / 8u, 1u);
			ctx->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
			ctx->CSSetShaderResources(0, 2, nullSrvs);
			prevUpSrv = m_bloomUpSrv[m];
		}
		bloomFinalSrv = prevUpSrv;
	}
	ctx->CSSetShader(nullptr, nullptr, 0);

	// ---- Pass 6A: Compute ACES Filmic Tonemapper + Bloom + Dither -> free m_hdrTex (sRGB + Luma in .a) ----
	const int toneOutIdx = (postSrcSrv == m_hdrSrv[0]) ? 1 : 0;
	WriteCB(ctx, m_cbPost, pcb);
	ctx->CSSetConstantBuffers(0, 1, &m_cbPost);
	ctx->CSSetShader(m_csTonemap, nullptr, 0);
	ID3D11ShaderResourceView *toneSrvs[2] = { postSrcSrv, bloomFinalSrv };
	ctx->CSSetShaderResources(0, 2, toneSrvs);
	ctx->CSSetUnorderedAccessViews(0, 1, &m_hdrUav[toneOutIdx], nullptr);
	ctx->Dispatch((w + 7u) / 8u, (h + 7u) / 8u, 1u);
	ctx->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
	ctx->CSSetShaderResources(0, 2, nullSrvs);
	ctx->CSSetShader(nullptr, nullptr, 0);

	// ---- Pass 6B: Conservative FXAA 3.11 Q29 Post-Tonemap Edge AA -> 3D Color RTV (0% HUD blur, 0% texture blur!) ----
	D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f };
	ctx->OMSetRenderTargets(1, &colorRtv, nullptr);
	ctx->RSSetViewports(1, &vp);
	ctx->RSSetState(m_rsNoCull);
	ctx->OMSetBlendState(m_bsOpaque, nullptr, 0xFFFFFFFFu);
	ctx->OMSetDepthStencilState(m_dsOff, 0);
	ctx->IASetInputLayout(nullptr);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx->VSSetShader(m_vsFullscreen, nullptr, 0);
	ctx->PSSetShader(m_psEdgeAa, nullptr, 0);
	ctx->PSSetConstantBuffers(0, 1, &m_cbPost);
	ctx->PSSetSamplers(0, 2, smps);
	ID3D11ShaderResourceView *edgeSrv = m_hdrSrv[toneOutIdx];
	ctx->PSSetShaderResources(0, 1, &edgeSrv);
	ctx->Draw(3, 0);

	// Cleanly unbind all resources so D3D11Executor resumes 2D HUD/chat/nametags with 0 hazards!
	ctx->PSSetShaderResources(0, 1, nullSrvs);
	ctx->OMSetRenderTargets(1, nullRtvs, nullptr);

	// Commit previous-frame linear depth AFTER GTAO, SSR, and TAA have all finished reading PrevDepthSrv()!
	m_ao.CommitPrevDepth(ctx, cam);

	// Save camera state for next frame's temporal reprojection
	if (cam.hasViewProj) {
		memcpy(m_prevVP, cam.viewProj, sizeof(m_prevVP));
		memcpy(m_prevCamPos, cam.camPos, sizeof(m_prevCamPos));
		m_hasPrevVP = true;
	} else {
		m_hasPrevVP = false;
	}
	++m_frameIdx;
}

namespace {

static constexpr size_t kTcTableSize = 8u * 23u; // 184 bytes = [8 time samples][23 weathers]

struct TimeCycleBackup {
	bool    captured = false;
	bool    applied  = false;
	uint8_t origAmbR[kTcTableSize];
	uint8_t origAmbG[kTcTableSize];
	uint8_t origAmbB[kTcTableSize];
	uint8_t origObjR[kTcTableSize];
	uint8_t origObjG[kTcTableSize];
	uint8_t origObjB[kTcTableSize];
	uint8_t origPfx1A[kTcTableSize];
	uint8_t origPfx2A[kTcTableSize];
	uint8_t origDirM[kTcTableSize];

	uint8_t trilAmbR[kTcTableSize];
	uint8_t trilAmbG[kTcTableSize];
	uint8_t trilAmbB[kTcTableSize];
	uint8_t trilObjR[kTcTableSize];
	uint8_t trilObjG[kTcTableSize];
	uint8_t trilObjB[kTcTableSize];
	uint8_t trilPfx1A[kTcTableSize];
	uint8_t trilPfx2A[kTcTableSize];
	uint8_t trilDirM[kTcTableSize];
};

static TimeCycleBackup g_tcOverride = {};

static uint8_t ClampU8(float v)
{
	if (v < 0.0f) return 0u;
	if (v > 255.0f) return 255u;
	return (uint8_t)(v + 0.5f);
}

static bool IsGtaSaUs10ForTc()
{
	__try {
		return (*reinterpret_cast<const uint32_t *>(0x0082457C) == 0x000094BFu) ||
		       (*reinterpret_cast<const uint8_t *>(0x005BBAC0) == 0x81u ||
		        *reinterpret_cast<const uint8_t *>(0x005BBAC0) == 0x83u ||
		        *reinterpret_cast<const uint8_t *>(0x005BBAC0) == 0x55u ||
		        *reinterpret_cast<const uint8_t *>(0x005BBAC0) == 0xE9u);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
}

static void BuildTrilogyTimeCycleTables(TimeCycleBackup &tc)
{
	// Exact GTA:SA aTimeSamples[8] = { 0, 5, 6, 7, 12, 19, 20, 22 }
	static const int kSampleHour[8] = { 0, 5, 6, 7, 12, 19, 20, 22 };
	for (int t = 0; t < 8; ++t) {
		const int h = kSampleHour[t];
		const bool isNight = (h == 0 || h == 22);
		const bool isDusk  = (h == 5 || h == 6 || h == 19 || h == 20);
		for (int w = 0; w < 23; ++w) {
			const size_t idx = (size_t)t * 23u + (size_t)w;
			const TrilogyHourSample &s = kTrilogyWeatherData[w][h];
			const bool isRain = (w == 8 || w == 16);
			const bool isFog  = (w == 9 || w == 19);

			// Normalized subtle tint from Steam Trilogy skylight curve (prevents extreme mono-channel red/purple!)
			float sr = ClampF(s.skylight[0], 0.02f, 1.0f);
			float sg = ClampF(s.skylight[1], 0.02f, 1.0f);
			float sb = ClampF(s.skylight[2], 0.02f, 1.0f);
			const float sAvg = (sr + sg + sb) * (1.0f / 3.0f);
			if (sAvg > 1e-3f) { sr /= sAvg; sg /= sAvg; sb /= sAvg; }
			else              { sr = sg = sb = 1.0f; }
			sr = LerpF(1.0f, ClampF(sr, 0.78f, 1.22f), 0.35f);
			sg = LerpF(1.0f, ClampF(sg, 0.78f, 1.22f), 0.35f);
			sb = LerpF(1.0f, ClampF(sb, 0.78f, 1.22f), 0.35f);
			if (isRain) { sr = 0.90f; sg = 0.98f; sb = 1.10f; }

			// Clean, balanced Trilogy world ambient (deep moody night, crisp sunlit day!)
			float baseAmb = isNight ? 18.0f : (isDusk ? 44.0f : 62.0f);
			if (isRain && !isNight) baseAmb = 50.0f;
			else if (isFog && !isNight) baseAmb = 56.0f;

			// Calibrated vehicle/ped/object ambient (cars/peds stay naturally grounded in dark alleys at night!)
			float baseObj = isNight ? 32.0f : (isDusk ? 84.0f : 104.0f);
			if (isRain && !isNight) baseObj = 94.0f;
			else if (isFog && !isNight) baseObj = 98.0f;

			tc.trilAmbR[idx]  = ClampU8(baseAmb * sr);
			tc.trilAmbG[idx]  = ClampU8(baseAmb * sg);
			tc.trilAmbB[idx]  = ClampU8(baseAmb * sb);
			tc.trilObjR[idx]  = ClampU8(baseObj * LerpF(1.0f, sr, 0.45f));
			tc.trilObjG[idx]  = ClampU8(baseObj * LerpF(1.0f, sg, 0.45f));
			tc.trilObjB[idx]  = ClampU8(baseObj * LerpF(1.0f, sb, 0.45f));
			tc.trilPfx1A[idx] = 0u;
			tc.trilPfx2A[idx] = 0u;
			tc.trilDirM[idx]  = isNight ? 34u : (isRain ? 68u : (isDusk ? 88u : 100u));
		}
	}
}

} // namespace

void TrilogyPipeline::SyncTimeCycleOverride(bool active)
{
	if (!IsGtaSaUs10ForTc()) return;

	// Exact GTA:SA 1.0 US CTimeCycle static [8][23] table addresses (verified from 0x5BBAC0)
	uint8_t *pAmbR  = reinterpret_cast<uint8_t *>(0x00B7C3C8);
	uint8_t *pAmbG  = reinterpret_cast<uint8_t *>(0x00B7C310);
	uint8_t *pAmbB  = reinterpret_cast<uint8_t *>(0x00B7C258);
	uint8_t *pObjR  = reinterpret_cast<uint8_t *>(0x00B7C1A0);
	uint8_t *pObjG  = reinterpret_cast<uint8_t *>(0x00B7C0E8);
	uint8_t *pObjB  = reinterpret_cast<uint8_t *>(0x00B7C030);
	uint8_t *pPfx1A = reinterpret_cast<uint8_t *>(0x00B7A598);
	uint8_t *pPfx2A = reinterpret_cast<uint8_t *>(0x00B7A2B8);
	uint8_t *pDirM  = reinterpret_cast<uint8_t *>(0x00B79FD8);

	__try {
		if (!g_tcOverride.captured) {
			if (!active) return; // Never snapshot or touch before Trilogy is actually enabled!
			// Guard against premature capture during intro/loading screen BEFORE GTA:SA's
			// CTimeCycle::Initialise() (0x5BBAC0) loads timecyc.dat into .bss. Capturing zeros
			// here would restore all-zero ambient/directional tables when switching to Standard,
			// turning all peds and vehicles pitch black!
			int nonZeroObj = 0, nonZeroDir = 0, nonZeroAmb = 0;
			for (size_t i = 0; i < kTcTableSize; ++i) {
				if ((pObjR[i] | pObjG[i] | pObjB[i]) != 0) ++nonZeroObj;
				if ((pAmbR[i] | pAmbG[i] | pAmbB[i]) != 0) ++nonZeroAmb;
				if (pDirM[i] != 0) ++nonZeroDir;
			}
			if (nonZeroObj < 16 || nonZeroAmb < 16 || nonZeroDir < 16)
				return; // CTimeCycle::Initialise() has not populated timecyc.dat yet!
			memcpy(g_tcOverride.origAmbR,  pAmbR,  kTcTableSize);
			memcpy(g_tcOverride.origAmbG,  pAmbG,  kTcTableSize);
			memcpy(g_tcOverride.origAmbB,  pAmbB,  kTcTableSize);
			memcpy(g_tcOverride.origObjR,  pObjR,  kTcTableSize);
			memcpy(g_tcOverride.origObjG,  pObjG,  kTcTableSize);
			memcpy(g_tcOverride.origObjB,  pObjB,  kTcTableSize);
			memcpy(g_tcOverride.origPfx1A, pPfx1A, kTcTableSize);
			memcpy(g_tcOverride.origPfx2A, pPfx2A, kTcTableSize);
			memcpy(g_tcOverride.origDirM,  pDirM,  kTcTableSize);
			BuildTrilogyTimeCycleTables(g_tcOverride);
			g_tcOverride.captured = true;
		}

		if (active) {
			// Enforce Trilogy priority (also guards against live Lua timecyc editors overwriting tables!)
			if (!g_tcOverride.applied ||
			    memcmp(pAmbR, g_tcOverride.trilAmbR, kTcTableSize) != 0 ||
			    memcmp(pObjR, g_tcOverride.trilObjR, kTcTableSize) != 0 ||
			    memcmp(pDirM, g_tcOverride.trilDirM, kTcTableSize) != 0) {
				memcpy(pAmbR,  g_tcOverride.trilAmbR,  kTcTableSize);
				memcpy(pAmbG,  g_tcOverride.trilAmbG,  kTcTableSize);
				memcpy(pAmbB,  g_tcOverride.trilAmbB,  kTcTableSize);
				memcpy(pObjR,  g_tcOverride.trilObjR,  kTcTableSize);
				memcpy(pObjG,  g_tcOverride.trilObjG,  kTcTableSize);
				memcpy(pObjB,  g_tcOverride.trilObjB,  kTcTableSize);
				memcpy(pPfx1A, g_tcOverride.trilPfx1A, kTcTableSize);
				memcpy(pPfx2A, g_tcOverride.trilPfx2A, kTcTableSize);
				memcpy(pDirM,  g_tcOverride.trilDirM,  kTcTableSize);
				if (!g_tcOverride.applied) {
					g_tcOverride.applied = true;
					Log("TrilogyPipeline: CTimeCycle priority override active (23x8 calibrated lighting, overrides modloader timecyc)");
				}
			}
		} else if (g_tcOverride.applied) {
			memcpy(pAmbR,  g_tcOverride.origAmbR,  kTcTableSize);
			memcpy(pAmbG,  g_tcOverride.origAmbG,  kTcTableSize);
			memcpy(pAmbB,  g_tcOverride.origAmbB,  kTcTableSize);
			memcpy(pObjR,  g_tcOverride.origObjR,  kTcTableSize);
			memcpy(pObjG,  g_tcOverride.origObjG,  kTcTableSize);
			memcpy(pObjB,  g_tcOverride.origObjB,  kTcTableSize);
			memcpy(pPfx1A, g_tcOverride.origPfx1A, kTcTableSize);
			memcpy(pPfx2A, g_tcOverride.origPfx2A, kTcTableSize);
			memcpy(pDirM,  g_tcOverride.origDirM,  kTcTableSize);
			g_tcOverride.applied = false;
			Log("TrilogyPipeline: CTimeCycle restored to user/modloader timecyc.dat");
		}
	} __except (EXCEPTION_EXECUTE_HANDLER) {
	}
}
