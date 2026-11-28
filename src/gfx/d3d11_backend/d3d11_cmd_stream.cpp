// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
#include "d3d11_cmd_stream.h"
#include "../../core/config.h"
#include "../../core/log.h"
#include "../../core/profiler.h"

#include "ffp_3d_vs_bc.h"
#include "ffp_2d_vs_bc.h"
#include "ffp_ps_bc.h"
#include "util_blit_vs_bc.h"
#include "util_blit_ps_bc.h"
#include "util_clear_vs_bc.h"
#include "util_clear_ps_bc.h"

#include <algorithm>
#include <math.h>
#include <string.h>

namespace d11 {

namespace {

template <typename T>
static inline void SafeRel(T *&p) { if (p) { p->Release(); p = nullptr; } }

template <typename T>
static inline void AssignRef(T *&dst, T *src)
{
	if (dst == src) return;
	if (src) src->AddRef();
	if (dst) dst->Release();
	dst = src;
}

template <typename T>
static inline void SafePrivRelObj(T *&p) { if (p) { p->ReleasePrivate(); p = nullptr; } }

template <typename T>
static inline void AssignPrivRefObj(T *&dst, T *src)
{
	if (dst == src) return;
	if (src) src->AddRefPrivate();
	if (dst) dst->ReleasePrivate();
	dst = src;
}

struct GpuLightCB {
	float posType[4];
	float dirRange[4];
	float diffuse[4];
	float ambient[4];
	float specular[4];
	float attenSpot[4];
	float spotExtra[4];
};

struct FfpVsCBData {
	float      mWorld[16];
	float      mWorldInvT[16];
	float      mView[16];
	float      mProj[16];
	float      mWV[16];
	float      mWVP[16];
	float      mTex[4][16];
	float      viewport[4];
	float      matDiffuse[4];
	float      matAmbient[4];
	float      matSpecular[4];
	float      matEmissive[4];
	float      globalAmbient[4];
	float      fogParams[4];
	uint32_t   flags[4];
	float      camPosWorld[4];
	GpuLightCB lights[8];
};
static_assert(sizeof(FfpVsCBData) == 1680, "FfpVsCBData size mismatch");

struct FfpPsCBData {
	float    texFactor[4];
	float    fogColor[4];
	float    stageConst[4][4];
	uint32_t psFlags[4];
	uint32_t stageOps[4][4];
	float    psFogParams[4];
};
static_assert(sizeof(FfpPsCBData) == 192, "FfpPsCBData size mismatch");

struct VsMetaCBData {
	uint32_t vsMeta[4];
	float    vsFogParams[4];
	float    vsHalfPixel[4];
};

struct PsMetaCBData {
	float    psFogColor[4];
	uint32_t psAlphaFog[4];
};

struct UtilCBData {
	float p0[4];
	float p1[4];
	float p2[4];
};

static inline void UnpackD3DColor(D3DCOLOR c, float out[4])
{
	out[0] = (float)((c >> 16) & 0xFFu) * (1.0f / 255.0f);
	out[1] = (float)((c >> 8)  & 0xFFu) * (1.0f / 255.0f);
	out[2] = (float)((c >> 0)  & 0xFFu) * (1.0f / 255.0f);
	out[3] = (float)((c >> 24) & 0xFFu) * (1.0f / 255.0f);
}

static inline float DwordToFloat(DWORD d)
{
	float f = 0.0f;
	memcpy(&f, &d, 4);
	return f;
}

static inline void MatIdentity(float m[16])
{
	memset(m, 0, 64);
	m[0] = m[5] = m[10] = m[15] = 1.0f;
}

static inline void MatMul4x4(const float a[16], const float b[16], float out[16])
{
	for (int r = 0; r < 4; ++r) {
		const float a0 = a[r * 4 + 0], a1 = a[r * 4 + 1], a2 = a[r * 4 + 2], a3 = a[r * 4 + 3];
		for (int c = 0; c < 4; ++c)
			out[r * 4 + c] = a0 * b[0 + c] + a1 * b[4 + c] + a2 * b[8 + c] + a3 * b[12 + c];
	}
}

static void ComputeUpper3x3InvTranspose(const float m[16], float out[16])
{
	const float a00 = m[0], a01 = m[1], a02 = m[2];
	const float a10 = m[4], a11 = m[5], a12 = m[6];
	const float a20 = m[8], a21 = m[9], a22 = m[10];
	const float c00 = a11 * a22 - a12 * a21;
	const float c01 = -(a10 * a22 - a12 * a20);
	const float c02 = a10 * a21 - a11 * a20;
	const float det = a00 * c00 + a01 * c01 + a02 * c02;
	MatIdentity(out);
	if (fabsf(det) < 1e-18f) {
		memcpy(out, m, 64);
		out[12] = out[13] = out[14] = 0.0f; out[15] = 1.0f;
		return;
	}
	const float inv = 1.0f / det;
	out[0] = c00 * inv;
	out[1] = c01 * inv;
	out[2] = c02 * inv;
	out[4] = -(a01 * a22 - a02 * a21) * inv;
	out[5] =  (a00 * a22 - a02 * a20) * inv;
	out[6] = -(a00 * a21 - a01 * a20) * inv;
	out[8]  =  (a01 * a12 - a02 * a11) * inv;
	out[9]  = -(a00 * a12 - a02 * a10) * inv;
	out[10] =  (a00 * a11 - a01 * a10) * inv;
}

static uint64_t HashBytes(const void *data, size_t bytes, uint64_t seed = 14695981039346656037ULL)
{
	uint64_t h = seed;
	const auto *p = (const uint8_t *)data;
	for (size_t i = 0; i < bytes; ++i) { h ^= p[i]; h *= 1099511628211ULL; }
	return h;
}

static D3D11_BLEND MapBlend(DWORD b, bool isAlpha)
{
	switch (b) {
	case D3DBLEND_ZERO:            return D3D11_BLEND_ZERO;
	case D3DBLEND_ONE:             return D3D11_BLEND_ONE;
	case D3DBLEND_SRCCOLOR:        return isAlpha ? D3D11_BLEND_SRC_ALPHA : D3D11_BLEND_SRC_COLOR;
	case D3DBLEND_INVSRCCOLOR:     return isAlpha ? D3D11_BLEND_INV_SRC_ALPHA : D3D11_BLEND_INV_SRC_COLOR;
	case D3DBLEND_SRCALPHA:        return D3D11_BLEND_SRC_ALPHA;
	case D3DBLEND_INVSRCALPHA:     return D3D11_BLEND_INV_SRC_ALPHA;
	case D3DBLEND_DESTALPHA:       return D3D11_BLEND_DEST_ALPHA;
	case D3DBLEND_INVDESTALPHA:    return D3D11_BLEND_INV_DEST_ALPHA;
	case D3DBLEND_DESTCOLOR:       return isAlpha ? D3D11_BLEND_DEST_ALPHA : D3D11_BLEND_DEST_COLOR;
	case D3DBLEND_INVDESTCOLOR:    return isAlpha ? D3D11_BLEND_INV_DEST_ALPHA : D3D11_BLEND_INV_DEST_COLOR;
	case D3DBLEND_SRCALPHASAT:     return D3D11_BLEND_SRC_ALPHA_SAT;
	case D3DBLEND_BLENDFACTOR:     return D3D11_BLEND_BLEND_FACTOR;
	case D3DBLEND_INVBLENDFACTOR:  return D3D11_BLEND_INV_BLEND_FACTOR;
	case D3DBLEND_BOTHSRCALPHA:    return D3D11_BLEND_SRC_ALPHA;
	case D3DBLEND_BOTHINVSRCALPHA: return D3D11_BLEND_INV_SRC_ALPHA;
	default:                       return D3D11_BLEND_ONE;
	}
}

static D3D11_BLEND_OP MapBlendOp(DWORD op)
{
	switch (op) {
	case D3DBLENDOP_SUBTRACT:    return D3D11_BLEND_OP_SUBTRACT;
	case D3DBLENDOP_REVSUBTRACT: return D3D11_BLEND_OP_REV_SUBTRACT;
	case D3DBLENDOP_MIN:         return D3D11_BLEND_OP_MIN;
	case D3DBLENDOP_MAX:         return D3D11_BLEND_OP_MAX;
	default:                     return D3D11_BLEND_OP_ADD;
	}
}

static D3D11_COMPARISON_FUNC MapCmp(DWORD fn)
{
	switch (fn) {
	case D3DCMP_NEVER:        return D3D11_COMPARISON_NEVER;
	case D3DCMP_LESS:         return D3D11_COMPARISON_LESS;
	case D3DCMP_EQUAL:        return D3D11_COMPARISON_EQUAL;
	case D3DCMP_LESSEQUAL:    return D3D11_COMPARISON_LESS_EQUAL;
	case D3DCMP_GREATER:      return D3D11_COMPARISON_GREATER;
	case D3DCMP_NOTEQUAL:     return D3D11_COMPARISON_NOT_EQUAL;
	case D3DCMP_GREATEREQUAL: return D3D11_COMPARISON_GREATER_EQUAL;
	default:                  return D3D11_COMPARISON_ALWAYS;
	}
}

static D3D11_STENCIL_OP MapStencilOp(DWORD op)
{
	switch (op) {
	case D3DSTENCILOP_ZERO:    return D3D11_STENCIL_OP_ZERO;
	case D3DSTENCILOP_REPLACE: return D3D11_STENCIL_OP_REPLACE;
	case D3DSTENCILOP_INCRSAT: return D3D11_STENCIL_OP_INCR_SAT;
	case D3DSTENCILOP_DECRSAT: return D3D11_STENCIL_OP_DECR_SAT;
	case D3DSTENCILOP_INVERT:  return D3D11_STENCIL_OP_INVERT;
	case D3DSTENCILOP_INCR:    return D3D11_STENCIL_OP_INCR;
	case D3DSTENCILOP_DECR:    return D3D11_STENCIL_OP_DECR;
	default:                   return D3D11_STENCIL_OP_KEEP;
	}
}

static D3D11_TEXTURE_ADDRESS_MODE MapAddr(DWORD a)
{
	switch (a) {
	case D3DTADDRESS_MIRROR:     return D3D11_TEXTURE_ADDRESS_MIRROR;
	case D3DTADDRESS_CLAMP:      return D3D11_TEXTURE_ADDRESS_CLAMP;
	case D3DTADDRESS_BORDER:     return D3D11_TEXTURE_ADDRESS_BORDER;
	case D3DTADDRESS_MIRRORONCE: return D3D11_TEXTURE_ADDRESS_MIRROR_ONCE;
	default:                     return D3D11_TEXTURE_ADDRESS_WRAP;
	}
}

static DXGI_FORMAT MapDeclType(BYTE t)
{
	switch (t) {
	case D3DDECLTYPE_FLOAT1:    return DXGI_FORMAT_R32_FLOAT;
	case D3DDECLTYPE_FLOAT2:    return DXGI_FORMAT_R32G32_FLOAT;
	case D3DDECLTYPE_FLOAT3:    return DXGI_FORMAT_R32G32B32_FLOAT;
	case D3DDECLTYPE_FLOAT4:    return DXGI_FORMAT_R32G32B32A32_FLOAT;
	case D3DDECLTYPE_D3DCOLOR:  return DXGI_FORMAT_B8G8R8A8_UNORM;
	case D3DDECLTYPE_UBYTE4:    return DXGI_FORMAT_R8G8B8A8_UNORM; // scaled *255 in shader when ubyte4Mask bit set
	case D3DDECLTYPE_UBYTE4N:   return DXGI_FORMAT_R8G8B8A8_UNORM;
	case D3DDECLTYPE_SHORT2:    return DXGI_FORMAT_R16G16_SNORM;
	case D3DDECLTYPE_SHORT4:    return DXGI_FORMAT_R16G16B16A16_SNORM;
	case D3DDECLTYPE_SHORT2N:   return DXGI_FORMAT_R16G16_SNORM;
	case D3DDECLTYPE_SHORT4N:   return DXGI_FORMAT_R16G16B16A16_SNORM;
	case D3DDECLTYPE_USHORT2N:  return DXGI_FORMAT_R16G16_UNORM;
	case D3DDECLTYPE_USHORT4N:  return DXGI_FORMAT_R16G16B16A16_UNORM;
	case D3DDECLTYPE_FLOAT16_2: return DXGI_FORMAT_R16G16_FLOAT;
	case D3DDECLTYPE_FLOAT16_4: return DXGI_FORMAT_R16G16B16A16_FLOAT;
	default:                    return DXGI_FORMAT_R32G32B32A32_FLOAT;
	}
}

static const char *UsageSemanticName(BYTE u)
{
	switch (u) {
	case D3DDECLUSAGE_POSITION:
	case D3DDECLUSAGE_POSITIONT:    return "POSITION";
	case D3DDECLUSAGE_BLENDWEIGHT:  return "BLENDWEIGHT";
	case D3DDECLUSAGE_BLENDINDICES: return "BLENDINDICES";
	case D3DDECLUSAGE_NORMAL:       return "NORMAL";
	case D3DDECLUSAGE_PSIZE:        return "PSIZE";
	case D3DDECLUSAGE_TEXCOORD:     return "TEXCOORD";
	case D3DDECLUSAGE_TANGENT:      return "TANGENT";
	case D3DDECLUSAGE_BINORMAL:     return "BINORMAL";
	case D3DDECLUSAGE_TESSFACTOR:   return "TESSFACTOR";
	case D3DDECLUSAGE_COLOR:        return "COLOR";
	case D3DDECLUSAGE_FOG:          return "FOG";
	case D3DDECLUSAGE_DEPTH:        return "DEPTH";
	case D3DDECLUSAGE_SAMPLE:       return "SAMPLE";
	default:                        return "TEXCOORD";
	}
}

static D3D11_PRIMITIVE_TOPOLOGY MapTopology(D3DPRIMITIVETYPE t, UINT &outVerts, UINT primCount)
{
	switch (t) {
	case D3DPT_POINTLIST:     outVerts = primCount;          return D3D11_PRIMITIVE_TOPOLOGY_POINTLIST;
	case D3DPT_LINELIST:      outVerts = primCount * 2u;     return D3D11_PRIMITIVE_TOPOLOGY_LINELIST;
	case D3DPT_LINESTRIP:     outVerts = primCount + 1u;     return D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP;
	case D3DPT_TRIANGLELIST:  outVerts = primCount * 3u;     return D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
	case D3DPT_TRIANGLESTRIP: outVerts = primCount + 2u;     return D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
	case D3DPT_TRIANGLEFAN:   outVerts = primCount * 3u;     return D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
	default:                  outVerts = 0;                  return D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
	}
}

} // namespace

bool D3D11Executor::Init(ID3D11Device *dev)
{
	m_dev = dev;
	if (!dev) return false;

	if (FAILED(dev->CreateVertexShader(kFfp3dVS, sizeof(kFfp3dVS), nullptr, &m_ffp3dVS))) return false;
	if (FAILED(dev->CreateVertexShader(kFfp2dVS, sizeof(kFfp2dVS), nullptr, &m_ffp2dVS))) return false;
	if (FAILED(dev->CreatePixelShader(kFfpPS, sizeof(kFfpPS), nullptr, &m_ffpPS))) return false;
	if (FAILED(dev->CreateVertexShader(kUtilBlitVS, sizeof(kUtilBlitVS), nullptr, &m_blitVS))) return false;
	if (FAILED(dev->CreatePixelShader(kUtilBlitPS, sizeof(kUtilBlitPS), nullptr, &m_blitPS))) return false;
	if (FAILED(dev->CreateVertexShader(kUtilClearVS, sizeof(kUtilClearVS), nullptr, &m_clearVS))) return false;
	if (FAILED(dev->CreatePixelShader(kUtilClearPS, sizeof(kUtilClearPS), nullptr, &m_clearPS))) return false;

	auto makeDynCB = [&](UINT bytes, ID3D11Buffer *&out) -> bool {
		D3D11_BUFFER_DESC bd = {};
		bd.ByteWidth = (bytes + 15u) & ~15u;
		bd.Usage = D3D11_USAGE_DYNAMIC;
		bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		return SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &out));
	};
	if (!makeDynCB(sizeof(FfpVsCBData), m_ffpVsCB) ||
	    !makeDynCB(sizeof(FfpPsCBData), m_ffpPsCB) ||
	    !makeDynCB(256 * 16, m_customVsCB) ||
	    !makeDynCB(256 * 16, m_customPsCB) ||
	    !makeDynCB(16 * 16, m_customICb) ||
	    !makeDynCB(4 * 16, m_customBCb) ||
	    !makeDynCB(16 * 16, m_customPsICb) ||
	    !makeDynCB(4 * 16, m_customPsBCb) ||
	    !makeDynCB(sizeof(VsMetaCBData), m_vsMetaCB) ||
	    !makeDynCB(sizeof(PsMetaCBData), m_psMetaCB) ||
	    !makeDynCB(sizeof(UtilCBData), m_utilCB))
		return false;

	// Dynamic Ring VB & IB for UP draws and fan expansion
	{
		D3D11_BUFFER_DESC bd = {};
		bd.ByteWidth = kRingVbBytes;
		bd.Usage = D3D11_USAGE_DYNAMIC;
		bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
		bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		if (FAILED(dev->CreateBuffer(&bd, nullptr, &m_ringVB))) return false;
		m_ringVbCap = kRingVbBytes;

		bd.ByteWidth = kRingIbBytes;
		bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
		if (FAILED(dev->CreateBuffer(&bd, nullptr, &m_ringIB))) return false;
		m_ringIbCap = kRingIbBytes;
	}

	// Precomputed static TRIANGLEFAN -> TRIANGLELIST index buffer (up to 65535 tris)
	{
		std::vector<uint32_t> fan(kFanMaxPrims * 3u);
		for (UINT i = 0; i < kFanMaxPrims; ++i) {
			fan[i * 3 + 0] = 0;
			fan[i * 3 + 1] = i + 1u;
			fan[i * 3 + 2] = i + 2u;
		}
		D3D11_BUFFER_DESC bd = {};
		bd.ByteWidth = (UINT)(fan.size() * sizeof(uint32_t));
		bd.Usage = D3D11_USAGE_IMMUTABLE;
		bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
		D3D11_SUBRESOURCE_DATA sd = { fan.data(), 0, 0 };
		if (FAILED(dev->CreateBuffer(&bd, &sd, &m_fanIB))) return false;
	}

	// 16-byte dummy zero VB bound on slot 15 for missing vertex attributes
	{
		static const float zeros[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
		D3D11_BUFFER_DESC bd = {};
		bd.ByteWidth = sizeof(zeros);
		bd.Usage = D3D11_USAGE_IMMUTABLE;
		bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
		D3D11_SUBRESOURCE_DATA sd = { zeros, 0, 0 };
		if (FAILED(dev->CreateBuffer(&bd, &sd, &m_dummyVB))) return false;
	}

	// 1x1 opaque white fallback texture
	{
		uint32_t px = 0xFFFFFFFFu;
		D3D11_TEXTURE2D_DESC td = {};
		td.Width = td.Height = td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
		td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
		td.Usage = D3D11_USAGE_IMMUTABLE;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		D3D11_SUBRESOURCE_DATA sd = { &px, 4, 0 };
		if (FAILED(dev->CreateTexture2D(&td, &sd, &m_whiteTex)) ||
		    FAILED(dev->CreateShaderResourceView(m_whiteTex, nullptr, &m_whiteSrv)))
			return false;
	}

	// Utility states
	{
		D3D11_SAMPLER_DESC sd = {};
		sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
		sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
		sd.MaxLOD = D3D11_FLOAT32_MAX;
		dev->CreateSamplerState(&sd, &m_utilSmpPoint);
		sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		dev->CreateSamplerState(&sd, &m_utilSmpLinear);

		D3D11_RASTERIZER_DESC rd = {};
		rd.FillMode = D3D11_FILL_SOLID;
		rd.CullMode = D3D11_CULL_NONE;
		rd.DepthClipEnable = FALSE;
		dev->CreateRasterizerState(&rd, &m_utilRast);
		rd.ScissorEnable = TRUE;
		dev->CreateRasterizerState(&rd, &m_utilRastScissor);

		D3D11_BLEND_DESC bd = {};
		bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		dev->CreateBlendState(&bd, &m_utilBlendAll);
		bd.RenderTarget[0].RenderTargetWriteMask = 0;
		dev->CreateBlendState(&bd, &m_utilBlendNone);

		D3D11_DEPTH_STENCIL_DESC dsd = {};
		dsd.DepthEnable = FALSE;
		dev->CreateDepthStencilState(&dsd, &m_utilDsOff);
	}

	// Initialize default D3D9 logical state
	memset(m_rs, 0, sizeof(m_rs));
	m_rs[D3DRS_ZENABLE] = D3DZB_TRUE;
	m_rs[D3DRS_FILLMODE] = D3DFILL_SOLID;
	m_rs[D3DRS_SHADEMODE] = D3DSHADE_GOURAUD;
	m_rs[D3DRS_ZWRITEENABLE] = TRUE;
	m_rs[D3DRS_SRCBLEND] = D3DBLEND_ONE;
	m_rs[D3DRS_DESTBLEND] = D3DBLEND_ZERO;
	m_rs[D3DRS_CULLMODE] = D3DCULL_CCW;
	m_rs[D3DRS_ZFUNC] = D3DCMP_LESSEQUAL;
	m_rs[D3DRS_ALPHAFUNC] = D3DCMP_ALWAYS;
	m_rs[D3DRS_FOGEND] = 0x3F800000u; // 1.0f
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
	m_rs[D3DRS_COLORWRITEENABLE] = 0x0Fu;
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
		m_ss[s][D3DSAMP_ADDRESSU] = m_ss[s][D3DSAMP_ADDRESSV] = m_ss[s][D3DSAMP_ADDRESSW] = D3DTADDRESS_WRAP;
		m_ss[s][D3DSAMP_MAGFILTER] = m_ss[s][D3DSAMP_MINFILTER] = D3DTEXF_POINT;
		m_ss[s][D3DSAMP_MIPFILTER] = D3DTEXF_NONE;
		m_ss[s][D3DSAMP_MAXANISOTROPY] = 1;
	}

	MatIdentity(m_matView);
	MatIdentity(m_matProj);
	MatIdentity(m_matWorld);
	for (int i = 0; i < 4; ++i) MatIdentity(m_matTex[i]);
	m_mat.Diffuse = { 1, 1, 1, 1 };
	m_mat.Ambient = { 1, 1, 1, 1 };
	return true;
}

void D3D11Executor::ClearBoundResources()
{
	for (int i = 0; i < 4; ++i) { SafeRel(m_curRtv[i]); SafeRel(m_curRtTex[i]); }
	SafeRel(m_curDsv);
	SafeRel(m_curDsTex);
	for (int i = 0; i < 16; ++i) {
		SafeRel(m_texRes[i]);
		SafeRel(m_texSrv[i]);
		SafeRel(m_streams[i].vb);
		m_streams[i].offset = 0;
		m_streams[i].stride = 0;
	}
	SafePrivRelObj(m_ibObj);
	SafeRel(m_ib);
	m_ibCpu = nullptr;
	m_ibBytes = 0;
	SafePrivRelObj(m_vs);
	SafePrivRelObj(m_ps);
	SafePrivRelObj(m_vdecl);
	ResetContextCache();
}

void D3D11Executor::Shutdown()
{
	ClearBoundResources();
	for (auto &kv : m_blendCache)   if (kv.second) kv.second->Release();
	for (auto &kv : m_depthCache)   if (kv.second) kv.second->Release();
	for (auto &kv : m_rastCache)    if (kv.second) kv.second->Release();
	for (auto &kv : m_samplerCache) if (kv.second) kv.second->Release();
	for (auto &kv : m_layoutCache)  if (kv.second) kv.second->Release();
	m_blendCache.clear();
	m_depthCache.clear();
	m_rastCache.clear();
	m_samplerCache.clear();
	m_layoutCache.clear();

	SafeRel(m_utilDsOff);
	SafeRel(m_utilBlendNone);
	SafeRel(m_utilBlendAll);
	SafeRel(m_utilRastScissor);
	SafeRel(m_utilRast);
	SafeRel(m_utilSmpLinear);
	SafeRel(m_utilSmpPoint);
	SafeRel(m_whiteSrv);
	SafeRel(m_whiteTex);
	SafeRel(m_dummyVB);
	SafeRel(m_fanIB);
	SafeRel(m_ringIB);
	SafeRel(m_ringVB);
	m_ringVbCap = m_ringIbCap = 0;
	SafeRel(m_utilCB);
	SafeRel(m_psMetaCB);
	SafeRel(m_vsMetaCB);
	SafeRel(m_customPsBCb);
	SafeRel(m_customPsICb);
	SafeRel(m_customBCb);
	SafeRel(m_customICb);
	SafeRel(m_customPsCB);
	SafeRel(m_customVsCB);
	SafeRel(m_ffpPsCB);
	SafeRel(m_ffpVsCB);
	SafeRel(m_clearPS);
	SafeRel(m_clearVS);
	SafeRel(m_blitPS);
	SafeRel(m_blitVS);
	SafeRel(m_ffpPS);
	SafeRel(m_ffp2dVS);
	SafeRel(m_ffp3dVS);
	m_dev = nullptr;
}

void D3D11Executor::BindSlotTargets(ID3D11Texture2D *const colorTex[2], ID3D11Texture2D *const world3dTex[2],
                                    ID3D11Texture2D *const depthTex[2], ID3D11Texture2D *const depthSnapTex[2],
                                    ID3D11Texture2D *const actorTex[2], ID3D11RenderTargetView *const hudRtv[2])
{
	for (int i = 0; i < 2; ++i) {
		m_slotColorTex[i]     = colorTex ? colorTex[i] : nullptr;
		m_slot3dTex[i]        = world3dTex ? world3dTex[i] : nullptr;
		m_slotDepthTex[i]     = depthTex ? depthTex[i] : nullptr;
		m_slotDepthSnapTex[i] = depthSnapTex ? depthSnapTex[i] : nullptr;
		m_slotActorTex[i]     = actorTex ? actorTex[i] : nullptr;
		m_slotHudRtv[i]       = hudRtv ? hudRtv[i] : nullptr;
	}
}

void D3D11Executor::ResetContextCache()
{
	m_boundVS = nullptr;
	m_boundPS = nullptr;
	m_boundIL = nullptr;
	m_boundBlend = nullptr;
	m_boundDepth = nullptr;
	m_boundRast = nullptr;
	m_boundStencilRef = 0xFFFFFFFFu;
	m_boundTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
	m_boundIb = nullptr;
	m_boundIbFmt = DXGI_FORMAT_UNKNOWN;
	m_boundIbOff = 0xFFFFFFFFu;
	m_dummyBound = false;
	for (int i = 0; i < 16; ++i) { m_boundSmp[i] = nullptr; m_boundSrv[i] = nullptr; m_boundSrvTex[i] = nullptr; }
	m_dirtyBlend = m_dirtyDepth = m_dirtyRast = m_dirtyLayout = true;
	m_dirtySamplers = 0xFFFFu;
	m_dirtyFfpVs = m_dirtyFfpPs = m_dirtyCustomVsF = m_dirtyCustomPsF = m_dirtyCustomIB = m_dirtyVsMeta = m_dirtyPsMeta = true;
}

UINT D3D11Executor::AppendRingVB(ID3D11DeviceContext *ctx, const void *data, UINT bytes)
{
	const UINT aligned = (bytes + 15u) & ~15u;
	if (aligned == 0) return ~0u;
	if (aligned > m_ringVbCap) {
		constexpr UINT kMaxRingVb = 32u * 1024u * 1024u;
		if (aligned > kMaxRingVb || !m_dev) return ~0u;
		UINT newCap = (aligned + 0xFFFFFu) & ~0xFFFFFu;
		if (newCap > kMaxRingVb) newCap = kMaxRingVb;
		D3D11_BUFFER_DESC bd = {};
		bd.ByteWidth = newCap;
		bd.Usage = D3D11_USAGE_DYNAMIC;
		bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
		bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		ID3D11Buffer *nb = nullptr;
		if (FAILED(m_dev->CreateBuffer(&bd, nullptr, &nb)) || !nb) return ~0u;
		SafeRel(m_ringVB);
		m_ringVB = nb;
		m_ringVbCap = newCap;
		m_ringVbPos = 0;
	}
	D3D11_MAP mapType = D3D11_MAP_WRITE_NO_OVERWRITE;
	if (m_ringVbPos + aligned > m_ringVbCap) {
		m_ringVbPos = 0;
		mapType = D3D11_MAP_WRITE_DISCARD;
	}
	D3D11_MAPPED_SUBRESOURCE ms = {};
	if (FAILED(ctx->Map(m_ringVB, 0, mapType, 0, &ms))) return ~0u;
	memcpy((uint8_t *)ms.pData + m_ringVbPos, data, bytes);
	ctx->Unmap(m_ringVB, 0);
	UINT off = m_ringVbPos;
	m_ringVbPos += aligned;
	return off;
}

UINT D3D11Executor::AppendRingIB(ID3D11DeviceContext *ctx, const void *data, UINT bytes)
{
	const UINT aligned = (bytes + 15u) & ~15u;
	if (aligned == 0) return ~0u;
	if (aligned > m_ringIbCap) {
		constexpr UINT kMaxRingIb = 8u * 1024u * 1024u;
		if (aligned > kMaxRingIb || !m_dev) return ~0u;
		UINT newCap = (aligned + 0xFFFFFu) & ~0xFFFFFu;
		if (newCap > kMaxRingIb) newCap = kMaxRingIb;
		D3D11_BUFFER_DESC bd = {};
		bd.ByteWidth = newCap;
		bd.Usage = D3D11_USAGE_DYNAMIC;
		bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
		bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		ID3D11Buffer *nb = nullptr;
		if (FAILED(m_dev->CreateBuffer(&bd, nullptr, &nb)) || !nb) return ~0u;
		if (m_boundIb == m_ringIB) m_boundIb = nullptr;
		SafeRel(m_ringIB);
		m_ringIB = nb;
		m_ringIbCap = newCap;
		m_ringIbPos = 0;
	}
	D3D11_MAP mapType = D3D11_MAP_WRITE_NO_OVERWRITE;
	if (m_ringIbPos + aligned > m_ringIbCap) {
		m_ringIbPos = 0;
		mapType = D3D11_MAP_WRITE_DISCARD;
	}
	D3D11_MAPPED_SUBRESOURCE ms = {};
	if (FAILED(ctx->Map(m_ringIB, 0, mapType, 0, &ms))) return ~0u;
	memcpy((uint8_t *)ms.pData + m_ringIbPos, data, bytes);
	ctx->Unmap(m_ringIB, 0);
	UINT off = m_ringIbPos;
	m_ringIbPos += aligned;
	return off;
}

void D3D11Executor::EnsureBlendState(ID3D11DeviceContext *ctx)
{
	if (m_dirtyBlend) {
		m_dirtyBlend = false;
		D3D11_BLEND_DESC bd = {};
		auto &rt = bd.RenderTarget[0];
		rt.BlendEnable = (m_rs[D3DRS_ALPHABLENDENABLE] != 0) ? TRUE : FALSE;
		DWORD srcB = m_rs[D3DRS_SRCBLEND];
		DWORD dstB = m_rs[D3DRS_DESTBLEND];
		if (srcB == D3DBLEND_BOTHSRCALPHA)    { srcB = D3DBLEND_SRCALPHA;    dstB = D3DBLEND_INVSRCALPHA; }
		if (srcB == D3DBLEND_BOTHINVSRCALPHA) { srcB = D3DBLEND_INVSRCALPHA; dstB = D3DBLEND_SRCALPHA; }
		rt.SrcBlend  = MapBlend(srcB, false);
		rt.DestBlend = MapBlend(dstB, false);
		rt.BlendOp   = MapBlendOp(m_rs[D3DRS_BLENDOP]);
		if (m_rs[D3DRS_SEPARATEALPHABLENDENABLE]) {
			rt.SrcBlendAlpha  = MapBlend(m_rs[D3DRS_SRCBLENDALPHA], true);
			rt.DestBlendAlpha = MapBlend(m_rs[D3DRS_DESTBLENDALPHA], true);
			rt.BlendOpAlpha   = MapBlendOp(m_rs[D3DRS_BLENDOPALPHA]);
		} else {
			rt.SrcBlendAlpha  = MapBlend(srcB, true);
			rt.DestBlendAlpha = MapBlend(dstB, true);
			rt.BlendOpAlpha   = rt.BlendOp;
		}
		const UINT8 m0 = (UINT8)(m_rs[D3DRS_COLORWRITEENABLE]  & 0x0Fu);
		const UINT8 m1 = (UINT8)(m_rs[D3DRS_COLORWRITEENABLE1] & 0x0Fu);
		const UINT8 m2 = (UINT8)(m_rs[D3DRS_COLORWRITEENABLE2] & 0x0Fu);
		const UINT8 m3 = (UINT8)(m_rs[D3DRS_COLORWRITEENABLE3] & 0x0Fu);
		rt.RenderTargetWriteMask = m0;
		const bool trackHud = m_hudRtv && m_curRtTex[0] == m_after3dColor;
		if (trackHud || m1 != m0 || m2 != m0 || m3 != m0) {
			bd.IndependentBlendEnable = TRUE;
			bd.RenderTarget[1] = rt; bd.RenderTarget[1].RenderTargetWriteMask = m1;
			bd.RenderTarget[2] = rt; bd.RenderTarget[2].RenderTargetWriteMask = m2;
			bd.RenderTarget[3] = rt; bd.RenderTarget[3].RenderTargetWriteMask = m3;
		}
		if (trackHud && (m0 & 7u)) {
			const auto keep = rt.BlendEnable ? rt.DestBlend : D3D11_BLEND_ZERO;
			const bool supportedKeep = keep == D3D11_BLEND_ZERO || keep == D3D11_BLEND_ONE ||
			                           keep == D3D11_BLEND_SRC_ALPHA || keep == D3D11_BLEND_INV_SRC_ALPHA;
			const bool sourceReadsTarget = rt.SrcBlend == D3D11_BLEND_DEST_COLOR ||
			                               rt.SrcBlend == D3D11_BLEND_INV_DEST_COLOR ||
			                               rt.SrcBlend == D3D11_BLEND_DEST_ALPHA ||
			                               rt.SrcBlend == D3D11_BLEND_INV_DEST_ALPHA;
			if ((m0 & 7u) != 7u || (rt.BlendEnable && (!supportedKeep || sourceReadsTarget ||
			                                         rt.BlendOp != D3D11_BLEND_OP_ADD))) {
				m_hudCoverageValid = false;
			} else {
				auto &mask = bd.RenderTarget[4];
				mask.BlendEnable = TRUE;
				mask.SrcBlend = D3D11_BLEND_ZERO;
				mask.DestBlend = keep;
				mask.BlendOp = D3D11_BLEND_OP_ADD;
				mask.SrcBlendAlpha = D3D11_BLEND_ZERO;
				mask.DestBlendAlpha = D3D11_BLEND_ONE;
				mask.BlendOpAlpha = D3D11_BLEND_OP_ADD;
				mask.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED;
			}
		}

		uint64_t key = HashBytes(&bd, sizeof(bd));
		auto it = m_blendCache.find(key);
		ID3D11BlendState *bs = nullptr;
		if (it != m_blendCache.end()) {
			bs = it->second;
		} else if (SUCCEEDED(m_dev->CreateBlendState(&bd, &bs))) {
			m_blendCache.emplace(key, bs);
			++m_profPsoCreates;
		}
		if (!bs && trackHud) m_hudCoverageValid = false;
		if (bs) {
			float bf[4];
			UnpackD3DColor(m_rs[D3DRS_BLENDFACTOR], bf);
			if (bs != m_boundBlend || memcmp(bf, m_boundBlendFactor, 16) != 0) {
				ctx->OMSetBlendState(bs, bf, 0xFFFFFFFFu);
				m_boundBlend = bs;
				memcpy(m_boundBlendFactor, bf, 16);
			}
		}
	}
}

void D3D11Executor::EnsureDepthState(ID3D11DeviceContext *ctx)
{
	if (m_dirtyDepth) {
		m_dirtyDepth = false;
		D3D11_DEPTH_STENCIL_DESC dsd = {};
		dsd.DepthEnable    = (m_rs[D3DRS_ZENABLE] != D3DZB_FALSE) ? TRUE : FALSE;
		dsd.DepthWriteMask = (m_rs[D3DRS_ZWRITEENABLE] != 0) ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
		dsd.DepthFunc      = MapCmp(m_rs[D3DRS_ZFUNC]);
		dsd.StencilEnable    = (m_rs[D3DRS_STENCILENABLE] != 0) ? TRUE : FALSE;
		dsd.StencilReadMask  = (UINT8)(m_rs[D3DRS_STENCILMASK] & 0xFFu);
		dsd.StencilWriteMask = (UINT8)(m_rs[D3DRS_STENCILWRITEMASK] & 0xFFu);
		dsd.FrontFace.StencilFailOp      = MapStencilOp(m_rs[D3DRS_STENCILFAIL]);
		dsd.FrontFace.StencilDepthFailOp = MapStencilOp(m_rs[D3DRS_STENCILZFAIL]);
		dsd.FrontFace.StencilPassOp      = MapStencilOp(m_rs[D3DRS_STENCILPASS]);
		dsd.FrontFace.StencilFunc        = MapCmp(m_rs[D3DRS_STENCILFUNC]);
		if (m_rs[D3DRS_TWOSIDEDSTENCILMODE]) {
			dsd.BackFace.StencilFailOp      = MapStencilOp(m_rs[D3DRS_CCW_STENCILFAIL]);
			dsd.BackFace.StencilDepthFailOp = MapStencilOp(m_rs[D3DRS_CCW_STENCILZFAIL]);
			dsd.BackFace.StencilPassOp      = MapStencilOp(m_rs[D3DRS_CCW_STENCILPASS]);
			dsd.BackFace.StencilFunc        = MapCmp(m_rs[D3DRS_CCW_STENCILFUNC]);
		} else {
			dsd.BackFace = dsd.FrontFace;
		}

		uint64_t key = HashBytes(&dsd, sizeof(dsd));
		auto it = m_depthCache.find(key);
		ID3D11DepthStencilState *ds = nullptr;
		if (it != m_depthCache.end()) {
			ds = it->second;
		} else if (SUCCEEDED(m_dev->CreateDepthStencilState(&dsd, &ds))) {
			m_depthCache.emplace(key, ds);
		}
		UINT sref = m_rs[D3DRS_STENCILREF] & 0xFFu;
		if (ds && (ds != m_boundDepth || sref != m_boundStencilRef)) {
			ctx->OMSetDepthStencilState(ds, sref);
			m_boundDepth = ds;
			m_boundStencilRef = sref;
		}
	}
}

void D3D11Executor::EnsureRastState(ID3D11DeviceContext *ctx)
{
	if (m_dirtyRast) {
		m_dirtyRast = false;
		D3D11_RASTERIZER_DESC rd = {};
		rd.FillMode = (m_rs[D3DRS_FILLMODE] == D3DFILL_WIREFRAME) ? D3D11_FILL_WIREFRAME : D3D11_FILL_SOLID;
		const bool isRhw = (!m_vs && m_vdecl && m_vdecl->IsRhw());
		if (isRhw || m_rs[D3DRS_CULLMODE] == D3DCULL_NONE) rd.CullMode = D3D11_CULL_NONE;
		else if (m_rs[D3DRS_CULLMODE] == D3DCULL_CW)       rd.CullMode = D3D11_CULL_FRONT;
		else                                               rd.CullMode = D3D11_CULL_BACK;
		rd.FrontCounterClockwise = FALSE;
		rd.DepthClipEnable = isRhw ? FALSE : TRUE;
		rd.ScissorEnable   = (m_rs[D3DRS_SCISSORTESTENABLE] != 0) ? TRUE : FALSE;
		float slopeBias = DwordToFloat(m_rs[D3DRS_SLOPESCALEDEPTHBIAS]);
		float depthBias = DwordToFloat(m_rs[D3DRS_DEPTHBIAS]);
		rd.SlopeScaledDepthBias = slopeBias;
		float scaledBias = depthBias * 16777215.0f;
		if (scaledBias > 1e7f) scaledBias = 1e7f;
		else if (scaledBias < -1e7f) scaledBias = -1e7f;
		rd.DepthBias = (INT)lroundf(scaledBias);

		uint64_t key = HashBytes(&rd, sizeof(rd));
		auto it = m_rastCache.find(key);
		ID3D11RasterizerState *rs = nullptr;
		if (it != m_rastCache.end()) {
			rs = it->second;
		} else if (SUCCEEDED(m_dev->CreateRasterizerState(&rd, &rs))) {
			m_rastCache.emplace(key, rs);
		}
		if (rs && rs != m_boundRast) {
			ctx->RSSetState(rs);
			m_boundRast = rs;
		}
	}
}

void D3D11Executor::EnsureSamplers(ID3D11DeviceContext *ctx, uint32_t mask)
{
	uint32_t todo = m_dirtySamplers & mask;
	if (!todo) return;
	for (UINT s = 0; s < 16; ++s) {
		if (!(todo & (1u << s))) continue;
		m_dirtySamplers &= ~(1u << s);

		DWORD minF = m_ss[s][D3DSAMP_MINFILTER];
		DWORD magF = m_ss[s][D3DSAMP_MAGFILTER];
		DWORD mipF = m_ss[s][D3DSAMP_MIPFILTER];
		DWORD af   = m_ss[s][D3DSAMP_MAXANISOTROPY];
		float lodBias = DwordToFloat(m_ss[s][D3DSAMP_MIPMAPLODBIAS]);
		const bool hudDraw = m_after3dColor && m_curRtTex[0] == m_after3dColor;
		const bool is3dDraw = !hudDraw && !(!m_vs && m_vdecl && m_vdecl->IsRhw()) &&
		                      (m_rs[D3DRS_ZENABLE] != D3DZB_FALSE);
		if (g_cfg.anisotropy >= 2 && is3dDraw) {
			if (minF == D3DTEXF_LINEAR || minF == D3DTEXF_POINT) {
				minF = D3DTEXF_ANISOTROPIC;
				af = (DWORD)g_cfg.anisotropy;
			} else if ((minF == D3DTEXF_ANISOTROPIC || magF == D3DTEXF_ANISOTROPIC) && af < (DWORD)g_cfg.anisotropy) {
				af = (DWORD)g_cfg.anisotropy;
			}
			if (mipF == D3DTEXF_POINT || mipF == D3DTEXF_NONE) mipF = D3DTEXF_LINEAR;
			if (lodBias < 0.0f) lodBias = 0.0f;
		}

		D3D11_SAMPLER_DESC sd = {};
		const bool isAniso = (minF == D3DTEXF_ANISOTROPIC || magF == D3DTEXF_ANISOTROPIC) && af > 1;
		if (isAniso) {
			sd.Filter = D3D11_FILTER_ANISOTROPIC;
			sd.MaxAnisotropy = (af > 16) ? 16u : (UINT)af;
		} else {
			UINT bits = 0;
			if (mipF >= D3DTEXF_LINEAR) bits |= 1u;
			if (magF >= D3DTEXF_LINEAR) bits |= 4u;
			if (minF >= D3DTEXF_LINEAR) bits |= 16u;
			sd.Filter = (D3D11_FILTER)bits;
			sd.MaxAnisotropy = 1;
		}
		sd.AddressU = MapAddr(m_ss[s][D3DSAMP_ADDRESSU]);
		sd.AddressV = MapAddr(m_ss[s][D3DSAMP_ADDRESSV]);
		sd.AddressW = MapAddr(m_ss[s][D3DSAMP_ADDRESSW]);
		sd.MipLODBias = lodBias;
		sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
		UnpackD3DColor(m_ss[s][D3DSAMP_BORDERCOLOR], sd.BorderColor);
		sd.MinLOD = (float)m_ss[s][D3DSAMP_MAXMIPLEVEL];
		sd.MaxLOD = (mipF == D3DTEXF_NONE) ? sd.MinLOD : D3D11_FLOAT32_MAX;

		uint64_t key = HashBytes(&sd, sizeof(sd));
		auto it = m_samplerCache.find(key);
		ID3D11SamplerState *smp = nullptr;
		if (it != m_samplerCache.end()) {
			smp = it->second;
		} else if (SUCCEEDED(m_dev->CreateSamplerState(&sd, &smp))) {
			m_samplerCache.emplace(key, smp);
		}
		if (smp && smp != m_boundSmp[s]) {
			ctx->PSSetSamplers(s, 1, &smp);
			m_boundSmp[s] = smp;
		}
	}
}

void D3D11Executor::EnsureInputLayout(ID3D11DeviceContext *ctx)
{
	if (!m_dirtyLayout) return;
	m_dirtyLayout = false;
	if (!m_vdecl) return;

	const bool customVS = (m_vs != nullptr);
	const uint64_t vsKey = customVS ? m_vs->Compiled().hash : (m_vdecl->IsRhw() ? 2ULL : 1ULL);
	const uint64_t key = m_vdecl->Hash() ^ (vsKey * 0x9E3779B97F4A7C15ULL);

	auto it = m_layoutCache.find(key);
	ID3D11InputLayout *il = nullptr;
	if (it != m_layoutCache.end()) {
		il = it->second;
	} else {
		std::vector<D3D11_INPUT_ELEMENT_DESC> descs;
		const auto &elems = m_vdecl->Elements();

		auto findElem = [&](BYTE wantUsage, BYTE wantIdx) -> const D3DVERTEXELEMENT9 * {
			for (const auto &e : elems) {
				BYTE u = (e.Usage == D3DDECLUSAGE_POSITIONT) ? D3DDECLUSAGE_POSITION : e.Usage;
				if (u == wantUsage && e.UsageIndex == wantIdx) return &e;
			}
			return nullptr;
		};

		auto addInput = [&](BYTE usage, BYTE idx) {
			D3D11_INPUT_ELEMENT_DESC d = {};
			d.SemanticName = UsageSemanticName(usage);
			d.SemanticIndex = idx;
			if (const D3DVERTEXELEMENT9 *e = findElem(usage, idx)) {
				d.Format = MapDeclType(e->Type);
				d.InputSlot = e->Stream;
				d.AlignedByteOffset = e->Offset;
				d.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
				d.InstanceDataStepRate = 0;
			} else {
				// Bind zeroed dummy buffer on slot 15 so CreateInputLayout ALWAYS succeeds!
				d.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
				d.InputSlot = 15;
				d.AlignedByteOffset = 0;
				d.InputSlotClass = D3D11_INPUT_PER_INSTANCE_DATA;
				d.InstanceDataStepRate = 0;
			}
			descs.push_back(d);
		};

		const void *bc = nullptr;
		size_t bcSize = 0;
		if (customVS) {
			for (const auto &vi : m_vs->Compiled().vsInputs)
				addInput(vi.usage, vi.usageIndex);
			bc = m_vs->Compiled().dxbc.data();
			bcSize = m_vs->Compiled().dxbc.size();
		} else {
			addInput(D3DDECLUSAGE_POSITION, 0);
			addInput(D3DDECLUSAGE_NORMAL,   0);
			addInput(D3DDECLUSAGE_COLOR,    0);
			addInput(D3DDECLUSAGE_COLOR,    1);
			addInput(D3DDECLUSAGE_TEXCOORD, 0);
			addInput(D3DDECLUSAGE_TEXCOORD, 1);
			addInput(D3DDECLUSAGE_TEXCOORD, 2);
			addInput(D3DDECLUSAGE_TEXCOORD, 3);
			bc = m_vdecl->IsRhw() ? (const void *)kFfp2dVS : (const void *)kFfp3dVS;
			bcSize = m_vdecl->IsRhw() ? sizeof(kFfp2dVS) : sizeof(kFfp3dVS);
		}

		if (SUCCEEDED(m_dev->CreateInputLayout(descs.data(), (UINT)descs.size(), bc, bcSize, &il))) {
			m_layoutCache.emplace(key, il);
			++m_profPsoCreates;
		} else {
			Log("D3D11Backend: CreateInputLayout failed (customVS=%d, elems=%u)", customVS ? 1 : 0, (unsigned)descs.size());
		}
	}

	if (il && il != m_boundIL) {
		ctx->IASetInputLayout(il);
		m_boundIL = il;
	}
	if (!m_dummyBound) {
		UINT stride = 16, off = 0;
		ctx->IASetVertexBuffers(15, 1, &m_dummyVB, &stride, &off);
		m_dummyBound = true;
	}
}

void D3D11Executor::UploadFfpVsCB(ID3D11DeviceContext *ctx)
{
	if (!m_dirtyFfpVs) return;
	m_dirtyFfpVs = false;

	D3D11_MAPPED_SUBRESOURCE ms = {};
	if (FAILED(ctx->Map(m_ffpVsCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) return;
	++m_profCbMaps;
	auto *cb = (FfpVsCBData *)ms.pData;

	memcpy(cb->mWorld, m_matWorld, 64);
	ComputeUpper3x3InvTranspose(m_matWorld, cb->mWorldInvT);
	memcpy(cb->mView, m_matView, 64);
	memcpy(cb->mProj, m_matProj, 64);
	// A WRITE_DISCARD mapping may be write-combined. Keep intermediate reads on the CPU stack.
	float worldView[16];
	MatMul4x4(m_matWorld, m_matView, worldView);
	MatMul4x4(worldView, m_matProj, cb->mWVP);
	memcpy(cb->mWV, worldView, sizeof(worldView));
	for (int i = 0; i < 4; ++i) memcpy(cb->mTex[i], m_matTex[i], 64);

	cb->viewport[0] = m_curVp.TopLeftX;
	cb->viewport[1] = m_curVp.TopLeftY;
	cb->viewport[2] = (m_curVp.Width  > 0.5f) ? (1.0f / m_curVp.Width)  : 1.0f;
	cb->viewport[3] = (m_curVp.Height > 0.5f) ? (1.0f / m_curVp.Height) : 1.0f;

	cb->matDiffuse[0] = m_mat.Diffuse.r; cb->matDiffuse[1] = m_mat.Diffuse.g; cb->matDiffuse[2] = m_mat.Diffuse.b; cb->matDiffuse[3] = m_mat.Diffuse.a;
	cb->matAmbient[0] = m_mat.Ambient.r; cb->matAmbient[1] = m_mat.Ambient.g; cb->matAmbient[2] = m_mat.Ambient.b; cb->matAmbient[3] = m_mat.Ambient.a;
	cb->matSpecular[0] = m_mat.Specular.r; cb->matSpecular[1] = m_mat.Specular.g; cb->matSpecular[2] = m_mat.Specular.b; cb->matSpecular[3] = m_mat.Power;
	cb->matEmissive[0] = m_mat.Emissive.r; cb->matEmissive[1] = m_mat.Emissive.g; cb->matEmissive[2] = m_mat.Emissive.b; cb->matEmissive[3] = m_mat.Emissive.a;
	UnpackD3DColor(m_rs[D3DRS_AMBIENT], cb->globalAmbient);

	float fStart = DwordToFloat(m_rs[D3DRS_FOGSTART]);
	float fEnd   = DwordToFloat(m_rs[D3DRS_FOGEND]);
	float fDens  = DwordToFloat(m_rs[D3DRS_FOGDENSITY]);
	cb->fogParams[0] = fStart;
	cb->fogParams[1] = fEnd;
	cb->fogParams[2] = fDens;
	cb->fogParams[3] = (fabsf(fEnd - fStart) > 1e-5f) ? (1.0f / (fEnd - fStart)) : 0.0f;

	uint32_t f0 = m_vdecl ? m_vdecl->FfpAttrMask() : 0u;
	if (m_rs[D3DRS_LIGHTING])         f0 |= (1u << 7);
	if (m_rs[D3DRS_COLORVERTEX])      f0 |= (1u << 8);
	if (m_rs[D3DRS_SPECULARENABLE])   f0 |= (1u << 9);
	if (m_rs[D3DRS_NORMALIZENORMALS]) f0 |= (1u << 10);
	if (m_rs[D3DRS_LOCALVIEWER])      f0 |= (1u << 11);
	DWORD fogMode = m_rs[D3DRS_FOGTABLEMODE] ? m_rs[D3DRS_FOGTABLEMODE] : m_rs[D3DRS_FOGVERTEXMODE];
	if (m_rs[D3DRS_FOGENABLE]) f0 |= (1u << 12);
	if (m_rs[D3DRS_RANGEFOGENABLE])   f0 |= (1u << 13);

	uint32_t activeLights = 0;
	if (m_rs[D3DRS_LIGHTING]) {
		for (int i = 0; i < 8; ++i) {
			if (!m_lightOn[i]) continue;
			const D3DLIGHT9 &lt = m_lights[i];
			GpuLightCB &gl = cb->lights[activeLights++];
			gl.posType[0] = lt.Position.x; gl.posType[1] = lt.Position.y; gl.posType[2] = lt.Position.z;
			gl.posType[3] = (float)lt.Type;
			float dx = lt.Direction.x, dy = lt.Direction.y, dz = lt.Direction.z;
			float dl = sqrtf(dx * dx + dy * dy + dz * dz);
			if (dl > 1e-6f) { dx /= dl; dy /= dl; dz /= dl; } else { dx = 0; dy = 0; dz = 1; }
			gl.dirRange[0] = dx; gl.dirRange[1] = dy; gl.dirRange[2] = dz; gl.dirRange[3] = lt.Range;
			gl.diffuse[0] = lt.Diffuse.r; gl.diffuse[1] = lt.Diffuse.g; gl.diffuse[2] = lt.Diffuse.b; gl.diffuse[3] = lt.Diffuse.a;
			gl.ambient[0] = lt.Ambient.r; gl.ambient[1] = lt.Ambient.g; gl.ambient[2] = lt.Ambient.b; gl.ambient[3] = lt.Ambient.a;
			gl.specular[0] = lt.Specular.r; gl.specular[1] = lt.Specular.g; gl.specular[2] = lt.Specular.b; gl.specular[3] = lt.Specular.a;
			gl.attenSpot[0] = lt.Attenuation0; gl.attenSpot[1] = lt.Attenuation1; gl.attenSpot[2] = lt.Attenuation2;
			gl.attenSpot[3] = cosf(lt.Phi * 0.5f);
			gl.spotExtra[0] = cosf(lt.Theta * 0.5f);
			gl.spotExtra[1] = lt.Falloff;
			gl.spotExtra[2] = gl.spotExtra[3] = 0.0f;
		}
	}

	uint32_t f1 = (m_rs[D3DRS_DIFFUSEMATERIALSOURCE] & 3u) |
	              ((m_rs[D3DRS_AMBIENTMATERIALSOURCE] & 3u) << 2) |
	              ((m_rs[D3DRS_SPECULARMATERIALSOURCE] & 3u) << 4) |
	              ((m_rs[D3DRS_EMISSIVEMATERIALSOURCE] & 3u) << 6) |
	              ((fogMode & 3u) << 8) |
	              ((activeLights & 15u) << 10);

	uint32_t tciPack = 0, ttfPack = 0;
	for (int s = 0; s < 4; ++s) {
		DWORD tci = m_tss[s][D3DTSS_TEXCOORDINDEX];
		uint32_t srcIdx = tci & 7u;
		uint32_t gen = (tci >> 16) & 7u;
		tciPack |= ((srcIdx | (gen << 4)) & 0xFFu) << (s * 8);
		DWORD ttf = m_tss[s][D3DTSS_TEXTURETRANSFORMFLAGS];
		uint32_t cnt = ttf & 7u;
		uint32_t proj = (ttf & D3DTTFF_PROJECTED) ? 16u : 0u;
		ttfPack |= ((cnt | proj) & 0xFFu) << (s * 8);
	}
	cb->flags[0] = f0;
	cb->flags[1] = f1;
	cb->flags[2] = tciPack;
	cb->flags[3] = ttfPack;

	// Camera world pos from view matrix (-R^T * t)
	const float *v = m_matView;
	cb->camPosWorld[0] = -(v[0] * v[12] + v[1] * v[13] + v[2] * v[14]);
	cb->camPosWorld[1] = -(v[4] * v[12] + v[5] * v[13] + v[6] * v[14]);
	cb->camPosWorld[2] = -(v[8] * v[12] + v[9] * v[13] + v[10] * v[14]);
	cb->camPosWorld[3] = 1.0f;

	ctx->Unmap(m_ffpVsCB, 0);
}

void D3D11Executor::UploadFfpPsCB(ID3D11DeviceContext *ctx)
{
	if (!m_dirtyFfpPs) return;
	m_dirtyFfpPs = false;

	D3D11_MAPPED_SUBRESOURCE ms = {};
	if (FAILED(ctx->Map(m_ffpPsCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) return;
	++m_profCbMaps;
	auto *cb = (FfpPsCBData *)ms.pData;

	UnpackD3DColor(m_rs[D3DRS_TEXTUREFACTOR], cb->texFactor);
	UnpackD3DColor(m_rs[D3DRS_FOGCOLOR], cb->fogColor);
	for (int s = 0; s < 4; ++s)
		UnpackD3DColor(m_tss[s][D3DTSS_CONSTANT], cb->stageConst[s]);

	uint32_t alphaFunc = m_rs[D3DRS_ALPHATESTENABLE] ? (m_rs[D3DRS_ALPHAFUNC] & 0xFu) : 0u;
	float alphaRefF = (float)(m_rs[D3DRS_ALPHAREF] & 0xFFu) * (1.0f / 255.0f);
	uint32_t alphaRefBits = 0;
	memcpy(&alphaRefBits, &alphaRefF, 4);

	uint32_t boundMask = 0;
	uint32_t activeStages = 0;
	uint32_t projMask = 0;
	for (int s = 0; s < 4; ++s) {
		if (m_texSrv[s] != nullptr) boundMask |= (1u << s);
		DWORD cOp = m_tss[s][D3DTSS_COLOROP];
		if (cOp <= D3DTOP_DISABLE) break;
		activeStages = (uint32_t)(s + 1);
		DWORD ttf = m_tss[s][D3DTSS_TEXTURETRANSFORMFLAGS];
		if (ttf & D3DTTFF_PROJECTED) {
			projMask |= (1u << s);
			if ((ttf & 7u) >= 4u) projMask |= (16u << s);
		}
		cb->stageOps[s][0] = cOp;
		cb->stageOps[s][1] = (m_tss[s][D3DTSS_COLORARG1] & 0xFFu) |
		                     ((m_tss[s][D3DTSS_COLORARG2] & 0xFFu) << 8) |
		                     ((m_tss[s][D3DTSS_COLORARG0] & 0xFFu) << 16) |
		                     ((m_tss[s][D3DTSS_RESULTARG] & 0xFFu) << 24);
		cb->stageOps[s][2] = m_tss[s][D3DTSS_ALPHAOP];
		cb->stageOps[s][3] = (m_tss[s][D3DTSS_ALPHAARG1] & 0xFFu) |
		                     ((m_tss[s][D3DTSS_ALPHAARG2] & 0xFFu) << 8) |
		                     ((m_tss[s][D3DTSS_ALPHAARG0] & 0xFFu) << 16);
	}
	for (uint32_t s = activeStages; s < 4; ++s)
		memset(cb->stageOps[s], 0, 16);

	uint32_t f = alphaFunc | (boundMask << 16);
	if (m_rs[D3DRS_SPECULARENABLE]) f |= (1u << 8);
	if (m_rs[D3DRS_FOGENABLE]) {
		f |= (1u << 9);
		const DWORD tblFog = m_rs[D3DRS_FOGTABLEMODE] & 3u;
		if (tblFog != D3DFOG_NONE)
			f |= (tblFog << 10);
	}

	cb->psFlags[0] = f;
	cb->psFlags[1] = alphaRefBits;
	cb->psFlags[2] = activeStages;
	cb->psFlags[3] = projMask;

	float fStart = DwordToFloat(m_rs[D3DRS_FOGSTART]);
	float fEnd   = DwordToFloat(m_rs[D3DRS_FOGEND]);
	cb->psFogParams[0] = fStart;
	cb->psFogParams[1] = fEnd;
	cb->psFogParams[2] = DwordToFloat(m_rs[D3DRS_FOGDENSITY]);
	cb->psFogParams[3] = (fabsf(fEnd - fStart) > 1e-5f) ? (1.0f / (fEnd - fStart)) : 0.0f;

	ctx->Unmap(m_ffpPsCB, 0);
}

void D3D11Executor::UploadCustomVsCB(ID3D11DeviceContext *ctx)
{
	if (m_dirtyCustomVsF) {
		m_dirtyCustomVsF = false;
		D3D11_MAPPED_SUBRESOURCE ms = {};
		if (SUCCEEDED(ctx->Map(m_customVsCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
			memcpy(ms.pData, m_vsConstF, 256 * 16);
			if (m_vs && m_vs->Compiled().usesRelativeConst) {
				auto *dst = (float (*)[4])ms.pData;
				for (const auto &ic : m_vs->Compiled().inlineConsts) {
					if (ic.regIndex < 256) memcpy(dst[ic.regIndex], ic.val, 16);
				}
			}
			ctx->Unmap(m_customVsCB, 0);
		}
	}
	if (m_dirtyVsMeta) {
		m_dirtyVsMeta = false;
		// Update VS metadata (ubyte4Mask for BLENDINDICES, shortMask for SHORT2/4, table fog params)
		D3D11_MAPPED_SUBRESOURCE ms = {};
		if (SUCCEEDED(ctx->Map(m_vsMetaCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
			auto *cb = (VsMetaCBData *)ms.pData;
			cb->vsMeta[0] = (m_vdecl && m_vs) ? m_vdecl->ComputeUbyte4Mask(m_vs->Compiled().vsInputs) : 0u;
			cb->vsMeta[1] = (m_vdecl && m_vs) ? m_vdecl->ComputeShortMask(m_vs->Compiled().vsInputs) : 0u;
			DWORD fogMode = m_rs[D3DRS_FOGTABLEMODE] ? m_rs[D3DRS_FOGTABLEMODE] : m_rs[D3DRS_FOGVERTEXMODE];
			cb->vsMeta[2] = m_rs[D3DRS_FOGENABLE] ? (fogMode & 3u) : 0u;
			cb->vsMeta[3] = 0u;
			float fStart = DwordToFloat(m_rs[D3DRS_FOGSTART]);
			float fEnd   = DwordToFloat(m_rs[D3DRS_FOGEND]);
			cb->vsFogParams[0] = fStart;
			cb->vsFogParams[1] = fEnd;
			cb->vsFogParams[2] = DwordToFloat(m_rs[D3DRS_FOGDENSITY]);
			cb->vsFogParams[3] = (fabsf(fEnd - fStart) > 1e-5f) ? (1.0f / (fEnd - fStart)) : 0.0f;
			// Direct3D 9 -> Direct3D 11 half-pixel center adjustment in clip space (+0.5px X, +0.5px Y).
			cb->vsHalfPixel[0] = (m_curVp.Width  > 0.5f) ? ( 1.0f / m_curVp.Width)  : 0.0f;
			cb->vsHalfPixel[1] = (m_curVp.Height > 0.5f) ? (-1.0f / m_curVp.Height) : 0.0f;
			cb->vsHalfPixel[2] = 0.0f;
			cb->vsHalfPixel[3] = 0.0f;
			ctx->Unmap(m_vsMetaCB, 0);
		}
	}
}

void D3D11Executor::UploadCustomPsCB(ID3D11DeviceContext *ctx)
{
	if (m_dirtyCustomPsF) {
		m_dirtyCustomPsF = false;
		D3D11_MAPPED_SUBRESOURCE ms = {};
		if (SUCCEEDED(ctx->Map(m_customPsCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
			memcpy(ms.pData, m_psConstF, 256 * 16);
			if (m_ps && m_ps->Compiled().usesRelativeConst) {
				auto *dst = (float (*)[4])ms.pData;
				for (const auto &ic : m_ps->Compiled().inlineConsts) {
					if (ic.regIndex < 256) memcpy(dst[ic.regIndex], ic.val, 16);
				}
			}
			ctx->Unmap(m_customPsCB, 0);
		}
	}
	if (m_dirtyPsMeta) {
		m_dirtyPsMeta = false;
		D3D11_MAPPED_SUBRESOURCE ms = {};
		if (SUCCEEDED(ctx->Map(m_psMetaCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
			auto *cb = (PsMetaCBData *)ms.pData;
			UnpackD3DColor(m_rs[D3DRS_FOGCOLOR], cb->psFogColor);
			uint32_t af = m_rs[D3DRS_ALPHATESTENABLE] ? (m_rs[D3DRS_ALPHAFUNC] & 0xFu) : 0u;
			if (m_rs[D3DRS_FOGENABLE] && m_ps && m_ps->Compiled().majorVer < 3) af |= 256u;
			float refA = (float)(m_rs[D3DRS_ALPHAREF] & 0xFFu) * (1.0f / 255.0f);
			uint32_t refBits = 0; memcpy(&refBits, &refA, 4);
			cb->psAlphaFog[0] = af;
			cb->psAlphaFog[1] = refBits;
			cb->psAlphaFog[2] = cb->psAlphaFog[3] = 0u;
			ctx->Unmap(m_psMetaCB, 0);
		}
	}
}

void D3D11Executor::ApplyDrawState(ID3D11DeviceContext *ctx, bool isUpDraw)
{
	EnsureBlendState(ctx);
	EnsureDepthState(ctx);
	EnsureRastState(ctx);
	EnsureInputLayout(ctx);

	// Bind VS
	ID3D11VertexShader *wantVS = m_vs ? m_vs->Compiled().vs :
	                             ((m_vdecl && m_vdecl->IsRhw()) ? m_ffp2dVS : m_ffp3dVS);
	if (wantVS != m_boundVS) {
		ctx->VSSetShader(wantVS, nullptr, 0);
		m_boundVS = wantVS;
	}
	if (m_vs) {
		UploadCustomVsCB(ctx);
		ID3D11Buffer *cbs[3] = { m_customVsCB, m_customICb, m_customBCb };
		ctx->VSSetConstantBuffers(0, 3, cbs);
		ctx->VSSetConstantBuffers(12, 1, &m_vsMetaCB);
	} else {
		UploadFfpVsCB(ctx);
		ctx->VSSetConstantBuffers(0, 1, &m_ffpVsCB);
	}

	// Bind PS
	ID3D11PixelShader *wantPS = m_ps ? m_ps->Compiled().ps : m_ffpPS;
	if (wantPS != m_boundPS) {
		ctx->PSSetShader(wantPS, nullptr, 0);
		m_boundPS = wantPS;
	}
	if (m_ps) {
		UploadCustomPsCB(ctx);
		ID3D11Buffer *cbs[3] = { m_customPsCB, m_customPsICb, m_customPsBCb };
		ctx->PSSetConstantBuffers(0, 3, cbs);
		ctx->PSSetConstantBuffers(13, 1, &m_psMetaCB);
	} else {
		UploadFfpPsCB(ctx);
		ctx->PSSetConstantBuffers(0, 1, &m_ffpPsCB);
	}

	// Bind SRVs (check hazard against active RTVs/DSV + substitute 1x1 white when unbound)
	const uint32_t smpMask = m_ps ? (m_ps->Compiled().samplerMask & 0xFFFFu) : 0x0Fu;
	EnsureSamplers(ctx, smpMask);

	for (UINT s = 0; s < 16; ++s) {
		if (!(smpMask & (1u << s))) continue;
		ID3D11ShaderResourceView *wantSrv = m_texSrv[s] ? m_texSrv[s] : m_whiteSrv;
		ID3D11Texture2D *wantTex = m_texSrv[s] ? m_texRes[s] : nullptr;
		// Prevent RTV/DSV/SRV collision hazard on D3D11
		if (wantTex) {
			if (m_curDsTex && m_curDsTex == wantTex) {
				wantSrv = m_whiteSrv;
				wantTex = nullptr;
			} else {
				for (int r = 0; r < 4; ++r) {
					if (m_curRtTex[r] && m_curRtTex[r] == wantTex) {
						wantSrv = m_whiteSrv;
						wantTex = nullptr;
						break;
					}
				}
			}
		}
		if (wantSrv != m_boundSrv[s]) {
			ctx->PSSetShaderResources(s, 1, &wantSrv);
			m_boundSrv[s] = wantSrv;
			m_boundSrvTex[s] = wantTex;
		}
	}

	if (!isUpDraw) {
		// Bind active vertex stream 0 (and any multi-stream slots declared in m_vdecl)
		UINT maxStream = 1;
		if (m_vdecl) {
			for (const auto &e : m_vdecl->Elements())
				if ((UINT)e.Stream + 1u > maxStream && e.Stream < 15) maxStream = (UINT)e.Stream + 1u;
		}
		ID3D11Buffer *vbs[15];
		UINT strides[15], offsets[15];
		for (UINT i = 0; i < maxStream; ++i) {
			vbs[i]     = m_streams[i].vb;
			strides[i] = m_streams[i].stride;
			offsets[i] = m_streams[i].offset;
		}
		ctx->IASetVertexBuffers(0, maxStream, vbs, strides, offsets);
	}
}

void D3D11Executor::ExecuteClear(ID3D11DeviceContext *ctx, const PayClear &p, const uint8_t *arena)
{
	const bool doColor   = (p.flags & D3DCLEAR_TARGET)  != 0 && m_curRtv[0] != nullptr;
	const bool doDepth   = (p.flags & D3DCLEAR_ZBUFFER) != 0 && m_curDsv != nullptr;
	const bool doStencil = (p.flags & D3DCLEAR_STENCIL) != 0 && m_curDsv != nullptr;
	if (!doColor && !doDepth && !doStencil) return;
	if (doColor && m_hudRtv && m_curRtTex[0] == m_after3dColor) m_hudCoverageValid = false;

	if (p.fullTarget && p.rectCount == 0) {
		if (doColor) {
			for (int r = 0; r < 4; ++r)
				if (m_curRtv[r]) ctx->ClearRenderTargetView(m_curRtv[r], p.rgba);
		}
		if (doDepth || doStencil) {
			UINT cf = (doDepth ? D3D11_CLEAR_DEPTH : 0u) | (doStencil ? D3D11_CLEAR_STENCIL : 0u);
			ctx->ClearDepthStencilView(m_curDsv, cf, p.z, p.stencil);
		}
		return;
	}

	// Partial / viewport-clipped clear via quad draw
	const bool temporarilyUnbindDsv = (!doDepth && !doStencil && m_curDsv != nullptr);
	if (temporarilyUnbindDsv)
		ctx->OMSetRenderTargets(4, m_curRtv, nullptr);
	D3D11_DEPTH_STENCIL_DESC dsd = {};
	dsd.DepthEnable    = doDepth ? TRUE : FALSE;
	dsd.DepthWriteMask = doDepth ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
	dsd.DepthFunc      = D3D11_COMPARISON_ALWAYS;
	dsd.StencilEnable  = doStencil ? TRUE : FALSE;
	dsd.StencilReadMask = 0xFF;
	dsd.StencilWriteMask = doStencil ? 0xFF : 0x00;
	dsd.FrontFace = { D3D11_STENCIL_OP_REPLACE, D3D11_STENCIL_OP_REPLACE, D3D11_STENCIL_OP_REPLACE, D3D11_COMPARISON_ALWAYS };
	dsd.BackFace  = dsd.FrontFace;
	uint64_t dsKey = HashBytes(&dsd, sizeof(dsd));
	ID3D11DepthStencilState *clearDs = nullptr;
	auto it = m_depthCache.find(dsKey);
	if (it != m_depthCache.end()) clearDs = it->second;
	else if (SUCCEEDED(m_dev->CreateDepthStencilState(&dsd, &clearDs))) m_depthCache.emplace(dsKey, clearDs);

	D3D11_VIEWPORT fullVp = { 0.0f, 0.0f, (float)m_curRtW, (float)m_curRtH, 0.0f, 1.0f };
	ctx->RSSetViewports(1, &fullVp);
	ctx->RSSetState((m_rs[D3DRS_SCISSORTESTENABLE] != 0 && m_utilRastScissor) ? m_utilRastScissor : m_utilRast);
	ctx->OMSetBlendState(doColor ? m_utilBlendAll : m_utilBlendNone, nullptr, 0xFFFFFFFFu);
	ctx->OMSetDepthStencilState(clearDs ? clearDs : m_utilDsOff, p.stencil);
	ctx->IASetInputLayout(nullptr);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
	ctx->VSSetShader(m_clearVS, nullptr, 0);
	ctx->PSSetShader(m_clearPS, nullptr, 0);
	ctx->VSSetConstantBuffers(0, 1, &m_utilCB);
	ctx->PSSetConstantBuffers(0, 1, &m_utilCB);

	auto drawRect = [&](float x0, float y0, float x1, float y1) {
		if (x1 <= x0 || y1 <= y0) return;
		const float invW = (m_curRtW > 0) ? (1.0f / (float)m_curRtW) : 1.0f;
		const float invH = (m_curRtH > 0) ? (1.0f / (float)m_curRtH) : 1.0f;
		float ndcX0 = x0 * invW * 2.0f - 1.0f;
		float ndcX1 = x1 * invW * 2.0f - 1.0f;
		float ndcY0 = 1.0f - y0 * invH * 2.0f;
		float ndcY1 = 1.0f - y1 * invH * 2.0f;
		D3D11_MAPPED_SUBRESOURCE ms = {};
		if (SUCCEEDED(ctx->Map(m_utilCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
			auto *cb = (UtilCBData *)ms.pData;
			memcpy(cb->p0, p.rgba, 16);
			cb->p1[0] = ndcX0; cb->p1[1] = ndcY0; cb->p1[2] = ndcX1 - ndcX0; cb->p1[3] = ndcY1 - ndcY0;
			cb->p2[0] = p.z; cb->p2[1] = cb->p2[2] = cb->p2[3] = 0.0f;
			ctx->Unmap(m_utilCB, 0);
		}
		ctx->Draw(4, 0);
	};

	const float vpX0 = m_curVp.TopLeftX, vpY0 = m_curVp.TopLeftY;
	const float vpX1 = vpX0 + m_curVp.Width, vpY1 = vpY0 + m_curVp.Height;
	if (p.rectCount > 0) {
		const auto *rects = reinterpret_cast<const D3DRECT *>(arena + p.arenaOff);
		for (UINT i = 0; i < p.rectCount; ++i) {
			float rx0 = std::max(vpX0, (float)rects[i].x1);
			float ry0 = std::max(vpY0, (float)rects[i].y1);
			float rx1 = std::min(vpX1, (float)rects[i].x2);
			float ry1 = std::min(vpY1, (float)rects[i].y2);
			drawRect(rx0, ry0, rx1, ry1);
		}
	} else {
		drawRect(vpX0, vpY0, vpX1, vpY1);
	}

	// Restore targets/viewport & mark context caches dirty
	if (temporarilyUnbindDsv)
		BindDrawTargets(ctx);
	ctx->RSSetViewports(1, &m_curVp);
	m_boundVS = nullptr; m_boundPS = nullptr; m_boundIL = nullptr;
	m_boundBlend = nullptr; m_boundDepth = nullptr; m_boundRast = nullptr;
	m_boundTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
	m_dirtyBlend = m_dirtyDepth = m_dirtyRast = m_dirtyLayout = true;
}

void D3D11Executor::ExecuteStretchRect(ID3D11DeviceContext *ctx, const PayStretchRect &p)
{
	if (!p.srcTex || !p.dstTex) return;
	const UINT sw = (UINT)(p.srcRc.right - p.srcRc.left);
	const UINT sh = (UINT)(p.srcRc.bottom - p.srcRc.top);
	const UINT dw = (UINT)(p.dstRc.right - p.dstRc.left);
	const UINT dh = (UINT)(p.dstRc.bottom - p.dstRc.top);
	if (sw == 0 || sh == 0 || dw == 0 || dh == 0) return;
	if (m_hudRtv && p.dstTex == m_after3dColor) m_hudCoverageValid = false;

	if (p.sameFmt && sw == dw && sh == dh && p.srcTex != p.dstTex) {
		if (p.srcRc.left == 0 && p.srcRc.top == 0 && sw == p.srcW && sh == p.srcH &&
		    p.dstRc.left == 0 && p.dstRc.top == 0 && dw == p.dstW && dh == p.dstH) {
			ctx->CopySubresourceRegion(p.dstTex, p.dstSub, 0, 0, 0, p.srcTex, p.srcSub, nullptr);
		} else {
			D3D11_BOX box = { (UINT)p.srcRc.left, (UINT)p.srcRc.top, 0, (UINT)p.srcRc.right, (UINT)p.srcRc.bottom, 1 };
			ctx->CopySubresourceRegion(p.dstTex, p.dstSub, (UINT)p.dstRc.left, (UINT)p.dstRc.top, 0, p.srcTex, p.srcSub, &box);
		}
		return;
	}

	if (!p.srcSrv || !p.dstRtv) return;
	// Unbind SRVs to avoid RTV collision
	ID3D11ShaderResourceView *nullSrvs[16] = {};
	ctx->PSSetShaderResources(0, 16, nullSrvs);
	for (int i = 0; i < 16; ++i) { m_boundSrv[i] = nullptr; m_boundSrvTex[i] = nullptr; }

	ID3D11Texture2D *tmpCopyTex = nullptr;
	ID3D11ShaderResourceView *useSrcSrv = p.srcSrv;
	float sampleMip = (float)p.srcSub;
	if (p.srcTex == p.dstTex && m_dev) {
		D3D11_TEXTURE2D_DESC td = {};
		p.srcTex->GetDesc(&td);
		D3D11_TEXTURE2D_DESC tmpd = {};
		tmpd.Width = p.srcW ? p.srcW : td.Width;
		tmpd.Height = p.srcH ? p.srcH : td.Height;
		tmpd.MipLevels = 1; tmpd.ArraySize = 1;
		tmpd.Format = td.Format; tmpd.SampleDesc.Count = 1;
		tmpd.Usage = D3D11_USAGE_DEFAULT; tmpd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		if (SUCCEEDED(m_dev->CreateTexture2D(&tmpd, nullptr, &tmpCopyTex)) && tmpCopyTex) {
			ctx->CopySubresourceRegion(tmpCopyTex, 0, 0, 0, 0, p.srcTex, p.srcSub, nullptr);
			if (SUCCEEDED(m_dev->CreateShaderResourceView(tmpCopyTex, nullptr, &useSrcSrv)) && useSrcSrv)
				sampleMip = 0.0f;
			else {
				SafeRel(tmpCopyTex);
				useSrcSrv = p.srcSrv;
			}
		}
	}

	D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)p.dstW, (float)p.dstH, 0.0f, 1.0f };
	ctx->OMSetRenderTargets(1, &p.dstRtv, nullptr);
	ctx->RSSetViewports(1, &vp);
	ctx->RSSetState(m_utilRast);
	ctx->OMSetBlendState(m_utilBlendAll, nullptr, 0xFFFFFFFFu);
	ctx->OMSetDepthStencilState(m_utilDsOff, 0);
	ctx->IASetInputLayout(nullptr);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
	ctx->VSSetShader(m_blitVS, nullptr, 0);
	ctx->PSSetShader(m_blitPS, nullptr, 0);

	D3D11_MAPPED_SUBRESOURCE ms = {};
	if (SUCCEEDED(ctx->Map(m_utilCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
		auto *cb = (UtilCBData *)ms.pData;
		float invSW = 1.0f / (float)(p.srcW ? p.srcW : 1u);
		float invSH = 1.0f / (float)(p.srcH ? p.srcH : 1u);
		float invDW = 1.0f / (float)(p.dstW ? p.dstW : 1u);
		float invDH = 1.0f / (float)(p.dstH ? p.dstH : 1u);
		cb->p0[0] = (float)p.srcRc.left * invSW;
		cb->p0[1] = (float)p.srcRc.top  * invSH;
		cb->p0[2] = (float)sw * invSW;
		cb->p0[3] = (float)sh * invSH;
		float nx0 = (float)p.dstRc.left * invDW * 2.0f - 1.0f;
		float nx1 = (float)p.dstRc.right * invDW * 2.0f - 1.0f;
		float ny0 = 1.0f - (float)p.dstRc.top * invDH * 2.0f;
		float ny1 = 1.0f - (float)p.dstRc.bottom * invDH * 2.0f;
		cb->p1[0] = nx0; cb->p1[1] = ny0; cb->p1[2] = nx1 - nx0; cb->p1[3] = ny1 - ny0;
		cb->p2[0] = 0.0f; cb->p2[1] = sampleMip; cb->p2[2] = 0.0f; cb->p2[3] = 0.0f;
		ctx->Unmap(m_utilCB, 0);
	}
	ID3D11SamplerState *smp = p.linear ? m_utilSmpLinear : m_utilSmpPoint;
	ctx->VSSetConstantBuffers(0, 1, &m_utilCB);
	ctx->PSSetConstantBuffers(0, 1, &m_utilCB);
	ctx->PSSetSamplers(0, 1, &smp);
	ctx->PSSetShaderResources(0, 1, &useSrcSrv);
	ctx->Draw(4, 0);
	ctx->PSSetShaderResources(0, 1, nullSrvs);
	if (useSrcSrv != p.srcSrv && useSrcSrv) useSrcSrv->Release();
	SafeRel(tmpCopyTex);

	// Restore previous targets & viewport
	BindDrawTargets(ctx);
	ctx->RSSetViewports(1, &m_curVp);
	m_boundVS = nullptr; m_boundPS = nullptr; m_boundIL = nullptr;
	m_boundBlend = nullptr; m_boundDepth = nullptr; m_boundRast = nullptr;
	m_boundSmp[0] = nullptr; m_boundTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
	m_dirtyBlend = m_dirtyDepth = m_dirtyRast = m_dirtyLayout = true;
	m_dirtySamplers |= 1u;
}

void D3D11Executor::BindDrawTargets(ID3D11DeviceContext *ctx)
{
	if (m_hudRtv && m_curRtTex[0] == m_after3dColor) {
		ID3D11RenderTargetView *targets[] = { m_curRtv[0], m_curRtv[1], m_curRtv[2], m_curRtv[3], m_hudRtv };
		ctx->OMSetRenderTargets(_countof(targets), targets, m_curDsv);
	} else {
		ctx->OMSetRenderTargets(4, m_curRtv, m_curDsv);
	}
}

bool D3D11Executor::Execute(ID3D11DeviceContext *ctx, const FrameCmdBuffer &cmd, int profSlot)
{
	if (!ctx || cmd.Empty()) return false;
	m_after3dColor = nullptr;
	m_hudRtv = nullptr;
	m_hudCoverageValid = false;
	const bool prof = (profSlot >= 0 && ProfIsActive());
	const int64_t tExecStart = prof ? ProfQpcNow() : 0;
	uint32_t profDraws = 0, profUpBuf = 0, profUpTex = 0;
	m_profCbMaps = 0;
	m_profPsoCreates = 0;
	ResetContextCache();

	// Re-bind active targets, viewport, scissor at start of replay (D3D11Presenter touched m_ctx last frame)
	if (m_curRtv[0] || m_curDsv)
		ctx->OMSetRenderTargets(4, m_curRtv, m_curDsv);
	ctx->RSSetViewports(1, &m_curVp);
	ctx->RSSetScissorRects(1, &m_curScissor);

	const uint8_t *ptr = cmd.CmdData();
	const uint8_t *end = ptr + cmd.CmdSize();
	const uint8_t *arena = cmd.ArenaData();

	while (ptr + sizeof(CmdHeader) <= end) {
		const auto *hdr = reinterpret_cast<const CmdHeader *>(ptr);
		const uint8_t *body = ptr + sizeof(CmdHeader);
		if (hdr->size < sizeof(CmdHeader) || ptr + hdr->size > end) break;

		switch (hdr->op) {
		case CmdOp::UploadBuffer: {
			++profUpBuf;
			const auto &p = *reinterpret_cast<const PayUploadBuffer *>(body);
			const uint8_t *src = arena + p.arenaOff;
			if (p.isDynamic) {
				D3D11_MAP mt = p.discard ? D3D11_MAP_WRITE_DISCARD : D3D11_MAP_WRITE_NO_OVERWRITE;
				D3D11_MAPPED_SUBRESOURCE ms = {};
				if (SUCCEEDED(ctx->Map(p.buf, 0, mt, 0, &ms))) {
					memcpy((uint8_t *)ms.pData + p.offset, src, p.size);
					ctx->Unmap(p.buf, 0);
				}
			} else {
				D3D11_BOX box = { p.offset, 0, 0, p.offset + p.size, 1, 1 };
				ctx->UpdateSubresource(p.buf, 0, &box, src, 0, 0);
			}
			break;
		}
		case CmdOp::UploadTex2D: {
			++profUpTex;
			const auto &p = *reinterpret_cast<const PayUploadTex2D *>(body);
			if (p.fullSubres) {
				ctx->UpdateSubresource(p.tex, p.subres, nullptr, arena + p.arenaOff, p.rowPitch, 0);
			} else {
				D3D11_BOX box = { p.x, p.y, 0, p.x + p.w, p.y + p.h, 1 };
				ctx->UpdateSubresource(p.tex, p.subres, &box, arena + p.arenaOff, p.rowPitch, 0);
			}
			if (p.genMips && p.srv) ctx->GenerateMips(p.srv);
			break;
		}
		case CmdOp::GenerateMips: {
			const auto &p = *reinterpret_cast<const PayGenerateMips *>(body);
			if (p.srv) ctx->GenerateMips(p.srv);
			break;
		}
		case CmdOp::SetTargets: {
			const auto &p = *reinterpret_cast<const PaySetTargets *>(body);
			// Unbind any ACTUALLY-BOUND PS SRV that collides with new RTVs or DSV
			for (int s = 0; s < 16; ++s) {
				if (!m_boundSrv[s] || !m_boundSrvTex[s]) continue;
				bool collide = (p.dsTex && p.dsTex == m_boundSrvTex[s]);
				for (int r = 0; !collide && r < 4; ++r) {
					if (p.rtTex[r] && p.rtTex[r] == m_boundSrvTex[s])
						collide = true;
				}
				if (collide) {
					ID3D11ShaderResourceView *nullSrv = nullptr;
					ctx->PSSetShaderResources(s, 1, &nullSrv);
					m_boundSrv[s] = nullptr;
					m_boundSrvTex[s] = nullptr;
				}
			}
			for (int r = 0; r < 4; ++r) { AssignRef(m_curRtv[r], p.rtv[r]); AssignRef(m_curRtTex[r], p.rtTex[r]); }
			AssignRef(m_curDsv, p.dsv);
			AssignRef(m_curDsTex, p.dsTex);
			m_curRtW = p.rtW ? p.rtW : 1u;
			m_curRtH = p.rtH ? p.rtH : 1u;
			BindDrawTargets(ctx);
			if (m_after3dColor) {
				m_dirtyBlend = true;
				m_dirtySamplers = 0xFFFFu;
			}
			break;
		}
		case CmdOp::SetViewport: {
			const auto &p = *reinterpret_cast<const PaySetViewport *>(body);
			m_curVp = p.vp;
			ctx->RSSetViewports(1, &m_curVp);
			m_dirtyFfpVs = true;
			m_dirtyVsMeta = true;
			break;
		}
		case CmdOp::SetScissor: {
			const auto &p = *reinterpret_cast<const PaySetScissor *>(body);
			m_curScissor = p.rc;
			ctx->RSSetScissorRects(1, &m_curScissor);
			break;
		}
		case CmdOp::Clear:
			ExecuteClear(ctx, *reinterpret_cast<const PayClear *>(body), arena);
			break;
		case CmdOp::StretchRect:
			ExecuteStretchRect(ctx, *reinterpret_cast<const PayStretchRect *>(body));
			break;
		case CmdOp::SetRS: {
			const auto &p = *reinterpret_cast<const PaySetRS *>(body);
			if (p.state < 256) {
				m_rs[p.state] = p.val;
				switch (p.state) {
				case D3DRS_ALPHABLENDENABLE: case D3DRS_SRCBLEND: case D3DRS_DESTBLEND:
				case D3DRS_BLENDOP: case D3DRS_SEPARATEALPHABLENDENABLE:
				case D3DRS_SRCBLENDALPHA: case D3DRS_DESTBLENDALPHA: case D3DRS_BLENDOPALPHA:
				case D3DRS_BLENDFACTOR: case D3DRS_COLORWRITEENABLE:
				case D3DRS_COLORWRITEENABLE1: case D3DRS_COLORWRITEENABLE2: case D3DRS_COLORWRITEENABLE3:
					m_dirtyBlend = true; break;
				case D3DRS_ZENABLE:
					m_dirtyDepth = true;
					if (g_cfg.anisotropy >= 2) m_dirtySamplers |= 0xFFFFu;
					break;
				case D3DRS_ZWRITEENABLE: case D3DRS_ZFUNC:
				case D3DRS_STENCILENABLE: case D3DRS_STENCILFAIL: case D3DRS_STENCILZFAIL:
				case D3DRS_STENCILPASS: case D3DRS_STENCILFUNC: case D3DRS_STENCILREF:
				case D3DRS_STENCILMASK: case D3DRS_STENCILWRITEMASK: case D3DRS_TWOSIDEDSTENCILMODE:
				case D3DRS_CCW_STENCILFAIL: case D3DRS_CCW_STENCILZFAIL:
				case D3DRS_CCW_STENCILPASS: case D3DRS_CCW_STENCILFUNC:
					m_dirtyDepth = true; break;
				case D3DRS_FILLMODE: case D3DRS_CULLMODE: case D3DRS_SCISSORTESTENABLE:
				case D3DRS_DEPTHBIAS: case D3DRS_SLOPESCALEDEPTHBIAS:
					m_dirtyRast = true; break;
				case D3DRS_ALPHATESTENABLE: case D3DRS_ALPHAFUNC: case D3DRS_ALPHAREF:
				case D3DRS_TEXTUREFACTOR: case D3DRS_FOGCOLOR:
					m_dirtyFfpPs = true; m_dirtyPsMeta = true; break;
				case D3DRS_FOGENABLE: case D3DRS_FOGTABLEMODE: case D3DRS_FOGVERTEXMODE:
				case D3DRS_FOGSTART: case D3DRS_FOGEND: case D3DRS_FOGDENSITY:
				case D3DRS_SPECULARENABLE:
					m_dirtyFfpVs = true; m_dirtyFfpPs = true; m_dirtyVsMeta = true; m_dirtyPsMeta = true; break;
				default:
					m_dirtyFfpVs = true; break;
				}
			}
			break;
		}
		case CmdOp::SetTSS: {
			const auto &p = *reinterpret_cast<const PaySetTSS *>(body);
			if (p.stage < 8 && p.type < 36) {
				m_tss[p.stage][p.type] = p.val;
				if (p.type == D3DTSS_TEXCOORDINDEX || p.type == D3DTSS_TEXTURETRANSFORMFLAGS)
					m_dirtyFfpVs = true;
				m_dirtyFfpPs = true;
			}
			break;
		}
		case CmdOp::SetSampler: {
			const auto &p = *reinterpret_cast<const PaySetSampler *>(body);
			if (p.sampler < 16 && p.type < 16) {
				m_ss[p.sampler][p.type] = p.val;
				m_dirtySamplers |= (1u << p.sampler);
			}
			break;
		}
		case CmdOp::SetTexture: {
			const auto &p = *reinterpret_cast<const PaySetTexture *>(body);
			if (p.stage < 16) {
				bool boundChanged = ((m_texSrv[p.stage] != nullptr) != (p.srv != nullptr));
				AssignRef(m_texRes[p.stage], p.tex);
				AssignRef(m_texSrv[p.stage], p.srv);
				if (boundChanged && p.stage < 4) m_dirtyFfpPs = true;
			}
			break;
		}
		case CmdOp::SetTransform: {
			const auto &p = *reinterpret_cast<const PaySetTransform *>(body);
			if (p.slot == 0) memcpy(m_matView, p.m, 64);
			else if (p.slot == 1) memcpy(m_matProj, p.m, 64);
			else if (p.slot >= 2 && p.slot <= 5) memcpy(m_matTex[p.slot - 2], p.m, 64);
			else if (p.slot == 6) memcpy(m_matWorld, p.m, 64);
			m_dirtyFfpVs = true;
			break;
		}
		case CmdOp::SetMaterial:
			m_mat = reinterpret_cast<const PaySetMaterial *>(body)->mat;
			m_dirtyFfpVs = true;
			break;
		case CmdOp::SetLight: {
			const auto &p = *reinterpret_cast<const PaySetLight *>(body);
			if (p.idx < 8) { m_lights[p.idx] = p.light; m_dirtyFfpVs = true; }
			break;
		}
		case CmdOp::LightEnable: {
			const auto &p = *reinterpret_cast<const PayLightEnable *>(body);
			if (p.idx < 8) { m_lightOn[p.idx] = (p.enable != 0); m_dirtyFfpVs = true; }
			break;
		}
		case CmdOp::SetVS: {
			const auto &p = *reinterpret_cast<const PaySetVS *>(body);
			if (m_vs != p.vs) {
				bool hadVs = (m_vs != nullptr);
				AssignPrivRefObj(m_vs, p.vs);
				m_dirtyLayout = true;
				m_dirtyRast = true;
				m_dirtyFfpPs = true;
				m_dirtyVsMeta = true;
				if (hadVs != (m_vs != nullptr) && g_cfg.anisotropy >= 2) m_dirtySamplers |= 0xFFFFu;
				if (m_vs) m_dirtyCustomVsF = true;
				else m_dirtyFfpVs = true;
			}
			break;
		}
		case CmdOp::SetPS: {
			const auto &p = *reinterpret_cast<const PaySetPS *>(body);
			if (m_ps != p.ps) {
				AssignPrivRefObj(m_ps, p.ps);
				if (m_ps) { m_dirtyCustomPsF = true; m_dirtyPsMeta = true; }
				else m_dirtyFfpPs = true;
			}
			break;
		}
		case CmdOp::SetVSConstF: {
			const auto &p = *reinterpret_cast<const PaySetConstF *>(body);
			if (p.startReg < 256) {
				UINT n = (p.startReg + p.count > 256) ? (256 - p.startReg) : p.count;
				memcpy(m_vsConstF[p.startReg], arena + p.arenaOff, (size_t)n * 16u);
				m_dirtyCustomVsF = true;
			}
			break;
		}
		case CmdOp::SetPSConstF: {
			const auto &p = *reinterpret_cast<const PaySetConstF *>(body);
			if (p.startReg < 256) {
				UINT n = (p.startReg + p.count > 256) ? (256 - p.startReg) : p.count;
				memcpy(m_psConstF[p.startReg], arena + p.arenaOff, (size_t)n * 16u);
				m_dirtyCustomPsF = true;
			}
			break;
		}
		case CmdOp::SetVSConstI: {
			const auto &p = *reinterpret_cast<const PaySetConstI *>(body);
			if (p.startReg < 16) {
				UINT n = (p.startReg + p.count > 16) ? (16 - p.startReg) : p.count;
				memcpy(m_vsConstI[p.startReg], arena + p.arenaOff, (size_t)n * 16u);
				D3D11_MAPPED_SUBRESOURCE ms = {};
				if (SUCCEEDED(ctx->Map(m_customICb, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
					memcpy(ms.pData, m_vsConstI, 16 * 16);
					ctx->Unmap(m_customICb, 0);
				}
			}
			break;
		}
		case CmdOp::SetVSConstB: {
			const auto &p = *reinterpret_cast<const PaySetConstB *>(body);
			if (p.startReg < 16) {
				UINT n = (p.startReg + p.count > 16) ? (16 - p.startReg) : p.count;
				memcpy(m_vsConstB + p.startReg, arena + p.arenaOff, (size_t)n * 4u);
				D3D11_MAPPED_SUBRESOURCE ms = {};
				if (SUCCEEDED(ctx->Map(m_customBCb, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
					memcpy(ms.pData, m_vsConstB, 16 * 4);
					ctx->Unmap(m_customBCb, 0);
				}
			}
			break;
		}
		case CmdOp::SetPSConstI: {
			const auto &p = *reinterpret_cast<const PaySetConstI *>(body);
			if (p.startReg < 16 && m_customPsICb) {
				UINT n = (p.startReg + p.count > 16) ? (16 - p.startReg) : p.count;
				memcpy(m_psConstI[p.startReg], arena + p.arenaOff, (size_t)n * 16u);
				D3D11_MAPPED_SUBRESOURCE ms = {};
				if (SUCCEEDED(ctx->Map(m_customPsICb, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
					memcpy(ms.pData, m_psConstI, 16 * 16);
					ctx->Unmap(m_customPsICb, 0);
				}
			}
			break;
		}
		case CmdOp::SetPSConstB: {
			const auto &p = *reinterpret_cast<const PaySetConstB *>(body);
			if (p.startReg < 16 && m_customPsBCb) {
				UINT n = (p.startReg + p.count > 16) ? (16 - p.startReg) : p.count;
				memcpy(m_psConstB + p.startReg, arena + p.arenaOff, (size_t)n * 4u);
				D3D11_MAPPED_SUBRESOURCE ms = {};
				if (SUCCEEDED(ctx->Map(m_customPsBCb, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
					memcpy(ms.pData, m_psConstB, 16 * 4);
					ctx->Unmap(m_customPsBCb, 0);
				}
			}
			break;
		}
		case CmdOp::SetStream: {
			const auto &p = *reinterpret_cast<const PaySetStream *>(body);
			if (p.stream < 16) {
				AssignRef(m_streams[p.stream].vb, p.vb);
				m_streams[p.stream].offset = p.offset;
				m_streams[p.stream].stride = p.stride;
			}
			break;
		}
		case CmdOp::SetIndices: {
			const auto &p = *reinterpret_cast<const PaySetIndices *>(body);
			AssignPrivRefObj(m_ibObj, p.ibObj);
			AssignRef(m_ib, p.ib);
			m_ibFmt = p.fmt; m_ibCpu = p.cpuIdx; m_ibBytes = p.ibBytes;
			break;
		}
		case CmdOp::SetVDecl: {
			const auto &p = *reinterpret_cast<const PaySetVDecl *>(body);
			if (m_vdecl != p.decl) {
				bool rhwChanged = ((m_vdecl && m_vdecl->IsRhw()) != (p.decl && p.decl->IsRhw()));
				AssignPrivRefObj(m_vdecl, p.decl);
				m_dirtyLayout = true;
				m_dirtyFfpVs = true;
				m_dirtyVsMeta = true;
				if (rhwChanged) {
					m_dirtyRast = true;
					m_dirtyFfpPs = true;
					if (g_cfg.anisotropy >= 2) m_dirtySamplers |= 0xFFFFu;
				}
			}
			break;
		}
		case CmdOp::DrawPrim: {
			++profDraws;
			const auto &p = *reinterpret_cast<const PayDrawPrim *>(body);
			if (p.primCount == 0) break;
			ApplyDrawState(ctx, false);
			UINT vCnt = 0;
			D3D11_PRIMITIVE_TOPOLOGY topo = MapTopology(p.type, vCnt, p.primCount);
			if (topo != m_boundTopo) { ctx->IASetPrimitiveTopology(topo); m_boundTopo = topo; }
			if (p.type == D3DPT_TRIANGLEFAN) {
				UINT prims = (p.primCount > kFanMaxPrims) ? kFanMaxPrims : p.primCount;
				if (m_boundIb != m_fanIB || m_boundIbFmt != DXGI_FORMAT_R32_UINT || m_boundIbOff != 0) {
					ctx->IASetIndexBuffer(m_fanIB, DXGI_FORMAT_R32_UINT, 0);
					m_boundIb = m_fanIB; m_boundIbFmt = DXGI_FORMAT_R32_UINT; m_boundIbOff = 0;
				}
				ctx->DrawIndexed(prims * 3u, 0, (INT)p.startVertex);
			} else {
				ctx->Draw(vCnt, p.startVertex);
			}
			break;
		}
		case CmdOp::DrawIndexed: {
			++profDraws;
			const auto &p = *reinterpret_cast<const PayDrawIndexed *>(body);
			if (p.primCount == 0 || !m_ib) break;
			ApplyDrawState(ctx, false);
			UINT iCnt = 0;
			D3D11_PRIMITIVE_TOPOLOGY topo = MapTopology(p.type, iCnt, p.primCount);
			if (topo != m_boundTopo) { ctx->IASetPrimitiveTopology(topo); m_boundTopo = topo; }
			if (p.type == D3DPT_TRIANGLEFAN) {
				const bool useSnap = (p.fanHasSnap != 0);
				const bool is32 = useSnap ? (p.fanIs32 != 0) : (m_ibFmt == DXGI_FORMAT_R32_UINT);
				const uint8_t *fanBase = nullptr;
				if (useSnap) {
					fanBase = arena + p.fanArenaOff;
				} else if (m_ibCpu) {
					const uint64_t elemSz = is32 ? 4ull : 2ull;
					if (((uint64_t)p.startIndex + (uint64_t)p.primCount + 2ull) * elemSz <= (uint64_t)m_ibBytes)
						fanBase = m_ibCpu + (size_t)p.startIndex * (size_t)elemSz;
				}
				if (!fanBase) break;
				if (is32) {
					m_fanScratch32.resize((size_t)p.primCount * 3u);
					const auto *src = reinterpret_cast<const uint32_t *>(fanBase);
					for (UINT t = 0; t < p.primCount; ++t) {
						m_fanScratch32[t * 3 + 0] = src[0];
						m_fanScratch32[t * 3 + 1] = src[t + 1];
						m_fanScratch32[t * 3 + 2] = src[t + 2];
					}
					UINT ibOff = AppendRingIB(ctx, m_fanScratch32.data(), (UINT)(m_fanScratch32.size() * 4u));
					if (ibOff == ~0u) break;
					ctx->IASetIndexBuffer(m_ringIB, DXGI_FORMAT_R32_UINT, ibOff);
					m_boundIb = m_ringIB; m_boundIbFmt = DXGI_FORMAT_R32_UINT; m_boundIbOff = ibOff;
				} else {
					m_fanScratch16.resize((size_t)p.primCount * 3u);
					const auto *src = reinterpret_cast<const uint16_t *>(fanBase);
					for (UINT t = 0; t < p.primCount; ++t) {
						m_fanScratch16[t * 3 + 0] = src[0];
						m_fanScratch16[t * 3 + 1] = src[t + 1];
						m_fanScratch16[t * 3 + 2] = src[t + 2];
					}
					UINT ibOff = AppendRingIB(ctx, m_fanScratch16.data(), (UINT)(m_fanScratch16.size() * 2u));
					if (ibOff == ~0u) break;
					ctx->IASetIndexBuffer(m_ringIB, DXGI_FORMAT_R16_UINT, ibOff);
					m_boundIb = m_ringIB; m_boundIbFmt = DXGI_FORMAT_R16_UINT; m_boundIbOff = ibOff;
				}
				ctx->DrawIndexed(p.primCount * 3u, 0, p.baseVertex);
			} else {
				if (m_boundIb != m_ib || m_boundIbFmt != m_ibFmt || m_boundIbOff != 0) {
					ctx->IASetIndexBuffer(m_ib, m_ibFmt, 0);
					m_boundIb = m_ib; m_boundIbFmt = m_ibFmt; m_boundIbOff = 0;
				}
				ctx->DrawIndexed(iCnt, p.startIndex, p.baseVertex);
			}
			break;
		}
		case CmdOp::DrawUP: {
			++profDraws;
			const auto &p = *reinterpret_cast<const PayDrawUP *>(body);
			if (p.primCount == 0 || p.vertCount == 0 || p.stride == 0) break;
			ApplyDrawState(ctx, true);
			UINT vbOff = AppendRingVB(ctx, arena + p.arenaOff, p.vertCount * p.stride);
			if (vbOff == ~0u) break;
			UINT stride = p.stride;
			ctx->IASetVertexBuffers(0, 1, &m_ringVB, &stride, &vbOff);
			UINT vCnt = 0;
			D3D11_PRIMITIVE_TOPOLOGY topo = MapTopology(p.type, vCnt, p.primCount);
			if (topo != m_boundTopo) { ctx->IASetPrimitiveTopology(topo); m_boundTopo = topo; }
			if (p.type == D3DPT_TRIANGLEFAN) {
				UINT prims = (p.primCount > kFanMaxPrims) ? kFanMaxPrims : p.primCount;
				if (m_boundIb != m_fanIB || m_boundIbFmt != DXGI_FORMAT_R32_UINT || m_boundIbOff != 0) {
					ctx->IASetIndexBuffer(m_fanIB, DXGI_FORMAT_R32_UINT, 0);
					m_boundIb = m_fanIB; m_boundIbFmt = DXGI_FORMAT_R32_UINT; m_boundIbOff = 0;
				}
				ctx->DrawIndexed(prims * 3u, 0, 0);
			} else {
				ctx->Draw(vCnt, 0);
			}
			break;
		}
		case CmdOp::DrawIndexedUP: {
			++profDraws;
			const auto &p = *reinterpret_cast<const PayDrawIndexedUP *>(body);
			if (p.primCount == 0 || p.numVertices == 0 || p.idxCount == 0 || p.stride == 0) break;
			ApplyDrawState(ctx, true);
			UINT vbOff = AppendRingVB(ctx, arena + p.vArenaOff, p.numVertices * p.stride);
			if (vbOff == ~0u) break;
			UINT stride = p.stride;
			ctx->IASetVertexBuffers(0, 1, &m_ringVB, &stride, &vbOff);

			DXGI_FORMAT fmt = p.idx32 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT;
			UINT idxBytes = p.idxCount * (p.idx32 ? 4u : 2u);
			UINT ibOff = 0;
			UINT drawIdxCount = p.idxCount;
			if (p.type == D3DPT_TRIANGLEFAN) {
				if (p.idx32) {
					m_fanScratch32.resize((size_t)p.primCount * 3u);
					const auto *src = reinterpret_cast<const uint32_t *>(arena + p.iArenaOff);
					for (UINT t = 0; t < p.primCount; ++t) {
						m_fanScratch32[t * 3 + 0] = src[0];
						m_fanScratch32[t * 3 + 1] = src[t + 1];
						m_fanScratch32[t * 3 + 2] = src[t + 2];
					}
					ibOff = AppendRingIB(ctx, m_fanScratch32.data(), (UINT)(m_fanScratch32.size() * 4u));
				} else {
					m_fanScratch16.resize((size_t)p.primCount * 3u);
					const auto *src = reinterpret_cast<const uint16_t *>(arena + p.iArenaOff);
					for (UINT t = 0; t < p.primCount; ++t) {
						m_fanScratch16[t * 3 + 0] = src[0];
						m_fanScratch16[t * 3 + 1] = src[t + 1];
						m_fanScratch16[t * 3 + 2] = src[t + 2];
					}
					ibOff = AppendRingIB(ctx, m_fanScratch16.data(), (UINT)(m_fanScratch16.size() * 2u));
				}
				drawIdxCount = p.primCount * 3u;
			} else {
				ibOff = AppendRingIB(ctx, arena + p.iArenaOff, idxBytes);
			}
			if (ibOff == ~0u) break;
			ctx->IASetIndexBuffer(m_ringIB, fmt, ibOff);
			m_boundIb = m_ringIB; m_boundIbFmt = fmt; m_boundIbOff = ibOff;

			UINT dummyV = 0;
			D3D11_PRIMITIVE_TOPOLOGY topo = MapTopology(p.type, dummyV, p.primCount);
			if (topo != m_boundTopo) { ctx->IASetPrimitiveTopology(topo); m_boundTopo = topo; }
			ctx->DrawIndexed(drawIdxCount, 0, 0);
			break;
		}
		case CmdOp::Snapshot3D: {
			const auto &p = *reinterpret_cast<const PaySnapshot3D *>(body);
			if (p.slot >= 0 && p.slot < 2) {
				if (p.copyColor && m_slotColorTex[p.slot] && m_slot3dTex[p.slot])
					ctx->CopyResource(m_slot3dTex[p.slot], m_slotColorTex[p.slot]);
				if (p.copyDepth && m_slotDepthTex[p.slot] && m_slotDepthSnapTex[p.slot])
					ctx->CopyResource(m_slotDepthSnapTex[p.slot], m_slotDepthTex[p.slot]);
				m_after3dColor = m_slotColorTex[p.slot];
				m_dirtySamplers = 0xFFFFu;
				if (p.trackHud && m_slot3dTex[p.slot] && m_slotHudRtv[p.slot]) {
					m_hudRtv = m_slotHudRtv[p.slot];
					m_hudCoverageValid = true;
					const float untouched[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
					ctx->ClearRenderTargetView(m_hudRtv, untouched);
					BindDrawTargets(ctx);
					m_dirtyBlend = true;
				}
			}
			break;
		}
		case CmdOp::CopyActorSlot: {
			const auto &p = *reinterpret_cast<const PayCopyActorSlot *>(body);
			if (p.slot >= 0 && p.slot < 2 && p.srcTex && m_slotActorTex[p.slot])
				ctx->CopyResource(m_slotActorTex[p.slot], p.srcTex);
			break;
		}
		default:
			break;
		}
		ptr += hdr->size;
	}

	// Cleanly unbind RTVs/SRVs before D3D11Presenter reads slot textures as SRVs
	ID3D11RenderTargetView *nullRtvs[4] = {};
	ctx->OMSetRenderTargets(4, nullRtvs, nullptr);
	ID3D11ShaderResourceView *nullSrvs[8] = {};
	ctx->PSSetShaderResources(0, 8, nullSrvs);

	if (prof) {
		auto &ps = ProfSlot(profSlot);
		ps.execMs     += ProfTicksToMs(ProfQpcNow() - tExecStart);
		ps.draws      += profDraws;
		ps.upBuf      += profUpBuf;
		ps.upTex      += profUpTex;
		ps.cbMaps     += m_profCbMaps;
		ps.psoCreates += m_profPsoCreates;
		ps.arenaKB    += (uint32_t)((cmd.ArenaSize() + 1023u) / 1024u);
		ps.cmdKB      += (uint32_t)((cmd.CmdSize() + 1023u) / 1024u);
	}
	return m_hudCoverageValid;
}

} // namespace d11
