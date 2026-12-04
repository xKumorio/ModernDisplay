// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
#include "d3d11_cmd_stream.h"
#include "../../core/config.h"
#include "../../core/log.h"
#include "../../core/profiler.h"

#include "ffp_3d_vs_bc.h"
#include "ffp_3d_inst_vs_bc.h"
#include "ffp_2d_vs_bc.h"
#include "ffp_2d_batch_vs_bc.h"
#include "ffp_ps_bc.h"
#include "ffp_1tex_fast_ps_bc.h"
#include "ffp_1tex_fog_at_ps_bc.h"
#include "ffp_notex_ps_bc.h"
#include "ffp_2d_batch_ps_bc.h"
#include "util_blit_vs_bc.h"
#include "util_blit_ps_bc.h"
#include "util_clear_vs_bc.h"
#include "util_clear_ps_bc.h"
#include "trilogy_csm_inst_vs_bc.h"
#include "trilogy_csm_cutout_ps_bc.h"
#include "trilogy_msaa_resolve_ps_bc.h"
#include "trilogy_gen_pbr_cs_bc.h"
#include "trilogy_envcube_sky_vs_bc.h"
#include "trilogy_envcube_sky_ps_bc.h"
#include "trilogy_envcube_world_vs_bc.h"
#include "trilogy_envcube_world_ps_bc.h"

#include <algorithm>
#include <intrin.h>
#include <math.h>
#include <string.h>
#include <xmmintrin.h>

namespace d11 {

static bool Invert4x4DoubleCsm(const double in[16], double out[16]);

namespace {

template <typename T>
static inline void SafeRel(T *&p) { if (p) { p->Release(); p = nullptr; } }

template <typename T>
static inline void SafePrivRelObj(T *&p) { if (p) { p->ReleasePrivate(); p = nullptr; } }

template <typename T>
static inline void AssignRefDeferred(T *&dst, T *src, std::vector<IUnknown *> &deferred)
{
	if (dst == src) return;
	if (src) src->AddRef();
	if (dst) deferred.push_back(dst);
	dst = src;
}

template <typename T>
static inline void AssignPrivRefDeferred(T *&dst, T *src, std::vector<FrameCmdBuffer::RetainedRef> &deferred)
{
	if (dst == src) return;
	if (src) src->AddRefPrivate();
	if (dst) deferred.push_back({ dst, [](void *p) { static_cast<T *>(p)->ReleasePrivate(); } });
	dst = src;
}

struct MsaaResolveCBData {
	uint32_t sampleCount;
	uint32_t hasMatMask;
	uint32_t pad0;
	uint32_t pad1;
};

static float HaltonSeq(uint32_t index, uint32_t base)
{
	float f = 1.0f;
	float r = 0.0f;
	uint32_t i = index;
	while (i > 0u) {
		f /= (float)base;
		r += f * (float)(i % base);
		i /= base;
	}
	return r;
}

struct FfpVsFrameCBData {
	float      mView[16];
	float      mProj[16];
	float      viewport[4];
	float      globalAmbient[4];
	float      fogParams[4];
	float      camPosWorld[4];
	float      lights[8 * 28]; // 8 x GpuLightCB (28 floats each)
};
static_assert(sizeof(FfpVsFrameCBData) == 1088, "FfpVsFrameCBData size mismatch");

struct FfpVsTexCBData {
	float mTex[4][16];
};
static_assert(sizeof(FfpVsTexCBData) == 256, "FfpVsTexCBData size mismatch");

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
	float    vsInvViewProj[16];
};

struct PsMetaCBData {
	float    psFogColor[4];
	uint32_t psAlphaFog[4];
	float    psMatMaskVal[4];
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

static inline bool IsMatIdentity(const float m[16])
{
	static const float kId[16] = {
		1.0f, 0.0f, 0.0f, 0.0f,
		0.0f, 1.0f, 0.0f, 0.0f,
		0.0f, 0.0f, 1.0f, 0.0f,
		0.0f, 0.0f, 0.0f, 1.0f
	};
	return memcmp(m, kId, 64) == 0;
}

static inline void MatMul4x4_SSE2(const float a[16], const float b[16], float out[16])
{
	const __m128 b0 = _mm_loadu_ps(b + 0);
	const __m128 b1 = _mm_loadu_ps(b + 4);
	const __m128 b2 = _mm_loadu_ps(b + 8);
	const __m128 b3 = _mm_loadu_ps(b + 12);
	for (int r = 0; r < 4; ++r) {
		const float *ar = a + r * 4;
		__m128 res = _mm_mul_ps(_mm_set1_ps(ar[0]), b0);
		res = _mm_add_ps(res, _mm_mul_ps(_mm_set1_ps(ar[1]), b1));
		res = _mm_add_ps(res, _mm_mul_ps(_mm_set1_ps(ar[2]), b2));
		res = _mm_add_ps(res, _mm_mul_ps(_mm_set1_ps(ar[3]), b3));
		_mm_storeu_ps(out + r * 4, res);
	}
}

// Double-precision 4x4 multiply for World*View so large world translations (~2000m in GTA:SA)
// cancel against camera translation in 64-bit precision before converting to float32 view space.
static inline void MatMul4x4_DoubleToFloat(const float a[16], const float b[16], float out[16])
{
	for (int r = 0; r < 4; ++r) {
		const double a0 = (double)a[r * 4 + 0];
		const double a1 = (double)a[r * 4 + 1];
		const double a2 = (double)a[r * 4 + 2];
		const double a3 = (double)a[r * 4 + 3];
		for (int c = 0; c < 4; ++c) {
			out[r * 4 + c] = (float)(a0 * (double)b[0 + c] +
			                         a1 * (double)b[4 + c] +
			                         a2 * (double)b[8 + c] +
			                         a3 * (double)b[12 + c]);
		}
	}
}

static inline void MatMul4x4_Double(const double a[16], const double b[16], double out[16])
{
	for (int r = 0; r < 4; ++r) {
		const double a0 = a[r * 4 + 0];
		const double a1 = a[r * 4 + 1];
		const double a2 = a[r * 4 + 2];
		const double a3 = a[r * 4 + 3];
		for (int c = 0; c < 4; ++c) {
			out[r * 4 + c] = a0 * b[0 + c] + a1 * b[4 + c] + a2 * b[8 + c] + a3 * b[12 + c];
		}
	}
}

static inline bool InvertSeparatedVP(const float viewF[16], const float projF[16],
                                     double outInvP[16], double outInvV[16])
{
	double vD[16], pD[16];
	for (int k = 0; k < 16; ++k) {
		if (!std::isfinite(viewF[k]) || !std::isfinite(projF[k])) return false;
		vD[k] = (double)viewF[k];
		pD[k] = (double)projF[k];
	}
	return Invert4x4DoubleCsm(pD, outInvP) && Invert4x4DoubleCsm(vD, outInvV);
}

// Recover and validate a 3D affine World matrix from custom VS c0..c3 = transpose(WVP) in camera-relative
// double precision: WV = WVP * inv(P) -> validate affine view-space WV -> enforce exact WV.col3 = [0,0,0,1]
// -> W = WV * inv(V). Eliminates both float32(V*P) catastrophic cancellation at large GTA:SA coordinates
// (e.g. |camPos| > 2500m) and any nearZ/farZ clip-plane mismatch between scene projection and custom VS!
static inline bool RecoverCustomVsWorldMatrix(const float vsConstF[256][4],
                                              const double invP[16], const double invV[16],
                                              float outWorld[16])
{
	double wvp[16];
	for (int r = 0; r < 4; ++r) {
		for (int c = 0; c < 4; ++c) {
			const float v = vsConstF[c][r];
			if (!std::isfinite(v)) return false;
			wvp[r * 4 + c] = (double)v;
		}
	}
	double wv[16];
	MatMul4x4_Double(wvp, invP, wv);
	for (int i = 0; i < 16; ++i)
		if (!std::isfinite(wv[i])) return false;
	// For any 3D perspective WVP (even with a different nearZ/farZ clip range), WV.col0..2 are exact
	// view-space basis + translation while WV[3,3] scales by the nearZ ratio (reject zero/negative/garbage).
	if (wv[15] <= 0.05 || wv[15] >= 20.0) return false;
	for (int r = 0; r < 3; ++r) {
		const double len2 = wv[r * 4 + 0] * wv[r * 4 + 0] +
		                    wv[r * 4 + 1] * wv[r * 4 + 1] +
		                    wv[r * 4 + 2] * wv[r * 4 + 2];
		if (len2 < 1e-6 || len2 > 4e6) return false;
		const double len = sqrt(len2);
		const double scaleRef = (len > 1.0) ? len : 1.0;
		if (fabs(wv[r * 4 + 3]) > 0.08 * scaleRef) return false;
	}
	// Exact affine view-space 4th column BEFORE multiplying by inv(V), so tiny WV.col3 rounding or
	// clip-plane differences are NEVER multiplied by |camPos| (~2500m)!
	wv[3] = wv[7] = wv[11] = 0.0;
	wv[15] = 1.0;

	double wD[16];
	MatMul4x4_Double(wv, invV, wD);
	for (int i = 0; i < 16; ++i) {
		if (!std::isfinite(wD[i])) return false;
		outWorld[i] = (float)wD[i];
	}
	const float sx = outWorld[0] * outWorld[0] + outWorld[1] * outWorld[1] + outWorld[2] * outWorld[2];
	const float sy = outWorld[4] * outWorld[4] + outWorld[5] * outWorld[5] + outWorld[6] * outWorld[6];
	const float sz = outWorld[8] * outWorld[8] + outWorld[9] * outWorld[9] + outWorld[10] * outWorld[10];
	if (sx < 1e-6f || sy < 1e-6f || sz < 1e-6f || sx > 4e6f || sy > 4e6f || sz > 4e6f) return false;
	outWorld[3] = outWorld[7] = outWorld[11] = 0.0f;
	outWorld[15] = 1.0f;
	return true;
}

// Fast upper 3x3 inverse-transpose with orthonormal & uniform-scale fast paths (~98% of GTA:SA objects).
static inline void ComputeUpper3x3InvTransposeFast(const float m[16], float out0[4], float out1[4], float out2[4])
{
	const float a00 = m[0], a01 = m[1], a02 = m[2];
	const float a10 = m[4], a11 = m[5], a12 = m[6];
	const float a20 = m[8], a21 = m[9], a22 = m[10];

	const float d0 = a00 * a00 + a01 * a01 + a02 * a02;
	const float d1 = a10 * a10 + a11 * a11 + a12 * a12;
	const float d2 = a20 * a20 + a21 * a21 + a22 * a22;
	const float o01 = a00 * a10 + a01 * a11 + a02 * a12;
	const float o02 = a00 * a20 + a01 * a21 + a02 * a22;
	const float o12 = a10 * a20 + a11 * a21 + a12 * a22;

	if (fabsf(d0 - 1.0f) < 1e-4f && fabsf(d1 - 1.0f) < 1e-4f && fabsf(d2 - 1.0f) < 1e-4f &&
	    fabsf(o01) < 1e-4f && fabsf(o02) < 1e-4f && fabsf(o12) < 1e-4f) {
		out0[0] = a00; out0[1] = a01; out0[2] = a02; out0[3] = 0.0f;
		out1[0] = a10; out1[1] = a11; out1[2] = a12; out1[3] = 0.0f;
		out2[0] = a20; out2[1] = a21; out2[2] = a22; out2[3] = 0.0f;
		return;
	}
	if (d0 > 1e-8f && fabsf(d0 - d1) < 1e-4f * d0 && fabsf(d0 - d2) < 1e-4f * d0 &&
	    fabsf(o01) < 1e-4f * d0 && fabsf(o02) < 1e-4f * d0 && fabsf(o12) < 1e-4f * d0) {
		const float invS = 1.0f / d0;
		out0[0] = a00 * invS; out0[1] = a01 * invS; out0[2] = a02 * invS; out0[3] = 0.0f;
		out1[0] = a10 * invS; out1[1] = a11 * invS; out1[2] = a12 * invS; out1[3] = 0.0f;
		out2[0] = a20 * invS; out2[1] = a21 * invS; out2[2] = a22 * invS; out2[3] = 0.0f;
		return;
	}

	const float c00 = a11 * a22 - a12 * a21;
	const float c01 = -(a10 * a22 - a12 * a20);
	const float c02 = a10 * a21 - a11 * a20;
	const float det = a00 * c00 + a01 * c01 + a02 * c02;
	if (fabsf(det) < 1e-18f) {
		out0[0] = a00; out0[1] = a01; out0[2] = a02; out0[3] = 0.0f;
		out1[0] = a10; out1[1] = a11; out1[2] = a12; out1[3] = 0.0f;
		out2[0] = a20; out2[1] = a21; out2[2] = a22; out2[3] = 0.0f;
		return;
	}
	const float inv = 1.0f / det;
	out0[0] = c00 * inv;
	out0[1] = c01 * inv;
	out0[2] = c02 * inv;
	out0[3] = 0.0f;
	out1[0] = -(a01 * a22 - a02 * a21) * inv;
	out1[1] =  (a00 * a22 - a02 * a20) * inv;
	out1[2] = -(a00 * a21 - a01 * a20) * inv;
	out1[3] = 0.0f;
	out2[0] =  (a01 * a12 - a02 * a11) * inv;
	out2[1] = -(a00 * a12 - a02 * a10) * inv;
	out2[2] =  (a00 * a11 - a01 * a10) * inv;
	out2[3] = 0.0f;
}

static uint64_t HashBytes(const void *data, size_t bytes, uint64_t seed = 14695981039346656037ULL)
{
	uint64_t h = seed;
	const auto *p = (const uint8_t *)data;
	for (size_t i = 0; i < bytes; ++i) { h ^= p[i]; h *= 1099511628211ULL; }
	return h;
}

static inline uint64_t HashMix(uint64_t h, uint64_t v)
{
	h ^= v + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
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
	case D3DDECLTYPE_UBYTE4:    return DXGI_FORMAT_R8G8B8A8_UNORM;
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

static inline bool IsModulateTexDiffuse(DWORD a1, DWORD a2)
{
	return (a1 == D3DTA_TEXTURE && (a2 == D3DTA_CURRENT || a2 == D3DTA_DIFFUSE)) ||
	       (a2 == D3DTA_TEXTURE && (a1 == D3DTA_CURRENT || a1 == D3DTA_DIFFUSE));
}

static inline bool IsFastAlphaOp(DWORD aOp, DWORD a1, DWORD a2, uint32_t &outEffectiveAOp)
{
	if (aOp <= D3DTOP_DISABLE) { outEffectiveAOp = 0u; return true; }
	if (aOp == D3DTOP_SELECTARG1 && a1 == D3DTA_TEXTURE) { outEffectiveAOp = 2u; return true; }
	if (aOp == D3DTOP_SELECTARG2 && (a2 == D3DTA_CURRENT || a2 == D3DTA_DIFFUSE)) { outEffectiveAOp = 0u; return true; }
	if (aOp == D3DTOP_MODULATE && IsModulateTexDiffuse(a1, a2)) { outEffectiveAOp = 4u; return true; }
	return false;
}

static inline bool IsUntexturedDiffuseOnlyStage0(DWORD cOp, DWORD cA1, DWORD cA2, DWORD resArg,
                                                 DWORD aOp, DWORD aA1, DWORD aA2, bool hasTex0)
{
	if (resArg == D3DTA_TEMP) return false;
	if (cOp <= D3DTOP_DISABLE) return true;
	const bool cNeedTex = ((cA1 & 0xFu) == D3DTA_TEXTURE && cOp != D3DTOP_SELECTARG2) ||
	                      ((cA2 & 0xFu) == D3DTA_TEXTURE && cOp != D3DTOP_SELECTARG1);
	const bool cPassDiff =
		(!hasTex0 && cNeedTex) ||
		(cOp == D3DTOP_SELECTARG1 && (cA1 == D3DTA_DIFFUSE || cA1 == D3DTA_CURRENT)) ||
		(cOp == D3DTOP_SELECTARG2 && (cA2 == D3DTA_DIFFUSE || cA2 == D3DTA_CURRENT));
	if (!cPassDiff) return false;

	if (aOp <= D3DTOP_DISABLE) return true;
	const bool aNeedTex = ((aA1 & 0xFu) == D3DTA_TEXTURE && aOp != D3DTOP_SELECTARG2) ||
	                      ((aA2 & 0xFu) == D3DTA_TEXTURE && aOp != D3DTOP_SELECTARG1);
	const bool aPassDiff =
		(!hasTex0 && aNeedTex) ||
		(aOp == D3DTOP_SELECTARG1 && (aA1 == D3DTA_DIFFUSE || aA1 == D3DTA_CURRENT)) ||
		(aOp == D3DTOP_SELECTARG2 && (aA2 == D3DTA_DIFFUSE || aA2 == D3DTA_CURRENT));
	return aPassDiff;
}

} // namespace

bool D3D11Executor::Init(ID3D11Device *dev)
{
	static_assert(sizeof(FfpVsDrawCBData) == 256, "FfpVsDrawCBData must be exact 256B");
	static_assert(sizeof(FfpInstanceData) == 176, "FfpInstanceData must be 176B");
	m_dev = dev;
	if (!dev) return false;

	// Create all precompiled FFP, specialized fast FFP, instancing, 2D batch, and utility shaders
	if (FAILED(dev->CreateVertexShader(kFfp3dVS, sizeof(kFfp3dVS), nullptr, &m_ffp3dVS))) return false;
	if (FAILED(dev->CreateVertexShader(kFfp3dInstVS, sizeof(kFfp3dInstVS), nullptr, &m_ffp3dInstVS))) return false;
	if (FAILED(dev->CreateVertexShader(kFfp2dVS, sizeof(kFfp2dVS), nullptr, &m_ffp2dVS))) return false;
	if (FAILED(dev->CreateVertexShader(kFfp2dBatchVS, sizeof(kFfp2dBatchVS), nullptr, &m_ffp2dBatchVS))) return false;
	if (FAILED(dev->CreatePixelShader(kFfpPS, sizeof(kFfpPS), nullptr, &m_ffpPS))) return false;
	if (FAILED(dev->CreatePixelShader(kFfp1TexFastPS, sizeof(kFfp1TexFastPS), nullptr, &m_ffp1TexFastPS))) return false;
	if (FAILED(dev->CreatePixelShader(kFfp1TexFogAtPS, sizeof(kFfp1TexFogAtPS), nullptr, &m_ffp1TexFogAtPS))) return false;
	if (FAILED(dev->CreatePixelShader(kFfpNoTexPS, sizeof(kFfpNoTexPS), nullptr, &m_ffpNoTexPS))) return false;
	if (FAILED(dev->CreatePixelShader(kFfp2dBatchPS, sizeof(kFfp2dBatchPS), nullptr, &m_ffp2dBatchPS))) return false;
	if (FAILED(dev->CreateVertexShader(kUtilBlitVS, sizeof(kUtilBlitVS), nullptr, &m_blitVS))) return false;
	if (FAILED(dev->CreatePixelShader(kUtilBlitPS, sizeof(kUtilBlitPS), nullptr, &m_blitPS))) return false;
	if (FAILED(dev->CreateVertexShader(kUtilClearVS, sizeof(kUtilClearVS), nullptr, &m_clearVS))) return false;
	if (FAILED(dev->CreatePixelShader(kUtilClearPS, sizeof(kUtilClearPS), nullptr, &m_clearPS))) return false;

	// Probe D3D11.1 ConstantBufferOffsetting and allocate large CB1 ring buffer
	m_hasCbOffsetting = false;
	m_cbRingCap = kCbRingBytes;
	{
		D3D11_FEATURE_DATA_D3D11_OPTIONS opts = {};
		if (SUCCEEDED(dev->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &opts, sizeof(opts))) &&
		    opts.ConstantBufferOffsetting) {
			static const UINT kRingSizes[] = { kCbRingBytes, 2u * 1024u * 1024u, 1u * 1024u * 1024u };
			for (UINT trySize : kRingSizes) {
				D3D11_BUFFER_DESC bd = {};
				bd.ByteWidth = trySize;
				bd.Usage = D3D11_USAGE_DYNAMIC;
				bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
				bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
				if (SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &m_cbRing)) && m_cbRing) {
					m_cbRingCap = trySize;
					m_hasCbOffsetting = true;
					break;
				}
			}
		}
	}

	auto makeDynCB = [&](UINT bytes, ID3D11Buffer *&out) -> bool {
		D3D11_BUFFER_DESC bd = {};
		bd.ByteWidth = (bytes + 15u) & ~15u;
		bd.Usage = D3D11_USAGE_DYNAMIC;
		bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		return SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &out));
	};
	if (!makeDynCB(sizeof(FfpVsFrameCBData), m_ffpVsFrameCB) ||
	    !makeDynCB(sizeof(FfpVsDrawCBData), m_ffpVsDrawCB) ||
	    !makeDynCB(sizeof(FfpVsTexCBData), m_ffpVsTexCB) ||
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

	// Dynamic StructuredBuffer for auto GPU instancing
	{
		D3D11_BUFFER_DESC bd = {};
		bd.ByteWidth = kInstMaxCount * sizeof(FfpInstanceData);
		bd.Usage = D3D11_USAGE_DYNAMIC;
		bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		bd.StructureByteStride = sizeof(FfpInstanceData);
		if (SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &m_instBuf)) && m_instBuf) {
			D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
			sd.Format = DXGI_FORMAT_UNKNOWN;
			sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			sd.Buffer.FirstElement = 0;
			sd.Buffer.NumElements = kInstMaxCount;
			if (SUCCEEDED(dev->CreateShaderResourceView(m_instBuf, &sd, &m_instSrv)) && m_instSrv) {
				m_instCap = kInstMaxCount;
			} else {
				SafeRel(m_instBuf);
			}
		}
	}

	// Dynamic slot-index VB (slot 14) for multi-texture 2D RHW batching
	{
		D3D11_BUFFER_DESC bd = {};
		bd.ByteWidth = kBatchSlotMaxVerts * sizeof(uint32_t);
		bd.Usage = D3D11_USAGE_DYNAMIC;
		bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
		bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		if (SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &m_batchSlotVB)) && m_batchSlotVB)
			m_batchSlotCap = kBatchSlotMaxVerts;
	}

	// Dynamic Ring VB & IB for UP draws, 2D batches, and fan expansion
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

	// Hardware MSAA closest-foreground Depth + MatMask/Normal resolve pipeline
	{
		dev->CreatePixelShader(kTrilogyMsaaResolvePS, sizeof(kTrilogyMsaaResolvePS), nullptr, &m_msaaResolvePS);
		makeDynCB(sizeof(MsaaResolveCBData), m_msaaResolveCB);
		D3D11_DEPTH_STENCIL_DESC rds = {};
		rds.DepthEnable = TRUE;
		rds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
		rds.DepthFunc = D3D11_COMPARISON_ALWAYS;
		dev->CreateDepthStencilState(&rds, &m_msaaResolveDs);
	}

	// 3-Cascade UE4-style CSM shadow map resources (depth-only + alpha-cutout foliage + skinned peds)
	{
		dev->CreateVertexShader(kTrilogyCsmInstVS, sizeof(kTrilogyCsmInstVS), nullptr, &m_csmInstVS);
		dev->CreatePixelShader(kTrilogyCsmCutoutPS, sizeof(kTrilogyCsmCutoutPS), nullptr, &m_csmCutoutPS);

		D3D11_RASTERIZER_DESC crd = {};
		crd.FillMode = D3D11_FILL_SOLID;
		crd.CullMode = D3D11_CULL_NONE;
		crd.DepthBias = 250;
		crd.SlopeScaledDepthBias = 3.50f;
		crd.DepthBiasClamp = 0.025f;
		crd.DepthClipEnable = FALSE; // Depth-clamp (pancake) tall buildings sunward of cascade near plane!
		dev->CreateRasterizerState(&crd, &m_csmRast);

		D3D11_DEPTH_STENCIL_DESC cdsd = {};
		cdsd.DepthEnable = TRUE;
		cdsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
		cdsd.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
		dev->CreateDepthStencilState(&cdsd, &m_csmDsState);

		makeDynCB(64u, m_csmFrameCB);
		makeDynCB(m_hasCbOffsetting ? (kCsmDrawCbMax * 256u) : 256u, m_csmDrawCB);

		D3D11_BUFFER_DESC wbd = {};
		wbd.ByteWidth = kCsmMaxWorlds * 64u;
		wbd.Usage = D3D11_USAGE_DYNAMIC;
		wbd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		wbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		wbd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		wbd.StructureByteStride = 64u;
		if (SUCCEEDED(dev->CreateBuffer(&wbd, nullptr, &m_csmWorldBuf)) && m_csmWorldBuf) {
			D3D11_SHADER_RESOURCE_VIEW_DESC wsd = {};
			wsd.Format = DXGI_FORMAT_UNKNOWN;
			wsd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			wsd.Buffer.FirstElement = 0;
			wsd.Buffer.NumElements = kCsmMaxWorlds;
			dev->CreateShaderResourceView(m_csmWorldBuf, &wsd, &m_csmWorldSrv);
		}
	}

	// Live 360 Dynamic HDR Cubemap resources (1 face/frame amortized, 128x128 RGBA16F)
	{
		dev->CreateVertexShader(kTrilogyEnvCubeSkyVS, sizeof(kTrilogyEnvCubeSkyVS), nullptr, &m_envCubeSkyVS);
		dev->CreatePixelShader(kTrilogyEnvCubeSkyPS, sizeof(kTrilogyEnvCubeSkyPS), nullptr, &m_envCubeSkyPS);
		dev->CreateVertexShader(kTrilogyEnvCubeWorldVS, sizeof(kTrilogyEnvCubeWorldVS), nullptr, &m_envCubeWorldVS);
		dev->CreatePixelShader(kTrilogyEnvCubeWorldPS, sizeof(kTrilogyEnvCubeWorldPS), nullptr, &m_envCubeWorldPS);
		D3D11_RASTERIZER_DESC erd = {};
		erd.FillMode = D3D11_FILL_SOLID;
		erd.CullMode = D3D11_CULL_NONE;
		erd.DepthClipEnable = TRUE;
		dev->CreateRasterizerState(&erd, &m_envCubeRast);
		makeDynCB(256u, m_envCubeFrameCB);
		makeDynCB(m_hasCbOffsetting ? (kCsmDrawCbMax * 256u) : 256u, m_envCubeDrawCB);
	}

	// 1-Time GPU Auto Normal + Roughness + Cavity Map Compute Pipeline
	{
		dev->CreateComputeShader(kTrilogyGenPbrCS, sizeof(kTrilogyGenPbrCS), nullptr, &m_genPbrCS);
		makeDynCB(16u, m_genPbrCB);
		D3D11_SAMPLER_DESC sd = {};
		sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		sd.MaxLOD = D3D11_FLOAT32_MAX;
		dev->CreateSamplerState(&sd, &m_genPbrSmp);
	}

	// Pre-reserve CPU staging containers to avoid runtime allocations
	m_cbStaging.reserve(1024u * 1024u);
	m_vbStaging.reserve(512u * 1024u);
	m_ibStaging.reserve(128u * 1024u);
	m_instStaging.reserve(1024u);
	m_batchSlotStaging.reserve(16384u);
	m_drawStates.reserve(2048u);
	m_ops.reserve(4096u);
	m_opaqueRun.reserve(kOpaqueRunMaxDraws);
	m_2dBatch.verts.reserve(65536u);
	m_2dBatch.slots.reserve(4096u);
	m_2dBatch.indices.reserve(8192u);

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
	m_worldIsIdentity = true;
	for (int i = 0; i < 4; ++i) MatIdentity(m_matTex[i]);
	m_mat.Diffuse = { 1, 1, 1, 1 };
	m_mat.Ambient = { 1, 1, 1, 1 };
	memset(m_gpuLights, 0, sizeof(m_gpuLights));

	Log("D3D11Executor: initialized (CB1Ring=%s %uKB, Instancing=%s+Cutout, 2DBatch=%s, FastFfpPS=ON, CbDedup=ON, LazySnap=ON, BucketSort=%s)",
	    m_hasCbOffsetting ? "ON" : "FALLBACK", (unsigned)(m_cbRingCap / 1024u),
	    m_instSrv ? "ON" : "OFF", m_batchSlotVB ? "ON" : "OFF",
	    g_cfg.dbgBucketSort ? "ON" : "OFF(OrderSafe)");
	return true;
}

void D3D11Executor::ReleaseDeferredFrameRefs()
{
	for (IUnknown *p : m_deferredComRel)
		if (p) p->Release();
	m_deferredComRel.clear();
	for (const auto &r : m_deferredPrivRel)
		if (r.ptr && r.releaseFn) r.releaseFn(r.ptr);
	m_deferredPrivRel.clear();
}

void D3D11Executor::ClearBoundResources()
{
	ReleaseDeferredFrameRefs();
	for (int i = 0; i < 4; ++i) { SafeRel(m_curRtv[i]); SafeRel(m_curRtTex[i]); }
	SafeRel(m_curDsv);
	SafeRel(m_curDsTex);
	for (int i = 0; i < 16; ++i) {
		SafeRel(m_texRes[i]);
		SafeRel(m_texSrv[i]);
		SafePrivRelObj(m_texObj[i]);
		SafeRel(m_streams[i].vb);
		m_streams[i].offset = 0;
		m_streams[i].stride = 0;
	}
	m_pendingNormGen.clear();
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

	ReleaseEnvCubeTargets();
	SafeRel(m_envCubeDrawCB);
	SafeRel(m_envCubeFrameCB);
	SafeRel(m_envCubeRast);
	SafeRel(m_envCubeWorldPS);
	SafeRel(m_envCubeWorldVS);
	SafeRel(m_envCubeSkyPS);
	SafeRel(m_envCubeSkyVS);
	SafeRel(m_genPbrSmp);
	SafeRel(m_genPbrCB);
	SafeRel(m_genPbrCS);

	ReleasePlanarTargets();
	SafeRel(m_planarDrawCB);
	SafeRel(m_planarFrameCB);
	SafeRel(m_planarRast);
	SafeRel(m_planarSkinPS);
	SafeRel(m_planarPS);
	SafeRel(m_planarVS);

	ReleaseCsmTargets();
	SafeRel(m_csmWorldSrv);
	SafeRel(m_csmWorldBuf);
	SafeRel(m_csmDrawCB);
	SafeRel(m_csmFrameCB);
	SafeRel(m_csmDsState);
	SafeRel(m_csmRast);
	SafeRel(m_csmCutoutPS);
	SafeRel(m_csmInstVS);
	SafeRel(m_stretchTmpRtv);
	SafeRel(m_stretchTmpTex);
	m_stretchTmpW = m_stretchTmpH = 0;
	m_stretchTmpFmt = DXGI_FORMAT_UNKNOWN;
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
	SafeRel(m_batchSlotVB);
	SafeRel(m_instSrv);
	SafeRel(m_instBuf);
	m_ringVbCap = m_ringIbCap = m_instCap = m_batchSlotCap = 0;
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
	SafeRel(m_ffpVsTexCB);
	SafeRel(m_ffpVsDrawCB);
	SafeRel(m_ffpVsFrameCB);
	SafeRel(m_cbRing);
	m_cbRingCap = 0;
	m_hasCbOffsetting = false;
	SafeRel(m_msaaResolveDs);
	SafeRel(m_msaaResolveCB);
	SafeRel(m_msaaResolvePS);
	SafeRel(m_clearPS);
	SafeRel(m_clearVS);
	SafeRel(m_blitPS);
	SafeRel(m_blitVS);
	SafeRel(m_ffp2dBatchPS);
	SafeRel(m_ffpNoTexPS);
	SafeRel(m_ffp1TexFogAtPS);
	SafeRel(m_ffp1TexFastPS);
	SafeRel(m_ffpPS);
	SafeRel(m_ffp2dBatchVS);
	SafeRel(m_ffp2dVS);
	SafeRel(m_ffp3dInstVS);
	SafeRel(m_ffp3dVS);
	m_dev = nullptr;
}

void D3D11Executor::BindSlotTargets(ID3D11Texture2D *const colorTex[2], ID3D11Texture2D *const world3dTex[2],
                                    ID3D11Texture2D *const depthTex[2], ID3D11Texture2D *const depthSnapTex[2],
                                    ID3D11Texture2D *const actorTex[2], ID3D11RenderTargetView *const hudRtv[2],
                                    bool hasDirectDepth, ID3D11RenderTargetView *const matMaskRtv[2])
{
	m_slotDirectDepthOk = hasDirectDepth;
	for (int i = 0; i < 2; ++i) {
		m_slotColorTex[i]     = colorTex ? colorTex[i] : nullptr;
		m_slot3dTex[i]        = world3dTex ? world3dTex[i] : nullptr;
		m_slotDepthTex[i]     = depthTex ? depthTex[i] : nullptr;
		m_slotDepthSnapTex[i] = depthSnapTex ? depthSnapTex[i] : nullptr;
		m_slotActorTex[i]     = actorTex ? actorTex[i] : nullptr;
		m_slotHudRtv[i]       = hudRtv ? hudRtv[i] : nullptr;
		m_slotMatMaskRtv[i]   = matMaskRtv ? matMaskRtv[i] : nullptr;
	}
}

void D3D11Executor::BindMsaaSlotTargets(ID3D11Texture2D *const msaaColorTex[2], ID3D11RenderTargetView *const msaaColorRtv[2],
                                        ID3D11ShaderResourceView *const msaaColorSrv[2],
                                        ID3D11DepthStencilView *const msaaDepthDsv[2], ID3D11ShaderResourceView *const msaaDepthSrv[2],
                                        ID3D11RenderTargetView *const msaaMatMaskRtv[2], ID3D11ShaderResourceView *const msaaMatMaskSrv[2],
                                        ID3D11RenderTargetView *const colorRtv[2],
                                        ID3D11DepthStencilView *const depthDsv[2], UINT msaaSamples, UINT msaaW, UINT msaaH)
{
	m_slotMsaaSamples = (msaaSamples > 1u) ? msaaSamples : 1u;
	m_slotMsaaW = msaaW;
	m_slotMsaaH = msaaH;
	for (int i = 0; i < 2; ++i) {
		m_slotMsaaColorTex[i]   = msaaColorTex ? msaaColorTex[i] : nullptr;
		m_slotMsaaColorRtv[i]   = msaaColorRtv ? msaaColorRtv[i] : nullptr;
		m_slotMsaaColorSrv[i]   = msaaColorSrv ? msaaColorSrv[i] : nullptr;
		m_slotMsaaDepthDsv[i]   = msaaDepthDsv ? msaaDepthDsv[i] : nullptr;
		m_slotMsaaDepthSrv[i]   = msaaDepthSrv ? msaaDepthSrv[i] : nullptr;
		m_slotMsaaMatMaskRtv[i] = msaaMatMaskRtv ? msaaMatMaskRtv[i] : nullptr;
		m_slotMsaaMatMaskSrv[i] = msaaMatMaskSrv ? msaaMatMaskSrv[i] : nullptr;
		m_slotColorRtv[i]       = colorRtv ? colorRtv[i] : nullptr;
		m_slotDepthDsv[i]       = depthDsv ? depthDsv[i] : nullptr;
	}
}

bool D3D11Executor::ShouldUseMsaaForPhase1() const
{
	return m_msaaActive && !m_sawSnapshot &&
	       m_execSlot >= 0 && m_execSlot < 2 &&
	       m_slotMsaaColorRtv[m_execSlot] != nullptr &&
	       m_curRtTex[0] == m_slotColorTex[m_execSlot] &&
	       m_curRtv[1] == nullptr && m_curRtv[2] == nullptr && m_curRtv[3] == nullptr &&
	       (m_curDsv == nullptr || m_curDsTex == m_slotDepthTex[m_execSlot]);
}

bool D3D11Executor::ShouldUseMsaaForReplay() const
{
	return m_msaaActive && !m_repResolvedMsaa &&
	       m_execSlot >= 0 && m_execSlot < 2 &&
	       m_slotMsaaColorRtv[m_execSlot] != nullptr &&
	       m_repRtTex[0] == m_slotColorTex[m_execSlot] &&
	       m_repRtv[1] == nullptr && m_repRtv[2] == nullptr && m_repRtv[3] == nullptr &&
	       (m_repDsv == nullptr || m_repDsTex == m_slotDepthTex[m_execSlot]);
}

bool D3D11Executor::ShouldUseA2c() const
{
	if (!g_cfg.trilogyEnabled) return false;
	if (!ShouldUseMsaaForPhase1()) return false;
	if (m_ps != nullptr) return false;
	if (!m_texSrv[0]) return false;
	if (m_tss[0][D3DTSS_COLOROP] == D3DTOP_DISABLE) return false;
	// Never enable A2C when stage 0 does not actually sample g_tex0 (ps_ffp_notex skips A2C alpha rescaling)
	const DWORD cA1 = m_tss[0][D3DTSS_COLORARG1] & 0x0Fu;
	const DWORD cA2 = m_tss[0][D3DTSS_COLORARG2] & 0x0Fu;
	const DWORD aOp = m_tss[0][D3DTSS_ALPHAOP];
	const DWORD aA1 = m_tss[0][D3DTSS_ALPHAARG1] & 0x0Fu;
	const DWORD aA2 = m_tss[0][D3DTSS_ALPHAARG2] & 0x0Fu;
	const bool usesTex0 = (cA1 == D3DTA_TEXTURE || cA2 == D3DTA_TEXTURE) ||
	                      (aOp != D3DTOP_DISABLE && (aA1 == D3DTA_TEXTURE || aA2 == D3DTA_TEXTURE));
	if (!usesTex0) return false;
	if (m_rs[D3DRS_ALPHATESTENABLE] == 0) return false;
	if (m_rs[D3DRS_ZWRITEENABLE] == 0) return false;
	if (m_vdecl && m_vdecl->IsRhw()) return false;
	// Only use hardware A2C for true non-blended binary alpha-test cutouts (ALPHABLENDENABLE=0):
	// GTA:SA palm trees, bushes, grass, and tree-top sprites set ALPHABLENDENABLE=1 with soft alpha
	// gradients over pure-black (0,0,0) DXT padding; disabling alpha blending for A2C turns their
	// transparent margins into thick solid black outlines (especially at 2x MSAA).
	if (m_rs[D3DRS_ALPHABLENDENABLE] != 0) return false;
	if ((m_matTag & 3u) == 1u) return false;
	if (m_rs[D3DRS_SPECULARENABLE] != 0 || m_tss[1][D3DTSS_COLOROP] > D3DTOP_DISABLE) return false;
	if (m_rs[D3DRS_DEPTHBIAS] != 0 || m_rs[D3DRS_SLOPESCALEDEPTHBIAS] != 0) return false;
	const DWORD af = m_rs[D3DRS_ALPHAFUNC];
	const DWORD aRef = m_rs[D3DRS_ALPHAREF] & 0xFFu;
	// Cutout foliage/fences use aRef >= 16 (commonly 32..128); never hijack low-aRef translucent decals/glass
	return (af == D3DCMP_GREATER || af == D3DCMP_GREATEREQUAL) && aRef >= 16u;
}

bool D3D11Executor::ShouldApplyJitter() const
{
	return m_execJitterActive && !m_sawSnapshot &&
	       m_execSlot >= 0 && m_execSlot < 2 &&
	       m_curRtTex[0] == m_slotColorTex[m_execSlot];
}

void D3D11Executor::BuildJitteredProj(float outProj[16]) const
{
	memcpy(outProj, m_matProj, 64);
	for (int r = 0; r < 4; ++r) {
		const float wCol = outProj[r * 4 + 3];
		outProj[r * 4 + 0] += wCol * m_execJitterNdcX;
		outProj[r * 4 + 1] += wCol * m_execJitterNdcY;
	}
}

void D3D11Executor::ResetContextCache()
{
	m_boundVS = nullptr;
	m_boundPS = nullptr;
	m_boundIL = nullptr;
	m_boundBlend = nullptr;
	m_boundBlendFactor[0] = m_boundBlendFactor[1] = m_boundBlendFactor[2] = m_boundBlendFactor[3] = -1.0f;
	m_boundDepth = nullptr;
	m_boundRast = nullptr;
	m_boundStencilRef = 0xFFFFFFFFu;
	m_boundTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
	m_boundIb = nullptr;
	m_boundIbFmt = DXGI_FORMAT_UNKNOWN;
	m_boundIbOff = 0xFFFFFFFFu;
	m_boundVsSrv0 = nullptr;
	m_dummyBound = false;
	for (int i = 0; i < 16; ++i) {
		m_boundSmp[i] = nullptr;
		m_boundSrv[i] = nullptr;
		m_boundSrvTex[i] = nullptr;
		m_boundVsCb[i] = {};
		m_boundPsCb[i] = {};
		m_boundVb[i] = {};
	}
	m_dirtyBlend = m_dirtyDepth = m_dirtyRast = m_dirtyLayout = m_dirtyBatchLayout = true;
	m_dirtySamplers = 0xFFFFu;
	m_dirtyFfpFrame = m_dirtyFfpDraw = m_dirtyFfpTex = m_dirtyFfpPs = true;
	m_dirtyCustomVsF = m_dirtyCustomPsF = true;
	m_dirtyCustomVsI = m_dirtyCustomVsB = m_dirtyCustomPsI = m_dirtyCustomPsB = true;
	m_dirtyVsMeta = m_dirtyPsMeta = m_dirtyInvVP = true;
}

bool D3D11Executor::GrowRingVB(UINT needBytes)
{
	constexpr UINT kMaxRingVb = 32u * 1024u * 1024u;
	if (needBytes > kMaxRingVb || !m_dev) return false;
	UINT newCap = (needBytes + 0xFFFFFu) & ~0xFFFFFu;
	if (newCap > kMaxRingVb) newCap = kMaxRingVb;
	D3D11_BUFFER_DESC bd = {};
	bd.ByteWidth = newCap;
	bd.Usage = D3D11_USAGE_DYNAMIC;
	bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
	bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	ID3D11Buffer *nb = nullptr;
	if (FAILED(m_dev->CreateBuffer(&bd, nullptr, &nb)) || !nb) return false;
	for (int i = 0; i < 16; ++i)
		if (m_boundVb[i].vb == m_ringVB) m_boundVb[i] = {};
	SafeRel(m_ringVB);
	m_ringVB = nb;
	m_ringVbCap = newCap;
	return true;
}

bool D3D11Executor::GrowRingIB(UINT needBytes)
{
	constexpr UINT kMaxRingIb = 8u * 1024u * 1024u;
	if (needBytes > kMaxRingIb || !m_dev) return false;
	UINT newCap = (needBytes + 0xFFFFFu) & ~0xFFFFFu;
	if (newCap > kMaxRingIb) newCap = kMaxRingIb;
	D3D11_BUFFER_DESC bd = {};
	bd.ByteWidth = newCap;
	bd.Usage = D3D11_USAGE_DYNAMIC;
	bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
	bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	ID3D11Buffer *nb = nullptr;
	if (FAILED(m_dev->CreateBuffer(&bd, nullptr, &nb)) || !nb) return false;
	if (m_boundIb == m_ringIB) m_boundIb = nullptr;
	SafeRel(m_ringIB);
	m_ringIB = nb;
	m_ringIbCap = newCap;
	return true;
}

// ============================================================================
// Phase 1: CPU-Only State & CB Slice Builders
// ============================================================================

void D3D11Executor::BeginChunk()
{
	memset(m_cbDedup, 0, sizeof(m_cbDedup));
	m_cbStaging.resize(256u);
	memset(m_cbStaging.data(), 0, 256u); // byte [0..255] = shared zero CB slice
	m_vbStaging.clear();
	m_ibStaging.clear();
	m_vbSpans.clear();
	m_ibSpans.clear();
	m_vbCursor = 0;
	m_ibCursor = 0;
	m_instStaging.clear();
	m_batchSlotStaging.clear();
	m_drawStates.clear();
	m_ops.clear();

	m_curFfpFrameSlice  = {};
	m_curFfpDrawSlice   = {};
	m_curFfpTexSlice    = {};
	m_curFfpPsSlice     = {};
	m_curFfpPsBoundMask = 0xFFFFFFFFu;
	m_curCustomVsFSlice = {};
	m_curCustomVsISlice = {};
	m_curCustomVsBSlice = {};
	m_curCustomPsFSlice = {};
	m_curCustomPsISlice = {};
	m_curCustomPsBSlice = {};
	m_curVsMetaSlice    = {};
	m_curPsMetaSlice    = {};

	m_dirtyFfpFrame = m_dirtyFfpDraw = m_dirtyFfpTex = m_dirtyFfpPs = true;
	m_dirtyCustomVsF = m_dirtyCustomPsF = true;
	m_dirtyCustomVsI = m_dirtyCustomVsB = m_dirtyCustomPsI = m_dirtyCustomPsB = true;
	m_dirtyVsMeta = m_dirtyPsMeta = m_dirtyInvVP = true;
}

D3D11Executor::CbSlice D3D11Executor::AllocCbSlice(const void *data, uint32_t dataBytes)
{
	const uint32_t aligned = (dataBytes == 0u) ? 256u : ((dataBytes + 255u) & ~255u);
	const uint32_t off = (uint32_t)m_cbStaging.size();
	m_cbStaging.resize((size_t)off + aligned);
	if (data && dataBytes > 0u)
		memcpy(m_cbStaging.data() + off, data, dataBytes);
	if (aligned > dataBytes)
		memset(m_cbStaging.data() + off + dataBytes, 0, aligned - dataBytes);
	return { off, aligned };
}

D3D11Executor::CbSlice D3D11Executor::AllocCbSliceDedup(const void *data, uint32_t dataBytes)
{
	if (!data || dataBytes == 0u) return { 0u, 256u };
	const uint32_t aligned = (dataBytes + 255u) & ~255u;
	uint64_t h = HashBytes(data, dataBytes);
	if (h == 0ULL) h = 1ULL;
	const uint32_t mask = kCbDedupSlots - 1u;
	uint32_t idx = (uint32_t)h & mask;
	uint32_t emptySlot = kCbDedupSlots;
	for (uint32_t p = 0; p < 4u; ++p) {
		const uint32_t s = (idx + p) & mask;
		const CbDedupEntry &e = m_cbDedup[s];
		if (e.hash == 0ULL) {
			emptySlot = s;
			break;
		}
		if (e.hash == h && e.slice.byteSize == aligned &&
		    e.slice.byteOff + dataBytes <= m_cbStaging.size() &&
		    memcmp(m_cbStaging.data() + e.slice.byteOff, data, dataBytes) == 0) {
			return e.slice;
		}
	}
	CbSlice sl = AllocCbSlice(data, dataBytes);
	const uint32_t dstSlot = (emptySlot < kCbDedupSlots) ? emptySlot : idx;
	m_cbDedup[dstSlot].hash = h;
	m_cbDedup[dstSlot].slice = sl;
	return sl;
}

UINT D3D11Executor::AllocStagingVB(const void *data, UINT bytes)
{
	const UINT aligned = (bytes + 15u) & ~15u;
	if (aligned == 0u) return ~0u;
	const UINT dstOff = m_vbCursor;
	const UINT srcOff = (UINT)m_vbStaging.size();
	m_vbStaging.resize((size_t)srcOff + bytes);
	memcpy(m_vbStaging.data() + srcOff, data, bytes);
	m_vbSpans.push_back({ dstOff, srcOff, bytes, false });
	m_vbCursor = dstOff + aligned;
	return dstOff;
}

UINT D3D11Executor::AllocArenaVB(UINT arenaOff, UINT bytes)
{
	const UINT aligned = (bytes + 15u) & ~15u;
	if (aligned == 0u) return ~0u;
	const UINT dstOff = m_vbCursor;
	m_vbSpans.push_back({ dstOff, arenaOff, bytes, true });
	m_vbCursor = dstOff + aligned;
	return dstOff;
}

UINT D3D11Executor::AllocStagingIB(const void *data, UINT bytes)
{
	const UINT aligned = (bytes + 15u) & ~15u;
	if (aligned == 0u) return ~0u;
	const UINT dstOff = m_ibCursor;
	const UINT srcOff = (UINT)m_ibStaging.size();
	m_ibStaging.resize((size_t)srcOff + bytes);
	memcpy(m_ibStaging.data() + srcOff, data, bytes);
	m_ibSpans.push_back({ dstOff, srcOff, bytes, false });
	m_ibCursor = dstOff + aligned;
	return dstOff;
}

UINT D3D11Executor::AllocArenaIB(UINT arenaOff, UINT bytes)
{
	const UINT aligned = (bytes + 15u) & ~15u;
	if (aligned == 0u) return ~0u;
	const UINT dstOff = m_ibCursor;
	m_ibSpans.push_back({ dstOff, arenaOff, bytes, true });
	m_ibCursor = dstOff + aligned;
	return dstOff;
}

bool D3D11Executor::OpaqueRunUsesBuf(ID3D11Buffer *buf) const
{
	if (!buf || m_opaqueRun.empty()) return false;
	for (ID3D11Buffer *b : m_opaqueUsedBufs)
		if (b == buf) return true;
	return false;
}

bool D3D11Executor::OpaqueRunUsesTex(ID3D11Texture2D *tex) const
{
	if (!tex || m_opaqueRun.empty()) return false;
	for (const OpaqueDrawItem &it : m_opaqueRun) {
		for (int s = 0; s < 4; ++s) {
			if ((it.smpMask & (1u << s)) && it.srvTex[s] == tex) return true;
		}
	}
	return false;
}

bool D3D11Executor::OpaqueRunUsesSrv(ID3D11ShaderResourceView *srv) const
{
	if (!srv || m_opaqueRun.empty()) return false;
	for (const OpaqueDrawItem &it : m_opaqueRun) {
		for (int s = 0; s < 4; ++s) {
			if ((it.smpMask & (1u << s)) && it.srv[s] == srv) return true;
		}
	}
	return false;
}

bool D3D11Executor::Batch2dUsesTex(ID3D11Texture2D *tex) const
{
	if (!tex || !m_2dBatch.active) return false;
	for (uint32_t s = 0; s < m_2dBatch.srvCount; ++s)
		if (m_2dBatch.srvTex[s] == tex) return true;
	return false;
}

bool D3D11Executor::Batch2dUsesSrv(ID3D11ShaderResourceView *srv) const
{
	if (!srv || !m_2dBatch.active) return false;
	for (uint32_t s = 0; s < m_2dBatch.srvCount; ++s)
		if (m_2dBatch.srvs[s] == srv) return true;
	return false;
}

UINT D3D11Executor::AllocStagingBatchSlots(const uint32_t *slots, UINT count)
{
	if (count == 0u) return ~0u;
	const size_t idx = m_batchSlotStaging.size();
	m_batchSlotStaging.resize(idx + count);
	memcpy(m_batchSlotStaging.data() + idx, slots, (size_t)count * sizeof(uint32_t));
	return (UINT)(idx * sizeof(uint32_t));
}

ID3D11BlendState *D3D11Executor::ResolveBlendState()
{
	if (!m_dirtyBlend && m_curBlend) return m_curBlend;
	m_dirtyBlend = false;

	const bool blendEn = (m_rs[D3DRS_ALPHABLENDENABLE] != 0);
	DWORD srcB = m_rs[D3DRS_SRCBLEND];
	DWORD dstB = m_rs[D3DRS_DESTBLEND];
	if (srcB == D3DBLEND_BOTHSRCALPHA)    { srcB = D3DBLEND_SRCALPHA;    dstB = D3DBLEND_INVSRCALPHA; }
	if (srcB == D3DBLEND_BOTHINVSRCALPHA) { srcB = D3DBLEND_INVSRCALPHA; dstB = D3DBLEND_SRCALPHA; }
	const DWORD bOp = m_rs[D3DRS_BLENDOP];
	const bool sepA = (m_rs[D3DRS_SEPARATEALPHABLENDENABLE] != 0);
	const DWORD srcBA = sepA ? m_rs[D3DRS_SRCBLENDALPHA] : srcB;
	const DWORD dstBA = sepA ? m_rs[D3DRS_DESTBLENDALPHA] : dstB;
	const DWORD bOpA  = sepA ? m_rs[D3DRS_BLENDOPALPHA] : bOp;
	const UINT8 m0 = (UINT8)(m_rs[D3DRS_COLORWRITEENABLE]  & 0x0Fu);
	const UINT8 m1 = (UINT8)(m_rs[D3DRS_COLORWRITEENABLE1] & 0x0Fu);
	const UINT8 m2 = (UINT8)(m_rs[D3DRS_COLORWRITEENABLE2] & 0x0Fu);
	const UINT8 m3 = (UINT8)(m_rs[D3DRS_COLORWRITEENABLE3] & 0x0Fu);
	const bool trackHud = m_hudRtv && m_curRtTex[0] == m_after3dColor;
	const bool hasSlotMatMask = (m_execSlot >= 0 && m_execSlot < 2) &&
	                            (ShouldUseMsaaForPhase1() ? (m_slotMsaaMatMaskRtv[m_execSlot] != nullptr)
	                                                      : (m_slotMatMaskRtv[m_execSlot] != nullptr));
	const bool trackMatMask = g_cfg.trilogyEnabled && !trackHud && !m_sawSnapshot && hasSlotMatMask &&
	                          m_curRtTex[0] == m_slotColorTex[m_execSlot];
	const bool additiveBlend = blendEn && (dstB == D3DBLEND_ONE);
	const bool isRhw = (m_vdecl && m_vdecl->IsRhw());
	const bool isWaterDraw = ((m_matTag & 3u) == 3u);
	// Write smooth normals + matTag for opaque/A2C Z-writing 3D draws, vehicle translucent glass (tag 4), and water!
	const bool isVehicleGlass = ((m_matTag & 3u) == 1u) && ((m_matTag & 8u) == 0u) && blendEn && !additiveBlend &&
	                            (m_rs[D3DRS_ZWRITEENABLE] != 0) &&
	                            ((m_mat.Diffuse.a < 0.99f) || (m_rs[D3DRS_SPECULARENABLE] != 0) || (m_tss[1][D3DTSS_COLOROP] > D3DTOP_DISABLE));
	const bool useA2c = ShouldUseA2c();
	const bool isSkinnedPed = (m_vs != nullptr && m_rs[D3DRS_ZWRITEENABLE] != 0);
	const bool customPs3dMat = (m_ps != nullptr && m_rs[D3DRS_ZWRITEENABLE] != 0 &&
	                            (!blendEn || isWaterDraw || isSkinnedPed || isVehicleGlass));
	const bool matMaskWrite = trackMatMask && !isRhw && !additiveBlend && (m0 & 7u) != 0 &&
	                          ((m_ps == nullptr && (((!blendEn || useA2c) && m_rs[D3DRS_ZWRITEENABLE] != 0) || isVehicleGlass || isWaterDraw || isSkinnedPed)) ||
	                           customPs3dMat);

	bool hudTrackActive = false;
	if (trackHud && (m0 & 7u)) {
		const D3D11_BLEND keep = blendEn ? MapBlend(dstB, false) : D3D11_BLEND_ZERO;
		const D3D11_BLEND sB = MapBlend(srcB, false);
		const D3D11_BLEND_OP op = MapBlendOp(bOp);
		const bool supportedKeep = keep == D3D11_BLEND_ZERO || keep == D3D11_BLEND_ONE ||
		                           keep == D3D11_BLEND_SRC_ALPHA || keep == D3D11_BLEND_INV_SRC_ALPHA;
		const bool sourceReadsTarget = sB == D3D11_BLEND_DEST_COLOR || sB == D3D11_BLEND_INV_DEST_COLOR ||
		                               sB == D3D11_BLEND_DEST_ALPHA || sB == D3D11_BLEND_INV_DEST_ALPHA;
		if ((m0 & 7u) != 7u || (blendEn && (!supportedKeep || sourceReadsTarget || op != D3D11_BLEND_OP_ADD))) {
			m_hudCoverageValid = false;
		} else {
			hudTrackActive = true;
		}
	}

	// Fast 64-bit packed key: zero 264-byte struct init/hash on 99.99% cache hits!
	uint64_t key = (uint64_t)(blendEn ? 1u : 0u) |
	               ((uint64_t)(srcB & 0x1Fu) << 1) |
	               ((uint64_t)(dstB & 0x1Fu) << 6) |
	               ((uint64_t)(bOp & 0x07u) << 11) |
	               ((uint64_t)(srcBA & 0x1Fu) << 14) |
	               ((uint64_t)(dstBA & 0x1Fu) << 19) |
	               ((uint64_t)(bOpA & 0x07u) << 24) |
	               ((uint64_t)m0 << 27) |
	               ((uint64_t)m1 << 31) |
	               ((uint64_t)m2 << 35) |
	               ((uint64_t)m3 << 39) |
	               ((uint64_t)(hudTrackActive ? 1u : 0u) << 43) |
	               ((uint64_t)(trackHud ? 1u : 0u) << 44) |
	               ((uint64_t)(trackMatMask ? 1u : 0u) << 45) |
	               ((uint64_t)(matMaskWrite ? 1u : 0u) << 46) |
	               ((uint64_t)(useA2c ? 1u : 0u) << 47);

	auto it = m_blendCache.find(key);
	ID3D11BlendState *bs = nullptr;
	if (it != m_blendCache.end()) {
		bs = it->second;
	} else {
		D3D11_BLEND_DESC bd = {};
		bd.AlphaToCoverageEnable = useA2c ? TRUE : FALSE;
		auto &rt = bd.RenderTarget[0];
		// When hardware A2C handles cutout coverage, disable alpha blending on RT0 so foliage/fence edges
		// stay razor-clean without double-blending or dark alpha fringes!
		rt.BlendEnable = (blendEn && !useA2c) ? TRUE : FALSE;
		rt.SrcBlend  = MapBlend(srcB, false);
		rt.DestBlend = MapBlend(dstB, false);
		rt.BlendOp   = MapBlendOp(bOp);
		rt.SrcBlendAlpha  = MapBlend(srcBA, true);
		rt.DestBlendAlpha = MapBlend(dstBA, true);
		rt.BlendOpAlpha   = MapBlendOp(bOpA);
		rt.RenderTargetWriteMask = m0;
		if (trackHud || trackMatMask || m1 != m0 || m2 != m0 || m3 != m0) {
			bd.IndependentBlendEnable = TRUE;
			bd.RenderTarget[1] = rt; bd.RenderTarget[1].RenderTargetWriteMask = m1;
			bd.RenderTarget[2] = rt; bd.RenderTarget[2].RenderTargetWriteMask = m2;
			bd.RenderTarget[3] = rt; bd.RenderTarget[3].RenderTargetWriteMask = m3;
		}
		if (hudTrackActive) {
			auto &mask = bd.RenderTarget[4];
			mask.BlendEnable = TRUE;
			mask.SrcBlend = D3D11_BLEND_ZERO;
			mask.DestBlend = blendEn ? rt.DestBlend : D3D11_BLEND_ZERO;
			mask.BlendOp = D3D11_BLEND_OP_ADD;
			mask.SrcBlendAlpha = D3D11_BLEND_ZERO;
			mask.DestBlendAlpha = D3D11_BLEND_ONE;
			mask.BlendOpAlpha = D3D11_BLEND_OP_ADD;
			mask.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED;
		} else if (matMaskWrite) {
			auto &mask = bd.RenderTarget[4];
			mask.BlendEnable = FALSE;
			mask.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		}
		if (SUCCEEDED(m_dev->CreateBlendState(&bd, &bs))) {
			m_blendCache.emplace(key, bs);
			++m_profPsoCreates;
		}
	}
	if (!bs && trackHud) m_hudCoverageValid = false;
	m_curBlend = bs;
	UnpackD3DColor(m_rs[D3DRS_BLENDFACTOR], m_curBlendFactor);
	return m_curBlend;
}

ID3D11DepthStencilState *D3D11Executor::ResolveDepthState()
{
	if (!m_dirtyDepth && m_curDepth) return m_curDepth;
	m_dirtyDepth = false;

	const bool zEn = (m_rs[D3DRS_ZENABLE] != D3DZB_FALSE);
	const bool zWr = (m_rs[D3DRS_ZWRITEENABLE] != 0);
	const DWORD zFn = m_rs[D3DRS_ZFUNC] & 0x0Fu;
	const bool stEn = (m_rs[D3DRS_STENCILENABLE] != 0);
	uint64_t key = (uint64_t)(zEn ? 1u : 0u) | ((uint64_t)(zWr ? 1u : 0u) << 1) |
	               ((uint64_t)zFn << 2) | ((uint64_t)(stEn ? 1u : 0u) << 6);
	if (stEn) {
		key |= ((uint64_t)(m_rs[D3DRS_STENCILMASK] & 0xFFu) << 7) |
		       ((uint64_t)(m_rs[D3DRS_STENCILWRITEMASK] & 0xFFu) << 15) |
		       ((uint64_t)(m_rs[D3DRS_STENCILFAIL] & 0x0Fu) << 23) |
		       ((uint64_t)(m_rs[D3DRS_STENCILZFAIL] & 0x0Fu) << 27) |
		       ((uint64_t)(m_rs[D3DRS_STENCILPASS] & 0x0Fu) << 31) |
		       ((uint64_t)(m_rs[D3DRS_STENCILFUNC] & 0x0Fu) << 35);
		if (m_rs[D3DRS_TWOSIDEDSTENCILMODE]) {
			key |= (1ULL << 39) |
			       ((uint64_t)(m_rs[D3DRS_CCW_STENCILFAIL] & 0x0Fu) << 40) |
			       ((uint64_t)(m_rs[D3DRS_CCW_STENCILZFAIL] & 0x0Fu) << 44) |
			       ((uint64_t)(m_rs[D3DRS_CCW_STENCILPASS] & 0x0Fu) << 48) |
			       ((uint64_t)(m_rs[D3DRS_CCW_STENCILFUNC] & 0x0Fu) << 52);
		}
	}

	auto it = m_depthCache.find(key);
	ID3D11DepthStencilState *ds = nullptr;
	if (it != m_depthCache.end()) {
		ds = it->second;
	} else {
		D3D11_DEPTH_STENCIL_DESC dsd = {};
		dsd.DepthEnable    = zEn ? TRUE : FALSE;
		dsd.DepthWriteMask = zWr ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
		dsd.DepthFunc      = MapCmp(m_rs[D3DRS_ZFUNC]);
		dsd.StencilEnable    = stEn ? TRUE : FALSE;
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
		if (SUCCEEDED(m_dev->CreateDepthStencilState(&dsd, &ds))) {
			m_depthCache.emplace(key, ds);
			++m_profPsoCreates;
		}
	}
	m_curDepth = ds;
	m_curStencilRef = m_rs[D3DRS_STENCILREF] & 0xFFu;
	return m_curDepth;
}

ID3D11RasterizerState *D3D11Executor::ResolveRastState()
{
	if (!m_dirtyRast && m_curRast) return m_curRast;
	m_dirtyRast = false;

	const bool wire  = (m_rs[D3DRS_FILLMODE] == D3DFILL_WIREFRAME);
	const bool isRhw = (!m_vs && m_vdecl && m_vdecl->IsRhw());
	const DWORD cull = isRhw ? (DWORD)D3DCULL_NONE : m_rs[D3DRS_CULLMODE];
	const bool scis  = (m_rs[D3DRS_SCISSORTESTENABLE] != 0);
	const DWORD slopeBits = m_rs[D3DRS_SLOPESCALEDEPTHBIAS];
	const DWORD depthBits = m_rs[D3DRS_DEPTHBIAS];

	uint64_t key = (uint64_t)(wire ? 1u : 0u) | ((uint64_t)(cull & 3u) << 1) |
	               ((uint64_t)(isRhw ? 1u : 0u) << 3) | ((uint64_t)(scis ? 1u : 0u) << 4);
	if (slopeBits || depthBits)
		key = HashMix(key, ((uint64_t)slopeBits << 32) | depthBits);

	auto it = m_rastCache.find(key);
	ID3D11RasterizerState *rs = nullptr;
	if (it != m_rastCache.end()) {
		rs = it->second;
	} else {
		D3D11_RASTERIZER_DESC rd = {};
		rd.FillMode = wire ? D3D11_FILL_WIREFRAME : D3D11_FILL_SOLID;
		if (cull == D3DCULL_NONE)    rd.CullMode = D3D11_CULL_NONE;
		else if (cull == D3DCULL_CW) rd.CullMode = D3D11_CULL_FRONT;
		else                         rd.CullMode = D3D11_CULL_BACK;
		rd.FrontCounterClockwise = FALSE;
		rd.DepthClipEnable = isRhw ? FALSE : TRUE;
		rd.ScissorEnable   = scis ? TRUE : FALSE;
		rd.MultisampleEnable = isRhw ? FALSE : TRUE;
		rd.SlopeScaledDepthBias = DwordToFloat(slopeBits);
		float scaledBias = DwordToFloat(depthBits) * 16777215.0f;
		if (scaledBias > 1e7f) scaledBias = 1e7f;
		else if (scaledBias < -1e7f) scaledBias = -1e7f;
		rd.DepthBias = (INT)lroundf(scaledBias);
		if (scaledBias < 0.0f && rd.DepthBias == 0) rd.DepthBias = -1;
		else if (scaledBias > 0.0f && rd.DepthBias == 0) rd.DepthBias = 1;
		if (SUCCEEDED(m_dev->CreateRasterizerState(&rd, &rs))) {
			m_rastCache.emplace(key, rs);
			++m_profPsoCreates;
		}
	}
	m_curRast = rs;
	return m_curRast;
}

static inline bool IsTexRtOrDepth(const D11Texture9 *t)
{
	if (!t) return true; // cubemap or unbound -> never force 16x AF upgrade
	if ((t->Usage() & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)) != 0) return true;
	const D3DFORMAT f = t->Format();
	return f == D3DFMT_D24S8 || f == D3DFMT_D24X8 || f == D3DFMT_D16 || f == D3DFMT_D32 ||
	       f == (D3DFORMAT)MAKEFOURCC('I', 'N', 'T', 'Z') ||
	       f == (D3DFORMAT)MAKEFOURCC('D', 'F', '2', '4') ||
	       f == (D3DFORMAT)MAKEFOURCC('D', 'F', '1', '6') ||
	       f == (D3DFORMAT)MAKEFOURCC('R', 'A', 'W', 'Z');
}

ID3D11SamplerState *D3D11Executor::ResolveSampler(UINT s)
{
	if (!(m_dirtySamplers & (1u << s)) && m_curSmp[s]) return m_curSmp[s];
	m_dirtySamplers &= ~(1u << s);

	DWORD minF = m_ss[s][D3DSAMP_MINFILTER];
	DWORD magF = m_ss[s][D3DSAMP_MAGFILTER];
	DWORD mipF = m_ss[s][D3DSAMP_MIPFILTER];
	DWORD af   = m_ss[s][D3DSAMP_MAXANISOTROPY];
	float lodBias = DwordToFloat(m_ss[s][D3DSAMP_MIPMAPLODBIAS]);

	// Upgrade 3D world material samplers to crisp 16x Anisotropic Filtering + trilinear mip filtering!
	// Strictly gated to regular 2D textures on the main 3D color target (never touch shadow depth maps,
	// render-target textures, or cubemaps!); clamp lodBias >= 0 at taa=0 so fine textures never shimmer.
	const bool is3dWorld = !m_sawSnapshot && !m_execFrontEnd && (!m_vdecl || !m_vdecl->IsRhw()) &&
	                       m_execSlot >= 0 && m_execSlot < 2 && m_curRtTex[0] == m_slotColorTex[m_execSlot];
	if (is3dWorld && !IsTexRtOrDepth(m_texObj[s]) && g_cfg.trilogyEnabled && g_cfg.anisoLevel > 1 &&
	    minF >= D3DTEXF_LINEAR && magF >= D3DTEXF_LINEAR) {
		minF = D3DTEXF_ANISOTROPIC;
		magF = D3DTEXF_ANISOTROPIC;
		if (mipF == D3DTEXF_NONE) mipF = D3DTEXF_LINEAR;
		if ((int)af < g_cfg.anisoLevel) af = (DWORD)g_cfg.anisoLevel;
		if (g_cfg.taaQuality == 0 && lodBias < 0.0f) lodBias = 0.0f;
	}

	const bool isAniso = (minF == D3DTEXF_ANISOTROPIC || magF == D3DTEXF_ANISOTROPIC) && af > 1;
	const UINT maxAniso = isAniso ? ((af > 16) ? 16u : (UINT)af) : 1u;
	const DWORD aU = m_ss[s][D3DSAMP_ADDRESSU] & 7u;
	const DWORD aV = m_ss[s][D3DSAMP_ADDRESSV] & 7u;
	const DWORD aW = m_ss[s][D3DSAMP_ADDRESSW] & 7u;
	const DWORD maxMip = m_ss[s][D3DSAMP_MAXMIPLEVEL] & 0x1Fu;
	const DWORD border = m_ss[s][D3DSAMP_BORDERCOLOR];
	uint32_t lodBits = 0; memcpy(&lodBits, &lodBias, 4);

	uint64_t key = (uint64_t)(isAniso ? 1u : 0u) |
	               ((uint64_t)(minF & 7u) << 1) | ((uint64_t)(magF & 7u) << 4) |
	               ((uint64_t)(mipF & 7u) << 7) | ((uint64_t)(maxAniso & 0x1Fu) << 10) |
	               ((uint64_t)aU << 15) | ((uint64_t)aV << 18) | ((uint64_t)aW << 21) |
	               ((uint64_t)maxMip << 24);
	if (lodBits || border)
		key = HashMix(key, ((uint64_t)lodBits << 32) | border);

	auto it = m_samplerCache.find(key);
	ID3D11SamplerState *smp = nullptr;
	if (it != m_samplerCache.end()) {
		smp = it->second;
	} else {
		D3D11_SAMPLER_DESC sd = {};
		if (isAniso) {
			sd.Filter = D3D11_FILTER_ANISOTROPIC;
			sd.MaxAnisotropy = maxAniso;
		} else {
			UINT bits = 0;
			if (mipF >= D3DTEXF_LINEAR) bits |= 1u;
			if (magF >= D3DTEXF_LINEAR) bits |= 4u;
			if (minF >= D3DTEXF_LINEAR) bits |= 16u;
			sd.Filter = (D3D11_FILTER)bits;
			sd.MaxAnisotropy = 1;
		}
		sd.AddressU = MapAddr(aU);
		sd.AddressV = MapAddr(aV);
		sd.AddressW = MapAddr(aW);
		sd.MipLODBias = lodBias;
		sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
		UnpackD3DColor(border, sd.BorderColor);
		sd.MinLOD = (float)maxMip;
		sd.MaxLOD = (mipF == D3DTEXF_NONE) ? sd.MinLOD : D3D11_FLOAT32_MAX;
		if (SUCCEEDED(m_dev->CreateSamplerState(&sd, &smp))) {
			m_samplerCache.emplace(key, smp);
			++m_profPsoCreates;
		}
	}
	m_curSmp[s] = smp;
	return smp;
}

ID3D11InputLayout *D3D11Executor::ResolveInputLayout(bool batch2d, bool forceFfp3d)
{
	if (!m_vdecl) return nullptr;
	if (!forceFfp3d) {
		if (!batch2d && !m_dirtyLayout && m_curIl) return m_curIl;
		if (batch2d && !m_dirtyBatchLayout && m_curBatchIl) return m_curBatchIl;
	}

	const bool customVS = (!batch2d && !forceFfp3d && m_vs != nullptr);
	const uint64_t vsKey = customVS ? m_vs->Compiled().hash :
	                       (forceFfp3d ? 1ULL : (batch2d ? 3ULL : (m_vdecl->IsRhw() ? 2ULL : 1ULL)));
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
			if (batch2d) {
				D3D11_INPUT_ELEMENT_DESC slotDesc = {};
				slotDesc.SemanticName = "BLENDINDICES";
				slotDesc.SemanticIndex = 0;
				slotDesc.Format = DXGI_FORMAT_R32_UINT;
				slotDesc.InputSlot = 14;
				slotDesc.AlignedByteOffset = 0;
				slotDesc.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
				slotDesc.InstanceDataStepRate = 0;
				descs.push_back(slotDesc);
				bc = kFfp2dBatchVS;
				bcSize = sizeof(kFfp2dBatchVS);
			} else {
				const bool use2d = !forceFfp3d && m_vdecl->IsRhw();
				bc = use2d ? (const void *)kFfp2dVS : (const void *)kFfp3dVS;
				bcSize = use2d ? sizeof(kFfp2dVS) : sizeof(kFfp3dVS);
			}
		}

		if (SUCCEEDED(m_dev->CreateInputLayout(descs.data(), (UINT)descs.size(), bc, bcSize, &il))) {
			m_layoutCache.emplace(key, il);
			++m_profPsoCreates;
		} else {
			Log("D3D11Backend: CreateInputLayout failed (customVS=%d, batch2d=%d, forceFfp3d=%d, elems=%u)",
			    customVS ? 1 : 0, batch2d ? 1 : 0, forceFfp3d ? 1 : 0, (unsigned)descs.size());
		}
	}

	if (!forceFfp3d) {
		if (batch2d) {
			m_dirtyBatchLayout = false;
			m_curBatchIl = il;
		} else {
			m_dirtyLayout = false;
			m_curIl = il;
		}
	}
	return il;
}

void D3D11Executor::ResolveSrvHazard(UINT s, ID3D11ShaderResourceView *&outSrv, ID3D11Texture2D *&outTex) const
{
	ID3D11ShaderResourceView *wantSrv = m_texSrv[s] ? m_texSrv[s] : m_whiteSrv;
	ID3D11Texture2D *wantTex = m_texSrv[s] ? m_texRes[s] : nullptr;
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
	outSrv = wantSrv;
	outTex = wantTex;
}

ID3D11PixelShader *D3D11Executor::SelectFfpPixelShader(uint32_t boundMask, uint32_t activeStages,
                                                       uint32_t projMask, bool isRhw, uint32_t &outSmpMask) const
{
	const bool specOn = (m_rs[D3DRS_SPECULARENABLE] != 0);
	const bool suppressVanillaFog =
		isRhw ||
		(g_cfg.trilogyEnabled && !m_sawSnapshot && !m_execFrontEnd &&
		 m_execCsmCam && !m_execCsmCam->inInterior && (g_cfg.fogIntensity > 0.01f));
	const bool fogOn  = (m_rs[D3DRS_FOGENABLE] != 0) && !suppressVanillaFog;
	const uint32_t alphaFunc = m_rs[D3DRS_ALPHATESTENABLE] ? (m_rs[D3DRS_ALPHAFUNC] & 0xFu) : 0u;
	const bool alphaTestOn = (alphaFunc != 0u && alphaFunc != D3DCMP_ALWAYS);

	if (!specOn) {
		if (activeStages == 0u) {
			outSmpMask = 0u;
			return m_ffpNoTexPS;
		}
		if (activeStages == 1u && projMask == 0u) {
			const DWORD cOp    = m_tss[0][D3DTSS_COLOROP];
			const DWORD cA1    = m_tss[0][D3DTSS_COLORARG1] & 0xFFu;
			const DWORD cA2    = m_tss[0][D3DTSS_COLORARG2] & 0xFFu;
			const DWORD resArg = m_tss[0][D3DTSS_RESULTARG] & 0xFFu;
			const DWORD aOp    = m_tss[0][D3DTSS_ALPHAOP];
			const DWORD aA1    = m_tss[0][D3DTSS_ALPHAARG1] & 0xFFu;
			const DWORD aA2    = m_tss[0][D3DTSS_ALPHAARG2] & 0xFFu;
			const bool hasTex0 = (boundMask & 1u) != 0u;

			if (IsUntexturedDiffuseOnlyStage0(cOp, cA1, cA2, resArg, aOp, aA1, aA2, hasTex0)) {
				outSmpMask = 0u;
				return m_ffpNoTexPS;
			}
			uint32_t effAOp = 0;
			if (hasTex0 && resArg != D3DTA_TEMP && cOp == D3DTOP_MODULATE &&
			    IsModulateTexDiffuse(cA1, cA2) && IsFastAlphaOp(aOp, aA1, aA2, effAOp)) {
				outSmpMask = 1u;
				return (!fogOn && !alphaTestOn) ? m_ffp1TexFastPS : m_ffp1TexFogAtPS;
			}
		}
	}

	outSmpMask = (activeStages > 0u) ? ((1u << activeStages) - 1u) : 0u;
	return m_ffpPS;
}

void D3D11Executor::EnsureFfpFrameCbSlice()
{
	if (!m_dirtyFfpFrame && m_curFfpFrameSlice.Valid()) return;
	m_dirtyFfpFrame = false;

	FfpVsFrameCBData cb = {};
	memcpy(cb.mView, m_matView, 64);
	if (ShouldApplyJitter()) BuildJitteredProj(cb.mProj);
	else                     memcpy(cb.mProj, m_matProj, 64);
	const bool jitterRhw = ShouldApplyJitter() && (m_rs[D3DRS_ZENABLE] != D3DZB_FALSE);
	cb.viewport[0] = m_curVp.TopLeftX - (jitterRhw ? m_execJitterPxX : 0.0f);
	cb.viewport[1] = m_curVp.TopLeftY - (jitterRhw ? m_execJitterPxY : 0.0f);
	cb.viewport[2] = (m_curVp.Width  > 0.5f) ? (1.0f / m_curVp.Width)  : 1.0f;
	cb.viewport[3] = (m_curVp.Height > 0.5f) ? (1.0f / m_curVp.Height) : 1.0f;
	UnpackD3DColor(m_rs[D3DRS_AMBIENT], cb.globalAmbient);
	if (m_execCsmCam && !m_execFrontEnd && g_cfg.trilogyEnabled && g_cfg.weatherFx) {
		float w = 0.22f + m_execCsmCam->wind * 0.72f;
		if (w < 0.22f) w = 0.22f;
		if (w > 1.0f) w = 1.0f;
		cb.globalAmbient[3] = w;
	} else {
		cb.globalAmbient[3] = 0.0f;
	}

	float fStart = DwordToFloat(m_rs[D3DRS_FOGSTART]);
	float fEnd   = DwordToFloat(m_rs[D3DRS_FOGEND]);
	if (g_cfg.fogDistOverride && !m_sawSnapshot && !m_execFrontEnd && (!m_execCsmCam || !m_execCsmCam->inInterior)) {
		const float fd = (g_cfg.fogDist < 0.0f) ? 0.0f : (g_cfg.fogDist > 3600.0f ? 3600.0f : g_cfg.fogDist);
		if (fd >= 3500.0f) {
			fStart = 1e6f; fEnd = 2e6f;
		} else {
			fStart = fd;
			const float targetEnd = fd + (fd * 2.2f + 120.0f);
			if (fEnd <= fd + 10.0f || fEnd > targetEnd) fEnd = targetEnd;
		}
	}
	const float fDens  = DwordToFloat(m_rs[D3DRS_FOGDENSITY]);
	cb.fogParams[0] = fStart;
	cb.fogParams[1] = fEnd;
	cb.fogParams[2] = fDens;
	cb.fogParams[3] = (fEnd > fStart + 1e-4f) ? (1.0f / (fEnd - fStart)) : 1e4f;

	// Camera world pos from view matrix (-R^T * t); .w carries elapsed seconds for live GPU tree wind sway
	const float *v = m_matView;
	cb.camPosWorld[0] = -(v[0] * v[12] + v[1] * v[13] + v[2] * v[14]);
	cb.camPosWorld[1] = -(v[4] * v[12] + v[5] * v[13] + v[6] * v[14]);
	cb.camPosWorld[2] = -(v[8] * v[12] + v[9] * v[13] + v[10] * v[14]);
	cb.camPosWorld[3] = m_execCsmCam ? m_execCsmCam->timeSec : 0.0f;

	if (m_rs[D3DRS_LIGHTING]) {
		uint32_t outIdx = 0;
		for (int i = 0; i < 32 && outIdx < 8u; ++i) {
			if (!m_lightOn[i]) continue;
			memcpy(cb.lights + outIdx * 28, &m_gpuLights[i], sizeof(GpuLightCB));
			++outIdx;
		}
	}

	m_curFfpFrameSlice = AllocCbSliceDedup(&cb, sizeof(cb));
}

void D3D11Executor::BuildFfpVsDrawCB(FfpVsDrawCBData &cb, bool isRhw)
{
	uint32_t f0 = m_vdecl ? m_vdecl->FfpAttrMask() : 0u;
	if (m_rs[D3DRS_LIGHTING])         f0 |= (1u << 7);
	if (m_rs[D3DRS_COLORVERTEX])      f0 |= (1u << 8);
	if (m_rs[D3DRS_SPECULARENABLE])   f0 |= (1u << 9);
	if (m_rs[D3DRS_NORMALIZENORMALS]) f0 |= (1u << 10);
	if (m_rs[D3DRS_LOCALVIEWER])      f0 |= (1u << 11);
	DWORD fogMode = m_rs[D3DRS_FOGTABLEMODE] ? m_rs[D3DRS_FOGTABLEMODE] : m_rs[D3DRS_FOGVERTEXMODE];
	if (!isRhw && m_rs[D3DRS_FOGENABLE]) f0 |= (1u << 12);
	if (m_rs[D3DRS_RANGEFOGENABLE])   f0 |= (1u << 13);
	if (!isRhw && !m_sawSnapshot && !m_worldIsIdentity && ((m_matTag & 4u) != 0u) &&
	    !m_execFrontEnd && g_cfg.trilogyEnabled && g_cfg.weatherFx) {
		f0 |= (1u << 14); // kStateWindSway (MI_ATOMIC_TREE / MI_ATOMIC_PALMTREE)
	}

	if (isRhw) {
		memset(&cb, 0, sizeof(cb));
	} else {
		memcpy(cb.mWorld, m_matWorld, 64);
		if (m_worldIsIdentity) {
			memcpy(cb.mWV, m_matView, 64);
			cb.mWorldInvT0[0] = 1.0f; cb.mWorldInvT0[1] = 0.0f; cb.mWorldInvT0[2] = 0.0f; cb.mWorldInvT0[3] = 0.0f;
			cb.mWorldInvT1[0] = 0.0f; cb.mWorldInvT1[1] = 1.0f; cb.mWorldInvT1[2] = 0.0f; cb.mWorldInvT1[3] = 0.0f;
			cb.mWorldInvT2[0] = 0.0f; cb.mWorldInvT2[1] = 0.0f; cb.mWorldInvT2[2] = 1.0f; cb.mWorldInvT2[3] = 0.0f;
		} else {
			MatMul4x4_DoubleToFloat(m_matWorld, m_matView, cb.mWV);
			if (f0 & 1u) {
				ComputeUpper3x3InvTransposeFast(m_matWorld, cb.mWorldInvT0, cb.mWorldInvT1, cb.mWorldInvT2);
			} else {
				cb.mWorldInvT0[0] = 1.0f; cb.mWorldInvT0[1] = 0.0f; cb.mWorldInvT0[2] = 0.0f; cb.mWorldInvT0[3] = 0.0f;
				cb.mWorldInvT1[0] = 0.0f; cb.mWorldInvT1[1] = 1.0f; cb.mWorldInvT1[2] = 0.0f; cb.mWorldInvT1[3] = 0.0f;
				cb.mWorldInvT2[0] = 0.0f; cb.mWorldInvT2[1] = 0.0f; cb.mWorldInvT2[2] = 1.0f; cb.mWorldInvT2[3] = 0.0f;
			}
		}
		cb.matDiffuse[0]  = m_mat.Diffuse.r;  cb.matDiffuse[1]  = m_mat.Diffuse.g;  cb.matDiffuse[2]  = m_mat.Diffuse.b;  cb.matDiffuse[3]  = m_mat.Diffuse.a;
		cb.matAmbient[0]  = m_mat.Ambient.r;  cb.matAmbient[1]  = m_mat.Ambient.g;  cb.matAmbient[2]  = m_mat.Ambient.b;  cb.matAmbient[3]  = m_mat.Ambient.a;
		cb.matSpecular[0] = m_mat.Specular.r; cb.matSpecular[1] = m_mat.Specular.g; cb.matSpecular[2] = m_mat.Specular.b; cb.matSpecular[3] = m_mat.Power;
		cb.matEmissive[0] = m_mat.Emissive.r; cb.matEmissive[1] = m_mat.Emissive.g; cb.matEmissive[2] = m_mat.Emissive.b; cb.matEmissive[3] = m_mat.Emissive.a;
	}

	uint32_t activeLights = 0;
	if (!isRhw && m_rs[D3DRS_LIGHTING]) {
		for (int i = 0; i < 32 && activeLights < 8u; ++i)
			if (m_lightOn[i]) ++activeLights;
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
	cb.flags[0] = f0;
	cb.flags[1] = f1;
	cb.flags[2] = tciPack;
	cb.flags[3] = ttfPack;
	m_curFfpTtfPack = ttfPack;
}

void D3D11Executor::EnsureFfpDrawCbSlice(bool isRhw)
{
	if (!m_dirtyFfpDraw && m_curFfpDrawSlice.Valid()) return;
	m_dirtyFfpDraw = false;

	FfpVsDrawCBData cb;
	BuildFfpVsDrawCB(cb, isRhw);
	m_curFfpDrawSlice = AllocCbSlice(&cb, sizeof(cb));
}

void D3D11Executor::EnsureFfpTexCbSlice()
{
	if (!m_dirtyFfpTex && m_curFfpTexSlice.Valid()) return;
	m_dirtyFfpTex = false;

	FfpVsTexCBData cb;
	for (int i = 0; i < 4; ++i) memcpy(cb.mTex[i], m_matTex[i], 64);
	m_curFfpTexSlice = AllocCbSliceDedup(&cb, sizeof(cb));
}

void D3D11Executor::EnsureFfpPsCbSlice(uint32_t boundMask, bool isRhw, uint32_t &outActiveStages, uint32_t &outProjMask)
{
	if (!m_dirtyFfpPs && m_curFfpPsSlice.Valid() && m_curFfpPsBoundMask == boundMask && m_curFfpPsIsRhw == isRhw) {
		outActiveStages = m_curFfpPsActiveStages;
		outProjMask = m_curFfpPsProjMask;
		return;
	}
	m_dirtyFfpPs = false;
	m_curFfpPsBoundMask = boundMask;
	m_curFfpPsIsRhw = isRhw;

	FfpPsCBData cb = {};
	UnpackD3DColor(m_rs[D3DRS_TEXTUREFACTOR], cb.texFactor);
	// Additive, screen, and premultiplied-alpha sprites (coronas, Hydra/police lights, rocket flares,
	// FX particles) must fog toward black (0,0,0), never toward fogColor — otherwise black billboard
	// corners become glowing cyan/mint squares!
	const DWORD fogSrcB = m_rs[D3DRS_SRCBLEND];
	const DWORD fogDstB = m_rs[D3DRS_DESTBLEND];
	const bool additiveFogBlack = (m_rs[D3DRS_ALPHABLENDENABLE] != 0) &&
		(fogDstB == D3DBLEND_ONE ||
		 fogDstB == D3DBLEND_INVSRCCOLOR ||
		 (fogSrcB == D3DBLEND_ONE && fogDstB == D3DBLEND_INVSRCALPHA));
	if (additiveFogBlack) {
		cb.fogColor[0] = cb.fogColor[1] = cb.fogColor[2] = cb.fogColor[3] = 0.0f;
	} else {
		UnpackD3DColor(m_rs[D3DRS_FOGCOLOR], cb.fogColor);
	}
	for (int s = 0; s < 4; ++s)
		UnpackD3DColor(m_tss[s][D3DTSS_CONSTANT], cb.stageConst[s]);

	uint32_t alphaFunc = m_rs[D3DRS_ALPHATESTENABLE] ? (m_rs[D3DRS_ALPHAFUNC] & 0xFu) : 0u;
	float alphaRefF = (float)(m_rs[D3DRS_ALPHAREF] & 0xFFu) * (1.0f / 255.0f);
	uint32_t alphaRefBits = 0;
	memcpy(&alphaRefBits, &alphaRefF, 4);

	uint32_t activeStages = 0;
	uint32_t projMask = 0;
	for (int s = 0; s < 4; ++s) {
		DWORD cOp = m_tss[s][D3DTSS_COLOROP];
		if (cOp <= D3DTOP_DISABLE) break;
		activeStages = (uint32_t)(s + 1);
		DWORD ttf = m_tss[s][D3DTSS_TEXTURETRANSFORMFLAGS];
		if (ttf & D3DTTFF_PROJECTED) {
			projMask |= (1u << s);
			if ((ttf & 7u) >= 4u) projMask |= (16u << s);
		}
		cb.stageOps[s][0] = cOp;
		cb.stageOps[s][1] = (m_tss[s][D3DTSS_COLORARG1] & 0xFFu) |
		                    ((m_tss[s][D3DTSS_COLORARG2] & 0xFFu) << 8) |
		                    ((m_tss[s][D3DTSS_COLORARG0] & 0xFFu) << 16) |
		                    ((m_tss[s][D3DTSS_RESULTARG] & 0xFFu) << 24);
		cb.stageOps[s][2] = m_tss[s][D3DTSS_ALPHAOP];
		cb.stageOps[s][3] = (m_tss[s][D3DTSS_ALPHAARG1] & 0xFFu) |
		                    ((m_tss[s][D3DTSS_ALPHAARG2] & 0xFFu) << 8) |
		                    ((m_tss[s][D3DTSS_ALPHAARG0] & 0xFFu) << 16);
	}

	uint32_t f = alphaFunc | (boundMask << 16);
	m_curFfpPsHasAutoNorm = false;
	if (!m_sawSnapshot) {
		// Exact GTA:SA + RwTexture->name + RenderWeaponCB 10-material PBR classification:
		//   0=world, 1=car_paint, 2=ped, 3=water, 4=car_glass, 5=asphalt, 6=metal_weapon,
		//   7=building_glass, 8=emissive_neon, 9=foliage
		const uint8_t baseTag = m_matTag & 3u;
		uint8_t effTag = baseTag;
		bool cleanCarFfp = false;
		D11Texture9 *t0 = m_texObj[0];
		const uint8_t texCls = (t0 && t0->IsTexClassified()) ? t0->TexMatClass() : 0u;
		if (m_vs != nullptr) {
			effTag = 2u;
		} else if ((m_matTag & 0x10u) != 0u) {
			// CVisibilityPlugins::RenderWeaponCB (held Deagle/M4/AK/Shotgun & pickups!)
			effTag = (texCls == 8u) ? 8u : 6u;
		} else if (baseTag == 3u) {
			effTag = 3u;
		} else if (baseTag == 1u && (m_matTag & 8u) == 0u) {
			const float specMax = (std::max)({ m_mat.Specular.r, m_mat.Specular.g, m_mat.Specular.b });
			const bool blendEn = (m_rs[D3DRS_ALPHABLENDENABLE] != 0);
			const bool additiveBlend = blendEn && (m_rs[D3DRS_DESTBLEND] == D3DBLEND_ONE);
			const bool zWrite = (m_rs[D3DRS_ZWRITEENABLE] != 0);
			const bool hasSpec = (m_rs[D3DRS_SPECULARENABLE] != 0) && (m_mat.Power >= 10.0f) && (specMax >= 0.12f);
			const DWORD stg1Op = m_tss[1][D3DTSS_COLOROP];
			const bool hasEnv1 = (stg1Op == D3DTOP_MULTIPLYADD) && ((boundMask & 2u) != 0u);
			const bool hasEnv2 = (stg1Op > D3DTOP_DISABLE) && (stg1Op != D3DTOP_MULTIPLYADD) && ((boundMask & 2u) != 0u);
			const bool isGlossyCar = hasEnv1 || hasEnv2 || hasSpec;
			const bool isCarGlass = blendEn && !additiveBlend && (texCls == 7u || (m_mat.Diffuse.a < 0.96f && (isGlossyCar || m_mat.Diffuse.a >= 0.15f)));
			if (isCarGlass) {
				effTag = 4u;
				if (g_cfg.trilogyEnabled && g_cfg.carPbr) cleanCarFfp = true;
			} else if (texCls == 8u) {
				effTag = 8u; // Vehicle headlight/taillight emissive lenses
			} else if (texCls == 10u) {
				effTag = 0u; // Rubber tires, seats, dashboards & matte trim stay genuinely matte!
			} else if (texCls == 6u) {
				effTag = 6u; // True chrome bumpers, rims & exhausts
				if (g_cfg.trilogyEnabled && g_cfg.carPbr) cleanCarFfp = true;
			} else if (!isGlossyCar) {
				effTag = 0u;
			} else if (g_cfg.trilogyEnabled && g_cfg.carPbr && (!blendEn || zWrite)) {
				cleanCarFfp = true;
			}
		} else if (baseTag == 1u && (m_matTag & 8u) != 0u) {
			effTag = 7u; // CBaseModelInfo MI_ATOMIC_CODEGLASS / ARTISTGLASS -> building glass
		} else if ((m_matTag & 4u) != 0u) {
			effTag = 9u; // CBaseModelInfo MI_ATOMIC_TREE / PALMTREE -> exact foliage
		} else if (texCls != 0u) {
			effTag = texCls; // RwTexture->name: 5=asphalt, 6=metal, 7=building_glass, 8=emissive_neon, 9=foliage
		}
		f |= (1u << 23) | ((uint32_t)(effTag & 0xFu) << 24);
		if (cleanCarFfp) f |= (1u << 13);

		// GPU Auto-Generated Normal + Roughness + Cavity Map (world/asphalt/metal/weapons, 0 texture packs!)
		if (g_cfg.trilogyEnabled && g_cfg.autoNormals && (boundMask & 1u) != 0u &&
		    (effTag == 0u || effTag == 5u || effTag == 6u) && t0 != nullptr && t0->AllowAutoNormal()) {
			if (t0->NormGenState() == 1u && t0->NormRoughSrv() != nullptr) {
				f |= (1u << 14);
				m_curFfpPsHasAutoNorm = true;
			} else if (t0->NormGenState() == 0u && m_pendingNormGen.size() < 4u &&
			           t0->Width() >= 32u && t0->Height() >= 32u && t0->Width() <= 2048u && t0->Height() <= 2048u &&
			           (t0->Usage() & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DYNAMIC)) == 0u) {
				bool seen = false;
				for (D11Texture9 *q : m_pendingNormGen) if (q == t0) { seen = true; break; }
				if (!seen) m_pendingNormGen.push_back(t0);
			}
		}
	}
	if (m_rs[D3DRS_SPECULARENABLE]) f |= (1u << 8);
	const bool suppressVanillaFog =
		isRhw ||
		(g_cfg.trilogyEnabled && !m_sawSnapshot && !m_execFrontEnd &&
		 m_execCsmCam && !m_execCsmCam->inInterior && (g_cfg.fogIntensity > 0.01f || g_cfg.fogDistOverride));
	if (m_rs[D3DRS_FOGENABLE] && !suppressVanillaFog) {
		f |= (1u << 9);
		const DWORD tblFog = m_rs[D3DRS_FOGTABLEMODE] & 3u;
		if (tblFog != D3DFOG_NONE)
			f |= (tblFog << 10);
	}
	if (ShouldUseA2c())
		f |= (1u << 12);

	cb.psFlags[0] = f;
	cb.psFlags[1] = alphaRefBits;
	cb.psFlags[2] = activeStages;
	cb.psFlags[3] = projMask;

	float fStart = DwordToFloat(m_rs[D3DRS_FOGSTART]);
	float fEnd   = DwordToFloat(m_rs[D3DRS_FOGEND]);
	if (g_cfg.fogDistOverride && !isRhw && !m_sawSnapshot && !m_execFrontEnd && (!m_execCsmCam || !m_execCsmCam->inInterior)) {
		const float fd = (g_cfg.fogDist < 0.0f) ? 0.0f : (g_cfg.fogDist > 3600.0f ? 3600.0f : g_cfg.fogDist);
		if (fd >= 3500.0f) {
			fStart = 1e6f; fEnd = 2e6f;
		} else {
			fStart = fd;
			const float targetEnd = fd + (fd * 2.2f + 120.0f);
			if (fEnd <= fd + 10.0f || fEnd > targetEnd) fEnd = targetEnd;
		}
	}
	cb.psFogParams[0] = fStart;
	cb.psFogParams[1] = fEnd;
	cb.psFogParams[2] = DwordToFloat(m_rs[D3DRS_FOGDENSITY]);
	cb.psFogParams[3] = (fEnd > fStart + 1e-4f) ? (1.0f / (fEnd - fStart)) : 1e4f;

	m_curFfpPsActiveStages = activeStages;
	m_curFfpPsProjMask = projMask;
	outActiveStages = activeStages;
	outProjMask = projMask;
	m_curFfpPsSlice = AllocCbSliceDedup(&cb, sizeof(cb));
}

void D3D11Executor::EnsureCachedInvVP()
{
	if (!m_dirtyInvVP) return;
	m_dirtyInvVP = false;
	m_hasCachedInvVP = InvertSeparatedVP(m_matView, m_matProj, m_cachedInvP, m_cachedInvV);
	if (m_hasCachedInvVP) {
		double invVpD[16];
		MatMul4x4_Double(m_cachedInvP, m_cachedInvV, invVpD);
		for (int k = 0; k < 16; ++k) m_cachedInvVP[k] = (float)invVpD[k];
	}
}

void D3D11Executor::EnsureCustomVsCbSlices()
{
	const uint32_t maxConsts = m_vs ? m_vs->Compiled().maxConstF : 256u;
	const uint32_t byteSize = maxConsts * 16u;
	if (m_dirtyCustomVsF || !m_curCustomVsFSlice.Valid() || m_curCustomVsFSlice.byteSize < byteSize) {
		m_dirtyCustomVsF = false;
		if (m_vs && m_vs->Compiled().usesRelativeConst && !m_vs->Compiled().inlineConsts.empty()) {
			float tmp[256][4];
			memcpy(tmp, m_vsConstF, 256u * 16u);
			for (const auto &ic : m_vs->Compiled().inlineConsts) {
				if (ic.regIndex < 256) memcpy(tmp[ic.regIndex], ic.val, 16);
			}
			m_curCustomVsFSlice = AllocCbSlice(tmp, 256u * 16u);
		} else {
			m_curCustomVsFSlice = AllocCbSlice(m_vsConstF, byteSize);
		}
	}
	if (m_dirtyCustomVsI || !m_curCustomVsISlice.Valid()) {
		m_dirtyCustomVsI = false;
		m_curCustomVsISlice = m_hasNonZeroVsI ? AllocCbSlice(m_vsConstI, 16u * 16u) : CbSlice{ 0u, 256u };
	}
	if (m_dirtyCustomVsB || !m_curCustomVsBSlice.Valid()) {
		m_dirtyCustomVsB = false;
		m_curCustomVsBSlice = m_hasNonZeroVsB ? AllocCbSlice(m_vsConstB, 16u * 4u) : CbSlice{ 0u, 256u };
	}
	if (m_dirtyVsMeta || !m_curVsMetaSlice.Valid()) {
		m_dirtyVsMeta = false;
		EnsureCachedInvVP();
		VsMetaCBData cb = {};
		cb.vsMeta[0] = (m_vdecl && m_vs) ? m_vdecl->ComputeUbyte4Mask(m_vs->Compiled().vsInputs) : 0u;
		cb.vsMeta[1] = (m_vdecl && m_vs) ? m_vdecl->ComputeShortMask(m_vs->Compiled().vsInputs) : 0u;
		DWORD fogMode = m_rs[D3DRS_FOGTABLEMODE] ? m_rs[D3DRS_FOGTABLEMODE] : m_rs[D3DRS_FOGVERTEXMODE];
		cb.vsMeta[2] = m_rs[D3DRS_FOGENABLE] ? (fogMode & 3u) : 0u;
		cb.vsMeta[3] = (!m_sawSnapshot && m_hasCachedInvVP) ? 1u : 0u;
		float fStart = DwordToFloat(m_rs[D3DRS_FOGSTART]);
		float fEnd   = DwordToFloat(m_rs[D3DRS_FOGEND]);
		if (g_cfg.fogDistOverride && !m_sawSnapshot && !m_execFrontEnd && (!m_execCsmCam || !m_execCsmCam->inInterior)) {
			const float fd = (g_cfg.fogDist < 0.0f) ? 0.0f : (g_cfg.fogDist > 3600.0f ? 3600.0f : g_cfg.fogDist);
			if (fd >= 3500.0f) {
				fStart = 1e6f; fEnd = 2e6f;
			} else {
				fStart = fd;
				const float targetEnd = fd + (fd * 2.2f + 120.0f);
				if (fEnd <= fd + 10.0f || fEnd > targetEnd) fEnd = targetEnd;
			}
		}
		cb.vsFogParams[0] = fStart;
		cb.vsFogParams[1] = fEnd;
		cb.vsFogParams[2] = DwordToFloat(m_rs[D3DRS_FOGDENSITY]);
		cb.vsFogParams[3] = (fabsf(fEnd - fStart) > 1e-5f) ? (1.0f / (fEnd - fStart)) : 0.0f;
		cb.vsHalfPixel[0] = (m_curVp.Width  > 0.5f) ? ( 1.0f / m_curVp.Width)  : 0.0f;
		cb.vsHalfPixel[1] = (m_curVp.Height > 0.5f) ? (-1.0f / m_curVp.Height) : 0.0f;
		if (ShouldApplyJitter()) {
			cb.vsHalfPixel[0] += m_execJitterNdcX;
			cb.vsHalfPixel[1] += m_execJitterNdcY;
		}
		if (m_hasCachedInvVP) {
			memcpy(cb.vsInvViewProj, m_cachedInvVP, sizeof(cb.vsInvViewProj));
		}
		m_curVsMetaSlice = AllocCbSliceDedup(&cb, sizeof(cb));
	}
}

void D3D11Executor::EnsureCustomPsCbSlices()
{
	const uint32_t maxConsts = m_ps ? m_ps->Compiled().maxConstF : 256u;
	const uint32_t byteSize = maxConsts * 16u;
	if (m_dirtyCustomPsF || !m_curCustomPsFSlice.Valid() || m_curCustomPsFSlice.byteSize < byteSize) {
		m_dirtyCustomPsF = false;
		if (m_ps && m_ps->Compiled().usesRelativeConst && !m_ps->Compiled().inlineConsts.empty()) {
			float tmp[256][4];
			memcpy(tmp, m_psConstF, sizeof(tmp));
			for (const auto &ic : m_ps->Compiled().inlineConsts) {
				if (ic.regIndex < 256) memcpy(tmp[ic.regIndex], ic.val, 16);
			}
			m_curCustomPsFSlice = AllocCbSlice(tmp, 256u * 16u);
		} else {
			m_curCustomPsFSlice = AllocCbSlice(m_psConstF, byteSize);
		}
	}
	if (m_dirtyCustomPsI || !m_curCustomPsISlice.Valid()) {
		m_dirtyCustomPsI = false;
		m_curCustomPsISlice = m_hasNonZeroPsI ? AllocCbSlice(m_psConstI, 16u * 16u) : CbSlice{ 0u, 256u };
	}
	if (m_dirtyCustomPsB || !m_curCustomPsBSlice.Valid()) {
		m_dirtyCustomPsB = false;
		m_curCustomPsBSlice = m_hasNonZeroPsB ? AllocCbSlice(m_psConstB, 16u * 4u) : CbSlice{ 0u, 256u };
	}
	if (m_dirtyPsMeta || !m_curPsMetaSlice.Valid()) {
		m_dirtyPsMeta = false;
		PsMetaCBData cb = {};
		const DWORD fogSrcB = m_rs[D3DRS_SRCBLEND];
		const DWORD fogDstB = m_rs[D3DRS_DESTBLEND];
		const bool additiveFogBlack = (m_rs[D3DRS_ALPHABLENDENABLE] != 0) &&
			(fogDstB == D3DBLEND_ONE ||
			 fogDstB == D3DBLEND_INVSRCCOLOR ||
			 (fogSrcB == D3DBLEND_ONE && fogDstB == D3DBLEND_INVSRCALPHA));
		if (additiveFogBlack) {
			cb.psFogColor[0] = cb.psFogColor[1] = cb.psFogColor[2] = cb.psFogColor[3] = 0.0f;
		} else {
			UnpackD3DColor(m_rs[D3DRS_FOGCOLOR], cb.psFogColor);
		}
		uint32_t af = m_rs[D3DRS_ALPHATESTENABLE] ? (m_rs[D3DRS_ALPHAFUNC] & 0xFu) : 0u;
		const bool suppressVanillaFog =
			g_cfg.trilogyEnabled && !m_sawSnapshot && !m_execFrontEnd &&
			m_execCsmCam && !m_execCsmCam->inInterior && (g_cfg.fogIntensity > 0.01f);
		if (m_rs[D3DRS_FOGENABLE] && !suppressVanillaFog && m_ps && m_ps->Compiled().majorVer < 3) af |= 256u;
		if (g_cfg.trilogyEnabled && !m_sawSnapshot && !m_execFrontEnd) {
			af |= 512u;
			const uint8_t baseTag = m_matTag & 3u;
			D11Texture9 *t0 = m_texObj[0];
			const uint8_t texCls = (t0 && t0->IsTexClassified()) ? t0->TexMatClass() : 0u;
			uint8_t effTag = baseTag;
			if (m_vs && m_vs->Compiled().usesRelativeConst) {
				effTag = 2u; // Skinned ped shader (e.g. PedSnow / custom skinned characters)
			} else if ((m_matTag & 0x10u) != 0u) {
				effTag = (texCls == 8u) ? 8u : 6u;
			} else if (baseTag == 3u) {
				effTag = 3u; // Water
			} else if (baseTag == 1u && (m_matTag & 8u) == 0u) {
				const bool blendEn = (m_rs[D3DRS_ALPHABLENDENABLE] != 0);
				const bool addB = blendEn && (m_rs[D3DRS_DESTBLEND] == D3DBLEND_ONE);
				if (blendEn && !addB && (texCls == 7u || m_mat.Diffuse.a < 0.96f)) effTag = 4u;
				else if (texCls == 8u) effTag = 8u;
				else if (texCls == 10u) effTag = 0u;
				else if (texCls == 6u) effTag = 6u;
				else effTag = 1u;
			} else if (baseTag == 1u && (m_matTag & 8u) != 0u) {
				effTag = 7u;
			} else if ((m_matTag & 4u) != 0u) {
				effTag = 9u;
			} else if (texCls != 0u) {
				effTag = texCls;
			}
			const uint32_t packed16 = (((uint32_t)(effTag & 0xFu)) << 12u) | (31u << 7u);
			cb.psMatMaskVal[0] = 0.5f;
			cb.psMatMaskVal[1] = 0.5f;
			cb.psMatMaskVal[2] = 0.5f;
			cb.psMatMaskVal[3] = (float)packed16 * (1.0f / 65535.0f);
		}
		float refA = (float)(m_rs[D3DRS_ALPHAREF] & 0xFFu) * (1.0f / 255.0f);
		uint32_t refBits = 0; memcpy(&refBits, &refA, 4);
		cb.psAlphaFog[0] = af;
		cb.psAlphaFog[1] = refBits;
		m_curPsMetaSlice = AllocCbSliceDedup(&cb, sizeof(cb));
	}
}

void D3D11Executor::CaptureDrawState(DrawStatePacket &pkt, bool isUpDraw)
{
	pkt.blend = ResolveBlendState();
	memcpy(pkt.blendFactor, m_curBlendFactor, 16);
	pkt.depth = ResolveDepthState();
	pkt.stencilRef = m_curStencilRef;
	pkt.rast = ResolveRastState();
	pkt.il = ResolveInputLayout(false);

	const bool isRhw = (!m_vs && m_vdecl && m_vdecl->IsRhw());
	pkt.customVS = (m_vs != nullptr);
	pkt.customPS = (m_ps != nullptr);
	pkt.usesInstancing = false;
	pkt.usesBatchSlot = false;

	if (m_vs) {
		pkt.vs = m_vs->Compiled().vs;
		EnsureCustomVsCbSlices();
		pkt.vsCb0 = m_curCustomVsFSlice;
		pkt.vsCb1 = m_curCustomVsISlice;
		pkt.vsCb2 = m_curCustomVsBSlice;
		pkt.vsMetaCb = m_curVsMetaSlice;
		pkt.usesFfpTexCb = false;
	} else {
		pkt.vs = isRhw ? m_ffp2dVS : m_ffp3dVS;
		EnsureFfpFrameCbSlice();
		EnsureFfpDrawCbSlice(isRhw);
		pkt.vsCb0 = m_curFfpFrameSlice;
		pkt.vsCb1 = m_curFfpDrawSlice;
		pkt.usesFfpTexCb = ((m_curFfpTtfPack & 0x07070707u) != 0u);
		if (pkt.usesFfpTexCb) {
			EnsureFfpTexCbSlice();
			pkt.vsCb2 = m_curFfpTexSlice;
		}
	}

	uint32_t smpMask = 0;
	if (m_ps) {
		pkt.ps = m_ps->Compiled().ps;
		EnsureCustomPsCbSlices();
		pkt.psCb0 = m_curCustomPsFSlice;
		pkt.psCb1 = m_curCustomPsISlice;
		pkt.psCb2 = m_curCustomPsBSlice;
		pkt.psMetaCb = m_curPsMetaSlice;
		smpMask = m_ps->Compiled().samplerMask & 0xFFFFu;
	} else {
		uint32_t boundMask = 0;
		for (UINT s = 0; s < 4; ++s) {
			if (m_texSrv[s] != nullptr) boundMask |= (1u << s);
		}
		uint32_t activeStages = 0, projMask = 0;
		EnsureFfpPsCbSlice(boundMask, isRhw, activeStages, projMask);
		pkt.ps = SelectFfpPixelShader(boundMask, activeStages, projMask, isRhw, smpMask);
		pkt.psCb0 = m_curFfpPsSlice;
	}

	pkt.smpMask = smpMask;
	pkt.srvMask = smpMask;
	for (UINT s = 0; s < 16; ++s) {
		if (!(smpMask & (1u << s))) continue;
		pkt.smp[s] = ResolveSampler(s);
		ResolveSrvHazard(s, pkt.srv[s], pkt.srvTex[s]);
	}
	if (m_ps == nullptr && m_curFfpPsHasAutoNorm && m_texObj[0] && m_texObj[0]->NormRoughSrv()) {
		ID3D11ShaderResourceView *nrSrv = m_texObj[0]->NormRoughSrv();
		nrSrv->AddRef();
		m_deferredComRel.push_back(nrSrv);
		pkt.srv[8] = nrSrv;
		pkt.srvTex[8] = nullptr;
		pkt.srvMask |= (1u << 8);
	}

	if (!isUpDraw) {
		const UINT maxStream = m_vdecl ? m_vdecl->MaxStreamCount() : 1u;
		pkt.streamCount = (uint8_t)maxStream;
		for (UINT i = 0; i < maxStream; ++i) {
			pkt.vbs[i]       = m_streams[i].vb;
			pkt.vbStrides[i] = m_streams[i].stride;
			pkt.vbOffsets[i] = m_streams[i].offset;
		}
	} else {
		pkt.streamCount = 0;
	}
}

// ============================================================================
// Opaque & Cutout 3D Front-to-Back Sorting + Automatic GPU Instancing
// ============================================================================

bool D3D11Executor::TryAppendOpaque3D(const PayDrawIndexed &p, ID3D11DeviceContext *ctx, ID3D11DeviceContext1 *ctx1,
                                      const uint8_t *arena, uint32_t &profDraws, uint32_t &profUpBuf, uint32_t &profUpTex)
{
	if (!g_cfg.dbgOpaqueBatch) return false;
	if (p.type != D3DPT_TRIANGLELIST && p.type != D3DPT_TRIANGLESTRIP) return false;
	if (m_vs != nullptr || m_ps != nullptr || !m_vdecl || m_vdecl->IsRhw()) return false;
	if (!m_curDsv || !m_ib) return false;
	if (m_hudRtv && m_curRtTex[0] == m_after3dColor) return false;

	// Must be strictly opaque or alpha-test cutout Z-writing geometry (order-independent under hardware Z-test)
	if (m_rs[D3DRS_ZENABLE] == D3DZB_FALSE || m_rs[D3DRS_ZWRITEENABLE] == 0) return false;
	if (m_rs[D3DRS_ZFUNC] != D3DCMP_LESSEQUAL && m_rs[D3DRS_ZFUNC] != D3DCMP_LESS) return false;
	if (m_rs[D3DRS_ALPHABLENDENABLE] != 0) return false;
	const bool isCutout = (m_rs[D3DRS_ALPHATESTENABLE] != 0 && m_rs[D3DRS_ALPHAFUNC] != D3DCMP_ALWAYS);
	if (m_rs[D3DRS_STENCILENABLE] != 0) return false;
	if (m_rs[D3DRS_FILLMODE] != D3DFILL_SOLID) return false;
	if ((m_rs[D3DRS_COLORWRITEENABLE] & 0x07u) != 0x07u) return false;
	if (m_rs[D3DRS_DEPTHBIAS] != 0 || m_rs[D3DRS_SLOPESCALEDEPTHBIAS] != 0) return false;

	// Fast cached single stream 0 check
	if (!m_vdecl->IsSingleStream0()) return false;

	// Ensure chunk capacity so FlushOpaqueRun will NEVER overflow CB or Instance staging mid-run
	const size_t estCbBytes = (m_opaqueRun.size() + 1u) * 256u + 8192u;
	if (m_opaqueRun.size() >= kOpaqueRunMaxDraws ||
	    m_cbStaging.size() + estCbBytes > m_cbRingCap ||
	    (m_instCap > 0 && m_instStaging.size() + m_opaqueRun.size() + 1u > m_instCap)) {
		FlushOpaqueRun(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);
		if (m_cbStaging.size() + 16384u > m_cbRingCap ||
		    (m_instCap > 0 && m_instStaging.size() + 128u > m_instCap)) {
			FlushChunk(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);
		}
	}

	OpaqueDrawItem item = {};
	item.blend = ResolveBlendState();
	memcpy(item.blendFactor, m_curBlendFactor, 16);
	item.depth = ResolveDepthState();
	item.stencilRef = m_curStencilRef;
	item.rast = ResolveRastState();
	item.il = ResolveInputLayout(false);

	EnsureFfpFrameCbSlice();
	item.frameCb = m_curFfpFrameSlice;

	BuildFfpVsDrawCB(item.drawCb, false);
	item.usesTexCb = ((m_curFfpTtfPack & 0x07070707u) != 0u);
	if (item.usesTexCb) {
		EnsureFfpTexCbSlice();
		item.texCb = m_curFfpTexSlice;
	}

	uint32_t boundMask = 0;
	for (UINT s = 0; s < 4; ++s)
		if (m_texSrv[s] != nullptr) boundMask |= (1u << s);
	uint32_t activeStages = 0, projMask = 0;
	EnsureFfpPsCbSlice(boundMask, false, activeStages, projMask);
	item.psCb = m_curFfpPsSlice;
	item.ps = SelectFfpPixelShader(boundMask, activeStages, projMask, false, item.smpMask);
	for (UINT s = 0; s < 4; ++s) {
		if (!(item.smpMask & (1u << s))) continue;
		item.smp[s] = ResolveSampler(s);
		ResolveSrvHazard(s, item.srv[s], item.srvTex[s]);
	}
	item.normRoughSrv = (m_curFfpPsHasAutoNorm && m_texObj[0]) ? m_texObj[0]->NormRoughSrv() : nullptr;
	if (item.normRoughSrv) {
		item.normRoughSrv->AddRef();
		m_deferredComRel.push_back(item.normRoughSrv);
	}

	item.vb0 = m_streams[0].vb;
	item.vbStride = m_streams[0].stride;
	item.vbOff = m_streams[0].offset;
	item.ib = m_ib;
	item.ibFmt = m_ibFmt;
	item.topo = MapTopology(p.type, item.indexCount, p.primCount);
	item.startIndex = p.startIndex;
	item.baseVertex = p.baseVertex;
	const float aRefF = (float)(m_rs[D3DRS_ALPHAREF] & 0xFFu) * (1.0f / 255.0f);
	memcpy(&item.alphaRefBits, &aRefF, 4);

	// Coarse 4-band Front-to-Back depth bucket for hardware Hi-Z Early-Z rejection
	// while keeping identical meshes within each band together for instancing.
	if (m_worldIsIdentity ||
	    (fabsf(m_matWorld[12]) < 1e-4f && fabsf(m_matWorld[13]) < 1e-4f && fabsf(m_matWorld[14]) < 1e-4f)) {
		item.depthBucket = 2;
	} else {
		const float vz = m_matWorld[12] * m_matView[2] + m_matWorld[13] * m_matView[6] +
		                 m_matWorld[14] * m_matView[10] + m_matView[14];
		if (vz < 35.0f)       item.depthBucket = 0;
		else if (vz < 110.0f) item.depthBucket = 1;
		else if (vz < 260.0f) item.depthBucket = 2;
		else                  item.depthBucket = 3;
	}
	// Draw all solid opaque geometry first (0..3) to populate hardware Hi-Z, then alpha-test cutouts (4..7)
	// so distant/occluded foliage & fences get rejected by Hi-Z while identical trees/fences still instance!
	if (isCutout) item.depthBucket = (uint8_t)(item.depthBucket + 4u);

	uint64_t pk = (uint64_t)(uintptr_t)item.ps;
	pk = HashMix(pk, (uint64_t)(uintptr_t)item.blend);
	pk = HashMix(pk, (uint64_t)(uintptr_t)item.depth);
	pk = HashMix(pk, (uint64_t)(uintptr_t)item.rast);
	pk = HashMix(pk, (uint64_t)(uintptr_t)item.il);
	pk = HashMix(pk, ((uint64_t)item.frameCb.byteOff << 32) | item.psCb.byteOff);
	pk = HashMix(pk, item.usesTexCb ? item.texCb.byteOff : 0xFFFFFFFFULL);
	item.psoKey = pk;

	uint64_t mk = (uint64_t)(uintptr_t)item.srv[0];
	mk = HashMix(mk, (uint64_t)(uintptr_t)item.vb0);
	mk = HashMix(mk, (uint64_t)(uintptr_t)item.ib);
	mk = HashMix(mk, ((uint64_t)item.startIndex << 32) | (uint32_t)item.baseVertex);
	mk = HashMix(mk, ((uint64_t)item.indexCount << 16) | ((uint64_t)item.topo << 4) | item.smpMask);
	mk = HashMix(mk, ((uint64_t)item.vbStride << 32) | item.vbOff);
	item.meshKey = mk;

	uint64_t matK = HashBytes(item.drawCb.matDiffuse, 64 + 16); // matDiffuse..Emissive + flags
	for (int s = 0; s < 4; ++s) {
		if (item.smpMask & (1u << s)) {
			matK = HashMix(matK, (uint64_t)(uintptr_t)item.smp[s]);
			if (s > 0) matK = HashMix(matK, (uint64_t)(uintptr_t)item.srv[s]);
		}
	}
	matK = HashMix(matK, (uint64_t)(uintptr_t)item.normRoughSrv);
	item.matKey = matK;

	if (m_profActive) {
		if (isCutout) ++m_profAlphaTestDraws;
		if (m_rs[D3DRS_LIGHTING]) {
			uint32_t nl = 0;
			for (int li = 0; li < 8; ++li) if (m_lightOn[li]) ++nl;
			if (nl > m_profFfpMaxLights) m_profFfpMaxLights = nl;
		}
	}

	m_opaqueRun.push_back(item);
	auto addBuf = [&](ID3D11Buffer *b) {
		if (!b) return;
		for (ID3D11Buffer *x : m_opaqueUsedBufs) if (x == b) return;
		m_opaqueUsedBufs.push_back(b);
	};
	addBuf(item.vb0);
	addBuf(item.ib);
	return true;
}

void D3D11Executor::FlushOpaqueRun(ID3D11DeviceContext *ctx, ID3D11DeviceContext1 *ctx1, const uint8_t *arena,
                                   uint32_t &profDraws, uint32_t &profUpBuf, uint32_t &profUpTex)
{
	(void)ctx; (void)ctx1; (void)arena; (void)profDraws; (void)profUpBuf; (void)profUpTex;
	if (m_opaqueRun.empty()) return;

	const size_t n = m_opaqueRun.size();
	m_opaqueOrder.resize(n);
	if (n == 1u || !g_cfg.dbgBucketSort) {
		for (size_t k = 0; k < n; ++k) m_opaqueOrder[k] = (uint32_t)k;
	} else {
		// Fast O(N) 8-bucket counting partition by depthBucket (0..3 solid, 4..7 cutout),
		// then stable_sort only each non-empty bucket on (psoKey, meshKey, matKey).
		const OpaqueDrawItem *items = m_opaqueRun.data();
		uint32_t counts[8] = {};
		for (size_t k = 0; k < n; ++k) ++counts[items[k].depthBucket & 7u];
		uint32_t starts[8] = {};
		uint32_t cursors[8] = {};
		uint32_t acc = 0;
		for (int b = 0; b < 8; ++b) {
			starts[b] = cursors[b] = acc;
			acc += counts[b];
		}
		for (size_t k = 0; k < n; ++k) {
			const uint8_t b = items[k].depthBucket & 7u;
			m_opaqueOrder[cursors[b]++] = (uint32_t)k;
		}
		auto cmpKeys = [items](uint32_t ia, uint32_t ib) {
			const auto &a = items[ia];
			const auto &b = items[ib];
			if (a.psoKey != b.psoKey)   return a.psoKey < b.psoKey;
			if (a.meshKey != b.meshKey) return a.meshKey < b.meshKey;
			return a.matKey < b.matKey;
		};
		for (int b = 0; b < 8; ++b) {
			if (counts[b] > 1u) {
				std::stable_sort(m_opaqueOrder.begin() + starts[b],
				                 m_opaqueOrder.begin() + starts[b] + counts[b], cmpKeys);
			}
		}
	}

	auto canInstance = [](const OpaqueDrawItem &a, const OpaqueDrawItem &b) -> bool {
		if (a.psoKey != b.psoKey || a.meshKey != b.meshKey || a.matKey != b.matKey) return false;
		if (a.ps != b.ps || a.blend != b.blend || a.depth != b.depth || a.rast != b.rast || a.il != b.il) return false;
		if (a.stencilRef != b.stencilRef || memcmp(a.blendFactor, b.blendFactor, 16) != 0) return false;
		if (a.vb0 != b.vb0 || a.vbStride != b.vbStride || a.vbOff != b.vbOff) return false;
		if (a.ib != b.ib || a.ibFmt != b.ibFmt || a.topo != b.topo) return false;
		if (a.startIndex != b.startIndex || a.baseVertex != b.baseVertex || a.indexCount != b.indexCount) return false;
		if (!(a.frameCb == b.frameCb) || !(a.psCb == b.psCb) || a.usesTexCb != b.usesTexCb) return false;
		if (a.usesTexCb && !(a.texCb == b.texCb)) return false;
		if (a.smpMask != b.smpMask) return false;
		for (int s = 0; s < 4; ++s) {
			if (a.smpMask & (1u << s)) {
				if (a.smp[s] != b.smp[s] || a.srv[s] != b.srv[s]) return false;
			}
		}
		if (memcmp(a.drawCb.matDiffuse, b.drawCb.matDiffuse, 64) != 0) return false;
		if (memcmp(a.drawCb.flags, b.drawCb.flags, 16) != 0) return false;
		return true;
	};

	size_t i = 0;
	while (i < n) {
		const OpaqueDrawItem &first = m_opaqueRun[m_opaqueOrder[i]];
		size_t j = i + 1u;
		if (g_cfg.dbgInstancing && m_instSrv && m_instCap > 0) {
			while (j < n && (j - i) < 2048u && canInstance(first, m_opaqueRun[m_opaqueOrder[j]]))
				++j;
		}
		const UINT count = (UINT)(j - i);
		const UINT pktIdx = (UINT)m_drawStates.size();
		m_drawStates.emplace_back();
		DrawStatePacket &pkt = m_drawStates.back();
		pkt.blend = first.blend;
		memcpy(pkt.blendFactor, first.blendFactor, 16);
		pkt.depth = first.depth;
		pkt.stencilRef = first.stencilRef;
		pkt.rast = first.rast;
		pkt.il = first.il;
		pkt.ps = first.ps;
		pkt.customVS = false;
		pkt.customPS = false;
		pkt.usesBatchSlot = false;
		pkt.vsCb0 = first.frameCb;
		pkt.usesFfpTexCb = first.usesTexCb;
		pkt.vsCb2 = first.texCb;
		pkt.psCb0 = first.psCb;
		pkt.smpMask = first.smpMask;
		pkt.srvMask = first.smpMask;
		for (int s = 0; s < 4; ++s) {
			if (first.smpMask & (1u << s)) {
				pkt.smp[s] = first.smp[s];
				pkt.srv[s] = first.srv[s];
				pkt.srvTex[s] = first.srvTex[s];
			}
		}
		if (first.normRoughSrv) {
			pkt.srv[8] = first.normRoughSrv;
			pkt.srvTex[8] = nullptr;
			pkt.srvMask |= (1u << 8);
		}
		pkt.streamCount = 1;
		pkt.vbs[0] = first.vb0;
		pkt.vbStrides[0] = first.vbStride;
		pkt.vbOffsets[0] = first.vbOff;
		pkt.ib = first.ib;
		pkt.ibFmt = first.ibFmt;
		pkt.ibOff = 0;
		pkt.topo = first.topo;

		ReplayOp op = {};
		if (count >= 2u && m_instSrv && m_instStaging.size() + count <= m_instCap) {
			const uint32_t baseInst = (uint32_t)m_instStaging.size();
			m_instStaging.resize((size_t)baseInst + count);
			for (UINT k = 0; k < count; ++k) {
				const FfpVsDrawCBData &dc = m_opaqueRun[m_opaqueOrder[i + k]].drawCb;
				FfpInstanceData &inst = m_instStaging[baseInst + k];
				memcpy(inst.mWorld, dc.mWorld, 64);
				memcpy(inst.mWV, dc.mWV, 64);
				memcpy(inst.mWorldInvT0, dc.mWorldInvT0, 16);
				memcpy(inst.mWorldInvT1, dc.mWorldInvT1, 16);
				memcpy(inst.mWorldInvT2, dc.mWorldInvT2, 16);
			}
			FfpVsDrawCBData patched = first.drawCb;
			memcpy(&patched.mWorldInvT0[3], &baseInst, 4);
			pkt.vsCb1 = AllocCbSlice(&patched, sizeof(patched));
			pkt.vs = m_ffp3dInstVS;
			pkt.usesInstancing = true;

			op.kind = ReplayKind::DrawInstanced;
			op.u.draw.drawStateIdx = pktIdx;
			op.u.draw.count = first.indexCount;
			op.u.draw.start = first.startIndex;
			op.u.draw.baseVertex = first.baseVertex;
			op.u.draw.instanceCount = count;
			if (m_profActive) {
				++m_profInstBatches;
				m_profInstInstances += count;
			}
		} else {
			pkt.vsCb1 = AllocCbSlice(&first.drawCb, sizeof(first.drawCb));
			pkt.vs = m_ffp3dVS;
			pkt.usesInstancing = false;

			op.kind = ReplayKind::DrawIndexed;
			op.u.draw.drawStateIdx = pktIdx;
			op.u.draw.count = first.indexCount;
			op.u.draw.start = first.startIndex;
			op.u.draw.baseVertex = first.baseVertex;
			op.u.draw.instanceCount = 1;
		}
		m_ops.push_back(op);
		// Record 3D world draw for Render-Thread 2-Cascade CSM & True 3D Planar Reflections (0% game CPU!)
		if (m_worldRecActive && !m_sawSnapshot && m_csmSlot >= 0 && m_csmSlot < 2 &&
		    m_curRtTex[0] == m_slotColorTex[m_csmSlot] && first.indexCount > 0 &&
		    (m_csmWorlds.size() / 16u) + count <= kCsmMaxWorlds &&
		    m_csmDraws.size() < kCsmDrawCbMax) {
			const UINT baseW = (UINT)(m_csmWorlds.size() / 16u);
			m_csmWorlds.resize((size_t)(baseW + count) * 16u);
			for (UINT k = 0; k < count; ++k) {
				memcpy(m_csmWorlds.data() + (size_t)(baseW + k) * 16u,
				       m_opaqueRun[m_opaqueOrder[i + k]].drawCb.mWorld, 64);
			}
			CsmDrawItem cd = {};
			cd.il           = first.il;
			cd.vb0          = first.vb0;
			cd.vbStride     = first.vbStride;
			cd.vbOff        = first.vbOff;
			cd.ib           = first.ib;
			cd.ibFmt        = first.ibFmt;
			cd.topo         = first.topo;
			cd.indexCount   = first.indexCount;
			cd.startIndex   = first.startIndex;
			cd.baseVertex   = first.baseVertex;
			cd.baseWorld    = baseW;
			cd.instCount    = count;
			cd.isCutout     = (first.depthBucket >= 4u) && (first.srv[0] != nullptr);
			cd.srv0         = first.srv[0];
			cd.smp0         = first.smp[0];
			cd.alphaRefBits = first.alphaRefBits;
			const uint32_t f0 = first.drawCb.flags[0];
			const uint32_t f1 = first.drawCb.flags[1];
			const bool colorVert = (f0 & (1u << 8)) != 0u;
			const uint32_t diffSrc = (f1 >> 0u) & 3u;
			const uint32_t ambSrc  = (f1 >> 2u) & 3u;
			const uint32_t emisSrc = (f1 >> 6u) & 3u;
			uint32_t pf = 0u;
			if (cd.srv0 != nullptr)          pf |= (1u << 0);
			if (cd.isCutout)                 pf |= (1u << 1);
			if (f0 & (1u << 1))              pf |= (1u << 2); // kAttrDiffuse
			if (f0 & (1u << 7))              pf |= (1u << 3); // kStateLighting
			if (f0 & (1u << 0))              pf |= (1u << 4); // kAttrNormal
			if (colorVert && diffSrc == 1u)  pf |= (1u << 5); // kPlanarDiffVert
			if (colorVert && emisSrc == 1u)  pf |= (1u << 6); // kPlanarEmisVert (GTA:SA prelit buildings/roads)
			if (!colorVert || emisSrc == 0u) pf |= (1u << 7); // kPlanarEmisMat (NEVER leak stale matEmissive!)
			if (colorVert && ambSrc == 1u)   pf |= (1u << 8); // kPlanarAmbVert
			cd.planarFlags = pf;
			memcpy(cd.matDiff, first.drawCb.matDiffuse, 16);
			memcpy(cd.matEmis, first.drawCb.matEmissive, 16);
			float gAmb[4] = {};
			UnpackD3DColor(m_rs[D3DRS_AMBIENT], gAmb);
			for (int c = 0; c < 3; ++c) cd.matAmb[c] = first.drawCb.matAmbient[c] * gAmb[c];
			cd.matAmb[3] = 1.0f;
			m_csmDraws.push_back(cd);
		}
		i = j;
	}

	m_opaqueRun.clear();
	m_opaqueUsedBufs.clear();
}

// ============================================================================
// Multi-Texture 2D RHW Batching (up to 8 Distinct Textures per Draw Call!)
// ============================================================================

bool D3D11Executor::TryAppend2dBatch(D3DPRIMITIVETYPE type, UINT primCount, UINT vertCount, UINT stride,
                                     const uint8_t *vertData, const void *idxData, UINT idxCount, bool idx32,
                                     ID3D11DeviceContext *ctx, ID3D11DeviceContext1 *ctx1, const uint8_t *arena,
                                     uint32_t &profDraws, uint32_t &profUpBuf, uint32_t &profUpTex)
{
	if (!g_cfg.dbg2dBatch || !m_batchSlotVB || m_batchSlotCap == 0) return false;
	if (m_vs != nullptr || m_ps != nullptr || !m_vdecl || !m_vdecl->IsRhw()) return false;
	if (type != D3DPT_TRIANGLELIST && type != D3DPT_TRIANGLESTRIP && type != D3DPT_TRIANGLEFAN) return false;
	if (primCount == 0 || vertCount == 0 || stride == 0 || vertCount > 32768u || primCount > 32768u) return false;
	if (m_rs[D3DRS_FOGENABLE] != 0 || m_rs[D3DRS_SPECULARENABLE] != 0) return false;

	// Reject any decl that uses BLENDINDICES0 or multiple streams
	for (const auto &e : m_vdecl->Elements()) {
		if (e.Stream != 0) return false;
		if (e.Usage == D3DDECLUSAGE_BLENDINDICES && e.UsageIndex == 0) return false;
	}

	// Stage 0 must use standard texcoord 0 without texture transform or projection
	if ((m_tss[0][D3DTSS_TEXCOORDINDEX] & 0x00070007u) != 0u) return false;
	if ((m_tss[0][D3DTSS_TEXTURETRANSFORMFLAGS] & (7u | D3DTTFF_PROJECTED)) != 0u) return false;
	// Must have at most 1 active texture stage
	if (m_tss[0][D3DTSS_COLOROP] > D3DTOP_DISABLE && m_tss[1][D3DTSS_COLOROP] > D3DTOP_DISABLE) return false;

	ID3D11ShaderResourceView *resolvedSrv = nullptr;
	ID3D11Texture2D *resolvedTex = nullptr;
	ResolveSrvHazard(0, resolvedSrv, resolvedTex);
	const bool hasTex0 = (m_texSrv[0] != nullptr);

	const DWORD cOp    = m_tss[0][D3DTSS_COLOROP];
	const DWORD cA1    = m_tss[0][D3DTSS_COLORARG1] & 0xFFu;
	const DWORD cA2    = m_tss[0][D3DTSS_COLORARG2] & 0xFFu;
	const DWORD resArg = m_tss[0][D3DTSS_RESULTARG] & 0xFFu;
	const DWORD aOp    = m_tss[0][D3DTSS_ALPHAOP];
	const DWORD aA1    = m_tss[0][D3DTSS_ALPHAARG1] & 0xFFu;
	const DWORD aA2    = m_tss[0][D3DTSS_ALPHAARG2] & 0xFFu;

	bool isUntextured = false;
	uint32_t effAOp = 4u;
	if (IsUntexturedDiffuseOnlyStage0(cOp, cA1, cA2, resArg, aOp, aA1, aA2, hasTex0)) {
		isUntextured = true;
		resolvedSrv = m_whiteSrv;
		resolvedTex = nullptr;
		effAOp = 4u; // works with both untextured and MODULATE textured draws (white.a == 1.0)
	} else if (hasTex0 && resArg != D3DTA_TEMP && cOp == D3DTOP_MODULATE &&
	           IsModulateTexDiffuse(cA1, cA2) && IsFastAlphaOp(aOp, aA1, aA2, effAOp)) {
		isUntextured = false;
	} else {
		return false;
	}

	// Validate source index bounds for DrawIndexedUP
	const UINT needSrcIdx = (type == D3DPT_TRIANGLELIST) ? (primCount * 3u) : (primCount + 2u);
	if (idxData) {
		if (idxCount < needSrcIdx) return false;
	} else {
		if (vertCount < needSrcIdx) return false;
	}

	ID3D11BlendState *bs = ResolveBlendState();
	ID3D11DepthStencilState *ds = ResolveDepthState();
	ID3D11RasterizerState *rs = ResolveRastState();
	ID3D11SamplerState *smp0 = ResolveSampler(0);
	const uint32_t alphaFunc = m_rs[D3DRS_ALPHATESTENABLE] ? (m_rs[D3DRS_ALPHAFUNC] & 0xFu) : 0u;
	const uint32_t normAlphaFunc = (alphaFunc == D3DCMP_ALWAYS) ? 0u : alphaFunc;
	float alphaRefF = (float)(m_rs[D3DRS_ALPHAREF] & 0xFFu) * (1.0f / 255.0f);
	uint32_t alphaRefBits = 0; memcpy(&alphaRefBits, &alphaRefF, 4);

	const UINT addVertBytes = vertCount * stride;
	const UINT addTriIdxCount = primCount * 3u;

	// Ensure staging buffers have room; if not, flush 2D batch & chunk cleanly
	const bool overflowStaging =
		(m_vbCursor + m_2dBatch.verts.size() + addVertBytes + 64u > m_ringVbCap) ||
		(m_ibCursor + (m_2dBatch.indices.size() + addTriIdxCount) * 4u + 64u > m_ringIbCap) ||
		(m_batchSlotStaging.size() + m_2dBatch.vertCount + vertCount > m_batchSlotCap) ||
		(m_cbStaging.size() + 4096u > m_cbRingCap);

	if (overflowStaging) {
		Flush2dBatch(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);
		if (m_vbCursor + addVertBytes + 64u > m_ringVbCap ||
		    m_ibCursor + addTriIdxCount * 4u + 64u > m_ringIbCap ||
		    m_batchSlotStaging.size() + vertCount > m_batchSlotCap ||
		    m_cbStaging.size() + 4096u > m_cbRingCap) {
			FlushChunk(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);
			if (addVertBytes + 64u > m_ringVbCap && !GrowRingVB(addVertBytes + 64u)) return false;
			if (addTriIdxCount * 4u + 64u > m_ringIbCap && !GrowRingIB(addTriIdxCount * 4u + 64u)) return false;
			if (vertCount > m_batchSlotCap) return false;
		}
	}

	EnsureFfpFrameCbSlice();
	EnsureFfpDrawCbSlice(true);

	// Check compatibility with currently open 2D batch
	uint32_t texSlot = 0xFFFFFFFFu;
	if (m_2dBatch.active) {
		const bool aOpCompat =
			(m_2dBatch.effectiveAOp == effAOp) ||
			(isUntextured && (m_2dBatch.effectiveAOp == 4u || m_2dBatch.effectiveAOp == 0u));
		const bool stateCompat =
			m_2dBatch.blend == bs &&
			memcmp(m_2dBatch.blendFactor, m_curBlendFactor, 16) == 0 &&
			m_2dBatch.depth == ds &&
			m_2dBatch.stencilRef == m_curStencilRef &&
			m_2dBatch.rast == rs &&
			m_2dBatch.vdecl == m_vdecl &&
			m_2dBatch.stride == stride &&
			(isUntextured || m_2dBatch.smp0 == smp0) &&
			m_2dBatch.alphaFunc == normAlphaFunc &&
			(normAlphaFunc == 0u || m_2dBatch.alphaRefBits == alphaRefBits) &&
			aOpCompat &&
			m_2dBatch.frameCb == m_curFfpFrameSlice &&
			m_2dBatch.drawCb == m_curFfpDrawSlice &&
			(m_2dBatch.vertCount + vertCount <= 65535u);

		if (stateCompat) {
			for (uint32_t s = 0; s < m_2dBatch.srvCount; ++s) {
				if (m_2dBatch.srvs[s] == resolvedSrv) { texSlot = s; break; }
			}
			if (texSlot == 0xFFFFFFFFu && m_2dBatch.srvCount < 8u) {
				texSlot = m_2dBatch.srvCount++;
				m_2dBatch.srvs[texSlot] = resolvedSrv;
				m_2dBatch.srvTex[texSlot] = resolvedTex;
			}
		}

		if (texSlot == 0xFFFFFFFFu) {
			Flush2dBatch(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);
		}
	}

	if (!m_2dBatch.active) {
		m_2dBatch.active = true;
		m_2dBatch.subDraws = 0;
		m_2dBatch.blend = bs;
		memcpy(m_2dBatch.blendFactor, m_curBlendFactor, 16);
		m_2dBatch.depth = ds;
		m_2dBatch.stencilRef = m_curStencilRef;
		m_2dBatch.rast = rs;
		m_2dBatch.vdecl = m_vdecl;
		m_2dBatch.stride = stride;
		m_2dBatch.smp0 = smp0;
		m_2dBatch.alphaFunc = normAlphaFunc;
		m_2dBatch.alphaRefBits = alphaRefBits;
		m_2dBatch.effectiveAOp = effAOp;
		m_2dBatch.frameCb = m_curFfpFrameSlice;
		m_2dBatch.drawCb = m_curFfpDrawSlice;
		m_2dBatch.srvCount = 1;
		m_2dBatch.srvs[0] = resolvedSrv;
		m_2dBatch.srvTex[0] = resolvedTex;
		m_2dBatch.verts.clear();
		m_2dBatch.slots.clear();
		m_2dBatch.indices.clear();
		m_2dBatch.vertCount = 0;
		texSlot = 0;
	}

	const uint32_t baseVert = m_2dBatch.vertCount;
	const size_t oldVBytes = m_2dBatch.verts.size();
	m_2dBatch.verts.resize(oldVBytes + addVertBytes);
	memcpy(m_2dBatch.verts.data() + oldVBytes, vertData, addVertBytes);

	const size_t oldSlots = m_2dBatch.slots.size();
	m_2dBatch.slots.resize(oldSlots + vertCount);
	uint32_t *slotDst = m_2dBatch.slots.data() + oldSlots;
	for (UINT k = 0; k < vertCount; ++k) slotDst[k] = texSlot;

	const size_t oldIdx = m_2dBatch.indices.size();
	m_2dBatch.indices.resize(oldIdx + addTriIdxCount);
	uint32_t *idxDst = m_2dBatch.indices.data() + oldIdx;

	auto readSrcIdx = [&](UINT k) -> uint32_t {
		if (!idxData) return k;
		return idx32 ? reinterpret_cast<const uint32_t *>(idxData)[k]
		             : (uint32_t)reinterpret_cast<const uint16_t *>(idxData)[k];
	};

	if (type == D3DPT_TRIANGLELIST) {
		for (UINT k = 0; k < addTriIdxCount; ++k)
			idxDst[k] = baseVert + readSrcIdx(k);
	} else if (type == D3DPT_TRIANGLESTRIP) {
		for (UINT t = 0; t < primCount; ++t) {
			uint32_t i0 = baseVert + readSrcIdx(t);
			uint32_t i1 = baseVert + readSrcIdx(t + 1u);
			uint32_t i2 = baseVert + readSrcIdx(t + 2u);
			if ((t & 1u) == 0u) {
				idxDst[t * 3 + 0] = i0; idxDst[t * 3 + 1] = i1; idxDst[t * 3 + 2] = i2;
			} else {
				idxDst[t * 3 + 0] = i0; idxDst[t * 3 + 1] = i2; idxDst[t * 3 + 2] = i1;
			}
		}
	} else { // D3DPT_TRIANGLEFAN
		const uint32_t i0 = baseVert + readSrcIdx(0);
		for (UINT t = 0; t < primCount; ++t) {
			idxDst[t * 3 + 0] = i0;
			idxDst[t * 3 + 1] = baseVert + readSrcIdx(t + 1u);
			idxDst[t * 3 + 2] = baseVert + readSrcIdx(t + 2u);
		}
	}

	m_2dBatch.vertCount += vertCount;
	++m_2dBatch.subDraws;
	return true;
}

void D3D11Executor::Flush2dBatch(ID3D11DeviceContext *ctx, ID3D11DeviceContext1 *ctx1, const uint8_t *arena,
                                 uint32_t &profDraws, uint32_t &profUpBuf, uint32_t &profUpTex)
{
	(void)ctx; (void)ctx1; (void)arena; (void)profDraws; (void)profUpBuf; (void)profUpTex;
	if (!m_2dBatch.active) return;
	m_2dBatch.active = false;
	if (m_2dBatch.indices.empty() || m_2dBatch.verts.empty()) return;

	const UINT vbOff = AllocStagingVB(m_2dBatch.verts.data(), (UINT)m_2dBatch.verts.size());
	const UINT ibOff = AllocStagingIB(m_2dBatch.indices.data(), (UINT)(m_2dBatch.indices.size() * sizeof(uint32_t)));
	if (vbOff == ~0u || ibOff == ~0u) return;

	FfpPsCBData psCb = {};
	psCb.psFlags[0] = m_2dBatch.alphaFunc | (1u << 16);
	psCb.psFlags[1] = m_2dBatch.alphaRefBits;
	psCb.psFlags[2] = 1u;
	psCb.stageOps[0][0] = D3DTOP_MODULATE;
	psCb.stageOps[0][2] = m_2dBatch.effectiveAOp;
	const CbSlice psSlice = AllocCbSliceDedup(&psCb, sizeof(psCb));

	// Temporarily ensure m_vdecl matches m_2dBatch.vdecl for InputLayout lookup
	D11VertexDecl9 *savedDecl = m_vdecl;
	const bool savedDirtyIl = m_dirtyLayout;
	const bool savedDirtyBatchIl = m_dirtyBatchLayout;
	ID3D11InputLayout *savedIl = m_curIl;
	ID3D11InputLayout *savedBatchIl = m_curBatchIl;
	if (m_vdecl != m_2dBatch.vdecl) {
		m_vdecl = m_2dBatch.vdecl;
		m_dirtyLayout = true;
		m_dirtyBatchLayout = true;
	}

	DrawStatePacket pkt = {};
	pkt.blend = m_2dBatch.blend;
	memcpy(pkt.blendFactor, m_2dBatch.blendFactor, 16);
	pkt.depth = m_2dBatch.depth;
	pkt.stencilRef = m_2dBatch.stencilRef;
	pkt.rast = m_2dBatch.rast;
	pkt.customVS = false;
	pkt.customPS = false;
	pkt.usesInstancing = false;
	pkt.usesFfpTexCb = false;
	pkt.vsCb0 = m_2dBatch.frameCb;
	pkt.vsCb1 = m_2dBatch.drawCb;
	pkt.psCb0 = psSlice;
	pkt.smpMask = 1u;
	pkt.smp[0] = m_2dBatch.smp0;
	pkt.streamCount = 1;
	pkt.vbs[0] = m_ringVB;
	pkt.vbStrides[0] = m_2dBatch.stride;
	pkt.vbOffsets[0] = vbOff;
	pkt.ib = m_ringIB;
	pkt.ibFmt = DXGI_FORMAT_R32_UINT;
	pkt.ibOff = ibOff;
	pkt.topo = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;

	if (m_2dBatch.srvCount <= 1u) {
		// Single-texture (or untextured) batch: use ultra-fast 1-tex / notex shader with zero slot-14 overhead!
		pkt.il = ResolveInputLayout(false);
		pkt.vs = m_ffp2dVS;
		pkt.usesBatchSlot = false;
		if (m_2dBatch.srvs[0] == m_whiteSrv) {
			pkt.ps = m_ffpNoTexPS;
			pkt.smpMask = 0u;
			pkt.srvMask = 0u;
		} else {
			pkt.ps = (m_2dBatch.alphaFunc == 0u) ? m_ffp1TexFastPS : m_ffp1TexFogAtPS;
			pkt.srvMask = 1u;
			pkt.srv[0] = m_2dBatch.srvs[0];
			pkt.srvTex[0] = m_2dBatch.srvTex[0];
		}
	} else {
		// Multi-texture batch (2..8 textures in ONE draw call!)
		pkt.il = ResolveInputLayout(true);
		pkt.vs = m_ffp2dBatchVS;
		pkt.ps = m_ffp2dBatchPS;
		pkt.usesBatchSlot = true;
		pkt.batchSlotByteOff = AllocStagingBatchSlots(m_2dBatch.slots.data(), m_2dBatch.vertCount);
		pkt.srvMask = (1u << m_2dBatch.srvCount) - 1u;
		for (uint32_t s = 0; s < m_2dBatch.srvCount; ++s) {
			pkt.srv[s] = m_2dBatch.srvs[s];
			pkt.srvTex[s] = m_2dBatch.srvTex[s];
		}
	}

	if (m_vdecl != savedDecl) {
		m_vdecl = savedDecl;
		m_dirtyLayout = savedDirtyIl;
		m_dirtyBatchLayout = savedDirtyBatchIl;
		m_curIl = savedIl;
		m_curBatchIl = savedBatchIl;
	}

	ReplayOp op = {};
	op.kind = ReplayKind::DrawIndexed;
	op.u.draw.drawStateIdx = (UINT)m_drawStates.size();
	op.u.draw.count = (UINT)m_2dBatch.indices.size();
	op.u.draw.start = 0;
	op.u.draw.baseVertex = 0;
	op.u.draw.instanceCount = 1;
	m_drawStates.push_back(pkt);
	m_ops.push_back(op);
}

void D3D11Executor::FlushAllPending(ID3D11DeviceContext *ctx, ID3D11DeviceContext1 *ctx1, const uint8_t *arena,
                                    uint32_t &profDraws, uint32_t &profUpBuf, uint32_t &profUpTex)
{
	if (!m_opaqueRun.empty()) FlushOpaqueRun(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);
	if (m_2dBatch.active)     Flush2dBatch(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);
}

// ============================================================================
// Phase 2: Bulk GPU Upload + Zero-Map D3D11 Replay
// ============================================================================

void D3D11Executor::BindVsCbSlice(ID3D11DeviceContext *ctx, ID3D11DeviceContext1 *ctx1, UINT slot,
                                  const CbSlice &sl, ID3D11Buffer *fallbackBuf)
{
	if (!sl.Valid()) return;
	if (m_hasCbOffsetting && ctx1 && m_cbRing) {
		const UINT firstC = sl.byteOff >> 4;
		const UINT numC   = sl.byteSize >> 4;
		auto &b = m_boundVsCb[slot];
		if (b.buf != m_cbRing || b.firstConst != firstC || b.numConsts != numC) {
			ctx1->VSSetConstantBuffers1(slot, 1, &m_cbRing, &firstC, &numC);
			b.buf = m_cbRing; b.firstConst = firstC; b.numConsts = numC;
		}
	} else if (fallbackBuf) {
		auto &b = m_boundVsCb[slot];
		if (b.buf != fallbackBuf || b.firstConst != sl.byteOff || b.numConsts != sl.byteSize) {
			D3D11_MAPPED_SUBRESOURCE ms = {};
			if (SUCCEEDED(ctx->Map(fallbackBuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
				++m_profCbMaps;
				D3D11_BUFFER_DESC bd = {};
				fallbackBuf->GetDesc(&bd);
				const UINT copyBytes = (sl.byteSize < bd.ByteWidth) ? sl.byteSize : bd.ByteWidth;
				memcpy(ms.pData, m_cbStaging.data() + sl.byteOff, copyBytes);
				ctx->Unmap(fallbackBuf, 0);
			}
			if (b.buf != fallbackBuf) ctx->VSSetConstantBuffers(slot, 1, &fallbackBuf);
			b.buf = fallbackBuf; b.firstConst = sl.byteOff; b.numConsts = sl.byteSize;
		}
	}
}

void D3D11Executor::BindPsCbSlice(ID3D11DeviceContext *ctx, ID3D11DeviceContext1 *ctx1, UINT slot,
                                  const CbSlice &sl, ID3D11Buffer *fallbackBuf)
{
	if (!sl.Valid()) return;
	if (m_hasCbOffsetting && ctx1 && m_cbRing) {
		const UINT firstC = sl.byteOff >> 4;
		const UINT numC   = sl.byteSize >> 4;
		auto &b = m_boundPsCb[slot];
		if (b.buf != m_cbRing || b.firstConst != firstC || b.numConsts != numC) {
			ctx1->PSSetConstantBuffers1(slot, 1, &m_cbRing, &firstC, &numC);
			b.buf = m_cbRing; b.firstConst = firstC; b.numConsts = numC;
		}
	} else if (fallbackBuf) {
		auto &b = m_boundPsCb[slot];
		if (b.buf != fallbackBuf || b.firstConst != sl.byteOff || b.numConsts != sl.byteSize) {
			D3D11_MAPPED_SUBRESOURCE ms = {};
			if (SUCCEEDED(ctx->Map(fallbackBuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
				++m_profCbMaps;
				D3D11_BUFFER_DESC bd = {};
				fallbackBuf->GetDesc(&bd);
				const UINT copyBytes = (sl.byteSize < bd.ByteWidth) ? sl.byteSize : bd.ByteWidth;
				memcpy(ms.pData, m_cbStaging.data() + sl.byteOff, copyBytes);
				ctx->Unmap(fallbackBuf, 0);
			}
			if (b.buf != fallbackBuf) ctx->PSSetConstantBuffers(slot, 1, &fallbackBuf);
			b.buf = fallbackBuf; b.firstConst = sl.byteOff; b.numConsts = sl.byteSize;
		}
	}
}

void D3D11Executor::ApplyDrawStatePacket(ID3D11DeviceContext *ctx, ID3D11DeviceContext1 *ctx1, const DrawStatePacket &pkt)
{
	if (pkt.blend && (pkt.blend != m_boundBlend || memcmp(pkt.blendFactor, m_boundBlendFactor, 16) != 0)) {
		ctx->OMSetBlendState(pkt.blend, pkt.blendFactor, 0xFFFFFFFFu);
		m_boundBlend = pkt.blend;
		memcpy(m_boundBlendFactor, pkt.blendFactor, 16);
	}
	if (pkt.depth && (pkt.depth != m_boundDepth || pkt.stencilRef != m_boundStencilRef)) {
		ctx->OMSetDepthStencilState(pkt.depth, pkt.stencilRef);
		m_boundDepth = pkt.depth;
		m_boundStencilRef = pkt.stencilRef;
	}
	if (pkt.rast && pkt.rast != m_boundRast) {
		ctx->RSSetState(pkt.rast);
		m_boundRast = pkt.rast;
	}
	if (pkt.il && pkt.il != m_boundIL) {
		ctx->IASetInputLayout(pkt.il);
		m_boundIL = pkt.il;
	}
	if (!m_dummyBound) {
		UINT stride = 16, off = 0;
		ctx->IASetVertexBuffers(15, 1, &m_dummyVB, &stride, &off);
		m_dummyBound = true;
	}

	if (pkt.vs != m_boundVS) {
		ctx->VSSetShader(pkt.vs, nullptr, 0);
		m_boundVS = pkt.vs;
	}
	if (pkt.customVS) {
		BindVsCbSlice(ctx, ctx1, 0, pkt.vsCb0, m_customVsCB);
		BindVsCbSlice(ctx, ctx1, 1, pkt.vsCb1, m_customICb);
		BindVsCbSlice(ctx, ctx1, 2, pkt.vsCb2, m_customBCb);
		BindVsCbSlice(ctx, ctx1, 12, pkt.vsMetaCb, m_vsMetaCB);
	} else {
		BindVsCbSlice(ctx, ctx1, 0, pkt.vsCb0, m_ffpVsFrameCB);
		BindVsCbSlice(ctx, ctx1, 1, pkt.vsCb1, m_ffpVsDrawCB);
		if (pkt.usesFfpTexCb)
			BindVsCbSlice(ctx, ctx1, 2, pkt.vsCb2, m_ffpVsTexCB);
	}

	if (pkt.usesInstancing) {
		if (m_boundVsSrv0 != m_instSrv) {
			ctx->VSSetShaderResources(0, 1, &m_instSrv);
			m_boundVsSrv0 = m_instSrv;
		}
	}

	if (pkt.ps != m_boundPS) {
		ctx->PSSetShader(pkt.ps, nullptr, 0);
		m_boundPS = pkt.ps;
	}
	if (pkt.customPS) {
		BindPsCbSlice(ctx, ctx1, 0, pkt.psCb0, m_customPsCB);
		BindPsCbSlice(ctx, ctx1, 1, pkt.psCb1, m_customPsICb);
		BindPsCbSlice(ctx, ctx1, 2, pkt.psCb2, m_customPsBCb);
		BindPsCbSlice(ctx, ctx1, 13, pkt.psMetaCb, m_psMetaCB);
	} else {
		BindPsCbSlice(ctx, ctx1, 0, pkt.psCb0, m_ffpPsCB);
	}

	uint32_t sm = pkt.smpMask;
	while (sm) {
		unsigned long s = 0; _BitScanForward(&s, sm); sm &= sm - 1u;
		if (pkt.smp[s] && pkt.smp[s] != m_boundSmp[s]) {
			ctx->PSSetSamplers(s, 1, &pkt.smp[s]);
			m_boundSmp[s] = pkt.smp[s];
		}
	}
	uint32_t rm = pkt.srvMask;
	while (rm) {
		unsigned long s = 0; _BitScanForward(&s, rm); rm &= rm - 1u;
		if (pkt.srv[s] != m_boundSrv[s]) {
			ctx->PSSetShaderResources(s, 1, &pkt.srv[s]);
			m_boundSrv[s] = pkt.srv[s];
			m_boundSrvTex[s] = pkt.srvTex[s];
		}
	}
	if ((pkt.srvMask & (1u << 8)) == 0u && m_boundSrv[8] != nullptr) {
		ID3D11ShaderResourceView *nullSrv = nullptr;
		ctx->PSSetShaderResources(8, 1, &nullSrv);
		m_boundSrv[8] = nullptr;
		m_boundSrvTex[8] = nullptr;
	}

	// Vertex Buffers (strictly cached!)
	if (pkt.streamCount == 1) {
		auto &bv = m_boundVb[0];
		if (bv.vb != pkt.vbs[0] || bv.stride != pkt.vbStrides[0] || bv.offset != pkt.vbOffsets[0]) {
			ctx->IASetVertexBuffers(0, 1, &pkt.vbs[0], &pkt.vbStrides[0], &pkt.vbOffsets[0]);
			bv.vb = pkt.vbs[0]; bv.stride = pkt.vbStrides[0]; bv.offset = pkt.vbOffsets[0];
		}
	} else if (pkt.streamCount > 1) {
		bool anyDiff = false;
		for (UINT i = 0; i < pkt.streamCount; ++i) {
			auto &bv = m_boundVb[i];
			if (bv.vb != pkt.vbs[i] || bv.stride != pkt.vbStrides[i] || bv.offset != pkt.vbOffsets[i]) {
				anyDiff = true;
				break;
			}
		}
		if (anyDiff) {
			ctx->IASetVertexBuffers(0, pkt.streamCount, pkt.vbs, pkt.vbStrides, pkt.vbOffsets);
			for (UINT i = 0; i < pkt.streamCount; ++i) {
				m_boundVb[i].vb = pkt.vbs[i];
				m_boundVb[i].stride = pkt.vbStrides[i];
				m_boundVb[i].offset = pkt.vbOffsets[i];
			}
		}
	}

	if (pkt.usesBatchSlot) {
		auto &bv = m_boundVb[14];
		const UINT stride = sizeof(uint32_t);
		if (bv.vb != m_batchSlotVB || bv.stride != stride || bv.offset != pkt.batchSlotByteOff) {
			ctx->IASetVertexBuffers(14, 1, &m_batchSlotVB, &stride, &pkt.batchSlotByteOff);
			bv.vb = m_batchSlotVB; bv.stride = stride; bv.offset = pkt.batchSlotByteOff;
		}
	}

	if (pkt.ib) {
		if (m_boundIb != pkt.ib || m_boundIbFmt != pkt.ibFmt || m_boundIbOff != pkt.ibOff) {
			ctx->IASetIndexBuffer(pkt.ib, pkt.ibFmt, pkt.ibOff);
			m_boundIb = pkt.ib; m_boundIbFmt = pkt.ibFmt; m_boundIbOff = pkt.ibOff;
		}
	}

	if (pkt.topo != m_boundTopo) {
		ctx->IASetPrimitiveTopology(pkt.topo);
		m_boundTopo = pkt.topo;
	}
}

void D3D11Executor::ApplyReplayViewportAndScissor(ID3D11DeviceContext *ctx)
{
	ctx->RSSetViewports(1, &m_repVp);
	ctx->RSSetScissorRects(1, &m_repScissor);
}

void D3D11Executor::BindReplayTargets(ID3D11DeviceContext *ctx)
{
	if (ShouldUseMsaaForReplay()) {
		m_repEverUsedMsaa = true;
		ID3D11DepthStencilView *msaaDsv = m_repDsv ? m_slotMsaaDepthDsv[m_execSlot] : nullptr;
		if (m_slotMsaaMatMaskRtv[m_execSlot]) {
			ID3D11RenderTargetView *targets[] = {
				m_slotMsaaColorRtv[m_execSlot], nullptr, nullptr, nullptr, m_slotMsaaMatMaskRtv[m_execSlot]
			};
			ctx->OMSetRenderTargets(_countof(targets), targets, msaaDsv);
		} else {
			ID3D11RenderTargetView *rt0 = m_slotMsaaColorRtv[m_execSlot];
			ctx->OMSetRenderTargets(1, &rt0, msaaDsv);
		}
		return;
	}
	if (m_repHudRtv && m_repRtTex[0] == m_repAfter3dColor) {
		ID3D11RenderTargetView *targets[] = { m_repRtv[0], m_repRtv[1], m_repRtv[2], m_repRtv[3], m_repHudRtv };
		ctx->OMSetRenderTargets(_countof(targets), targets, m_repDsv);
	} else if (m_repMatMaskRtv && m_repRtTex[0] == m_repMatMaskColor) {
		ID3D11RenderTargetView *targets[] = { m_repRtv[0], m_repRtv[1], m_repRtv[2], m_repRtv[3], m_repMatMaskRtv };
		ctx->OMSetRenderTargets(_countof(targets), targets, m_repDsv);
	} else {
		ctx->OMSetRenderTargets(4, m_repRtv, m_repDsv);
	}
}

void D3D11Executor::ResolveMsaaColorOnly(ID3D11DeviceContext *ctx, int slot)
{
	if (!ctx || slot < 0 || slot >= 2 || !m_slotMsaaColorTex[slot] || !m_slotColorTex[slot]) return;
	ID3D11RenderTargetView *nullRtvs[5] = {};
	ctx->OMSetRenderTargets(5, nullRtvs, nullptr);
	ctx->ResolveSubresource(m_slotColorTex[slot], 0, m_slotMsaaColorTex[slot], 0, DXGI_FORMAT_B8G8R8A8_UNORM);
}

void D3D11Executor::ResolveMsaaTargets(ID3D11DeviceContext *ctx, int slot)
{
	if (!ctx || slot < 0 || slot >= 2 || !m_slotMsaaColorTex[slot] || !m_slotColorTex[slot]) return;

	ID3D11RenderTargetView *nullRtvs[5] = {};
	ctx->OMSetRenderTargets(5, nullRtvs, nullptr);
	ID3D11ShaderResourceView *nullSrvs[3] = {};
	ctx->PSSetShaderResources(0, 3, nullSrvs);
	m_boundSrv[0] = m_boundSrv[1] = m_boundSrv[2] = nullptr;
	m_boundSrvTex[0] = m_boundSrvTex[1] = m_boundSrvTex[2] = nullptr;

	// When Trilogy is active, run coverage-preserving MSAA Color + Depth + MatMask/Normal Resolve in ONE pass.
	// When /md off (vanilla GTA:SA MSAA), use pure hardware ResolveSubresource for 100% vanilla color fidelity!
	if (g_cfg.trilogyEnabled && m_msaaResolvePS && m_msaaResolveCB && m_msaaResolveDs &&
	    m_slotMsaaColorSrv[slot] && m_slotColorRtv[slot] &&
	    m_slotMsaaDepthSrv[slot] && m_slotDepthDsv[slot] && m_slotMsaaW > 0 && m_slotMsaaH > 0) {
		const bool hasMat = (m_slotMsaaMatMaskSrv[slot] != nullptr && m_slotMatMaskRtv[slot] != nullptr);
		D3D11_MAPPED_SUBRESOURCE ms = {};
		if (SUCCEEDED(ctx->Map(m_utilCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
			auto *cb = (UtilCBData *)ms.pData;
			cb->p0[0] = 0.0f; cb->p0[1] = 0.0f; cb->p0[2] = 1.0f; cb->p0[3] = 1.0f;
			cb->p1[0] = -1.0f; cb->p1[1] = 1.0f; cb->p1[2] = 2.0f; cb->p1[3] = -2.0f;
			cb->p2[0] = cb->p2[1] = cb->p2[2] = cb->p2[3] = 0.0f;
			ctx->Unmap(m_utilCB, 0);
		}
		if (SUCCEEDED(ctx->Map(m_msaaResolveCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
			auto *rcb = (MsaaResolveCBData *)ms.pData;
			rcb->sampleCount = m_slotMsaaSamples;
			rcb->hasMatMask  = hasMat ? 1u : 0u;
			rcb->pad0 = rcb->pad1 = 0u;
			ctx->Unmap(m_msaaResolveCB, 0);
		}

		D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)m_slotMsaaW, (float)m_slotMsaaH, 0.0f, 1.0f };
		ID3D11RenderTargetView *rtvs[2] = { m_slotColorRtv[slot], hasMat ? m_slotMatMaskRtv[slot] : nullptr };
		ctx->OMSetRenderTargets(hasMat ? 2u : 1u, rtvs, m_slotDepthDsv[slot]);
		ctx->RSSetViewports(1, &vp);
		ctx->RSSetState(m_utilRast);
		ctx->OMSetBlendState(m_utilBlendAll, nullptr, 0xFFFFFFFFu);
		ctx->OMSetDepthStencilState(m_msaaResolveDs, 0);
		ctx->IASetInputLayout(nullptr);
		ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
		ctx->VSSetShader(m_blitVS, nullptr, 0);
		ctx->VSSetConstantBuffers(0, 1, &m_utilCB);
		ctx->PSSetShader(m_msaaResolvePS, nullptr, 0);
		ctx->PSSetConstantBuffers(0, 1, &m_msaaResolveCB);
		ID3D11ShaderResourceView *srvs[3] = {
			m_slotMsaaDepthSrv[slot],
			hasMat ? m_slotMsaaMatMaskSrv[slot] : nullptr,
			m_slotMsaaColorSrv[slot]
		};
		ctx->PSSetShaderResources(0, 3, srvs);
		ctx->Draw(4, 0);
		ctx->PSSetShaderResources(0, 3, nullSrvs);
		ctx->OMSetRenderTargets(5, nullRtvs, nullptr);

		m_boundVS = nullptr; m_boundPS = nullptr; m_boundIL = nullptr;
		m_boundBlend = nullptr; m_boundDepth = nullptr; m_boundRast = nullptr;
		m_boundTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
		m_boundVsCb[0] = {}; m_boundPsCb[0] = {};
	} else {
		ctx->ResolveSubresource(m_slotColorTex[slot], 0, m_slotMsaaColorTex[slot], 0, DXGI_FORMAT_B8G8R8A8_UNORM);
	}

	m_repResolvedMsaa = true;
}

void D3D11Executor::ExecuteClear(ID3D11DeviceContext *ctx, const PayClear &p, bool scissorEnable, const uint8_t *arena)
{
	const bool doColor   = (p.flags & D3DCLEAR_TARGET)  != 0 && m_repRtv[0] != nullptr;
	const bool doDepth   = (p.flags & D3DCLEAR_ZBUFFER) != 0 && m_repDsv != nullptr;
	const bool doStencil = (p.flags & D3DCLEAR_STENCIL) != 0 && m_repDsv != nullptr;
	if (!doColor && !doDepth && !doStencil) return;

	const bool useMsaa = ShouldUseMsaaForReplay();
	if (useMsaa) m_repEverUsedMsaa = true;

	if (p.fullTarget && p.rectCount == 0) {
		if (useMsaa) {
			if (doColor) {
				ctx->ClearRenderTargetView(m_slotMsaaColorRtv[m_execSlot], p.rgba);
				if (m_slotMsaaMatMaskRtv[m_execSlot]) {
					const float zeroMask[4] = { 0.5f, 0.5f, 0.5f, 0.0f };
					ctx->ClearRenderTargetView(m_slotMsaaMatMaskRtv[m_execSlot], zeroMask);
				}
			}
			if ((doDepth || doStencil) && m_slotMsaaDepthDsv[m_execSlot]) {
				UINT cf = (doDepth ? D3D11_CLEAR_DEPTH : 0u) | (doStencil ? D3D11_CLEAR_STENCIL : 0u);
				ctx->ClearDepthStencilView(m_slotMsaaDepthDsv[m_execSlot], cf, p.z, p.stencil);
			}
			return;
		}
		if (doColor) {
			for (int r = 0; r < 4; ++r)
				if (m_repRtv[r]) ctx->ClearRenderTargetView(m_repRtv[r], p.rgba);
			if (m_repMatMaskRtv && !m_repHudRtv && m_repRtTex[0] == m_repMatMaskColor) {
				const float zeroMask[4] = { 0.5f, 0.5f, 0.5f, 0.0f };
				ctx->ClearRenderTargetView(m_repMatMaskRtv, zeroMask);
			}
		}
		if (doDepth || doStencil) {
			UINT cf = (doDepth ? D3D11_CLEAR_DEPTH : 0u) | (doStencil ? D3D11_CLEAR_STENCIL : 0u);
			ctx->ClearDepthStencilView(m_repDsv, cf, p.z, p.stencil);
		}
		return;
	}

	// Partial / viewport-clipped clear via quad draw
	const bool temporarilyUnbindDsv = (!doDepth && !doStencil && m_repDsv != nullptr);
	if (temporarilyUnbindDsv) {
		if (useMsaa) {
			ID3D11RenderTargetView *rt0 = m_slotMsaaColorRtv[m_execSlot];
			ctx->OMSetRenderTargets(1, &rt0, nullptr);
		} else {
			ctx->OMSetRenderTargets(4, m_repRtv, nullptr);
		}
	}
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

	D3D11_VIEWPORT fullVp = { 0.0f, 0.0f, (float)m_repRtW, (float)m_repRtH, 0.0f, 1.0f };
	ctx->RSSetViewports(1, &fullVp);
	ctx->RSSetState((scissorEnable && m_utilRastScissor) ? m_utilRastScissor : m_utilRast);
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
		const float invW = (m_repRtW > 0) ? (1.0f / (float)m_repRtW) : 1.0f;
		const float invH = (m_repRtH > 0) ? (1.0f / (float)m_repRtH) : 1.0f;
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

	const float vpX0 = m_repVp.TopLeftX, vpY0 = m_repVp.TopLeftY;
	const float vpX1 = vpX0 + m_repVp.Width, vpY1 = vpY0 + m_repVp.Height;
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

	if (temporarilyUnbindDsv)
		BindReplayTargets(ctx);
	ApplyReplayViewportAndScissor(ctx);
	m_boundVS = nullptr; m_boundPS = nullptr; m_boundIL = nullptr;
	m_boundBlend = nullptr; m_boundDepth = nullptr; m_boundRast = nullptr;
	m_boundTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
	m_boundVsCb[0] = {}; m_boundPsCb[0] = {};
}

void D3D11Executor::ExecuteStretchRect(ID3D11DeviceContext *ctx, const PayStretchRect &p)
{
	if (!p.srcTex || !p.dstTex) return;
	const UINT sw = (UINT)(p.srcRc.right - p.srcRc.left);
	const UINT sh = (UINT)(p.srcRc.bottom - p.srcRc.top);
	const UINT dw = (UINT)(p.dstRc.right - p.dstRc.left);
	const UINT dh = (UINT)(p.dstRc.bottom - p.dstRc.top);
	if (sw == 0 || sh == 0 || dw == 0 || dh == 0) return;

	const bool msaaPreResolve = m_msaaActive && !m_repResolvedMsaa && m_execSlot >= 0 && m_execSlot < 2;
	const bool srcIsMainMsaa = msaaPreResolve && m_repEverUsedMsaa && p.srcTex == m_slotColorTex[m_execSlot];
	const bool dstIsMainMsaa = msaaPreResolve && m_slotMsaaColorRtv[m_execSlot] != nullptr && p.dstTex == m_slotColorTex[m_execSlot];
	if (srcIsMainMsaa) {
		ResolveMsaaColorOnly(ctx, m_execSlot);
		if (!dstIsMainMsaa) BindReplayTargets(ctx);
	}

	if (!dstIsMainMsaa && p.sameFmt && sw == dw && sh == dh && p.srcTex != p.dstTex) {
		if (p.srcRc.left == 0 && p.srcRc.top == 0 && sw == p.srcW && sh == p.srcH &&
		    p.dstRc.left == 0 && p.dstRc.top == 0 && dw == p.dstW && dh == p.dstH) {
			ctx->CopySubresourceRegion(p.dstTex, p.dstSub, 0, 0, 0, p.srcTex, p.srcSub, nullptr);
		} else {
			D3D11_BOX box = { (UINT)p.srcRc.left, (UINT)p.srcRc.top, 0, (UINT)p.srcRc.right, (UINT)p.srcRc.bottom, 1 };
			ctx->CopySubresourceRegion(p.dstTex, p.dstSub, (UINT)p.dstRc.left, (UINT)p.dstRc.top, 0, p.srcTex, p.srcSub, &box);
		}
		return;
	}

	if (!p.srcSrv) return;
	ID3D11RenderTargetView *useDstRtv = dstIsMainMsaa ? m_slotMsaaColorRtv[m_execSlot] : p.dstRtv;
	if (dstIsMainMsaa) m_repEverUsedMsaa = true;
	bool useTmpDst = false;
	if (!useDstRtv) {
		if (!m_dev) return;
		D3D11_TEXTURE2D_DESC dd = {};
		p.dstTex->GetDesc(&dd);
		if (dd.Format == DXGI_FORMAT_BC1_UNORM || dd.Format == DXGI_FORMAT_BC2_UNORM || dd.Format == DXGI_FORMAT_BC3_UNORM)
			return;
		if (!m_stretchTmpTex || !m_stretchTmpRtv || m_stretchTmpW != dw || m_stretchTmpH != dh || m_stretchTmpFmt != dd.Format) {
			SafeRel(m_stretchTmpRtv);
			SafeRel(m_stretchTmpTex);
			m_stretchTmpW = m_stretchTmpH = 0;
			m_stretchTmpFmt = DXGI_FORMAT_UNKNOWN;
			D3D11_TEXTURE2D_DESC tmpd = {};
			tmpd.Width = dw; tmpd.Height = dh; tmpd.MipLevels = 1; tmpd.ArraySize = 1;
			tmpd.Format = dd.Format; tmpd.SampleDesc.Count = 1;
			tmpd.Usage = D3D11_USAGE_DEFAULT;
			tmpd.BindFlags = D3D11_BIND_RENDER_TARGET;
			if (SUCCEEDED(m_dev->CreateTexture2D(&tmpd, nullptr, &m_stretchTmpTex)) && m_stretchTmpTex &&
			    SUCCEEDED(m_dev->CreateRenderTargetView(m_stretchTmpTex, nullptr, &m_stretchTmpRtv)) && m_stretchTmpRtv) {
				m_stretchTmpW = dw; m_stretchTmpH = dh; m_stretchTmpFmt = dd.Format;
			} else {
				SafeRel(m_stretchTmpRtv);
				SafeRel(m_stretchTmpTex);
				return;
			}
		}
		useDstRtv = m_stretchTmpRtv;
		useTmpDst = true;
	}
	ID3D11ShaderResourceView *nullSrvs[16] = {};
	ctx->PSSetShaderResources(0, 16, nullSrvs);
	for (int i = 0; i < 16; ++i) { m_boundSrv[i] = nullptr; m_boundSrvTex[i] = nullptr; }

	ID3D11Texture2D *tmpCopyTex = nullptr;
	ID3D11ShaderResourceView *useSrcSrv = p.srcSrv;
	float sampleMip = (float)p.srcSub;
	if (!useTmpDst && p.srcTex == p.dstTex && m_dev) {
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

	const UINT rtW = useTmpDst ? dw : p.dstW;
	const UINT rtH = useTmpDst ? dh : p.dstH;
	D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)rtW, (float)rtH, 0.0f, 1.0f };
	ctx->OMSetRenderTargets(1, &useDstRtv, nullptr);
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
		cb->p0[0] = (float)p.srcRc.left * invSW;
		cb->p0[1] = (float)p.srcRc.top  * invSH;
		cb->p0[2] = (float)sw * invSW;
		cb->p0[3] = (float)sh * invSH;
		if (useTmpDst) {
			cb->p1[0] = -1.0f; cb->p1[1] = 1.0f; cb->p1[2] = 2.0f; cb->p1[3] = -2.0f;
		} else {
			float invDW = 1.0f / (float)(p.dstW ? p.dstW : 1u);
			float invDH = 1.0f / (float)(p.dstH ? p.dstH : 1u);
			float nx0 = (float)p.dstRc.left * invDW * 2.0f - 1.0f;
			float nx1 = (float)p.dstRc.right * invDW * 2.0f - 1.0f;
			float ny0 = 1.0f - (float)p.dstRc.top * invDH * 2.0f;
			float ny1 = 1.0f - (float)p.dstRc.bottom * invDH * 2.0f;
			cb->p1[0] = nx0; cb->p1[1] = ny0; cb->p1[2] = nx1 - nx0; cb->p1[3] = ny1 - ny0;
		}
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

	if (useTmpDst && m_stretchTmpTex) {
		ctx->CopySubresourceRegion(p.dstTex, p.dstSub, (UINT)p.dstRc.left, (UINT)p.dstRc.top, 0, m_stretchTmpTex, 0, nullptr);
	}

	BindReplayTargets(ctx);
	ApplyReplayViewportAndScissor(ctx);
	m_boundVS = nullptr; m_boundPS = nullptr; m_boundIL = nullptr;
	m_boundBlend = nullptr; m_boundDepth = nullptr; m_boundRast = nullptr;
	m_boundSmp[0] = nullptr; m_boundTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
	m_boundVsCb[0] = {}; m_boundPsCb[0] = {};
}

void D3D11Executor::FlushChunk(ID3D11DeviceContext *ctx, ID3D11DeviceContext1 *ctx1, const uint8_t *arena,
                               uint32_t &profDraws, uint32_t &profUpBuf, uint32_t &profUpTex, bool isFinal)
{
	if (!isFinal && m_sawSnapshot) {
		m_snapFlushedEarly = true;
		m_snapOpIdx = (size_t)-1;
	}
	if (m_ops.empty()) {
		BeginChunk();
		return;
	}

	// Single bulk Map(WRITE_DISCARD) upload for ALL staging buffers!
	if (m_hasCbOffsetting && ctx1 && m_cbRing && !m_cbStaging.empty()) {
		D3D11_MAPPED_SUBRESOURCE ms = {};
		if (SUCCEEDED(ctx->Map(m_cbRing, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
			++m_profCbMaps;
			memcpy(ms.pData, m_cbStaging.data(), m_cbStaging.size());
			ctx->Unmap(m_cbRing, 0);
		}
		// Invalidate CB cache after chunk flush (both CB1 ring AND fallback dynamic CBs)
		for (int i = 0; i < 16; ++i) {
			m_boundVsCb[i] = {};
			m_boundPsCb[i] = {};
		}
	} else {
		for (int i = 0; i < 16; ++i) {
			m_boundVsCb[i] = {};
			m_boundPsCb[i] = {};
		}
	}
	if (!m_vbSpans.empty() && m_ringVB) {
		D3D11_MAPPED_SUBRESOURCE ms = {};
		if (SUCCEEDED(ctx->Map(m_ringVB, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
			uint8_t *dstBase = static_cast<uint8_t *>(ms.pData);
			const uint8_t *stgBase = m_vbStaging.data();
			for (const StagingCopySpan &sp : m_vbSpans)
				memcpy(dstBase + sp.dstOff, (sp.fromArena ? arena : stgBase) + sp.srcOff, sp.bytes);
			ctx->Unmap(m_ringVB, 0);
		}
		for (int i = 0; i < 16; ++i)
			if (m_boundVb[i].vb == m_ringVB) m_boundVb[i] = {};
	}
	if (!m_ibSpans.empty() && m_ringIB) {
		D3D11_MAPPED_SUBRESOURCE ms = {};
		if (SUCCEEDED(ctx->Map(m_ringIB, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
			uint8_t *dstBase = static_cast<uint8_t *>(ms.pData);
			const uint8_t *stgBase = m_ibStaging.data();
			for (const StagingCopySpan &sp : m_ibSpans)
				memcpy(dstBase + sp.dstOff, (sp.fromArena ? arena : stgBase) + sp.srcOff, sp.bytes);
			ctx->Unmap(m_ringIB, 0);
		}
		if (m_boundIb == m_ringIB) m_boundIb = nullptr;
	}
	if (!m_instStaging.empty() && m_instBuf) {
		D3D11_MAPPED_SUBRESOURCE ms = {};
		if (SUCCEEDED(ctx->Map(m_instBuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
			memcpy(ms.pData, m_instStaging.data(), m_instStaging.size() * sizeof(FfpInstanceData));
			ctx->Unmap(m_instBuf, 0);
		}
	}
	if (!m_batchSlotStaging.empty() && m_batchSlotVB) {
		D3D11_MAPPED_SUBRESOURCE ms = {};
		if (SUCCEEDED(ctx->Map(m_batchSlotVB, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
			memcpy(ms.pData, m_batchSlotStaging.data(), m_batchSlotStaging.size() * sizeof(uint32_t));
			ctx->Unmap(m_batchSlotVB, 0);
		}
		if (m_boundVb[14].vb == m_batchSlotVB) m_boundVb[14] = {};
	}

	// Pure GPU replay loop: ZERO CB/VB/IB Map calls for draws!
	for (const ReplayOp &op : m_ops) {
		switch (op.kind) {
		case ReplayKind::UploadBuffer: {
			++profUpBuf;
			const auto &p = op.u.upBuf;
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
		case ReplayKind::UploadTex2D: {
			++profUpTex;
			const auto &p = op.u.upTex;
			if (p.gpuDxtFmt != 0 && m_dev && p.tex && p.w >= 4u && p.h >= 4u) {
				// Zero-CPU hardware BC1/BC2/BC3 decode on GPU -> mip-0 BGRA8 RTV -> hardware GenerateMips!
				DXGI_FORMAT bcFmt = (p.gpuDxtFmt == 1u) ? DXGI_FORMAT_BC1_UNORM :
				                    ((p.gpuDxtFmt == 2u) ? DXGI_FORMAT_BC2_UNORM : DXGI_FORMAT_BC3_UNORM);
				D3D11_TEXTURE2D_DESC sd = {};
				sd.Width = p.w; sd.Height = p.h; sd.MipLevels = 1; sd.ArraySize = 1;
				sd.Format = bcFmt; sd.SampleDesc.Count = 1;
				sd.Usage = D3D11_USAGE_IMMUTABLE;
				sd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
				D3D11_SUBRESOURCE_DATA initD = { arena + p.arenaOff, p.rowPitch, 0 };
				ID3D11Texture2D *bcTex = nullptr;
				ID3D11ShaderResourceView *bcSrv = nullptr;
				ID3D11RenderTargetView *dstRtv = nullptr;
				D3D11_RENDER_TARGET_VIEW_DESC rd = {};
				rd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
				rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
				rd.Texture2D.MipSlice = p.subres;
				if (SUCCEEDED(m_dev->CreateTexture2D(&sd, &initD, &bcTex)) && bcTex &&
				    SUCCEEDED(m_dev->CreateShaderResourceView(bcTex, nullptr, &bcSrv)) && bcSrv &&
				    SUCCEEDED(m_dev->CreateRenderTargetView(p.tex, &rd, &dstRtv)) && dstRtv) {
					ID3D11ShaderResourceView *nullSrvs[16] = {};
					ctx->PSSetShaderResources(0, 16, nullSrvs);
					for (int i = 0; i < 16; ++i) { m_boundSrv[i] = nullptr; m_boundSrvTex[i] = nullptr; }
					D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)p.w, (float)p.h, 0.0f, 1.0f };
					ctx->OMSetRenderTargets(1, &dstRtv, nullptr);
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
						cb->p0[0] = 0.0f; cb->p0[1] = 0.0f; cb->p0[2] = 1.0f; cb->p0[3] = 1.0f;
						cb->p1[0] = -1.0f; cb->p1[1] = 1.0f; cb->p1[2] = 2.0f; cb->p1[3] = -2.0f;
						cb->p2[0] = 0.0f; cb->p2[1] = 0.0f; cb->p2[2] = 0.0f; cb->p2[3] = 0.0f;
						ctx->Unmap(m_utilCB, 0);
					}
					ctx->VSSetConstantBuffers(0, 1, &m_utilCB);
					ctx->PSSetConstantBuffers(0, 1, &m_utilCB);
					ctx->PSSetSamplers(0, 1, &m_utilSmpPoint);
					ctx->PSSetShaderResources(0, 1, &bcSrv);
					ctx->Draw(4, 0);
					ctx->PSSetShaderResources(0, 1, nullSrvs);
					ID3D11RenderTargetView *nullRtv = nullptr;
					ctx->OMSetRenderTargets(1, &nullRtv, nullptr);
					if (p.genMips && p.srv) ctx->GenerateMips(p.srv);
					BindReplayTargets(ctx);
					ApplyReplayViewportAndScissor(ctx);
					m_boundVS = nullptr; m_boundPS = nullptr; m_boundIL = nullptr;
					m_boundBlend = nullptr; m_boundDepth = nullptr; m_boundRast = nullptr;
					m_boundSmp[0] = nullptr; m_boundTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
					m_boundVsCb[0] = {}; m_boundPsCb[0] = {};
				}
				SafeRel(dstRtv);
				SafeRel(bcSrv);
				SafeRel(bcTex);
				break;
			}
			if (p.fullSubres) {
				ctx->UpdateSubresource(p.tex, p.subres, nullptr, arena + p.arenaOff, p.rowPitch, 0);
			} else {
				D3D11_BOX box = { p.x, p.y, 0, p.x + p.w, p.y + p.h, 1 };
				ctx->UpdateSubresource(p.tex, p.subres, &box, arena + p.arenaOff, p.rowPitch, 0);
			}
			if (p.genMips && p.srv) ctx->GenerateMips(p.srv);
			if (p.ownerTex && p.subres == 0u) {
				ID3D11Texture2D *oldNrTex = nullptr;
				ID3D11ShaderResourceView *oldNrSrv = nullptr;
				p.ownerTex->DetachNormRough(oldNrTex, oldNrSrv);
				if (oldNrSrv) {
					if (m_boundSrv[8] == oldNrSrv) {
						ID3D11ShaderResourceView *nullSrv = nullptr;
						ctx->PSSetShaderResources(8, 1, &nullSrv);
						m_boundSrv[8] = nullptr;
						m_boundSrvTex[8] = nullptr;
					}
					m_deferredComRel.push_back(oldNrSrv);
				}
				if (oldNrTex) m_deferredComRel.push_back(oldNrTex);
			}
			break;
		}
		case ReplayKind::GenerateMips:
			if (op.u.genMips.srv) {
				ID3D11RenderTargetView *nullRtvs[5] = {};
				ctx->OMSetRenderTargets(5, nullRtvs, nullptr);
				ctx->GenerateMips(op.u.genMips.srv);
				BindReplayTargets(ctx);
			}
			break;
		case ReplayKind::SetTargets: {
			const auto &p = op.u.targets;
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
			for (int r = 0; r < 4; ++r) { m_repRtv[r] = p.rtv[r]; m_repRtTex[r] = p.rtTex[r]; }
			m_repDsv = p.dsv;
			m_repDsTex = p.dsTex;
			m_repRtW = p.rtW ? p.rtW : 1u;
			m_repRtH = p.rtH ? p.rtH : 1u;
			// External full-resolution scene depth buffer (e.g. INTZ G-Buffer depth bound with main backbuffer):
			// keep Color + MatMask + INTZ Depth coherently on 1x targets and record the INTZ depth for Snapshot3D copy.
			if (!m_repAfter3dColor && m_execSlot >= 0 && m_execSlot < 2 &&
			    m_repRtTex[0] == m_slotColorTex[m_execSlot] &&
			    m_repDsTex != nullptr && m_slotDepthTex[m_execSlot] != nullptr &&
			    m_repDsTex != m_slotDepthTex[m_execSlot]) {
				D3D11_TEXTURE2D_DESC ddExt = {}, ddSlot = {};
				m_repDsTex->GetDesc(&ddExt);
				m_slotDepthTex[m_execSlot]->GetDesc(&ddSlot);
				if (ddExt.Width == ddSlot.Width && ddExt.Height == ddSlot.Height &&
				    ddExt.Format == ddSlot.Format && ddExt.SampleDesc.Count == 1u) {
					if (m_msaaActive && !m_repResolvedMsaa) {
						if (m_repEverUsedMsaa)
							ResolveMsaaColorOnly(ctx, m_execSlot);
						if (m_repMatMaskRtv) {
							const float zeroMask[4] = { 0.5f, 0.5f, 0.5f, 0.0f };
							ctx->ClearRenderTargetView(m_repMatMaskRtv, zeroMask);
						}
						m_repResolvedMsaa = true;
					}
					m_repSceneIntzDepth = m_repDsTex;
					m_extIntzFramesLeft = 60;
				}
			}
			BindReplayTargets(ctx);
			ApplyReplayViewportAndScissor(ctx);
			break;
		}
		case ReplayKind::SetViewport:
			m_repVp = op.u.vp.vp;
			ApplyReplayViewportAndScissor(ctx);
			break;
		case ReplayKind::SetScissor:
			m_repScissor = op.u.scissor.rc;
			ApplyReplayViewportAndScissor(ctx);
			break;
		case ReplayKind::Clear:
			ExecuteClear(ctx, op.u.clear, op.clearScissorEnable, arena);
			break;
		case ReplayKind::StretchRect:
			ExecuteStretchRect(ctx, op.u.stretch);
			break;
		case ReplayKind::Snapshot3D: {
			const auto &p = op.u.snap;
			if (p.slot >= 0 && p.slot < 2) {
				if (m_msaaActive && m_repEverUsedMsaa && !m_repResolvedMsaa)
					ResolveMsaaTargets(ctx, p.slot);
				if (m_repSceneIntzDepth && m_slotDepthTex[p.slot]) {
					ID3D11RenderTargetView *nullRtvs[5] = {};
					ctx->OMSetRenderTargets(5, nullRtvs, nullptr);
					for (int s = 0; s < 16; ++s) {
						if (m_boundSrvTex[s] == m_slotDepthTex[p.slot]) {
							ID3D11ShaderResourceView *nullSrv = nullptr;
							ctx->PSSetShaderResources(s, 1, &nullSrv);
							m_boundSrv[s] = nullptr;
							m_boundSrvTex[s] = nullptr;
						}
					}
					ctx->CopyResource(m_slotDepthTex[p.slot], m_repSceneIntzDepth);
				}
				if (p.copyColor && m_slotColorTex[p.slot] && m_slot3dTex[p.slot])
					ctx->CopyResource(m_slot3dTex[p.slot], m_slotColorTex[p.slot]);
				if (p.copyDepth && m_slotDepthTex[p.slot] && m_slotDepthSnapTex[p.slot])
					ctx->CopyResource(m_slotDepthSnapTex[p.slot], m_slotDepthTex[p.slot]);
				m_repAfter3dColor = m_slotColorTex[p.slot];
				m_repMatMaskRtv = nullptr;
				if (p.trackHud && m_slot3dTex[p.slot] && m_slotHudRtv[p.slot]) {
					m_repHudRtv = m_slotHudRtv[p.slot];
					const float untouched[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
					ctx->ClearRenderTargetView(m_repHudRtv, untouched);
				}
				if (m_after3dFn) {
					if (m_csmRecording && m_execCsmCam && m_execResPtr) {
						RenderCsmShadowMaps(ctx, ctx1, *m_execCsmCam, *m_execResPtr);
						m_csmRecording = false;
					}
					if (m_envCubeRecording && m_execCsmCam && m_execResPtr) {
						RenderEnvCubemapFace(ctx, ctx1, *m_execCsmCam, *m_execResPtr);
						m_envCubeRecording = false;
					}
					ExecuteResult snapRes = m_execResPtr ? *m_execResPtr : ExecuteResult{};
					snapRes.jitterActive = m_execJitterActive;
					snapRes.jitterX      = m_execJitterPxX;
					snapRes.jitterY      = m_execJitterPxY;
					m_after3dFn(m_after3dUser, p.slot, ctx, snapRes);
					ResetContextCache();
				}
				BindReplayTargets(ctx);
				ApplyReplayViewportAndScissor(ctx);
			}
			break;
		}
		case ReplayKind::CopyActorSlot: {
			const auto &p = op.u.actor;
			if (p.slot >= 0 && p.slot < 2 && p.srcTex && m_slotActorTex[p.slot])
				ctx->CopyResource(m_slotActorTex[p.slot], p.srcTex);
			break;
		}
		case ReplayKind::Draw:
			++profDraws;
			ApplyDrawStatePacket(ctx, ctx1, m_drawStates[op.u.draw.drawStateIdx]);
			ctx->Draw(op.u.draw.count, op.u.draw.start);
			break;
		case ReplayKind::DrawIndexed:
			++profDraws;
			ApplyDrawStatePacket(ctx, ctx1, m_drawStates[op.u.draw.drawStateIdx]);
			ctx->DrawIndexed(op.u.draw.count, op.u.draw.start, op.u.draw.baseVertex);
			break;
		case ReplayKind::DrawInstanced:
			++profDraws;
			ApplyDrawStatePacket(ctx, ctx1, m_drawStates[op.u.draw.drawStateIdx]);
			ctx->DrawIndexedInstanced(op.u.draw.count, op.u.draw.instanceCount,
			                          op.u.draw.start, op.u.draw.baseVertex, 0);
			break;
		}
	}

	BeginChunk();
}

// ============================================================================
// Render-Thread 2-Cascade Sun Shadow Maps (CSM — 0% Game CPU!)
// ============================================================================

void D3D11Executor::ReleaseCsmTargets()
{
	SafeRel(m_csmSrv);
	for (int c = 0; c < 3; ++c) SafeRel(m_csmDsv[c]);
	SafeRel(m_csmTex);
	m_csmRes = 0;
}

bool D3D11Executor::EnsureCsmTargets(UINT res)
{
	if (!m_dev || res < 256u || res > 8192u) return false;
	if (m_csmTex && m_csmSrv && m_csmDsv[0] && m_csmDsv[1] && m_csmDsv[2] && m_csmRes == res)
		return true;
	ReleaseCsmTargets();

	D3D11_TEXTURE2D_DESC td = {};
	td.Width = res;
	td.Height = res;
	td.MipLevels = 1;
	td.ArraySize = 3;
	td.Format = DXGI_FORMAT_R32_TYPELESS;
	td.SampleDesc.Count = 1;
	td.Usage = D3D11_USAGE_DEFAULT;
	td.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
	if (FAILED(m_dev->CreateTexture2D(&td, nullptr, &m_csmTex)) || !m_csmTex) {
		ReleaseCsmTargets();
		if (res > 2048u) return EnsureCsmTargets(res > 4096u ? 4096u : 2048u);
		return false;
	}
	for (UINT c = 0; c < 3; ++c) {
		D3D11_DEPTH_STENCIL_VIEW_DESC dsvd = {};
		dsvd.Format = DXGI_FORMAT_D32_FLOAT;
		dsvd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
		dsvd.Texture2DArray.MipSlice = 0;
		dsvd.Texture2DArray.FirstArraySlice = c;
		dsvd.Texture2DArray.ArraySize = 1;
		if (FAILED(m_dev->CreateDepthStencilView(m_csmTex, &dsvd, &m_csmDsv[c])) || !m_csmDsv[c]) {
			ReleaseCsmTargets();
			return false;
		}
	}
	D3D11_SHADER_RESOURCE_VIEW_DESC srvd = {};
	srvd.Format = DXGI_FORMAT_R32_FLOAT;
	srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
	srvd.Texture2DArray.MostDetailedMip = 0;
	srvd.Texture2DArray.MipLevels = 1;
	srvd.Texture2DArray.FirstArraySlice = 0;
	srvd.Texture2DArray.ArraySize = 3;
	if (FAILED(m_dev->CreateShaderResourceView(m_csmTex, &srvd, &m_csmSrv)) || !m_csmSrv) {
		ReleaseCsmTargets();
		return false;
	}
	m_csmRes = res;
	Log("CSM: 3-Cascade UE4 Shadow Maps ready (%ux%u D32F, 0%% CPU)", res, res);
	return true;
}

static bool Invert4x4DoubleCsm(const double in[16], double out[16])
{
	double a[4][8] = {};
	for (int r = 0; r < 4; ++r) {
		for (int c = 0; c < 4; ++c) {
			a[r][c] = in[r * 4 + c];
			a[r][c + 4] = (r == c) ? 1.0 : 0.0;
		}
	}
	for (int col = 0; col < 4; ++col) {
		int piv = col;
		double maxAbs = fabs(a[col][col]);
		for (int r = col + 1; r < 4; ++r) {
			double v = fabs(a[r][col]);
			if (v > maxAbs) { maxAbs = v; piv = r; }
		}
		if (maxAbs < 1e-12) return false;
		if (piv != col) {
			for (int c = 0; c < 8; ++c) { double tmp = a[col][c]; a[col][c] = a[piv][c]; a[piv][c] = tmp; }
		}
		double invDiag = 1.0 / a[col][col];
		for (int c = 0; c < 8; ++c) a[col][c] *= invDiag;
		for (int r = 0; r < 4; ++r) {
			if (r == col) continue;
			double f = a[r][col];
			if (f == 0.0) continue;
			for (int c = 0; c < 8; ++c) a[r][c] -= f * a[col][c];
		}
	}
	for (int r = 0; r < 4; ++r)
		for (int c = 0; c < 4; ++c)
			out[r * 4 + c] = a[r][c + 4];
	return true;
}

void D3D11Executor::RenderCsmShadowMaps(ID3D11DeviceContext *ctx, ID3D11DeviceContext1 *ctx1,
                                        const CsmCameraInput &cam, ExecuteResult &outRes)
{
	if (!ctx || m_csmDraws.empty() || !m_csmTex || !m_csmSrv || !m_csmDsv[0] || !m_csmDsv[1] || !m_csmDsv[2] ||
	    !m_csmInstVS || !m_csmCutoutPS || !m_csmRast || !m_csmDsState ||
	    !m_csmFrameCB || !m_csmDrawCB || !m_csmWorldBuf || !m_csmWorldSrv)
		return;

	// Extract camera world position & forward direction from D3D9 row-major View matrix
	const float *vm = cam.viewMat;
	const float camPos[3] = {
		-(vm[0] * vm[12] + vm[1] * vm[13] + vm[2] * vm[14]),
		-(vm[4] * vm[12] + vm[5] * vm[13] + vm[6] * vm[14]),
		-(vm[8] * vm[12] + vm[9] * vm[13] + vm[10] * vm[14]),
	};
	float camFwd[3] = { vm[2], vm[6], vm[10] };
	const float fwdLen = sqrtf(camFwd[0] * camFwd[0] + camFwd[1] * camFwd[1] + camFwd[2] * camFwd[2]);
	if (fwdLen > 1e-4f) { camFwd[0] /= fwdLen; camFwd[1] /= fwdLen; camFwd[2] /= fwdLen; }
	else { camFwd[0] = 0.0f; camFwd[1] = 1.0f; camFwd[2] = 0.0f; }

	// Sun direction (clamp minimum elevation to ~9 deg so sunset shadows stay long without infinite stretch)
	float sx = cam.sunDirWorld[0], sy = cam.sunDirWorld[1], sz = cam.sunDirWorld[2];
	if (sz < 0.16f) sz = 0.16f;
	const float sLen = sqrtf(sx * sx + sy * sy + sz * sz);
	if (sLen < 1e-4f) return;
	sx /= sLen; sy /= sLen; sz /= sLen;

	// Light ray direction (from sun into ground) & orthonormal basis (GTA:SA is Z-up)
	const float lDir[3] = { -sx, -sy, -sz };
	const bool useZUp = (fabsf(lDir[2]) < 0.99f);
	const float upRef[3] = { 0.0f, useZUp ? 0.0f : 1.0f, useZUp ? 1.0f : 0.0f };
	float lRight[3] = {
		upRef[1] * lDir[2] - upRef[2] * lDir[1],
		upRef[2] * lDir[0] - upRef[0] * lDir[2],
		upRef[0] * lDir[1] - upRef[1] * lDir[0],
	};
	const float rLen = sqrtf(lRight[0] * lRight[0] + lRight[1] * lRight[1] + lRight[2] * lRight[2]);
	if (rLen < 1e-4f) return;
	lRight[0] /= rLen; lRight[1] /= rLen; lRight[2] /= rLen;
	const float lUp[3] = {
		lDir[1] * lRight[2] - lDir[2] * lRight[1],
		lDir[2] * lRight[0] - lDir[0] * lRight[2],
		lDir[0] * lRight[1] - lDir[1] * lRight[0],
	};

	// Build texel-snapped orthographic cascade matrices (Trilogy CascadeDistributionExponent=1.75)
	// Sun: 3 cascades up to 155m; Moon: 2 cascades up to 85m (matches BP_Exterior_DL_Moon)
	const int numCasc = cam.isMoonLight ? 2 : 3;
	// Wide cascade spheres covering full 16:9 horizontal frustum + corners (no screen-edge shadow cutoffs!)
	const float kSunFwd[3]  = { 11.0f, 38.0f,  96.0f };
	const float kSunRad[3]  = { 26.0f, 76.0f, 190.0f };
	const float kMoonFwd[3] = { 13.0f, 46.0f,  90.0f };
	const float kMoonRad[3] = { 30.0f, 92.0f, 140.0f };
	const float *cFwd = cam.isMoonLight ? kMoonFwd : kSunFwd;
	const float *cRad = cam.isMoonLight ? kMoonRad : kSunRad;
	static constexpr float kZNear        = -180.0f;
	static constexpr float kZFar         =  220.0f;
	static constexpr float kInvZSpan     = 1.0f / (kZFar - kZNear);

	float lightVP[3][16] = {};
	for (int c = 0; c < numCasc; ++c) {
		const float center[3] = {
			camPos[0] + camFwd[0] * cFwd[c],
			camPos[1] + camFwd[1] * cFwd[c],
			camPos[2] + camFwd[2] * cFwd[c],
		};
		const float rad = cRad[c];
		const float texelWorld = (2.0f * rad) / (float)m_csmRes;
		outRes.csmWorldTexel[c] = texelWorld;

		const float dotR = center[0] * lRight[0] + center[1] * lRight[1] + center[2] * lRight[2];
		const float dotU = center[0] * lUp[0]    + center[1] * lUp[1]    + center[2] * lUp[2];
		const float dotD = center[0] * lDir[0]   + center[1] * lDir[1]   + center[2] * lDir[2];
		const float cx = floorf(dotR / texelWorld) * texelWorld;
		const float cy = floorf(dotU / texelWorld) * texelWorld;
		const float invR = 1.0f / rad;

		float *m = lightVP[c];
		m[0]  = lRight[0] * invR; m[1]  = lUp[0] * invR; m[2]  = lDir[0] * kInvZSpan; m[3]  = 0.0f;
		m[4]  = lRight[1] * invR; m[5]  = lUp[1] * invR; m[6]  = lDir[1] * kInvZSpan; m[7]  = 0.0f;
		m[8]  = lRight[2] * invR; m[9]  = lUp[2] * invR; m[10] = lDir[2] * kInvZSpan; m[11] = 0.0f;
		m[12] = -cx * invR;       m[13] = -cy * invR;    m[14] = -(dotD + kZNear) * kInvZSpan; m[15] = 1.0f;
		memcpy(outRes.csmLightVP[c], m, 64);
	}

	// Precompute T[c] = (inv(P) * inv(V)) * lightVP[c] in double precision for exact skinned-ped shadow reprojection
	bool hasSkinTransform = false;
	float skinT[3][16] = {};
	if (!m_csmSkinConsts.empty()) {
		double invP[16], invV[16], invVpD[16];
		bool okInv = false;
		if (m_hasExecSceneInvVP) {
			MatMul4x4_Double(m_execSceneInvP, m_execSceneInvV, invVpD);
			okInv = true;
		} else if (InvertSeparatedVP(cam.viewMat, cam.projMat, invP, invV)) {
			MatMul4x4_Double(invP, invV, invVpD);
			okInv = true;
		} else {
			double vpD[16];
			for (int k = 0; k < 16; ++k) vpD[k] = (double)cam.viewProj[k];
			okInv = Invert4x4DoubleCsm(vpD, invVpD);
		}
		if (okInv) {
			hasSkinTransform = true;
			for (int c = 0; c < numCasc; ++c) {
				for (int r = 0; r < 4; ++r) {
					for (int col = 0; col < 4; ++col) {
						double s = 0.0;
						for (int k = 0; k < 4; ++k) s += invVpD[r * 4 + k] * (double)lightVP[c][k * 4 + col];
						skinT[c][r * 4 + col] = (float)s;
					}
				}
			}
		}
	}

	// Single bulk upload of all FFP world matrices into StructuredBuffer
	if (!m_csmWorlds.empty()) {
		D3D11_MAPPED_SUBRESOURCE ms = {};
		if (SUCCEEDED(ctx->Map(m_csmWorldBuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
			memcpy(ms.pData, m_csmWorlds.data(), m_csmWorlds.size() * sizeof(float));
			ctx->Unmap(m_csmWorldBuf, 0);
		}
	}

	// Single bulk upload of all CsmDrawCB slices when D3D11.1 CB offsetting is available (1 Map for ALL draws!)
	const UINT drawCount = (m_csmDraws.size() > kCsmDrawCbMax) ? kCsmDrawCbMax : (UINT)m_csmDraws.size();
	const bool useCb1 = m_hasCbOffsetting && (ctx1 != nullptr);
	static bool s_loggedCsmFirst = false;
	static bool s_loggedCsmSkin = false;
	if (!s_loggedCsmFirst || !s_loggedCsmSkin) {
		UINT skinCnt = 0, cutCnt = 0;
		for (UINT di = 0; di < drawCount; ++di) {
			if (m_csmDraws[di].isSkinned) ++skinCnt;
			if (m_csmDraws[di].isCutout)  ++cutCnt;
		}
		if (!s_loggedCsmFirst) {
			s_loggedCsmFirst = true;
			Log("CSM first render: draws=%u (cutout=%u, skinned=%u) worlds=%u res=%u useCb1=%d",
			    drawCount, cutCnt, skinCnt, (UINT)(m_csmWorlds.size() / 16u), m_csmRes, useCb1 ? 1 : 0);
		}
		if (!s_loggedCsmSkin && skinCnt > 0) {
			s_loggedCsmSkin = true;
			Log("CSM skinned peds active: draws=%u (skinned=%u, hasSkinXform=%d)",
			    drawCount, skinCnt, hasSkinTransform ? 1 : 0);
		}
	}
	if (useCb1) {
		m_csmDrawCbStaging.assign((size_t)drawCount * 256u, 0);
		for (UINT di = 0; di < drawCount; ++di) {
			const CsmDrawItem &d = m_csmDraws[di];
			uint32_t *dst = reinterpret_cast<uint32_t *>(m_csmDrawCbStaging.data() + (size_t)di * 256u);
			dst[0] = d.baseWorld;
			dst[1] = d.alphaRefBits;
			dst[2] = d.isCutout ? 1u : 0u;
			dst[3] = 0u;
		}
		D3D11_MAPPED_SUBRESOURCE ms = {};
		if (SUCCEEDED(ctx->Map(m_csmDrawCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
			memcpy(ms.pData, m_csmDrawCbStaging.data(), m_csmDrawCbStaging.size());
			ctx->Unmap(m_csmDrawCB, 0);
		}
	}

	// Unbind main targets/SRVs cleanly before depth-only shadow pass
	ID3D11RenderTargetView *nullRtvs[5] = {};
	ID3D11ShaderResourceView *nullSrvs[16] = {};
	ctx->PSSetShaderResources(0, 16, nullSrvs);

	D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)m_csmRes, (float)m_csmRes, 0.0f, 1.0f };
	ctx->RSSetViewports(1, &vp);
	ctx->RSSetState(m_csmRast);
	ctx->OMSetDepthStencilState(m_csmDsState, 0);
	ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);

	UINT dummyStride = 16, dummyOff = 0;
	ctx->IASetVertexBuffers(15, 1, &m_dummyVB, &dummyStride, &dummyOff);
	ctx->VSSetShaderResources(0, 1, &m_csmWorldSrv);
	// Explicitly clear VS/PS/GS before the cascade loop so local curVS/curPS==nullptr caches always
	// match GPU state (when MSAA is OFF, ResolveMsaaTargets does not run and GTA:SA's last alpha-tested
	// FFP PS stayed bound, discarding all non-cutout/ped shadows against unbound null SRVs!).
	ctx->VSSetShader(nullptr, nullptr, 0);
	ctx->PSSetShader(nullptr, nullptr, 0);
	ctx->GSSetShader(nullptr, nullptr, 0);

	float skinScratch[256 * 4];

	ID3D11VertexShader       *curVS   = nullptr;
	ID3D11PixelShader        *curPS   = nullptr;
	ID3D11InputLayout        *curIL   = nullptr;
	ID3D11Buffer             *curVB   = nullptr;
	UINT                      curStr  = 0, curOff = 0xFFFFFFFFu;
	ID3D11Buffer             *curIB   = nullptr;
	DXGI_FORMAT               curIbF  = DXGI_FORMAT_UNKNOWN;
	D3D11_PRIMITIVE_TOPOLOGY  curTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
	ID3D11ShaderResourceView *curSrv  = nullptr;
	ID3D11SamplerState       *curSmp  = nullptr;

	for (int c = 0; c < numCasc; ++c) {
		ctx->ClearDepthStencilView(m_csmDsv[c], D3D11_CLEAR_DEPTH, 1.0f, 0);
		ctx->OMSetRenderTargets(0, nullptr, m_csmDsv[c]);

		D3D11_MAPPED_SUBRESOURCE ms = {};
		if (SUCCEEDED(ctx->Map(m_csmFrameCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
			memcpy(ms.pData, lightVP[c], 64);
			ctx->Unmap(m_csmFrameCB, 0);
		}
		ctx->VSSetConstantBuffers(0, 1, &m_csmFrameCB);
		bool curVsIsSkin = false;

		for (UINT di = 0; di < drawCount; ++di) {
			const CsmDrawItem &d = m_csmDraws[di];
			if (!d.il || !d.vb0 || !d.ib || d.indexCount == 0) continue;

			if (d.isSkinned) {
				if (!hasSkinTransform || !d.skinVS || d.skinConstCount < 4u || d.skinConstCount > 256u) continue;
				if (!m_customVsCB || !m_vsMetaCB) continue;
				const float *srcC = m_csmSkinConsts.data() + (size_t)d.skinConstOff * 4u;
				memcpy(skinScratch, srcC, (size_t)d.skinConstCount * 16u);
				// Patch c0..c3 = transpose(transpose(c0..c3) * inv(sceneVP) * lightVP[c])
				float mOrig[16], mNew[16];
				for (int r = 0; r < 4; ++r)
					for (int col = 0; col < 4; ++col)
						mOrig[r * 4 + col] = srcC[col * 4 + r];
				MatMul4x4_SSE2(mOrig, skinT[c], mNew);
				for (int r = 0; r < 4; ++r)
					for (int col = 0; col < 4; ++col)
						skinScratch[col * 4 + r] = mNew[r * 4 + col];

				if (SUCCEEDED(ctx->Map(m_customVsCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
					memcpy(ms.pData, skinScratch, (size_t)d.skinConstCount * 16u);
					ctx->Unmap(m_customVsCB, 0);
				}
				if (SUCCEEDED(ctx->Map(m_vsMetaCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
					auto *meta = (VsMetaCBData *)ms.pData;
					memset(meta, 0, sizeof(*meta));
					meta->vsMeta[0] = d.skinUbyte4Mask;
					meta->vsMeta[1] = d.skinShortMask;
					ctx->Unmap(m_vsMetaCB, 0);
				}
				ctx->VSSetConstantBuffers(0, 1, &m_customVsCB);
				ctx->VSSetConstantBuffers(12, 1, &m_vsMetaCB);
				curVsIsSkin = true;

				if (curVS != d.skinVS) { ctx->VSSetShader(d.skinVS, nullptr, 0); curVS = d.skinVS; }
				if (curPS != nullptr)  { ctx->PSSetShader(nullptr, nullptr, 0);  curPS = nullptr; }
			} else {
				if (curVsIsSkin) {
					ctx->VSSetConstantBuffers(0, 1, &m_csmFrameCB);
					curVsIsSkin = false;
				}
				if (curVS != m_csmInstVS) { ctx->VSSetShader(m_csmInstVS, nullptr, 0); curVS = m_csmInstVS; }
				if (useCb1) {
					const UINT firstC = di * 16u;
					const UINT numC = 16u;
					ctx1->VSSetConstantBuffers1(1, 1, &m_csmDrawCB, &firstC, &numC);
					if (d.isCutout) ctx1->PSSetConstantBuffers1(1, 1, &m_csmDrawCB, &firstC, &numC);
				} else {
					if (SUCCEEDED(ctx->Map(m_csmDrawCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
						uint32_t *dst = (uint32_t *)ms.pData;
						dst[0] = d.baseWorld; dst[1] = d.alphaRefBits; dst[2] = d.isCutout ? 1u : 0u; dst[3] = 0u;
						ctx->Unmap(m_csmDrawCB, 0);
					}
					ctx->VSSetConstantBuffers(1, 1, &m_csmDrawCB);
					if (d.isCutout) ctx->PSSetConstantBuffers(1, 1, &m_csmDrawCB);
				}
				ID3D11PixelShader *wantPS = d.isCutout ? m_csmCutoutPS : nullptr;
				if (curPS != wantPS) { ctx->PSSetShader(wantPS, nullptr, 0); curPS = wantPS; }
				if (d.isCutout) {
					if (curSrv != d.srv0) { ctx->PSSetShaderResources(0, 1, &d.srv0); curSrv = d.srv0; }
					ID3D11SamplerState *useSmp = d.smp0 ? d.smp0 : m_utilSmpLinear;
					if (curSmp != useSmp) { ctx->PSSetSamplers(0, 1, &useSmp); curSmp = useSmp; }
				}
			}

			if (curIL != d.il) { ctx->IASetInputLayout(d.il); curIL = d.il; }
			if (curVB != d.vb0 || curStr != d.vbStride || curOff != d.vbOff) {
				ctx->IASetVertexBuffers(0, 1, &d.vb0, &d.vbStride, &d.vbOff);
				curVB = d.vb0; curStr = d.vbStride; curOff = d.vbOff;
			}
			if (curIB != d.ib || curIbF != d.ibFmt) {
				ctx->IASetIndexBuffer(d.ib, d.ibFmt, 0);
				curIB = d.ib; curIbF = d.ibFmt;
			}
			if (curTopo != d.topo) { ctx->IASetPrimitiveTopology(d.topo); curTopo = d.topo; }

			if (!d.isSkinned)
				ctx->DrawIndexedInstanced(d.indexCount, d.instCount > 0u ? d.instCount : 1u, d.startIndex, d.baseVertex, 0);
			else
				ctx->DrawIndexed(d.indexCount, d.startIndex, d.baseVertex);
		}
	}

	ctx->OMSetRenderTargets(5, nullRtvs, nullptr);
	ctx->PSSetShaderResources(0, 1, nullSrvs);
	ctx->VSSetShaderResources(0, 1, nullSrvs);
	m_boundVsSrv0 = nullptr;

	outRes.csmSrv          = m_csmSrv;
	outRes.csmInvRes       = 1.0f / (float)m_csmRes;
	outRes.csmCascadeCount = numCasc;
	outRes.csmIsMoon       = cam.isMoonLight;
	if (cam.isMoonLight) {
		outRes.csmSplitDist[0] = 24.0f;
		outRes.csmSplitDist[1] = 85.0f;
		outRes.csmSplitDist[2] = 85.0f;
	} else {
		outRes.csmSplitDist[0] = 20.0f;
		outRes.csmSplitDist[1] = 66.0f;
		outRes.csmSplitDist[2] = 160.0f;
	}
	outRes.csmValid        = true;
}

void D3D11Executor::ReleasePlanarTargets()
{
	SafeRel(m_planarDsv);
	SafeRel(m_planarDepthTex);
	SafeRel(m_planarSrv);
	SafeRel(m_planarRtv);
	SafeRel(m_planarTex);
	m_planarW = m_planarH = 0;
}

bool D3D11Executor::EnsurePlanarTargets(UINT w, UINT h)
{
	if (w < 64u) w = 64u;
	if (h < 64u) h = 64u;
	if (m_planarTex && m_planarRtv && m_planarSrv && m_planarDsv && m_planarW == w && m_planarH == h)
		return true;
	ReleasePlanarTargets();

	D3D11_TEXTURE2D_DESC ctd = {};
	ctd.Width = w;
	ctd.Height = h;
	ctd.MipLevels = 1;
	ctd.ArraySize = 1;
	ctd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	ctd.SampleDesc.Count = 1;
	ctd.Usage = D3D11_USAGE_DEFAULT;
	ctd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
	if (FAILED(m_dev->CreateTexture2D(&ctd, nullptr, &m_planarTex)) || !m_planarTex ||
	    FAILED(m_dev->CreateRenderTargetView(m_planarTex, nullptr, &m_planarRtv)) || !m_planarRtv ||
	    FAILED(m_dev->CreateShaderResourceView(m_planarTex, nullptr, &m_planarSrv)) || !m_planarSrv) {
		ReleasePlanarTargets();
		return false;
	}

	D3D11_TEXTURE2D_DESC dtd = {};
	dtd.Width = w;
	dtd.Height = h;
	dtd.MipLevels = 1;
	dtd.ArraySize = 1;
	dtd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
	dtd.SampleDesc.Count = 1;
	dtd.Usage = D3D11_USAGE_DEFAULT;
	dtd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
	if (FAILED(m_dev->CreateTexture2D(&dtd, nullptr, &m_planarDepthTex)) || !m_planarDepthTex ||
	    FAILED(m_dev->CreateDepthStencilView(m_planarDepthTex, nullptr, &m_planarDsv)) || !m_planarDsv) {
		ReleasePlanarTargets();
		return false;
	}
	m_planarW = w;
	m_planarH = h;
	Log("Rain: true 3D planar world reflections ready (%ux%u, 0%% game CPU)", w, h);
	return true;
}

void D3D11Executor::RenderPlanarReflection(ID3D11DeviceContext *ctx, ID3D11DeviceContext1 *ctx1,
                                           const CsmCameraInput &cam, ExecuteResult &outRes)
{
	if (!ctx || m_csmDraws.empty() || !m_planarRtv || !m_planarDsv || !m_planarSrv ||
	    !m_planarVS || !m_planarPS || !m_planarRast || !m_csmDsState ||
	    !m_planarFrameCB || !m_planarDrawCB || !m_csmWorldBuf || !m_csmWorldSrv)
		return;

	// Exact algebraic planar mirror across Z = groundZ:
	// [x, y, z, 1] * M_mirror * sceneVP = [x, y, 2*groundZ - z, 1] * sceneVP
	// Every reflected world point above the road lands at the EXACT screen UV of the puddle pixel!
	float mirrorVP[16];
	const float twoZ = 2.0f * cam.planarGroundZ;
	for (int c = 0; c < 4; ++c) {
		mirrorVP[0 * 4 + c] =  cam.viewProj[0 * 4 + c];
		mirrorVP[1 * 4 + c] =  cam.viewProj[1 * 4 + c];
		mirrorVP[2 * 4 + c] = -cam.viewProj[2 * 4 + c];
		mirrorVP[3 * 4 + c] =  cam.viewProj[3 * 4 + c] + twoZ * cam.viewProj[2 * 4 + c];
	}

	const float *vm = cam.viewMat;
	const float camPos[3] = {
		-(vm[0] * vm[12] + vm[1] * vm[13] + vm[2] * vm[14]),
		-(vm[4] * vm[12] + vm[5] * vm[13] + vm[6] * vm[14]),
		-(vm[8] * vm[12] + vm[9] * vm[13] + vm[10] * vm[14]),
	};
	// Only render if camera is above the reflection plane
	if (camPos[2] <= cam.planarGroundZ + 0.15f)
		return;

	// Upload world matrices if CSM did not already upload them this frame
	if (!m_csmRecording && !m_csmWorlds.empty()) {
		D3D11_MAPPED_SUBRESOURCE ms = {};
		if (SUCCEEDED(ctx->Map(m_csmWorldBuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
			memcpy(ms.pData, m_csmWorlds.data(), m_csmWorlds.size() * sizeof(float));
			ctx->Unmap(m_csmWorldBuf, 0);
		}
	}

	struct PlanarFrameCBData {
		float mMirrorVP[16];
		float planeParams[4]; // x=groundZ, y=clipBias, z=fogStart, w=invFogSpan
		float fogColor[4];    // rgb=skyBot, a=fogStr
		float lightDirAmb[4]; // xyz=sunDir, w=ambientBase
		float camPosW[4];
	};
	static_assert(sizeof(PlanarFrameCBData) == 128, "PlanarFrameCBData must be 128 bytes");

	float sx = cam.sunDirWorld[0], sy = cam.sunDirWorld[1], sz = cam.sunDirWorld[2];
	const float sLen = sqrtf(sx * sx + sy * sy + sz * sz);
	if (sLen > 1e-4f) { sx /= sLen; sy /= sLen; sz /= sLen; }
	else { sx = 0.3f; sy = 0.5f; sz = 0.8f; }
	const float lightScale = (sz > 0.05f) ? (0.40f + 0.55f * (sz > 0.6f ? 0.6f : sz)) : 0.22f;

	{
		D3D11_MAPPED_SUBRESOURCE ms = {};
		if (SUCCEEDED(ctx->Map(m_planarFrameCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
			auto *fb = reinterpret_cast<PlanarFrameCBData *>(ms.pData);
			memcpy(fb->mMirrorVP, mirrorVP, 64);
			const float fogSpan = (cam.farZ > cam.fogStart + 25.0f) ? (cam.farZ - cam.fogStart) : 250.0f;
			fb->planeParams[0] = cam.planarGroundZ;
			fb->planeParams[1] = 0.10f; // cleanly clips road mesh itself & low curbs
			fb->planeParams[2] = cam.fogStart;
			fb->planeParams[3] = 1.0f / fogSpan;
			fb->fogColor[0] = cam.skyBot[0];
			fb->fogColor[1] = cam.skyBot[1];
			fb->fogColor[2] = cam.skyBot[2];
			fb->fogColor[3] = 0.50f;
			fb->lightDirAmb[0] = sx;
			fb->lightDirAmb[1] = sy;
			fb->lightDirAmb[2] = sz;
			fb->lightDirAmb[3] = lightScale;
			fb->camPosW[0] = camPos[0];
			fb->camPosW[1] = camPos[1];
			fb->camPosW[2] = camPos[2];
			fb->camPosW[3] = 0.0f;
			ctx->Unmap(m_planarFrameCB, 0);
		}
	}

	const UINT drawCount = (m_csmDraws.size() > kCsmDrawCbMax) ? kCsmDrawCbMax : (UINT)m_csmDraws.size();
	const bool useCb1 = m_hasCbOffsetting && (ctx1 != nullptr);
	if (useCb1) {
		m_planarDrawCbStaging.assign((size_t)drawCount * 256u, 0);
		for (UINT di = 0; di < drawCount; ++di) {
			const CsmDrawItem &d = m_csmDraws[di];
			uint8_t *base = m_planarDrawCbStaging.data() + (size_t)di * 256u;
			uint32_t *u = reinterpret_cast<uint32_t *>(base);
			u[0] = d.baseWorld;
			u[1] = d.alphaRefBits;
			u[2] = d.planarFlags;
			u[3] = 0u;
			memcpy(base + 16u, d.matDiff, 16u);
			memcpy(base + 32u, d.matEmis, 16u);
			memcpy(base + 48u, d.matAmb,  16u);
		}
		D3D11_MAPPED_SUBRESOURCE ms = {};
		if (SUCCEEDED(ctx->Map(m_planarDrawCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
			memcpy(ms.pData, m_planarDrawCbStaging.data(), m_planarDrawCbStaging.size());
			ctx->Unmap(m_planarDrawCB, 0);
		}
	}

	ID3D11RenderTargetView *nullRtvs[5] = {};
	ID3D11ShaderResourceView *nullSrvs[16] = {};
	ctx->PSSetShaderResources(0, 16, nullSrvs);

	const float clearCol[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	ctx->ClearRenderTargetView(m_planarRtv, clearCol);
	ctx->ClearDepthStencilView(m_planarDsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
	ctx->OMSetRenderTargets(1, &m_planarRtv, m_planarDsv);

	D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)m_planarW, (float)m_planarH, 0.0f, 1.0f };
	ctx->RSSetViewports(1, &vp);
	ctx->RSSetState(m_planarRast);
	ctx->OMSetDepthStencilState(m_csmDsState, 0);
	ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);

	UINT dummyStride = 16, dummyOff = 0;
	ctx->IASetVertexBuffers(15, 1, &m_dummyVB, &dummyStride, &dummyOff);
	ctx->VSSetShaderResources(0, 1, &m_csmWorldSrv);
	ctx->VSSetConstantBuffers(0, 1, &m_planarFrameCB);
	ctx->PSSetConstantBuffers(0, 1, &m_planarFrameCB);
	ctx->VSSetShader(m_planarVS, nullptr, 0);
	ctx->PSSetShader(m_planarPS, nullptr, 0);

	ID3D11InputLayout        *curIL   = nullptr;
	ID3D11Buffer             *curVB   = nullptr;
	UINT                      curStr  = 0, curOff = 0xFFFFFFFFu;
	ID3D11Buffer             *curIB   = nullptr;
	DXGI_FORMAT               curIbF  = DXGI_FORMAT_UNKNOWN;
	D3D11_PRIMITIVE_TOPOLOGY  curTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
	ID3D11ShaderResourceView *curSrv  = nullptr;
	ID3D11SamplerState       *curSmp  = nullptr;

	for (UINT di = 0; di < drawCount; ++di) {
		const CsmDrawItem &d = m_csmDraws[di];
		// Skip skinned peds here: custom skinVS lacks SV_ClipDistance0 and local player already has full-res actorReflection.
		if (d.isSkinned || !d.il || !d.vb0 || !d.ib || d.indexCount == 0) continue;

		if (useCb1) {
			const UINT firstC = di * 16u;
			const UINT numC = 16u;
			ctx1->VSSetConstantBuffers1(1, 1, &m_planarDrawCB, &firstC, &numC);
			ctx1->PSSetConstantBuffers1(1, 1, &m_planarDrawCB, &firstC, &numC);
		} else {
			D3D11_MAPPED_SUBRESOURCE ms = {};
			if (SUCCEEDED(ctx->Map(m_planarDrawCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
				uint8_t *base = (uint8_t *)ms.pData;
				uint32_t *u = reinterpret_cast<uint32_t *>(base);
				u[0] = d.baseWorld; u[1] = d.alphaRefBits; u[2] = d.planarFlags; u[3] = 0u;
				memcpy(base + 16u, d.matDiff, 16u);
				memcpy(base + 32u, d.matEmis, 16u);
				memcpy(base + 48u, d.matAmb,  16u);
				ctx->Unmap(m_planarDrawCB, 0);
			}
			ctx->VSSetConstantBuffers(1, 1, &m_planarDrawCB);
			ctx->PSSetConstantBuffers(1, 1, &m_planarDrawCB);
		}

		ID3D11ShaderResourceView *useSrv = d.srv0 ? d.srv0 : m_whiteSrv;
		if (curSrv != useSrv) { ctx->PSSetShaderResources(0, 1, &useSrv); curSrv = useSrv; }
		ID3D11SamplerState *useSmp = d.smp0 ? d.smp0 : m_utilSmpLinear;
		if (curSmp != useSmp) { ctx->PSSetSamplers(0, 1, &useSmp); curSmp = useSmp; }

		if (curIL != d.il) { ctx->IASetInputLayout(d.il); curIL = d.il; }
		if (curVB != d.vb0 || curStr != d.vbStride || curOff != d.vbOff) {
			ctx->IASetVertexBuffers(0, 1, &d.vb0, &d.vbStride, &d.vbOff);
			curVB = d.vb0; curStr = d.vbStride; curOff = d.vbOff;
		}
		if (curIB != d.ib || curIbF != d.ibFmt) {
			ctx->IASetIndexBuffer(d.ib, d.ibFmt, 0);
			curIB = d.ib; curIbF = d.ibFmt;
		}
		if (curTopo != d.topo) { ctx->IASetPrimitiveTopology(d.topo); curTopo = d.topo; }

		if (d.instCount > 1u)
			ctx->DrawIndexedInstanced(d.indexCount, d.instCount, d.startIndex, d.baseVertex, 0);
		else
			ctx->DrawIndexed(d.indexCount, d.startIndex, d.baseVertex);
	}

	ctx->OMSetRenderTargets(5, nullRtvs, nullptr);
	ctx->PSSetShaderResources(0, 1, nullSrvs);
	ctx->VSSetShaderResources(0, 1, nullSrvs);
	m_boundVsSrv0 = nullptr;

	outRes.planarSrv     = m_planarSrv;
	outRes.planarGroundZ = cam.planarGroundZ;
	outRes.planarValid   = true;
}

// ============================================================================
// Live 360 Dynamic HDR Cubemap (1 Face/Frame Amortized, 128x128 RGBA16F 8-Mip)
// & 1-Time GPU Auto-Generated Tangent-Space Normal + Roughness Maps
// ============================================================================

void D3D11Executor::ReleaseEnvCubeTargets()
{
	for (int f = 0; f < 6; ++f) SafeRel(m_envCubeFaceRtv[f]);
	SafeRel(m_envCubeSrv);
	SafeRel(m_envCubeTex);
	SafeRel(m_envCubeDsv);
	SafeRel(m_envCubeDepthTex);
	m_envCubeWarmed = false;
}

bool D3D11Executor::EnsureEnvCubeTargets()
{
	if (m_envCubeTex && m_envCubeSrv && m_envCubeDsv && m_envCubeFaceRtv[0])
		return true;
	ReleaseEnvCubeTargets();
	if (!m_dev) return false;

	D3D11_TEXTURE2D_DESC ctd = {};
	ctd.Width = kEnvCubeSize;
	ctd.Height = kEnvCubeSize;
	ctd.MipLevels = 0; // full 8-mip chain for hardware prefiltered Metallic Basecoat IBL!
	ctd.ArraySize = 6;
	ctd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
	ctd.SampleDesc.Count = 1;
	ctd.Usage = D3D11_USAGE_DEFAULT;
	ctd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
	ctd.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE | D3D11_RESOURCE_MISC_GENERATE_MIPS;
	if (FAILED(m_dev->CreateTexture2D(&ctd, nullptr, &m_envCubeTex)) || !m_envCubeTex) {
		ReleaseEnvCubeTargets();
		return false;
	}

	for (UINT f = 0; f < 6u; ++f) {
		D3D11_RENDER_TARGET_VIEW_DESC rvd = {};
		rvd.Format = ctd.Format;
		rvd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
		rvd.Texture2DArray.MipSlice = 0;
		rvd.Texture2DArray.FirstArraySlice = f;
		rvd.Texture2DArray.ArraySize = 1;
		if (FAILED(m_dev->CreateRenderTargetView(m_envCubeTex, &rvd, &m_envCubeFaceRtv[f])) || !m_envCubeFaceRtv[f]) {
			ReleaseEnvCubeTargets();
			return false;
		}
	}

	D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
	svd.Format = ctd.Format;
	svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
	svd.TextureCube.MostDetailedMip = 0;
	svd.TextureCube.MipLevels = (UINT)-1;
	if (FAILED(m_dev->CreateShaderResourceView(m_envCubeTex, &svd, &m_envCubeSrv)) || !m_envCubeSrv) {
		ReleaseEnvCubeTargets();
		return false;
	}

	D3D11_TEXTURE2D_DESC dtd = {};
	dtd.Width = kEnvCubeSize;
	dtd.Height = kEnvCubeSize;
	dtd.MipLevels = 1;
	dtd.ArraySize = 1;
	dtd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
	dtd.SampleDesc.Count = 1;
	dtd.Usage = D3D11_USAGE_DEFAULT;
	dtd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
	if (FAILED(m_dev->CreateTexture2D(&dtd, nullptr, &m_envCubeDepthTex)) || !m_envCubeDepthTex ||
	    FAILED(m_dev->CreateDepthStencilView(m_envCubeDepthTex, nullptr, &m_envCubeDsv)) || !m_envCubeDsv) {
		ReleaseEnvCubeTargets();
		return false;
	}

	m_envCubeWarmed = false;
	return true;
}

void D3D11Executor::RenderEnvCubemapFace(ID3D11DeviceContext *ctx, ID3D11DeviceContext1 *ctx1,
                                         const CsmCameraInput &cam, ExecuteResult &outRes)
{
	if (!m_envCubeSkyVS || !m_envCubeSkyPS || !m_envCubeWorldVS || !m_envCubeWorldPS ||
	    !m_envCubeFrameCB || !m_envCubeDrawCB || !m_envCubeRast || !m_csmWorldSrv)
		return;
	if (!EnsureEnvCubeTargets()) return;

	// Upload world matrix StructuredBuffer if CSM didn't already upload it this frame
	if (!outRes.csmValid && !m_csmWorlds.empty() && m_csmWorldBuf) {
		D3D11_MAPPED_SUBRESOURCE ms = {};
		if (SUCCEEDED(ctx->Map(m_csmWorldBuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
			memcpy(ms.pData, m_csmWorlds.data(), m_csmWorlds.size() * sizeof(float));
			ctx->Unmap(m_csmWorldBuf, 0);
		}
	}

	const UINT nDraws = (UINT)m_csmDraws.size();
	const UINT drawLimit = (nDraws < kCsmDrawCbMax) ? nDraws : kCsmDrawCbMax;
	if (m_hasCbOffsetting && ctx1 && drawLimit > 0u) {
		const size_t bytes = (size_t)drawLimit * 256u;
		if (m_envCubeDrawCbStaging.size() < bytes) m_envCubeDrawCbStaging.resize(bytes);
		memset(m_envCubeDrawCbStaging.data(), 0, bytes);
		for (UINT i = 0; i < drawLimit; ++i) {
			const CsmDrawItem &d = m_csmDraws[i];
			uint8_t *base = m_envCubeDrawCbStaging.data() + (size_t)i * 256u;
			uint32_t info[4] = { d.baseWorld, d.alphaRefBits, d.planarFlags, 0u };
			memcpy(base +  0u, info,      16u);
			memcpy(base + 16u, d.matDiff, 16u);
			memcpy(base + 32u, d.matEmis, 16u);
			memcpy(base + 48u, d.matAmb,  16u);
		}
		D3D11_MAPPED_SUBRESOURCE ms = {};
		if (SUCCEEDED(ctx->Map(m_envCubeDrawCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
			memcpy(ms.pData, m_envCubeDrawCbStaging.data(), bytes);
			ctx->Unmap(m_envCubeDrawCB, 0);
		}
	}

	// Render all 6 faces on first frame or after teleport (>40m), then 1 face/frame amortized (<0.15ms)!
	const float pdx = cam.probePos[0] - m_envCubeLastPos[0];
	const float pdy = cam.probePos[1] - m_envCubeLastPos[1];
	const float pdz = cam.probePos[2] - m_envCubeLastPos[2];
	const bool needAll6 = (!m_envCubeWarmed) || (pdx * pdx + pdy * pdy + pdz * pdz > 1600.0f);
	const UINT faceCount = needAll6 ? 6u : 1u;
	m_envCubeLastPos[0] = cam.probePos[0];
	m_envCubeLastPos[1] = cam.probePos[1];
	m_envCubeLastPos[2] = cam.probePos[2];

	// Exact verified GTA Z-up -> D3D11 Y-up TextureCube face bases (matches SampleLevel(float3(R.x, R.z, R.y))):
	// Each row: { right(3), up(3), look(3) } in GTA Z-up world coordinates
	static const float kFaceBasis[6][9] = {
		{  0.0f, -1.0f,  0.0f,   0.0f,  0.0f,  1.0f,   1.0f,  0.0f,  0.0f }, // +X (cube +cx = +gx)
		{  0.0f,  1.0f,  0.0f,   0.0f,  0.0f,  1.0f,  -1.0f,  0.0f,  0.0f }, // -X (cube -cx = -gx)
		{  1.0f,  0.0f,  0.0f,   0.0f, -1.0f,  0.0f,   0.0f,  0.0f,  1.0f }, // +Y (cube +cy = +gz sky!)
		{  1.0f,  0.0f,  0.0f,   0.0f,  1.0f,  0.0f,   0.0f,  0.0f, -1.0f }, // -Y (cube -cy = -gz ground!)
		{  1.0f,  0.0f,  0.0f,   0.0f,  0.0f,  1.0f,   0.0f,  1.0f,  0.0f }, // +Z (cube +cz = +gy)
		{ -1.0f,  0.0f,  0.0f,   0.0f,  0.0f,  1.0f,   0.0f, -1.0f,  0.0f }, // -Z (cube -cz = -gy)
	};

	const float nightBlend = (cam.clockHours < 5.0f || cam.clockHours >= 21.0f) ? 1.0f :
	                         ((cam.clockHours < 6.5f) ? (1.0f - (cam.clockHours - 5.0f) / 1.5f) :
	                          ((cam.clockHours >= 19.5f) ? ((cam.clockHours - 19.5f) / 1.5f) : 0.0f));
	const float dryF = 1.0f - ((cam.rain * 0.85f > 1.0f) ? 1.0f : (cam.rain * 0.85f < 0.0f ? 0.0f : cam.rain * 0.85f));
	auto srgbToLin = [](float c) -> float { return (c > 0.0f) ? powf(c, 2.2f) : 0.0f; };
	auto calRefl = [&](const float raw[3], float maxSat, float targetLuma, float outC[3]) {
		float r = srgbToLin(raw[0]), g = srgbToLin(raw[1]), b = srgbToLin(raw[2]);
		float luma = r * 0.2126f + g * 0.7152f + b * 0.0722f;
		float mx = (r > g) ? ((r > b) ? r : b) : ((g > b) ? g : b);
		float mn = (r < g) ? ((r < b) ? r : b) : ((g < b) ? g : b);
		float sat = (mx > 1e-4f) ? ((mx - mn) / mx) : 0.0f;
		float sc = (sat > maxSat) ? (maxSat / sat) : 1.0f;
		r = luma + (r - luma) * sc;
		g = luma + (g - luma) * sc;
		b = luma + (b - luma) * sc;
		float bl = r * 0.2126f + g * 0.7152f + b * 0.0722f;
		if (bl < 1e-3f) bl = 1e-3f;
		float dayC = 1.0f - nightBlend;
		float des = bl + ((bl + (targetLuma - bl) * 0.75f) - bl) * dayC;
		float mul = des / bl;
		if (mul < 0.35f) mul = 0.35f;
		if (mul > 1.85f) mul = 1.85f;
		outC[0] = r * mul; outC[1] = g * mul; outC[2] = b * mul;
	};
	float topCal[3], botCal[3];
	calRefl(cam.skyTop, 0.42f, 0.08f + 0.10f * dryF, topCal);
	calRefl(cam.skyBot, 0.28f, 0.14f + 0.28f * dryF, botCal);
	if (cam.rain > 0.05f) {
		const float rt = (cam.rain * 0.85f > 0.90f) ? 0.90f : (cam.rain * 0.85f);
		const float sTop[3] = { 0.068f * (1.0f - nightBlend) + 0.014f * nightBlend, 0.080f * (1.0f - nightBlend) + 0.018f * nightBlend, 0.098f * (1.0f - nightBlend) + 0.026f * nightBlend };
		const float sBot[3] = { 0.092f * (1.0f - nightBlend) + 0.020f * nightBlend, 0.106f * (1.0f - nightBlend) + 0.026f * nightBlend, 0.124f * (1.0f - nightBlend) + 0.036f * nightBlend };
		for (int i = 0; i < 3; ++i) {
			topCal[i] += (sTop[i] - topCal[i]) * rt;
			botCal[i] += (sBot[i] - botCal[i]) * rt;
		}
	}

	// Unbind SRVs before binding cubemap face RTV
	ID3D11ShaderResourceView *nullSrvs[16] = {};
	ctx->PSSetShaderResources(0, 16, nullSrvs);
	ctx->CSSetShaderResources(0, 16, nullSrvs);

	D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)kEnvCubeSize, (float)kEnvCubeSize, 0.0f, 1.0f };
	ctx->RSSetViewports(1, &vp);
	ctx->RSSetState(m_envCubeRast);
	ctx->OMSetBlendState(m_utilBlendAll, nullptr, 0xFFFFFFFFu);

	// CRITICAL: bind m_dummyVB to slot 15 for FFP InputLayouts whose meshes omit NORMAL0 / COLOR0 / TEXCOORD0!
	UINT dummyStride = 16, dummyOff = 0;
	ctx->IASetVertexBuffers(15, 1, &m_dummyVB, &dummyStride, &dummyOff);

	const float zn = 0.6f, zf = 240.0f;
	const float pA = zf / (zf - zn);
	const float pB = (-zn * zf) / (zf - zn);

	for (UINT pass = 0; pass < faceCount; ++pass) {
		const UINT face = needAll6 ? pass : (m_envCubeFace % 6u);
		const float *fb = kFaceBasis[face];
		const float rx = fb[0], ry = fb[1], rz = fb[2];
		const float ux = fb[3], uy = fb[4], uz = fb[5];
		const float lx = fb[6], ly = fb[7], lz = fb[8];
		const float px = cam.probePos[0], py = cam.probePos[1], pz = cam.probePos[2];

		// 90 deg FOV LH ViewProj = View * Proj (row-vector convention matching HLSL mul(v, mViewProj))
		const float tx = -(rx * px + ry * py + rz * pz);
		const float ty = -(ux * px + uy * py + uz * pz);
		const float tz = -(lx * px + ly * py + lz * pz);
		float vpMat[16] = {
			rx, ux, lx * pA, lx,
			ry, uy, ly * pA, ly,
			rz, uz, lz * pA, lz,
			tx, ty, tz * pA + pB, tz
		};
		// Camera-relative V_rot * P for sky clear ray reconstruction
		double vpRelD[16] = {
			rx, ux, lx * pA, lx,
			ry, uy, ly * pA, ly,
			rz, uz, lz * pA, lz,
			0.0, 0.0, pB, 0.0
		};
		double invVpRelD[16] = {};
		Invert4x4DoubleCsm(vpRelD, invVpRelD);
		float invVpRelF[16];
		for (int k = 0; k < 16; ++k) invVpRelF[k] = (float)invVpRelD[k];

		struct EnvFrameCB {
			float mViewProj[16];
			float mInvViewProj[16];
			float probePosMinDist[4];
			float sunDirNight[4];
			float skyTopCol[4];
			float skyBotCol[4];
		};
		EnvFrameCB fcb = {};
		memcpy(fcb.mViewProj, vpMat, 64);
		memcpy(fcb.mInvViewProj, invVpRelF, 64);
		fcb.probePosMinDist[0] = px; fcb.probePosMinDist[1] = py; fcb.probePosMinDist[2] = pz;
		fcb.probePosMinDist[3] = 3.2f * 3.2f; // cylindrical self-hull exclusion (keeps asphalt road & curbs beneath car!)
		fcb.sunDirNight[0] = cam.sunDirWorld[0]; fcb.sunDirNight[1] = cam.sunDirWorld[1];
		fcb.sunDirNight[2] = cam.sunDirWorld[2]; fcb.sunDirNight[3] = nightBlend;
		fcb.skyTopCol[0] = topCal[0]; fcb.skyTopCol[1] = topCal[1]; fcb.skyTopCol[2] = topCal[2]; fcb.skyTopCol[3] = cam.timeSec;
		fcb.skyBotCol[0] = botCal[0]; fcb.skyBotCol[1] = botCal[1]; fcb.skyBotCol[2] = botCal[2]; fcb.skyBotCol[3] = cam.rain;

		D3D11_MAPPED_SUBRESOURCE ms = {};
		if (SUCCEEDED(ctx->Map(m_envCubeFrameCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
			memcpy(ms.pData, &fcb, sizeof(fcb));
			ctx->Unmap(m_envCubeFrameCB, 0);
		}

		ctx->ClearDepthStencilView(m_envCubeDsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
		ctx->OMSetRenderTargets(1, &m_envCubeFaceRtv[face], m_envCubeDsv);
		ctx->VSSetConstantBuffers(0, 1, &m_envCubeFrameCB);
		ctx->PSSetConstantBuffers(0, 1, &m_envCubeFrameCB);

		// 1) Analytical HDR Sky + Horizon + Ground background pass
		ctx->OMSetDepthStencilState(m_utilDsOff, 0);
		ctx->IASetInputLayout(nullptr);
		ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx->VSSetShader(m_envCubeSkyVS, nullptr, 0);
		ctx->PSSetShader(m_envCubeSkyPS, nullptr, 0);
		ctx->Draw(3, 0);

		// 2) World geometry replay into this cubemap face
		ctx->OMSetDepthStencilState(m_csmDsState, 0);
		ctx->VSSetShader(m_envCubeWorldVS, nullptr, 0);
		ctx->PSSetShader(m_envCubeWorldPS, nullptr, 0);
		ctx->VSSetShaderResources(0, 1, &m_csmWorldSrv);

		ID3D11InputLayout *curIL = nullptr;
		ID3D11Buffer *curVB = nullptr, *curIB = nullptr;
		UINT curStr = 0, curOff = 0;
		DXGI_FORMAT curIbF = DXGI_FORMAT_UNKNOWN;
		D3D11_PRIMITIVE_TOPOLOGY curTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
		ID3D11ShaderResourceView *curSrv = nullptr;
		ID3D11SamplerState *curSmp = nullptr;

		for (UINT i = 0; i < drawLimit; ++i) {
			const CsmDrawItem &d = m_csmDraws[i];
			if (d.isSkinned || !d.il || !d.vb0 || !d.ib || d.indexCount == 0u) continue;
			if (m_hasCbOffsetting && ctx1) {
				const UINT firstC = i * 16u;
				const UINT numC   = 16u;
				ctx1->VSSetConstantBuffers1(1, 1, &m_envCubeDrawCB, &firstC, &numC);
				ctx1->PSSetConstantBuffers1(1, 1, &m_envCubeDrawCB, &firstC, &numC);
			} else {
				D3D11_MAPPED_SUBRESOURCE dms = {};
				if (SUCCEEDED(ctx->Map(m_envCubeDrawCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &dms))) {
					uint8_t *base = static_cast<uint8_t *>(dms.pData);
					uint32_t info[4] = { d.baseWorld, d.alphaRefBits, d.planarFlags, 0u };
					memcpy(base +  0u, info,      16u);
					memcpy(base + 16u, d.matDiff, 16u);
					memcpy(base + 32u, d.matEmis, 16u);
					memcpy(base + 48u, d.matAmb,  16u);
					ctx->Unmap(m_envCubeDrawCB, 0);
				}
				ctx->VSSetConstantBuffers(1, 1, &m_envCubeDrawCB);
				ctx->PSSetConstantBuffers(1, 1, &m_envCubeDrawCB);
			}
			ID3D11ShaderResourceView *useSrv = d.srv0 ? d.srv0 : m_whiteSrv;
			if (curSrv != useSrv) { ctx->PSSetShaderResources(1, 1, &useSrv); curSrv = useSrv; }
			ID3D11SamplerState *useSmp = d.smp0 ? d.smp0 : m_utilSmpLinear;
			if (curSmp != useSmp) { ctx->PSSetSamplers(0, 1, &useSmp); curSmp = useSmp; }
			if (curIL != d.il) { ctx->IASetInputLayout(d.il); curIL = d.il; }
			if (curVB != d.vb0 || curStr != d.vbStride || curOff != d.vbOff) {
				ctx->IASetVertexBuffers(0, 1, &d.vb0, &d.vbStride, &d.vbOff);
				curVB = d.vb0; curStr = d.vbStride; curOff = d.vbOff;
			}
			if (curIB != d.ib || curIbF != d.ibFmt) {
				ctx->IASetIndexBuffer(d.ib, d.ibFmt, 0);
				curIB = d.ib; curIbF = d.ibFmt;
			}
			if (curTopo != d.topo) { ctx->IASetPrimitiveTopology(d.topo); curTopo = d.topo; }
			ctx->DrawIndexedInstanced(d.indexCount, d.instCount > 0u ? d.instCount : 1u, d.startIndex, d.baseVertex, 0);
		}
	}

	ID3D11RenderTargetView *nullRtvs[5] = {};
	ctx->OMSetRenderTargets(5, nullRtvs, nullptr);
	ctx->PSSetShaderResources(0, 2, nullSrvs);
	ctx->VSSetShaderResources(0, 1, nullSrvs);
	m_boundVsSrv0 = nullptr;

	// Build hardware 8-mip prefiltered pyramid (mip 0..1 sharp ClearCoat/glass, mip 4..5 Metallic Basecoat IBL!)
	ctx->GenerateMips(m_envCubeSrv);
	ResetContextCache();
	m_envCubeFace = (m_envCubeFace + 1u) % 6u;
	m_envCubeWarmed = true;

	outRes.envCubeSrv   = m_envCubeSrv;
	outRes.envCubeValid = true;
}

void D3D11Executor::GeneratePendingAutoNormals(ID3D11DeviceContext *ctx)
{
	if (!ctx || !m_dev || !m_genPbrCS || !m_genPbrCB || !m_genPbrSmp || m_pendingNormGen.empty())
		return;

	ID3D11RenderTargetView *nullRtvs[5] = {};
	ctx->OMSetRenderTargets(5, nullRtvs, nullptr);
	ID3D11ShaderResourceView *nullSrvs[16] = {};
	ctx->PSSetShaderResources(0, 16, nullSrvs);

	ctx->CSSetShader(m_genPbrCS, nullptr, 0);
	ctx->CSSetSamplers(0, 1, &m_genPbrSmp);

	for (D11Texture9 *t : m_pendingNormGen) {
		if (!t || t->NormGenState() != 0u || !t->AllowAutoNormal() || !t->Srv()) continue;
		const UINT srcW = t->Width();
		const UINT srcH = t->Height();
		if (srcW < 32u || srcH < 32u || srcW > 2048u || srcH > 2048u) {
			t->SetNormGenState(2u);
			continue;
		}
		const UINT dstW = (srcW > 512u) ? 512u : srcW;
		const UINT dstH = (srcH > 512u) ? 512u : srcH;

		D3D11_TEXTURE2D_DESC td = {};
		td.Width = dstW;
		td.Height = dstH;
		td.MipLevels = 0; // full mip chain for shimmer-free distant walls!
		td.ArraySize = 1;
		td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		td.SampleDesc.Count = 1;
		td.Usage = D3D11_USAGE_DEFAULT;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET;
		td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;

		ID3D11Texture2D *nrTex = nullptr;
		ID3D11ShaderResourceView *nrSrv = nullptr;
		ID3D11UnorderedAccessView *nrUav = nullptr;
		if (FAILED(m_dev->CreateTexture2D(&td, nullptr, &nrTex)) || !nrTex) {
			t->SetNormGenState(2u);
			continue;
		}
		D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
		sd.Format = td.Format;
		sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		sd.Texture2D.MostDetailedMip = 0;
		sd.Texture2D.MipLevels = (UINT)-1;

		D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
		ud.Format = td.Format;
		ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
		ud.Texture2D.MipSlice = 0;

		if (FAILED(m_dev->CreateShaderResourceView(nrTex, &sd, &nrSrv)) || !nrSrv ||
		    FAILED(m_dev->CreateUnorderedAccessView(nrTex, &ud, &nrUav)) || !nrUav) {
			SafeRel(nrUav); SafeRel(nrSrv); SafeRel(nrTex);
			t->SetNormGenState(2u);
			continue;
		}

		struct GenPbrCBData {
			uint32_t dstW, dstH, matClass;
			float bumpScale;
		};
		GenPbrCBData gcb = { dstW, dstH, t->IsTexClassified() ? (uint32_t)t->TexMatClass() : 0u, 2.35f };
		D3D11_MAPPED_SUBRESOURCE ms = {};
		if (SUCCEEDED(ctx->Map(m_genPbrCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
			memcpy(ms.pData, &gcb, sizeof(gcb));
			ctx->Unmap(m_genPbrCB, 0);
		}

		ID3D11ShaderResourceView *srcSrv = t->Srv();
		ctx->CSSetConstantBuffers(0, 1, &m_genPbrCB);
		ctx->CSSetShaderResources(0, 1, &srcSrv);
		ctx->CSSetUnorderedAccessViews(0, 1, &nrUav, nullptr);
		ctx->Dispatch((dstW + 7u) / 8u, (dstH + 7u) / 8u, 1u);

		ID3D11UnorderedAccessView *nullUav = nullptr;
		ctx->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
		ctx->CSSetShaderResources(0, 1, nullSrvs);
		SafeRel(nrUav);

		// Generate full hardware mip chain so distant normal-mapped walls NEVER shimmer!
		ctx->GenerateMips(nrSrv);
		t->SetNormRoughRes(nrTex, nrSrv);
	}

	ctx->CSSetShader(nullptr, nullptr, 0);
	ResetContextCache();
	m_pendingNormGen.clear();
}

// ============================================================================
// Main Frame Entry Point: Two-Phase Execute()
// ============================================================================

ExecuteResult D3D11Executor::Execute(ID3D11DeviceContext *ctx, const FrameCmdBuffer &cmd, int profSlot,
                                     const CsmCameraInput *csmCam)
{
	ExecuteResult execRes = {};
	if (!ctx || cmd.Empty()) return execRes;

	ID3D11DeviceContext1 *ctx1 = nullptr;
	if (m_hasCbOffsetting)
		ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), (void **)&ctx1);

	m_csmDraws.clear();
	m_csmWorlds.clear();
	m_csmSkinConsts.clear();
	const bool isMidFlush = (profSlot <= -2);
	const int  resolvedSlot = (profSlot >= 0 && profSlot < 2) ? profSlot
	                        : (isMidFlush ? (-2 - profSlot)
	                        : ((m_curRtTex[0] && m_curRtTex[0] == m_slotColorTex[0]) ? 0
	                        : ((m_curRtTex[0] && m_curRtTex[0] == m_slotColorTex[1]) ? 1 : -1)));
	const bool isContinuation = (resolvedSlot >= 0 && resolvedSlot == m_midFrameActiveSlot);
	if (isMidFlush && resolvedSlot >= 0 && resolvedSlot < 2)
		m_midFrameActiveSlot = resolvedSlot;
	else if (!isMidFlush)
		m_midFrameActiveSlot = -1;

	m_csmSlot = profSlot;
	m_execCsmCam = csmCam;
	m_execResPtr = &execRes;
	m_execSlot = (resolvedSlot >= 0 && resolvedSlot < 2) ? resolvedSlot : -1;
	m_execFrontEnd = (csmCam != nullptr && csmCam->frontEnd);
	m_hasExecSceneInvVP = false;
	if (csmCam && csmCam->hasViewProj) {
		m_hasExecSceneInvVP = InvertSeparatedVP(csmCam->viewMat, csmCam->projMat, m_execSceneInvP, m_execSceneInvV);
	}

	if (!isContinuation) {
		m_repResolvedMsaa = false;
		m_repEverUsedMsaa = false;
		m_repSceneIntzDepth = nullptr;
		if (m_extIntzFramesLeft > 0) --m_extIntzFramesLeft;
	}
	m_msaaActive = (!m_execFrontEnd && m_extIntzFramesLeft == 0 && m_slotMsaaSamples > 1u && m_execSlot >= 0 && m_execSlot < 2 &&
	                m_slotMsaaColorTex[m_execSlot] != nullptr && m_slotMsaaColorRtv[m_execSlot] != nullptr &&
	                m_slotMsaaDepthDsv[m_execSlot] != nullptr &&
	                (!g_cfg.trilogyEnabled || (m_slotMsaaColorSrv[m_execSlot] != nullptr && m_slotColorRtv[m_execSlot] != nullptr &&
	                                           m_slotMsaaDepthSrv[m_execSlot] != nullptr && m_msaaResolvePS != nullptr &&
	                                           m_msaaResolveCB != nullptr && m_msaaResolveDs != nullptr)));
	execRes.msaaActive = m_msaaActive;

	if (csmCam && csmCam->jitterPhases > 0 && csmCam->renderW > 0 && csmCam->renderH > 0) {
		m_jitterPhase = (m_jitterPhase + 1u) % (uint32_t)csmCam->jitterPhases;
		m_execJitterActive = true;
		m_execJitterPxX  = HaltonSeq(m_jitterPhase + 1u, 2u) - 0.5f;
		m_execJitterPxY  = HaltonSeq(m_jitterPhase + 1u, 3u) - 0.5f;
		m_execJitterNdcX =  (2.0f * m_execJitterPxX) / (float)csmCam->renderW;
		m_execJitterNdcY = -(2.0f * m_execJitterPxY) / (float)csmCam->renderH;
	} else {
		m_execJitterActive = false;
		m_execJitterPxX = m_execJitterPxY = m_execJitterNdcX = m_execJitterNdcY = 0.0f;
	}
	m_dirtyFfpFrame = true;
	m_dirtyFfpDraw = true;
	m_dirtyVsMeta = true;

	const bool wantCsm = (csmCam != nullptr && !csmCam->frontEnd && csmCam->quality > 0 && csmCam->hasViewProj &&
	                      !csmCam->inInterior && csmCam->sunDirWorld[2] > 0.03f && csmCam->rain < 0.88f &&
	                      profSlot >= 0 && profSlot < 2 && m_csmInstVS && m_csmCutoutPS && m_csmWorldSrv);
	UINT csmRes = 1024u;
	if (csmCam) {
		if (csmCam->quality >= 4)      csmRes = 8192u;
		else if (csmCam->quality == 3) csmRes = 4096u;
		else if (csmCam->quality == 2) csmRes = 2048u;
	}
	if (!wantCsm && profSlot >= 0 && !m_execFrontEnd && (!g_cfg.trilogyEnabled || g_cfg.shadowsQuality == 0) && m_csmTex)
		ReleaseCsmTargets();
	m_csmRecording = wantCsm && EnsureCsmTargets(csmRes);

	const bool wantPlanar = (csmCam != nullptr && csmCam->planarEnabled && csmCam->hasViewProj &&
	                         !csmCam->inInterior && profSlot >= 0 && profSlot < 2 &&
	                         m_planarVS && m_planarPS && m_planarRast && m_csmWorldSrv);
	const UINT planarW = (csmCam && csmCam->renderW > 0) ? ((csmCam->renderW / 2u) > 320u ? (csmCam->renderW / 2u) : 320u) : 640u;
	const UINT planarH = (csmCam && csmCam->renderH > 0) ? ((csmCam->renderH / 2u) > 180u ? (csmCam->renderH / 2u) : 180u) : 360u;
	m_planarRecording = wantPlanar && EnsurePlanarTargets(planarW, planarH);
	const bool wantEnvCube = (csmCam != nullptr && csmCam->envCubeEnabled && csmCam->hasViewProj &&
	                          !csmCam->inInterior && !csmCam->frontEnd && profSlot >= 0 && profSlot < 2 &&
	                          m_envCubeSkyVS && m_envCubeWorldVS && m_csmWorldSrv);
	if (!wantEnvCube && profSlot >= 0 && !m_execFrontEnd && (!g_cfg.trilogyEnabled || !g_cfg.envCubemap) && m_envCubeTex)
		ReleaseEnvCubeTargets();
	m_envCubeRecording = wantEnvCube && EnsureEnvCubeTargets();
	m_worldRecActive = m_csmRecording || m_planarRecording || m_envCubeRecording;
	m_pendingNormGen.clear();

	m_after3dColor = nullptr;
	m_hudRtv = nullptr;
	m_hudCoverageValid = false;
	if (!isContinuation) {
		m_sawSnapshot = false;
		m_snapFlushedEarly = false;
		m_snapSlot = -1;
		m_snapOpIdx = (size_t)-1;
		m_post3dWroteColor = false;
		m_post3dWroteDepth = false;
		m_matTag = 0;
	}
	m_dirtyBlend = true;
	m_dirtyFfpPs = true;

	auto markPost3dDraw = [&]() {
		if (!m_sawSnapshot || m_snapSlot < 0 || m_snapSlot >= 2) return;
		if (m_curRtTex[0] == m_slotColorTex[m_snapSlot] && (m_rs[D3DRS_COLORWRITEENABLE] & 0x0Fu) != 0u)
			m_post3dWroteColor = true;
		if (m_curDsTex == m_slotDepthTex[m_snapSlot] &&
		    m_rs[D3DRS_ZENABLE] != D3DZB_FALSE && m_rs[D3DRS_ZWRITEENABLE] != 0u)
			m_post3dWroteDepth = true;
	};

	// Snapshot initial targets/viewport/scissor for Phase 2 before Phase 1 mutates m_cur*
	for (int r = 0; r < 4; ++r) { m_repRtv[r] = m_curRtv[r]; m_repRtTex[r] = m_curRtTex[r]; }
	m_repDsv = m_curDsv;
	m_repDsTex = m_curDsTex;
	m_repRtW = m_curRtW;
	m_repRtH = m_curRtH;
	m_repVp = m_curVp;
	m_repScissor = m_curScissor;
	m_repAfter3dColor = nullptr;
	m_repHudRtv = nullptr;
	m_repMatMaskRtv   = (g_cfg.trilogyEnabled && m_execSlot >= 0 && m_execSlot < 2 && !m_sawSnapshot) ? m_slotMatMaskRtv[m_execSlot] : nullptr;
	m_repMatMaskColor = (m_execSlot >= 0 && m_execSlot < 2 && !m_sawSnapshot) ? m_slotColorTex[m_execSlot]   : nullptr;
	if (!isContinuation) {
		if (m_msaaActive && m_slotMsaaMatMaskRtv[m_execSlot]) {
			const float zeroMask[4] = { 0.5f, 0.5f, 0.5f, 0.0f };
			ctx->ClearRenderTargetView(m_slotMsaaMatMaskRtv[m_execSlot], zeroMask);
		} else if (m_repMatMaskRtv) {
			const float zeroMask[4] = { 0.5f, 0.5f, 0.5f, 0.0f };
			ctx->ClearRenderTargetView(m_repMatMaskRtv, zeroMask);
		}
	}

	const bool prof = (profSlot >= 0 && ProfIsActive());
	const int64_t tExecStart = prof ? ProfQpcNow() : 0;
	uint32_t profDraws = 0, profUpBuf = 0, profUpTex = 0;
	m_profCbMaps = 0;
	m_profPsoCreates = 0;
	m_profActive = prof;
	m_profPedDraws = 0;
	m_profAlphaTestDraws = 0;
	m_profAlphaBlendDraws = 0;
	m_profZWriteOffDraws = 0;
	m_profInstBatches = 0;
	m_profInstInstances = 0;
	m_profFfpMaxLights = 0;
	ResetContextCache();
	BeginChunk();

	// Re-bind active targets, viewport, scissor at start of replay (D3D11Presenter touched m_ctx last frame)
	if (m_repRtv[0] || m_repDsv)
		BindReplayTargets(ctx);
	ApplyReplayViewportAndScissor(ctx);

	const uint8_t *ptr = cmd.CmdData();
	const uint8_t *end = ptr + cmd.CmdSize();
	const uint8_t *arena = cmd.ArenaData();

	while (ptr + sizeof(CmdHeader) <= end) {
		const auto *hdr = reinterpret_cast<const CmdHeader *>(ptr);
		const uint8_t *body = ptr + sizeof(CmdHeader);
		if (hdr->size < sizeof(CmdHeader) || ptr + hdr->size > end) break;

		switch (hdr->op) {
		case CmdOp::UploadBuffer: {
			const auto &p = *reinterpret_cast<const PayUploadBuffer *>(body);
			// m_2dBatch holds CPU vertex copies and never references game VBs/IBs;
			// only flush m_opaqueRun if it actually reads p.buf.
			if (OpaqueRunUsesBuf(p.buf))
				FlushOpaqueRun(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);
			ReplayOp op = {};
			op.kind = ReplayKind::UploadBuffer;
			op.u.upBuf = p;
			m_ops.push_back(op);
			break;
		}
		case CmdOp::UploadTex2D: {
			const auto &p = *reinterpret_cast<const PayUploadTex2D *>(body);
			if (OpaqueRunUsesTex(p.tex))
				FlushOpaqueRun(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);
			if (Batch2dUsesTex(p.tex))
				Flush2dBatch(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);
			ReplayOp op = {};
			op.kind = ReplayKind::UploadTex2D;
			op.u.upTex = p;
			m_ops.push_back(op);
			break;
		}
		case CmdOp::GenerateMips: {
			const auto &p = *reinterpret_cast<const PayGenerateMips *>(body);
			if (OpaqueRunUsesSrv(p.srv))
				FlushOpaqueRun(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);
			if (Batch2dUsesSrv(p.srv))
				Flush2dBatch(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);
			ReplayOp op = {};
			op.kind = ReplayKind::GenerateMips;
			op.u.genMips = p;
			m_ops.push_back(op);
			break;
		}
		case CmdOp::SetTargets: {
			FlushAllPending(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);
			const auto &p = *reinterpret_cast<const PaySetTargets *>(body);
			for (int r = 0; r < 4; ++r) {
				AssignRefDeferred(m_curRtv[r], p.rtv[r], m_deferredComRel);
				AssignRefDeferred(m_curRtTex[r], p.rtTex[r], m_deferredComRel);
			}
			AssignRefDeferred(m_curDsv, p.dsv, m_deferredComRel);
			AssignRefDeferred(m_curDsTex, p.dsTex, m_deferredComRel);
			m_curRtW = p.rtW ? p.rtW : 1u;
			m_curRtH = p.rtH ? p.rtH : 1u;
			m_dirtyBlend = true;
			if (m_msaaActive) m_dirtyFfpPs = true;
			if (m_execJitterActive) {
				m_dirtyFfpFrame = true;
				m_dirtyFfpDraw = true;
				m_dirtyVsMeta = true;
			}
			m_dirtySamplers = 0xFFFFu;
			ReplayOp op = {};
			op.kind = ReplayKind::SetTargets;
			op.u.targets = p;
			m_ops.push_back(op);
			break;
		}
		case CmdOp::SetViewport: {
			FlushAllPending(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);
			const auto &p = *reinterpret_cast<const PaySetViewport *>(body);
			m_curVp = p.vp;
			m_dirtyFfpFrame = true;
			m_dirtyVsMeta = true;
			ReplayOp op = {};
			op.kind = ReplayKind::SetViewport;
			op.u.vp = p;
			m_ops.push_back(op);
			break;
		}
		case CmdOp::SetScissor: {
			FlushAllPending(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);
			const auto &p = *reinterpret_cast<const PaySetScissor *>(body);
			m_curScissor = p.rc;
			ReplayOp op = {};
			op.kind = ReplayKind::SetScissor;
			op.u.scissor = p;
			m_ops.push_back(op);
			break;
		}
		case CmdOp::Clear: {
			FlushAllPending(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);
			const auto &p = *reinterpret_cast<const PayClear *>(body);
			const bool doColor = (p.flags & D3DCLEAR_TARGET) != 0 && m_curRtv[0] != nullptr;
			if (doColor && m_hudRtv && m_curRtTex[0] == m_after3dColor)
				m_hudCoverageValid = false;
			if (m_sawSnapshot && m_snapSlot >= 0 && m_snapSlot < 2) {
				if (doColor && m_curRtTex[0] == m_slotColorTex[m_snapSlot]) m_post3dWroteColor = true;
				if ((p.flags & (D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL)) != 0 && m_curDsTex == m_slotDepthTex[m_snapSlot])
					m_post3dWroteDepth = true;
			}
			ReplayOp op = {};
			op.kind = ReplayKind::Clear;
			op.u.clear = p;
			op.clearScissorEnable = (m_rs[D3DRS_SCISSORTESTENABLE] != 0);
			m_ops.push_back(op);
			break;
		}
		case CmdOp::StretchRect: {
			FlushAllPending(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);
			const auto &p = *reinterpret_cast<const PayStretchRect *>(body);
			if (m_hudRtv && p.dstTex == m_after3dColor)
				m_hudCoverageValid = false;
			if (m_sawSnapshot && m_snapSlot >= 0 && m_snapSlot < 2 && p.dstTex == m_slotColorTex[m_snapSlot])
				m_post3dWroteColor = true;
			ReplayOp op = {};
			op.kind = ReplayKind::StretchRect;
			op.u.stretch = p;
			m_ops.push_back(op);
			break;
		}
		case CmdOp::SetRS: {
			const auto &p = *reinterpret_cast<const PaySetRS *>(body);
			if (p.state < 256 && m_rs[p.state] != p.val) {
				m_rs[p.state] = p.val;
				switch (p.state) {
				case D3DRS_ALPHABLENDENABLE:
				case D3DRS_SRCBLEND: case D3DRS_DESTBLEND:
					m_dirtyBlend = true;
					m_dirtyFfpPs = true;
					m_dirtyPsMeta = true;
					break;
				case D3DRS_BLENDOP: case D3DRS_SEPARATEALPHABLENDENABLE:
				case D3DRS_SRCBLENDALPHA: case D3DRS_DESTBLENDALPHA: case D3DRS_BLENDOPALPHA:
				case D3DRS_BLENDFACTOR: case D3DRS_COLORWRITEENABLE:
				case D3DRS_COLORWRITEENABLE1: case D3DRS_COLORWRITEENABLE2: case D3DRS_COLORWRITEENABLE3:
					m_dirtyBlend = true; break;
				case D3DRS_ZENABLE:
					m_dirtyDepth = true;
					if (m_execJitterActive) m_dirtyFfpFrame = true;
					break;
				case D3DRS_ZWRITEENABLE:
					m_dirtyDepth = true; m_dirtyBlend = true;
					if (m_msaaActive) m_dirtyFfpPs = true;
					break;
				case D3DRS_ZFUNC:
				case D3DRS_STENCILENABLE: case D3DRS_STENCILFAIL: case D3DRS_STENCILZFAIL:
				case D3DRS_STENCILPASS: case D3DRS_STENCILFUNC: case D3DRS_STENCILREF:
				case D3DRS_STENCILMASK: case D3DRS_STENCILWRITEMASK: case D3DRS_TWOSIDEDSTENCILMODE:
				case D3DRS_CCW_STENCILFAIL: case D3DRS_CCW_STENCILZFAIL:
				case D3DRS_CCW_STENCILPASS: case D3DRS_CCW_STENCILFUNC:
					m_dirtyDepth = true; break;
				case D3DRS_CULLMODE:
					m_dirtyRast = true;
					if (m_msaaActive) { m_dirtyBlend = true; m_dirtyFfpPs = true; }
					break;
				case D3DRS_FILLMODE: case D3DRS_SCISSORTESTENABLE:
					m_dirtyRast = true; break;
				case D3DRS_DEPTHBIAS: case D3DRS_SLOPESCALEDEPTHBIAS:
					m_dirtyRast = true;
					if (m_msaaActive) { m_dirtyBlend = true; m_dirtyFfpPs = true; }
					break;
				case D3DRS_ALPHATESTENABLE: case D3DRS_ALPHAFUNC: case D3DRS_ALPHAREF:
					m_dirtyFfpPs = true; m_dirtyPsMeta = true;
					if (m_msaaActive) m_dirtyBlend = true;
					break;
				case D3DRS_TEXTUREFACTOR: case D3DRS_FOGCOLOR:
					m_dirtyFfpPs = true; m_dirtyPsMeta = true; break;
				case D3DRS_AMBIENT:
					m_dirtyFfpFrame = true; break;
				case D3DRS_FOGSTART: case D3DRS_FOGEND: case D3DRS_FOGDENSITY:
					m_dirtyFfpFrame = true; m_dirtyFfpPs = true; m_dirtyVsMeta = true; break;
				case D3DRS_FOGENABLE: case D3DRS_FOGTABLEMODE: case D3DRS_FOGVERTEXMODE:
				case D3DRS_SPECULARENABLE:
					m_dirtyFfpDraw = true; m_dirtyFfpPs = true; m_dirtyVsMeta = true; m_dirtyPsMeta = true;
					if ((m_matTag & 3u) == 1u) m_dirtyBlend = true;
					break;
				case D3DRS_LIGHTING:
					m_dirtyFfpFrame = true; m_dirtyFfpDraw = true; m_dirtyFfpPs = true; break;
				default:
					m_dirtyFfpDraw = true; break;
				}
			}
			break;
		}
		case CmdOp::SetTSS: {
			const auto &p = *reinterpret_cast<const PaySetTSS *>(body);
			if (p.stage < 8 && p.type < 36 && m_tss[p.stage][p.type] != p.val) {
				m_tss[p.stage][p.type] = p.val;
				if (p.type == D3DTSS_TEXCOORDINDEX || p.type == D3DTSS_TEXTURETRANSFORMFLAGS)
					m_dirtyFfpDraw = true;
				if (p.stage == 0 || p.stage == 1) m_dirtyBlend = true;
				m_dirtyFfpPs = true;
			}
			break;
		}
		case CmdOp::SetSampler: {
			const auto &p = *reinterpret_cast<const PaySetSampler *>(body);
			if (p.sampler < 16 && p.type < 16 && m_ss[p.sampler][p.type] != p.val) {
				m_ss[p.sampler][p.type] = p.val;
				m_dirtySamplers |= (1u << p.sampler);
			}
			break;
		}
		case CmdOp::SetTexture: {
			const auto &p = *reinterpret_cast<const PaySetTexture *>(body);
			if (p.stage < 16) {
				bool boundChanged = ((m_texSrv[p.stage] != nullptr) != (p.srv != nullptr));
				bool objChanged = (m_texObj[p.stage] != p.texObj);
				const bool wasRtOrDs = IsTexRtOrDepth(m_texObj[p.stage]);
				const bool nowRtOrDs = IsTexRtOrDepth(p.texObj);
				AssignRefDeferred(m_texRes[p.stage], p.tex, m_deferredComRel);
				AssignRefDeferred(m_texSrv[p.stage], p.srv, m_deferredComRel);
				AssignPrivRefDeferred(m_texObj[p.stage], p.texObj, m_deferredPrivRel);
				if (wasRtOrDs != nowRtOrDs) m_dirtySamplers |= (1u << p.stage);
				if ((boundChanged && p.stage < 4) || (objChanged && p.stage == 0)) m_dirtyFfpPs = true;
				if (objChanged && p.stage == 0) m_dirtyPsMeta = true;
				if (boundChanged && p.stage == 0 && m_msaaActive) m_dirtyBlend = true;
			}
			break;
		}
		case CmdOp::SetTransform: {
			const auto &p = *reinterpret_cast<const PaySetTransform *>(body);
			if (p.slot == 0) {
				memcpy(m_matView, p.m, 64);
				m_dirtyFfpFrame = true;
				m_dirtyFfpDraw = true;
				m_dirtyVsMeta = true;
				m_dirtyInvVP = true;
			} else if (p.slot == 1) {
				memcpy(m_matProj, p.m, 64);
				m_dirtyFfpFrame = true;
				m_dirtyFfpDraw = true;
				m_dirtyVsMeta = true;
				m_dirtyInvVP = true;
			} else if (p.slot >= 2 && p.slot <= 5) {
				memcpy(m_matTex[p.slot - 2], p.m, 64);
				m_dirtyFfpTex = true;
			} else if (p.slot == 6) {
				memcpy(m_matWorld, p.m, 64);
				m_worldIsIdentity = IsMatIdentity(m_matWorld);
				m_dirtyFfpDraw = true;
			}
			break;
		}
		case CmdOp::SetMaterial: {
			const float oldSpecMax = (std::max)({ m_mat.Specular.r, m_mat.Specular.g, m_mat.Specular.b });
			const bool oldGloss = (m_mat.Power >= 10.0f) && (oldSpecMax >= 0.12f);
			const bool oldTrans = (m_mat.Diffuse.a < 0.99f);
			m_mat = reinterpret_cast<const PaySetMaterial *>(body)->mat;
			m_dirtyFfpDraw = true;
			const float newSpecMax = (std::max)({ m_mat.Specular.r, m_mat.Specular.g, m_mat.Specular.b });
			const bool newGloss = (m_mat.Power >= 10.0f) && (newSpecMax >= 0.12f);
			const bool newTrans = (m_mat.Diffuse.a < 0.99f);
			if (newTrans != oldTrans) {
				m_dirtyBlend = true;
				m_dirtyFfpPs = true;
			} else if ((m_matTag & 3u) == 1u && (m_matTag & 8u) == 0u && newGloss != oldGloss) {
				m_dirtyFfpPs = true;
			}
			break;
		}
		case CmdOp::SetLight: {
			const auto &p = *reinterpret_cast<const PaySetLight *>(body);
			if (p.idx < 32) {
				m_lights[p.idx] = p.light;
				const D3DLIGHT9 &lt = p.light;
				GpuLightCB &gl = m_gpuLights[p.idx];
				gl.posType[0] = lt.Position.x; gl.posType[1] = lt.Position.y; gl.posType[2] = lt.Position.z;
				gl.posType[3] = (float)lt.Type;
				float dx = lt.Direction.x, dy = lt.Direction.y, dz = lt.Direction.z;
				float dl = sqrtf(dx * dx + dy * dy + dz * dz);
				if (dl > 1e-6f) { dx /= dl; dy /= dl; dz /= dl; } else { dx = 0.0f; dy = 0.0f; dz = 1.0f; }
				gl.dirRange[0] = dx; gl.dirRange[1] = dy; gl.dirRange[2] = dz; gl.dirRange[3] = lt.Range;
				gl.diffuse[0] = lt.Diffuse.r; gl.diffuse[1] = lt.Diffuse.g; gl.diffuse[2] = lt.Diffuse.b; gl.diffuse[3] = lt.Diffuse.a;
				gl.ambient[0] = lt.Ambient.r; gl.ambient[1] = lt.Ambient.g; gl.ambient[2] = lt.Ambient.b; gl.ambient[3] = lt.Ambient.a;
				gl.specular[0] = lt.Specular.r; gl.specular[1] = lt.Specular.g; gl.specular[2] = lt.Specular.b; gl.specular[3] = lt.Specular.a;
				gl.attenSpot[0] = lt.Attenuation0; gl.attenSpot[1] = lt.Attenuation1; gl.attenSpot[2] = lt.Attenuation2;
				gl.attenSpot[3] = cosf(lt.Phi * 0.5f);
				gl.spotExtra[0] = cosf(lt.Theta * 0.5f);
				gl.spotExtra[1] = lt.Falloff;
				gl.spotExtra[2] = gl.spotExtra[3] = 0.0f;
				m_dirtyFfpFrame = true;
			}
			break;
		}
		case CmdOp::LightEnable: {
			const auto &p = *reinterpret_cast<const PayLightEnable *>(body);
			if (p.idx < 32) {
				const bool en = (p.enable != 0);
				if (m_lightOn[p.idx] != en) {
					m_lightOn[p.idx] = en;
					m_dirtyFfpFrame = true;
					m_dirtyFfpDraw = true;
				}
			}
			break;
		}
		case CmdOp::SetVS: {
			const auto &p = *reinterpret_cast<const PaySetVS *>(body);
			if (m_vs != p.vs) {
				AssignPrivRefDeferred(m_vs, p.vs, m_deferredPrivRel);
				m_dirtyLayout = true;
				m_dirtyBatchLayout = true;
				m_dirtyBlend = true;
				m_dirtyRast = true;
				m_dirtyFfpPs = true;
				m_dirtyVsMeta = true;
				m_dirtyPsMeta = true;
				if (m_vs) m_dirtyCustomVsF = true;
				else { m_dirtyFfpFrame = true; m_dirtyFfpDraw = true; }
			}
			break;
		}
		case CmdOp::SetPS: {
			const auto &p = *reinterpret_cast<const PaySetPS *>(body);
			if (m_ps != p.ps) {
				const bool hadPs = (m_ps != nullptr);
				AssignPrivRefDeferred(m_ps, p.ps, m_deferredPrivRel);
				if (hadPs != (m_ps != nullptr)) m_dirtyBlend = true;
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
				m_hasNonZeroVsI = true;
				m_dirtyCustomVsI = true;
			}
			break;
		}
		case CmdOp::SetVSConstB: {
			const auto &p = *reinterpret_cast<const PaySetConstB *>(body);
			if (p.startReg < 16) {
				UINT n = (p.startReg + p.count > 16) ? (16 - p.startReg) : p.count;
				memcpy(m_vsConstB + p.startReg, arena + p.arenaOff, (size_t)n * 4u);
				m_hasNonZeroVsB = true;
				m_dirtyCustomVsB = true;
			}
			break;
		}
		case CmdOp::SetPSConstI: {
			const auto &p = *reinterpret_cast<const PaySetConstI *>(body);
			if (p.startReg < 16) {
				UINT n = (p.startReg + p.count > 16) ? (16 - p.startReg) : p.count;
				memcpy(m_psConstI[p.startReg], arena + p.arenaOff, (size_t)n * 16u);
				m_hasNonZeroPsI = true;
				m_dirtyCustomPsI = true;
			}
			break;
		}
		case CmdOp::SetPSConstB: {
			const auto &p = *reinterpret_cast<const PaySetConstB *>(body);
			if (p.startReg < 16) {
				UINT n = (p.startReg + p.count > 16) ? (16 - p.startReg) : p.count;
				memcpy(m_psConstB + p.startReg, arena + p.arenaOff, (size_t)n * 4u);
				m_hasNonZeroPsB = true;
				m_dirtyCustomPsB = true;
			}
			break;
		}
		case CmdOp::SetStream: {
			const auto &p = *reinterpret_cast<const PaySetStream *>(body);
			if (p.stream < 16) {
				AssignRefDeferred(m_streams[p.stream].vb, p.vb, m_deferredComRel);
				m_streams[p.stream].offset = p.offset;
				m_streams[p.stream].stride = p.stride;
			}
			break;
		}
		case CmdOp::SetIndices: {
			const auto &p = *reinterpret_cast<const PaySetIndices *>(body);
			AssignPrivRefDeferred(m_ibObj, p.ibObj, m_deferredPrivRel);
			AssignRefDeferred(m_ib, p.ib, m_deferredComRel);
			m_ibFmt = p.fmt; m_ibCpu = p.cpuIdx; m_ibBytes = p.ibBytes;
			break;
		}
		case CmdOp::SetVDecl: {
			const auto &p = *reinterpret_cast<const PaySetVDecl *>(body);
			if (m_vdecl != p.decl) {
				bool rhwChanged = ((m_vdecl && m_vdecl->IsRhw()) != (p.decl && p.decl->IsRhw()));
				AssignPrivRefDeferred(m_vdecl, p.decl, m_deferredPrivRel);
				m_dirtyLayout = true;
				m_dirtyBatchLayout = true;
				m_dirtyFfpDraw = true;
				m_dirtyVsMeta = true;
				if (rhwChanged) {
					m_dirtyRast = true;
					m_dirtyBlend = true;
					m_dirtyFfpPs = true;
					m_dirtySamplers = 0xFFFFu;
				}
			}
			break;
		}
		case CmdOp::DrawPrim: {
			const auto &p = *reinterpret_cast<const PayDrawPrim *>(body);
			if (p.primCount == 0) break;
			markPost3dDraw();
			FlushAllPending(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);
			if (m_cbStaging.size() + 12288u > m_cbRingCap)
				FlushChunk(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);

			DrawStatePacket pkt = {};
			CaptureDrawState(pkt, false);
			UINT vCnt = 0;
			pkt.topo = MapTopology(p.type, vCnt, p.primCount);
			ReplayOp op = {};
			if (p.type == D3DPT_TRIANGLEFAN) {
				UINT prims = (p.primCount > kFanMaxPrims) ? kFanMaxPrims : p.primCount;
				pkt.ib = m_fanIB;
				pkt.ibFmt = DXGI_FORMAT_R32_UINT;
				pkt.ibOff = 0;
				op.kind = ReplayKind::DrawIndexed;
				op.u.draw.drawStateIdx = (UINT)m_drawStates.size();
				op.u.draw.count = prims * 3u;
				op.u.draw.start = 0;
				op.u.draw.baseVertex = (INT)p.startVertex;
			} else {
				op.kind = ReplayKind::Draw;
				op.u.draw.drawStateIdx = (UINT)m_drawStates.size();
				op.u.draw.count = vCnt;
				op.u.draw.start = p.startVertex;
			}
			m_drawStates.push_back(pkt);
			m_ops.push_back(op);
			break;
		}
		case CmdOp::DrawIndexed: {
			const auto &p = *reinterpret_cast<const PayDrawIndexed *>(body);
			if (p.primCount == 0 || !m_ib) break;
			markPost3dDraw();
			if (m_2dBatch.active) Flush2dBatch(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);

			if (TryAppendOpaque3D(p, ctx, ctx1, arena, profDraws, profUpBuf, profUpTex))
				break;

			// Strictly opaque Z-writing custom-VS draws (e.g. skinned GTA:SA peds/players) are order-independent
			// under hardware Z-test when BucketSort is enabled; in OrderSafe mode flush OpaqueRun to keep strict 1:1 order.
			const bool opaqueCustomPass =
				g_cfg.dbgBucketSort &&
				!m_opaqueRun.empty() && m_curDsv && !(m_hudRtv && m_curRtTex[0] == m_after3dColor) &&
				p.type != D3DPT_TRIANGLEFAN &&
				m_rs[D3DRS_ZENABLE] != D3DZB_FALSE && m_rs[D3DRS_ZWRITEENABLE] != 0 &&
				(m_rs[D3DRS_ZFUNC] == D3DCMP_LESSEQUAL || m_rs[D3DRS_ZFUNC] == D3DCMP_LESS) &&
				m_rs[D3DRS_ALPHABLENDENABLE] == 0 && m_rs[D3DRS_STENCILENABLE] == 0 &&
				m_rs[D3DRS_FILLMODE] == D3DFILL_SOLID && (m_rs[D3DRS_COLORWRITEENABLE] & 0x07u) == 0x07u &&
				m_rs[D3DRS_DEPTHBIAS] == 0 && m_rs[D3DRS_SLOPESCALEDEPTHBIAS] == 0;
			if (!m_opaqueRun.empty() && !opaqueCustomPass)
				FlushOpaqueRun(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);

			if (m_profActive && !m_sawSnapshot && (!m_vdecl || !m_vdecl->IsRhw())) {
				if (m_vs != nullptr) ++m_profPedDraws;
				if (m_rs[D3DRS_ALPHATESTENABLE] != 0 && m_rs[D3DRS_ALPHAFUNC] != D3DCMP_ALWAYS) ++m_profAlphaTestDraws;
				if (m_rs[D3DRS_ALPHABLENDENABLE] != 0) ++m_profAlphaBlendDraws;
				if (m_rs[D3DRS_ZWRITEENABLE] == 0) ++m_profZWriteOffDraws;
				if (m_rs[D3DRS_LIGHTING]) {
					uint32_t nl = 0;
					for (int li = 0; li < 8; ++li) if (m_lightOn[li]) ++nl;
					if (nl > m_profFfpMaxLights) m_profFfpMaxLights = nl;
				}
			}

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

				const UINT fanBytes = p.primCount * 3u * (is32 ? 4u : 2u);
				if (m_cbStaging.size() + 12288u > m_cbRingCap || m_ibCursor + fanBytes + 32u > m_ringIbCap) {
					FlushChunk(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);
					if (fanBytes + 32u > m_ringIbCap && !GrowRingIB(fanBytes + 32u)) break;
				}

				UINT ibOff = ~0u;
				if (is32) {
					m_fanScratch32.resize((size_t)p.primCount * 3u);
					const auto *src = reinterpret_cast<const uint32_t *>(fanBase);
					for (UINT t = 0; t < p.primCount; ++t) {
						m_fanScratch32[t * 3 + 0] = src[0];
						m_fanScratch32[t * 3 + 1] = src[t + 1];
						m_fanScratch32[t * 3 + 2] = src[t + 2];
					}
					ibOff = AllocStagingIB(m_fanScratch32.data(), (UINT)(m_fanScratch32.size() * 4u));
				} else {
					m_fanScratch16.resize((size_t)p.primCount * 3u);
					const auto *src = reinterpret_cast<const uint16_t *>(fanBase);
					for (UINT t = 0; t < p.primCount; ++t) {
						m_fanScratch16[t * 3 + 0] = src[0];
						m_fanScratch16[t * 3 + 1] = src[t + 1];
						m_fanScratch16[t * 3 + 2] = src[t + 2];
					}
					ibOff = AllocStagingIB(m_fanScratch16.data(), (UINT)(m_fanScratch16.size() * 2u));
				}
				if (ibOff == ~0u) break;

				DrawStatePacket pkt = {};
				CaptureDrawState(pkt, false);
				pkt.ib = m_ringIB;
				pkt.ibFmt = is32 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT;
				pkt.ibOff = ibOff;
				pkt.topo = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
				ReplayOp op = {};
				op.kind = ReplayKind::DrawIndexed;
				op.u.draw.drawStateIdx = (UINT)m_drawStates.size();
				op.u.draw.count = p.primCount * 3u;
				op.u.draw.start = 0;
				op.u.draw.baseVertex = p.baseVertex;
				m_drawStates.push_back(pkt);
				m_ops.push_back(op);
			} else {
				if (m_cbStaging.size() + 12288u > m_cbRingCap) {
					if (!m_opaqueRun.empty()) FlushOpaqueRun(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);
					FlushChunk(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);
				}

				DrawStatePacket pkt = {};
				CaptureDrawState(pkt, false);
				UINT iCnt = 0;
				pkt.topo = MapTopology(p.type, iCnt, p.primCount);
				pkt.ib = m_ib;
				pkt.ibFmt = m_ibFmt;
				pkt.ibOff = 0;
				ReplayOp op = {};
				op.kind = ReplayKind::DrawIndexed;
				op.u.draw.drawStateIdx = (UINT)m_drawStates.size();
				op.u.draw.count = iCnt;
				op.u.draw.start = p.startIndex;
				op.u.draw.baseVertex = p.baseVertex;
				m_drawStates.push_back(pkt);
				m_ops.push_back(op);

				// Record skinned peds / static custom-VS world meshes / non-batched opaque 3D draws + alpha-blended/cutout world objects into CSM!
				// Always include truly skinned meshes (usesRelativeConst) even if custom HD ped skins enable ALPHABLEND without ALPHATEST.
				// Note: GTA:SA DefinedState() sets ALPHAREF=2 and CVisibilityPlugins::RenderFadingEntities sets ALPHAREF=0 (and mods like
				// vsettings/DualPass keep ALPHAREF=0..2), while CCustomBuildingDNPipeline enables ALPHABLEND on any mesh with vertexAlpha
				// or texture alpha (lamp posts, palm trees, trees, fences, sign boards). Never require ALPHAREF >= 16 here — ps_csm_cutout
				// and envcube clip at >= 0.25 so transparent edges/decals discard cleanly while solid trunks/poles/foliage cast crisp shadows!
				const bool hasCustomVs4 = (m_vs != nullptr && m_vs->Compiled().vs &&
				                           m_vs->Compiled().maxConstF >= 4u &&
				                           m_rs[D3DRS_DESTBLEND] != D3DBLEND_ONE);
				const bool isSkinnedDraw = hasCustomVs4 && m_vs->Compiled().usesRelativeConst;
				const bool isStaticCustomVs = hasCustomVs4 && !m_vs->Compiled().usesRelativeConst;
				const bool usesMatAlpha = (m_rs[D3DRS_LIGHTING] != 0) &&
				                          (m_rs[D3DRS_COLORVERTEX] == 0 || (m_rs[D3DRS_DIFFUSEMATERIALSOURCE] & 3u) == D3DMCS_MATERIAL);
				const bool isAlphaBlendCaster = (m_rs[D3DRS_ALPHABLENDENABLE] != 0 &&
				                                 m_rs[D3DRS_DESTBLEND] != D3DBLEND_ONE &&
				                                 m_rs[D3DRS_SRCBLEND] != D3DBLEND_ZERO &&
				                                 m_rs[D3DRS_DESTBLEND] != D3DBLEND_SRCCOLOR &&
				                                 (!usesMatAlpha || m_mat.Diffuse.a >= 0.65f) &&
				                                 (m_matTag & 3u) != 1u);
				if (m_worldRecActive && !m_sawSnapshot && m_csmSlot >= 0 && m_csmSlot < 2 &&
				    m_curRtTex[0] == m_slotColorTex[m_csmSlot] && m_curDsv && iCnt > 0 &&
				    (m_matTag & 3u) != 3u &&
				    m_rs[D3DRS_ZENABLE] != D3DZB_FALSE && m_rs[D3DRS_ZWRITEENABLE] != 0 &&
				    (m_rs[D3DRS_ALPHABLENDENABLE] == 0 || isAlphaBlendCaster || isSkinnedDraw) &&
				    m_rs[D3DRS_FILLMODE] == D3DFILL_SOLID &&
				    (m_rs[D3DRS_COLORWRITEENABLE] & 0x07u) == 0x07u &&
				    m_csmDraws.size() < kCsmDrawCbMax && pkt.streamCount >= 1 && pkt.vbs[0]) {
					if (hasCustomVs4 && !m_hasExecSceneInvVP) {
						EnsureCachedInvVP();
					}
					const bool hasInvVP = m_hasExecSceneInvVP || m_hasCachedInvVP;
					const double *invP = m_hasExecSceneInvVP ? m_execSceneInvP : m_cachedInvP;
					const double *invV = m_hasExecSceneInvVP ? m_execSceneInvV : m_cachedInvV;
					float recWorld[16];
					if (isSkinnedDraw) {
						const bool validSkinWorld = !hasInvVP || RecoverCustomVsWorldMatrix(m_vsConstF, invP, invV, recWorld);
						const bool needInline = (m_vs->Compiled().usesRelativeConst && !m_vs->Compiled().inlineConsts.empty());
						const UINT nConst = needInline ? 256u : m_vs->Compiled().maxConstF;
						const UINT offF4 = (UINT)(m_csmSkinConsts.size() / 4u);
						if (validSkinWorld && (size_t)(offF4 + nConst) <= 256u * 256u) {
							m_csmSkinConsts.resize((size_t)(offF4 + nConst) * 4u);
							float *dstC = m_csmSkinConsts.data() + (size_t)offF4 * 4u;
							memcpy(dstC, m_vsConstF, (size_t)nConst * 16u);
							if (needInline) {
								for (const auto &ic : m_vs->Compiled().inlineConsts) {
									if (ic.regIndex < nConst) memcpy(dstC + (size_t)ic.regIndex * 4u, ic.val, 16);
								}
							}
							const bool hasAlphaTest = (m_rs[D3DRS_ALPHATESTENABLE] != 0 && m_rs[D3DRS_ALPHAFUNC] != D3DCMP_ALWAYS);
							const bool isCut = ((m_rs[D3DRS_ALPHABLENDENABLE] != 0 || hasAlphaTest) && pkt.srv[0] != nullptr);
							float aRefF = hasAlphaTest ? ((float)(m_rs[D3DRS_ALPHAREF] & 0xFFu) * (1.0f / 255.0f)) : 0.25f;
							if (m_rs[D3DRS_ALPHABLENDENABLE] != 0 && aRefF < 0.25f) aRefF = 0.25f;
							uint32_t aRefBits = 0; memcpy(&aRefBits, &aRefF, 4);
							CsmDrawItem cd = {};
							cd.il             = pkt.il;
							cd.vb0            = pkt.vbs[0];
							cd.vbStride       = pkt.vbStrides[0];
							cd.vbOff          = pkt.vbOffsets[0];
							cd.ib             = pkt.ib;
							cd.ibFmt          = pkt.ibFmt;
							cd.topo           = pkt.topo;
							cd.indexCount     = iCnt;
							cd.startIndex     = p.startIndex;
							cd.baseVertex     = p.baseVertex;
							cd.srv0           = pkt.srv[0];
							cd.smp0           = pkt.smp[0];
							cd.alphaRefBits   = aRefBits;
							cd.isCutout       = isCut;
							cd.planarFlags    = (cd.srv0 ? 1u : 0u) | (isCut ? 2u : 0u);
							cd.isSkinned      = true;
							cd.skinVS         = m_vs->Compiled().vs;
							cd.skinConstOff   = offF4;
							cd.skinConstCount = nConst;
							cd.skinUbyte4Mask = m_vdecl ? m_vdecl->ComputeUbyte4Mask(m_vs->Compiled().vsInputs) : 0u;
							cd.skinShortMask  = m_vdecl ? m_vdecl->ComputeShortMask(m_vs->Compiled().vsInputs) : 0u;
							m_csmDraws.push_back(cd);
						}
					} else if ((m_vs == nullptr || (isStaticCustomVs && hasInvVP && RecoverCustomVsWorldMatrix(m_vsConstF, invP, invV, recWorld))) &&
					           m_vdecl && !m_vdecl->IsRhw() && m_vdecl->IsSingleStream0() &&
					           (m_csmWorlds.size() / 16u) + 1u <= kCsmMaxWorlds) {
						ID3D11InputLayout *csmIl = isStaticCustomVs ? ResolveInputLayout(false, true) : pkt.il;
						if (csmIl) {
							const UINT baseW = (UINT)(m_csmWorlds.size() / 16u);
							m_csmWorlds.resize((size_t)(baseW + 1u) * 16u);
							memcpy(m_csmWorlds.data() + (size_t)baseW * 16u, isStaticCustomVs ? recWorld : m_matWorld, 64);
							const bool hasAlphaTest = (m_rs[D3DRS_ALPHATESTENABLE] != 0 && m_rs[D3DRS_ALPHAFUNC] != D3DCMP_ALWAYS);
							const bool isCut = ((m_rs[D3DRS_ALPHABLENDENABLE] != 0 || hasAlphaTest) && pkt.srv[0] != nullptr);
							float aRefF = hasAlphaTest ? ((float)(m_rs[D3DRS_ALPHAREF] & 0xFFu) * (1.0f / 255.0f)) : 0.25f;
							if (m_rs[D3DRS_ALPHABLENDENABLE] != 0 && aRefF < 0.25f) aRefF = 0.25f;
							uint32_t aRefBits = 0; memcpy(&aRefBits, &aRefF, 4);
							CsmDrawItem cd = {};
							cd.il           = csmIl;
							cd.vb0          = pkt.vbs[0];
							cd.vbStride     = pkt.vbStrides[0];
							cd.vbOff        = pkt.vbOffsets[0];
							cd.ib           = pkt.ib;
							cd.ibFmt        = pkt.ibFmt;
							cd.topo         = pkt.topo;
							cd.indexCount   = iCnt;
							cd.startIndex   = p.startIndex;
							cd.baseVertex   = p.baseVertex;
							cd.baseWorld    = baseW;
							cd.instCount    = 1;
							cd.isCutout     = isCut;
							cd.srv0         = pkt.srv[0];
							cd.smp0         = pkt.smp[0];
							cd.alphaRefBits = aRefBits;
							const uint32_t attrMask = m_vdecl->FfpAttrMask();
							const bool colorVert = (m_rs[D3DRS_COLORVERTEX] != 0);
							const DWORD diffSrc  = m_rs[D3DRS_DIFFUSEMATERIALSOURCE] & 3u;
							const DWORD ambSrc   = m_rs[D3DRS_AMBIENTMATERIALSOURCE] & 3u;
							const DWORD emisSrc  = m_rs[D3DRS_EMISSIVEMATERIALSOURCE] & 3u;
							uint32_t pf = 0u;
							if (cd.srv0 != nullptr)          pf |= (1u << 0);
							if (isCut)                       pf |= (1u << 1);
							if (attrMask & (1u << 1))        pf |= (1u << 2); // kAttrDiffuse
							if (m_rs[D3DRS_LIGHTING] != 0)   pf |= (1u << 3); // kStateLighting
							if (attrMask & (1u << 0))        pf |= (1u << 4); // kAttrNormal
							if (colorVert && diffSrc == 1u)  pf |= (1u << 5); // kPlanarDiffVert
							if (colorVert && emisSrc == 1u)  pf |= (1u << 6); // kPlanarEmisVert
							if (!colorVert || emisSrc == 0u) pf |= (1u << 7); // kPlanarEmisMat
							if (colorVert && ambSrc == 1u)   pf |= (1u << 8); // kPlanarAmbVert
							cd.planarFlags = pf;
							cd.matDiff[0] = m_mat.Diffuse.r; cd.matDiff[1] = m_mat.Diffuse.g; cd.matDiff[2] = m_mat.Diffuse.b; cd.matDiff[3] = m_mat.Diffuse.a;
							cd.matEmis[0] = m_mat.Emissive.r; cd.matEmis[1] = m_mat.Emissive.g; cd.matEmis[2] = m_mat.Emissive.b; cd.matEmis[3] = m_mat.Emissive.a;
							float gAmb[4] = {};
							UnpackD3DColor(m_rs[D3DRS_AMBIENT], gAmb);
							cd.matAmb[0] = m_mat.Ambient.r * gAmb[0];
							cd.matAmb[1] = m_mat.Ambient.g * gAmb[1];
							cd.matAmb[2] = m_mat.Ambient.b * gAmb[2];
							cd.matAmb[3] = 1.0f;
							m_csmDraws.push_back(cd);
						}
					}
				}
			}
			break;
		}
		case CmdOp::DrawUP: {
			const auto &p = *reinterpret_cast<const PayDrawUP *>(body);
			if (p.primCount == 0 || p.vertCount == 0 || p.stride == 0) break;
			markPost3dDraw();
			if (!m_opaqueRun.empty()) FlushOpaqueRun(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);

			if (TryAppend2dBatch(p.type, p.primCount, p.vertCount, p.stride, arena + p.arenaOff,
			                     nullptr, 0, false, ctx, ctx1, arena, profDraws, profUpBuf, profUpTex))
				break;

			if (m_2dBatch.active) Flush2dBatch(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);

			const UINT vbBytes = p.vertCount * p.stride;
			if (m_cbStaging.size() + 12288u > m_cbRingCap || m_vbCursor + vbBytes + 32u > m_ringVbCap) {
				FlushChunk(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);
				if (vbBytes + 32u > m_ringVbCap && !GrowRingVB(vbBytes + 32u)) break;
			}
			const UINT vbOff = AllocArenaVB(p.arenaOff, vbBytes);
			if (vbOff == ~0u) break;

			DrawStatePacket pkt = {};
			CaptureDrawState(pkt, true);
			pkt.streamCount = 1;
			pkt.vbs[0] = m_ringVB;
			pkt.vbStrides[0] = p.stride;
			pkt.vbOffsets[0] = vbOff;
			UINT vCnt = 0;
			pkt.topo = MapTopology(p.type, vCnt, p.primCount);
			ReplayOp op = {};
			if (p.type == D3DPT_TRIANGLEFAN) {
				UINT prims = (p.primCount > kFanMaxPrims) ? kFanMaxPrims : p.primCount;
				pkt.ib = m_fanIB;
				pkt.ibFmt = DXGI_FORMAT_R32_UINT;
				pkt.ibOff = 0;
				op.kind = ReplayKind::DrawIndexed;
				op.u.draw.drawStateIdx = (UINT)m_drawStates.size();
				op.u.draw.count = prims * 3u;
				op.u.draw.start = 0;
				op.u.draw.baseVertex = 0;
			} else {
				op.kind = ReplayKind::Draw;
				op.u.draw.drawStateIdx = (UINT)m_drawStates.size();
				op.u.draw.count = vCnt;
				op.u.draw.start = 0;
			}
			m_drawStates.push_back(pkt);
			m_ops.push_back(op);
			break;
		}
		case CmdOp::DrawIndexedUP: {
			const auto &p = *reinterpret_cast<const PayDrawIndexedUP *>(body);
			if (p.primCount == 0 || p.numVertices == 0 || p.idxCount == 0 || p.stride == 0) break;
			markPost3dDraw();
			if (!m_opaqueRun.empty()) FlushOpaqueRun(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);

			if (TryAppend2dBatch(p.type, p.primCount, p.numVertices, p.stride, arena + p.vArenaOff,
			                     arena + p.iArenaOff, p.idxCount, p.idx32 != 0,
			                     ctx, ctx1, arena, profDraws, profUpBuf, profUpTex))
				break;

			if (m_2dBatch.active) Flush2dBatch(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);

			const UINT vbBytes = p.numVertices * p.stride;
			const UINT needIdxBytes = (p.type == D3DPT_TRIANGLEFAN)
			                        ? (p.primCount * 3u * (p.idx32 ? 4u : 2u))
			                        : (p.idxCount * (p.idx32 ? 4u : 2u));
			if (m_cbStaging.size() + 12288u > m_cbRingCap ||
			    m_vbCursor + vbBytes + 32u > m_ringVbCap ||
			    m_ibCursor + needIdxBytes + 32u > m_ringIbCap) {
				FlushChunk(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);
				if (vbBytes + 32u > m_ringVbCap && !GrowRingVB(vbBytes + 32u)) break;
				if (needIdxBytes + 32u > m_ringIbCap && !GrowRingIB(needIdxBytes + 32u)) break;
			}

			const UINT vbOff = AllocArenaVB(p.vArenaOff, vbBytes);
			if (vbOff == ~0u) break;

			DXGI_FORMAT fmt = p.idx32 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT;
			UINT ibOff = ~0u;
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
					ibOff = AllocStagingIB(m_fanScratch32.data(), (UINT)(m_fanScratch32.size() * 4u));
				} else {
					m_fanScratch16.resize((size_t)p.primCount * 3u);
					const auto *src = reinterpret_cast<const uint16_t *>(arena + p.iArenaOff);
					for (UINT t = 0; t < p.primCount; ++t) {
						m_fanScratch16[t * 3 + 0] = src[0];
						m_fanScratch16[t * 3 + 1] = src[t + 1];
						m_fanScratch16[t * 3 + 2] = src[t + 2];
					}
					ibOff = AllocStagingIB(m_fanScratch16.data(), (UINT)(m_fanScratch16.size() * 2u));
				}
				drawIdxCount = p.primCount * 3u;
			} else {
				ibOff = AllocArenaIB(p.iArenaOff, needIdxBytes);
			}
			if (ibOff == ~0u) break;

			DrawStatePacket pkt = {};
			CaptureDrawState(pkt, true);
			pkt.streamCount = 1;
			pkt.vbs[0] = m_ringVB;
			pkt.vbStrides[0] = p.stride;
			pkt.vbOffsets[0] = vbOff;
			pkt.ib = m_ringIB;
			pkt.ibFmt = fmt;
			pkt.ibOff = ibOff;
			UINT dummyV = 0;
			pkt.topo = MapTopology(p.type, dummyV, p.primCount);

			ReplayOp op = {};
			op.kind = ReplayKind::DrawIndexed;
			op.u.draw.drawStateIdx = (UINT)m_drawStates.size();
			op.u.draw.count = drawIdxCount;
			op.u.draw.start = 0;
			op.u.draw.baseVertex = 0;
			m_drawStates.push_back(pkt);
			m_ops.push_back(op);
			break;
		}
		case CmdOp::Snapshot3D: {
			FlushAllPending(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);
			const auto &p = *reinterpret_cast<const PaySnapshot3D *>(body);
			if (p.slot >= 0 && p.slot < 2) {
				m_after3dColor = m_slotColorTex[p.slot];
				m_dirtySamplers = 0xFFFFu;
				if (p.trackHud && m_slot3dTex[p.slot] && m_slotHudRtv[p.slot]) {
					m_hudRtv = m_slotHudRtv[p.slot];
					m_hudCoverageValid = true;
					m_dirtyBlend = true;
				}
				m_sawSnapshot = true;
				m_dirtyBlend = true;
				m_dirtyFfpPs = true;
				m_dirtyPsMeta = true;
				if (m_execJitterActive) {
					m_dirtyFfpFrame = true;
					m_dirtyFfpDraw = true;
					m_dirtyVsMeta = true;
				}
				m_snapFlushedEarly = false;
				m_snapSlot = p.slot;
				m_snapOpIdx = m_ops.size();
				m_post3dWroteColor = false;
				m_post3dWroteDepth = false;
			}
			ReplayOp op = {};
			op.kind = ReplayKind::Snapshot3D;
			op.u.snap = p;
			m_ops.push_back(op);
			break;
		}
		case CmdOp::CopyActorSlot: {
			FlushAllPending(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);
			ReplayOp op = {};
			op.kind = ReplayKind::CopyActorSlot;
			op.u.actor = *reinterpret_cast<const PayCopyActorSlot *>(body);
			m_ops.push_back(op);
			break;
		}
		case CmdOp::SetMaterialTag: {
			const auto &p = *reinterpret_cast<const PaySetMaterialTag *>(body);
			if (m_matTag != p.tag) {
				if ((m_matTag & 4u) != (p.tag & 4u)) m_dirtyFfpDraw = true;
				if ((m_matTag & 0xBu) != (p.tag & 0xBu)) m_dirtyBlend = true;
				m_matTag = p.tag;
				m_dirtyFfpPs = true;
				m_dirtyPsMeta = true;
			}
			break;
		}
		default:
			break;
		}
		ptr += hdr->size;
	}

	// Flush all remaining batched/sorted draws, elide unneeded 3D snapshot copies, and replay!
	FlushAllPending(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex);
	if (m_sawSnapshot && !m_snapFlushedEarly && m_snapOpIdx < m_ops.size()) {
		auto &snap = m_ops[m_snapOpIdx].u.snap;
		if (!m_post3dWroteDepth && m_slotDirectDepthOk) {
			snap.copyDepth = 0;
			execRes.useDirectDepth = true;
		}
		if (!m_post3dWroteColor) {
			snap.copyColor = 0;
			snap.trackHud = 0;
			m_hudCoverageValid = false;
			execRes.hasHudDraws = false;
		}
	}
	FlushChunk(ctx, ctx1, arena, profDraws, profUpBuf, profUpTex, true);

	if (profSlot >= 0 && m_msaaActive && !m_repResolvedMsaa && m_repEverUsedMsaa)
		ResolveMsaaTargets(ctx, m_execSlot);

	if (m_csmRecording && csmCam)
		RenderCsmShadowMaps(ctx, ctx1, *csmCam, execRes);
	if (m_envCubeRecording && csmCam)
		RenderEnvCubemapFace(ctx, ctx1, *csmCam, execRes);
	if (m_planarRecording && csmCam)
		RenderPlanarReflection(ctx, ctx1, *csmCam, execRes);
	GeneratePendingAutoNormals(ctx);
	m_csmRecording = false;
	m_envCubeRecording = false;
	m_planarRecording = false;
	m_worldRecActive = false;
	m_execCsmCam = nullptr;
	m_execResPtr = nullptr;

	// Cleanly unbind RTVs/SRVs before D3D11Presenter reads slot textures as SRVs
	ID3D11RenderTargetView *nullRtvs[5] = {};
	ctx->OMSetRenderTargets(5, nullRtvs, nullptr);
	ID3D11ShaderResourceView *nullSrvs[16] = {};
	ctx->PSSetShaderResources(0, 16, nullSrvs);
	if (m_boundVsSrv0) {
		ctx->VSSetShaderResources(0, 1, nullSrvs);
		m_boundVsSrv0 = nullptr;
	}

	ReleaseDeferredFrameRefs();
	SafeRel(ctx1);

	if (prof) {
		auto &ps = ProfSlot(profSlot);
		ps.execMs          += ProfTicksToMs(ProfQpcNow() - tExecStart);
		ps.draws           += profDraws;
		ps.upBuf           += profUpBuf;
		ps.upTex           += profUpTex;
		ps.cbMaps          += m_profCbMaps;
		ps.psoCreates      += m_profPsoCreates;
		ps.arenaKB         += (uint32_t)((cmd.ArenaSize() + 1023u) / 1024u);
		ps.cmdKB           += (uint32_t)((cmd.CmdSize() + 1023u) / 1024u);
		ps.pedDraws        += m_profPedDraws;
		ps.alphaTestDraws  += m_profAlphaTestDraws;
		ps.alphaBlendDraws += m_profAlphaBlendDraws;
		ps.zWriteOffDraws  += m_profZWriteOffDraws;
		ps.instBatches     += m_profInstBatches;
		ps.instInstances   += m_profInstInstances;
		if (m_profFfpMaxLights > ps.ffpMaxLights) ps.ffpMaxLights = m_profFfpMaxLights;
		uint32_t csmCut = 0, csmSkin = 0;
		for (const auto &cd : m_csmDraws) {
			if (cd.isCutout)  ++csmCut;
			if (cd.isSkinned) ++csmSkin;
		}
		ps.csmDraws        += (uint32_t)m_csmDraws.size();
		ps.csmCutoutDraws  += csmCut;
		ps.csmSkinnedDraws += csmSkin;
		if (m_sawSnapshot) ps.fxMask |= kProfFxSawSnap;
	}
	m_profActive = false;
	execRes.hudCoverage  = m_hudCoverageValid;
	execRes.msaaActive   = m_msaaActive;
	execRes.jitterActive = m_execJitterActive;
	execRes.jitterX      = m_execJitterPxX;
	execRes.jitterY      = m_execJitterPxY;
	return execRes;
}

} // namespace d11
