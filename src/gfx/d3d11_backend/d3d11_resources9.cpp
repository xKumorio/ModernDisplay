// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
#include "d3d11_resources9.h"
#include "d3d11_device9.h"
#include "../../core/log.h"

#include <algorithm>
#include <emmintrin.h>
#include <string.h>

namespace d11 {

// Private interface GUIDs for safe downcasting
const GUID IID_D11Texture9      = { 0x8a1c3101, 0x4b10, 0x4f91, { 0x91, 0x01, 0x55, 0xaa, 0x11, 0x00, 0x00, 0x01 } };
const GUID IID_D11CubeTexture9  = { 0x8a1c3102, 0x4b10, 0x4f91, { 0x91, 0x02, 0x55, 0xaa, 0x11, 0x00, 0x00, 0x02 } };
const GUID IID_D11Surface9      = { 0x8a1c3103, 0x4b10, 0x4f91, { 0x91, 0x03, 0x55, 0xaa, 0x11, 0x00, 0x00, 0x03 } };
const GUID IID_D11VertexBuffer9 = { 0x8a1c3104, 0x4b10, 0x4f91, { 0x91, 0x04, 0x55, 0xaa, 0x11, 0x00, 0x00, 0x04 } };
const GUID IID_D11IndexBuffer9  = { 0x8a1c3105, 0x4b10, 0x4f91, { 0x91, 0x05, 0x55, 0xaa, 0x11, 0x00, 0x00, 0x05 } };
const GUID IID_D11VertexDecl9   = { 0x8a1c3106, 0x4b10, 0x4f91, { 0x91, 0x06, 0x55, 0xaa, 0x11, 0x00, 0x00, 0x06 } };
const GUID IID_D11VertexShader9 = { 0x8a1c3107, 0x4b10, 0x4f91, { 0x91, 0x07, 0x55, 0xaa, 0x11, 0x00, 0x00, 0x07 } };
const GUID IID_D11PixelShader9  = { 0x8a1c3108, 0x4b10, 0x4f91, { 0x91, 0x08, 0x55, 0xaa, 0x11, 0x00, 0x00, 0x08 } };

template <typename T>
static inline void SafeRel(T *&p) { if (p) { p->Release(); p = nullptr; } }

FormatInfo GetFormatInfo(D3DFORMAT fmt, bool isRenderTarget, UINT baseW, UINT baseH)
{
	FormatInfo fi = {};
	const bool bcAligned = ((baseW & 3u) == 0 && (baseH & 3u) == 0);

	if (fmt == (D3DFORMAT)MAKEFOURCC('I', 'N', 'T', 'Z')) {
		fi.texFmt = DXGI_FORMAT_R24G8_TYPELESS;
		fi.dsvFmt = DXGI_FORMAT_D24_UNORM_S8_UINT;
		fi.srvFmt = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
		fi.bytesPerPixel = 4;
		fi.isDepth = true;
		return fi;
	}
	switch (fmt) {
	case D3DFMT_A8R8G8B8:
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
		fi.bytesPerPixel = 4;
		return fi;
	case D3DFMT_X8R8G8B8:
		fi.texFmt = isRenderTarget ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_B8G8R8X8_UNORM;
		fi.srvFmt = fi.texFmt;
		fi.rtvFmt = fi.texFmt;
		fi.bytesPerPixel = 4;
		return fi;
	case D3DFMT_A8B8G8R8:
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
		fi.bytesPerPixel = 4;
		return fi;
	case D3DFMT_X8B8G8R8:
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
		fi.bytesPerPixel = 4;
		fi.needsCpuConv = true;
		return fi;
	case D3DFMT_A8:
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_A8_UNORM;
		fi.bytesPerPixel = 1;
		return fi;
	case D3DFMT_DXT1:
		if (bcAligned) {
			fi.texFmt = fi.srvFmt = DXGI_FORMAT_BC1_UNORM;
			fi.bytesPerPixel = 8;
			fi.isBlockCompressed = true;
			return fi;
		}
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
		fi.bytesPerPixel = 8;
		fi.isBlockCompressed = true;
		fi.needsCpuConv = true;
		return fi;
	case D3DFMT_DXT2:
	case D3DFMT_DXT3:
		if (bcAligned) {
			fi.texFmt = fi.srvFmt = DXGI_FORMAT_BC2_UNORM;
			fi.bytesPerPixel = 16;
			fi.isBlockCompressed = true;
			return fi;
		}
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
		fi.bytesPerPixel = 16;
		fi.isBlockCompressed = true;
		fi.needsCpuConv = true;
		return fi;
	case D3DFMT_DXT4:
	case D3DFMT_DXT5:
		if (bcAligned) {
			fi.texFmt = fi.srvFmt = DXGI_FORMAT_BC3_UNORM;
			fi.bytesPerPixel = 16;
			fi.isBlockCompressed = true;
			return fi;
		}
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
		fi.bytesPerPixel = 16;
		fi.isBlockCompressed = true;
		fi.needsCpuConv = true;
		return fi;
	case D3DFMT_R32F:
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_R32_FLOAT;
		fi.bytesPerPixel = 4;
		return fi;
	case D3DFMT_G16R16F:
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_R16G16_FLOAT;
		fi.bytesPerPixel = 4;
		return fi;
	case D3DFMT_A16B16G16R16F:
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_R16G16B16A16_FLOAT;
		fi.bytesPerPixel = 8;
		return fi;
	case D3DFMT_A32B32G32R32F:
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_R32G32B32A32_FLOAT;
		fi.bytesPerPixel = 16;
		return fi;
	case D3DFMT_D24S8:
	case D3DFMT_D24X8:
	case D3DFMT_D24FS8:
		fi.texFmt = DXGI_FORMAT_R24G8_TYPELESS;
		fi.dsvFmt = DXGI_FORMAT_D24_UNORM_S8_UINT;
		fi.srvFmt = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
		fi.bytesPerPixel = 4;
		fi.isDepth = true;
		return fi;
	case D3DFMT_D16:
	case D3DFMT_D16_LOCKABLE:
		fi.texFmt = DXGI_FORMAT_R16_TYPELESS;
		fi.dsvFmt = DXGI_FORMAT_D16_UNORM;
		fi.srvFmt = DXGI_FORMAT_R16_UNORM;
		fi.bytesPerPixel = 2;
		fi.isDepth = true;
		return fi;
	case D3DFMT_D32:
	case D3DFMT_D32F_LOCKABLE:
		fi.texFmt = DXGI_FORMAT_R32_TYPELESS;
		fi.dsvFmt = DXGI_FORMAT_D32_FLOAT;
		fi.srvFmt = DXGI_FORMAT_R32_FLOAT;
		fi.bytesPerPixel = 4;
		fi.isDepth = true;
		return fi;
	// Converted legacy 16-bit / luminance / RGB24 formats -> native BGRA8 on GPU
	case D3DFMT_R5G6B5:
	case D3DFMT_X1R5G5B5:
	case D3DFMT_A1R5G5B5:
	case D3DFMT_A4R4G4B4:
	case D3DFMT_X4R4G4B4:
	case D3DFMT_A8L8:
	case D3DFMT_V8U8:
	case D3DFMT_L16:
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
		fi.bytesPerPixel = 2;
		fi.needsCpuConv = true;
		return fi;
	case D3DFMT_L8:
	case D3DFMT_A4L4:
	case D3DFMT_P8:
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
		fi.bytesPerPixel = 1;
		fi.needsCpuConv = true;
		return fi;
	case D3DFMT_R8G8B8:
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
		fi.bytesPerPixel = 3;
		fi.needsCpuConv = true;
		return fi;
	default:
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
		fi.bytesPerPixel = 4;
		return fi;
	}
}

UINT CalcMipRowPitch(D3DFORMAT fmt, UINT w)
{
	if (w == 0) w = 1;
	if (fmt == D3DFMT_DXT1) return ((w + 3u) / 4u) * 8u;
	if (fmt == D3DFMT_DXT2 || fmt == D3DFMT_DXT3 || fmt == D3DFMT_DXT4 || fmt == D3DFMT_DXT5)
		return ((w + 3u) / 4u) * 16u;
	FormatInfo fi = GetFormatInfo(fmt, false);
	return w * fi.bytesPerPixel;
}

UINT CalcMipSliceSize(D3DFORMAT fmt, UINT w, UINT h)
{
	if (w == 0) w = 1;
	if (h == 0) h = 1;
	const UINT pitch = CalcMipRowPitch(fmt, w);
	if (fmt == D3DFMT_DXT1 || fmt == D3DFMT_DXT2 || fmt == D3DFMT_DXT3 || fmt == D3DFMT_DXT4 || fmt == D3DFMT_DXT5)
		return pitch * ((h + 3u) / 4u);
	return pitch * h;
}

static inline uint32_t PackBgra(uint32_t r, uint32_t g, uint32_t b, uint32_t a)
{
	return (a << 24) | (r << 16) | (g << 8) | b;
}

static void DecodeSmallDxt(D3DFORMAT fmt, const uint8_t *src, int srcPitch,
                           uint8_t *dstBgra, int dstPitch, UINT w, UINT h)
{
	const bool isDxt1 = (fmt == D3DFMT_DXT1);
	const bool isDxt3 = (fmt == D3DFMT_DXT2 || fmt == D3DFMT_DXT3);
	const size_t blkBytes = isDxt1 ? 8u : 16u;
	const UINT bxCnt = (w + 3u) / 4u;
	const UINT byCnt = (h + 3u) / 4u;
	for (UINT by = 0; by < byCnt; ++by) {
		const uint8_t *rowSrc = src + (size_t)by * (size_t)srcPitch;
		for (UINT bx = 0; bx < bxCnt; ++bx) {
			const uint8_t *blk = rowSrc + (size_t)bx * blkBytes;
			uint8_t a16[16];
			const uint8_t *cblk = blk;
			if (!isDxt1) {
				cblk = blk + 8;
				if (isDxt3) {
					for (int i = 0; i < 8; ++i) {
						uint8_t b = blk[i];
						a16[i * 2 + 0] = (uint8_t)(((b & 0xF) << 4) | (b & 0xF));
						a16[i * 2 + 1] = (uint8_t)((b & 0xF0) | (b >> 4));
					}
				} else {
					uint8_t aLut[8] = { blk[0], blk[1] };
					if (aLut[0] > aLut[1]) {
						for (int k = 1; k <= 6; ++k) aLut[k + 1] = (uint8_t)(((7 - k) * aLut[0] + k * aLut[1] + 3) / 7);
					} else {
						for (int k = 1; k <= 4; ++k) aLut[k + 1] = (uint8_t)(((5 - k) * aLut[0] + k * aLut[1] + 2) / 5);
						aLut[6] = 0; aLut[7] = 255;
					}
					uint64_t bits = 0;
					for (int i = 0; i < 6; ++i) bits |= ((uint64_t)blk[2 + i]) << (i * 8);
					for (int i = 0; i < 16; ++i) a16[i] = aLut[(bits >> (i * 3)) & 7u];
				}
			}
			uint16_t c0 = (uint16_t)(cblk[0] | (cblk[1] << 8));
			uint16_t c1 = (uint16_t)(cblk[2] | (cblk[3] << 8));
			uint32_t r0 = ((c0 >> 11) & 31u) * 255u / 31u, g0 = ((c0 >> 5) & 63u) * 255u / 63u, b0 = (c0 & 31u) * 255u / 31u;
			uint32_t r1 = ((c1 >> 11) & 31u) * 255u / 31u, g1 = ((c1 >> 5) & 63u) * 255u / 63u, b1 = (c1 & 31u) * 255u / 31u;
			uint32_t lut[4] = { PackBgra(r0, g0, b0, 255), PackBgra(r1, g1, b1, 255), 0, 0 };
			if (!isDxt1 || c0 > c1) {
				lut[2] = PackBgra((2 * r0 + r1 + 1) / 3, (2 * g0 + g1 + 1) / 3, (2 * b0 + b1 + 1) / 3, 255);
				lut[3] = PackBgra((r0 + 2 * r1 + 1) / 3, (g0 + 2 * g1 + 1) / 3, (b0 + 2 * b1 + 1) / 3, 255);
			} else {
				lut[2] = PackBgra((r0 + r1) >> 1, (g0 + g1) >> 1, (b0 + b1) >> 1, 255);
				lut[3] = PackBgra((r0 + r1) >> 1, (g0 + g1) >> 1, (b0 + b1) >> 1, 0);
			}
			uint32_t idxs = (uint32_t)cblk[4] | ((uint32_t)cblk[5] << 8) | ((uint32_t)cblk[6] << 16) | ((uint32_t)cblk[7] << 24);
			for (UINT py = 0; py < 4 && (by * 4 + py) < h; ++py) {
				auto *dstRow = reinterpret_cast<uint32_t *>(dstBgra + (size_t)(by * 4 + py) * (size_t)dstPitch);
				for (UINT px = 0; px < 4 && (bx * 4 + px) < w; ++px) {
					int pi = (int)(py * 4 + px);
					uint32_t col = lut[(idxs >> (pi * 2)) & 3u];
					if (!isDxt1) col = (col & 0x00FFFFFFu) | ((uint32_t)a16[pi] << 24);
					dstRow[bx * 4 + px] = col;
				}
			}
		}
	}
}

void ConvertSurfaceRectToBgra8(D3DFORMAT srcFmt, const uint8_t *src, int srcPitch,
                               uint8_t *dstBgra, int dstPitch, UINT w, UINT h)
{
	if (srcFmt == D3DFMT_DXT1 || srcFmt == D3DFMT_DXT2 || srcFmt == D3DFMT_DXT3 ||
	    srcFmt == D3DFMT_DXT4 || srcFmt == D3DFMT_DXT5) {
		DecodeSmallDxt(srcFmt, src, srcPitch, dstBgra, dstPitch, w, h);
		return;
	}

	for (UINT y = 0; y < h; ++y) {
		const uint8_t *sRow = src + (size_t)y * (size_t)srcPitch;
		auto *dRow = reinterpret_cast<uint32_t *>(dstBgra + (size_t)y * (size_t)dstPitch);
		switch (srcFmt) {
		case D3DFMT_R5G6B5: {
			const auto *s16 = reinterpret_cast<const uint16_t *>(sRow);
			for (UINT x = 0; x < w; ++x) {
				uint16_t v = s16[x];
				uint32_t r = ((v >> 11) & 31u) * 255u / 31u;
				uint32_t g = ((v >> 5)  & 63u) * 255u / 63u;
				uint32_t b = (v & 31u)         * 255u / 31u;
				dRow[x] = PackBgra(r, g, b, 255u);
			}
			break;
		}
		case D3DFMT_A1R5G5B5:
		case D3DFMT_X1R5G5B5: {
			const auto *s16 = reinterpret_cast<const uint16_t *>(sRow);
			const bool hasA = (srcFmt == D3DFMT_A1R5G5B5);
			for (UINT x = 0; x < w; ++x) {
				uint16_t v = s16[x];
				uint32_t a = hasA ? ((v & 0x8000u) ? 255u : 0u) : 255u;
				uint32_t r = ((v >> 10) & 31u) * 255u / 31u;
				uint32_t g = ((v >> 5)  & 31u) * 255u / 31u;
				uint32_t b = (v & 31u)         * 255u / 31u;
				dRow[x] = PackBgra(r, g, b, a);
			}
			break;
		}
		case D3DFMT_A4R4G4B4:
		case D3DFMT_X4R4G4B4: {
			const auto *s16 = reinterpret_cast<const uint16_t *>(sRow);
			const bool hasA = (srcFmt == D3DFMT_A4R4G4B4);
			for (UINT x = 0; x < w; ++x) {
				uint16_t v = s16[x];
				uint32_t a = hasA ? (((v >> 12) & 15u) * 17u) : 255u;
				uint32_t r = ((v >> 8)  & 15u) * 17u;
				uint32_t g = ((v >> 4)  & 15u) * 17u;
				uint32_t b = (v & 15u)         * 17u;
				dRow[x] = PackBgra(r, g, b, a);
			}
			break;
		}
		case D3DFMT_L8:
		case D3DFMT_P8:
			for (UINT x = 0; x < w; ++x) { uint32_t l = sRow[x]; dRow[x] = PackBgra(l, l, l, 255u); }
			break;
		case D3DFMT_A4L4:
			for (UINT x = 0; x < w; ++x) {
				uint32_t l = (sRow[x] & 0x0Fu) * 17u;
				uint32_t a = ((sRow[x] >> 4) & 0x0Fu) * 17u;
				dRow[x] = PackBgra(l, l, l, a);
			}
			break;
		case D3DFMT_A8L8:
			for (UINT x = 0; x < w; ++x) {
				uint32_t l = sRow[x * 2 + 0];
				uint32_t a = sRow[x * 2 + 1];
				dRow[x] = PackBgra(l, l, l, a);
			}
			break;
		case D3DFMT_R8G8B8:
			for (UINT x = 0; x < w; ++x)
				dRow[x] = PackBgra(sRow[x * 3 + 2], sRow[x * 3 + 1], sRow[x * 3 + 0], 255u);
			break;
		case D3DFMT_X8R8G8B8:
			for (UINT x = 0; x < w; ++x)
				dRow[x] = PackBgra(sRow[x * 4 + 2], sRow[x * 4 + 1], sRow[x * 4 + 0], 255u);
			break;
		case D3DFMT_X8B8G8R8:
			for (UINT x = 0; x < w; ++x)
				dRow[x] = PackBgra(sRow[x * 4 + 0], sRow[x * 4 + 1], sRow[x * 4 + 2], 255u);
			break;
		case D3DFMT_V8U8:
			for (UINT x = 0; x < w; ++x) {
				uint32_t u = (uint32_t)((int8_t)sRow[x * 2 + 0] + 128);
				uint32_t v = (uint32_t)((int8_t)sRow[x * 2 + 1] + 128);
				dRow[x] = PackBgra(u, v, 255u, 255u);
			}
			break;
		case D3DFMT_L16: {
			const auto *s16 = reinterpret_cast<const uint16_t *>(sRow);
			for (UINT x = 0; x < w; ++x) { uint32_t l = s16[x] >> 8; dRow[x] = PackBgra(l, l, l, 255u); }
			break;
		}
		default:
			if (dstPitch >= (int)(w * 4u))
				memcpy(dRow, sRow, (size_t)w * 4u);
			break;
		}
	}
}

void ConvertBgra8ToSurfaceRect(D3DFORMAT dstFmt, const uint8_t *srcBgra, int srcPitch,
                               uint8_t *dst, int dstPitch, UINT w, UINT h)
{
	for (UINT y = 0; y < h; ++y) {
		const auto *sRow = reinterpret_cast<const uint32_t *>(srcBgra + (size_t)y * (size_t)srcPitch);
		uint8_t *dRow = dst + (size_t)y * (size_t)dstPitch;
		switch (dstFmt) {
		case D3DFMT_R5G6B5: {
			auto *d16 = reinterpret_cast<uint16_t *>(dRow);
			for (UINT x = 0; x < w; ++x) {
				uint32_t p = sRow[x];
				uint32_t b = (p & 0xFFu) >> 3;
				uint32_t g = ((p >> 8) & 0xFFu) >> 2;
				uint32_t r = ((p >> 16) & 0xFFu) >> 3;
				d16[x] = (uint16_t)((r << 11) | (g << 5) | b);
			}
			break;
		}
		case D3DFMT_A1R5G5B5:
		case D3DFMT_X1R5G5B5: {
			auto *d16 = reinterpret_cast<uint16_t *>(dRow);
			const bool hasA = (dstFmt == D3DFMT_A1R5G5B5);
			for (UINT x = 0; x < w; ++x) {
				uint32_t p = sRow[x];
				uint32_t b = (p & 0xFFu) >> 3;
				uint32_t g = ((p >> 8) & 0xFFu) >> 3;
				uint32_t r = ((p >> 16) & 0xFFu) >> 3;
				uint32_t a = hasA ? (((p >> 24) >= 128u) ? 0x8000u : 0u) : 0x8000u;
				d16[x] = (uint16_t)(a | (r << 10) | (g << 5) | b);
			}
			break;
		}
		case D3DFMT_A4R4G4B4:
		case D3DFMT_X4R4G4B4: {
			auto *d16 = reinterpret_cast<uint16_t *>(dRow);
			const bool hasA = (dstFmt == D3DFMT_A4R4G4B4);
			for (UINT x = 0; x < w; ++x) {
				uint32_t p = sRow[x];
				uint32_t b = (p & 0xFFu) >> 4;
				uint32_t g = ((p >> 8) & 0xFFu) >> 4;
				uint32_t r = ((p >> 16) & 0xFFu) >> 4;
				uint32_t a = hasA ? ((p >> 28) & 0xFu) : 0xFu;
				d16[x] = (uint16_t)((a << 12) | (r << 8) | (g << 4) | b);
			}
			break;
		}
		case D3DFMT_L8:
		case D3DFMT_P8:
			for (UINT x = 0; x < w; ++x) dRow[x] = (uint8_t)((sRow[x] >> 16) & 0xFFu);
			break;
		case D3DFMT_A4L4:
			for (UINT x = 0; x < w; ++x) {
				uint32_t l = (sRow[x] >> 20) & 0x0Fu;
				uint32_t a = (sRow[x] >> 28) & 0x0Fu;
				dRow[x] = (uint8_t)((a << 4) | l);
			}
			break;
		case D3DFMT_A8L8:
			for (UINT x = 0; x < w; ++x) {
				dRow[x * 2 + 0] = (uint8_t)((sRow[x] >> 16) & 0xFFu);
				dRow[x * 2 + 1] = (uint8_t)((sRow[x] >> 24) & 0xFFu);
			}
			break;
		case D3DFMT_R8G8B8:
			for (UINT x = 0; x < w; ++x) {
				uint32_t p = sRow[x];
				dRow[x * 3 + 0] = (uint8_t)(p & 0xFFu);
				dRow[x * 3 + 1] = (uint8_t)((p >> 8) & 0xFFu);
				dRow[x * 3 + 2] = (uint8_t)((p >> 16) & 0xFFu);
			}
			break;
		case D3DFMT_X8R8G8B8:
			for (UINT x = 0; x < w; ++x) {
				uint32_t p = sRow[x];
				dRow[x * 4 + 0] = (uint8_t)(p & 0xFFu);
				dRow[x * 4 + 1] = (uint8_t)((p >> 8) & 0xFFu);
				dRow[x * 4 + 2] = (uint8_t)((p >> 16) & 0xFFu);
				dRow[x * 4 + 3] = 255u;
			}
			break;
		case D3DFMT_X8B8G8R8:
			for (UINT x = 0; x < w; ++x) {
				uint32_t p = sRow[x];
				dRow[x * 4 + 0] = (uint8_t)((p >> 16) & 0xFFu);
				dRow[x * 4 + 1] = (uint8_t)((p >> 8) & 0xFFu);
				dRow[x * 4 + 2] = (uint8_t)(p & 0xFFu);
				dRow[x * 4 + 3] = 255u;
			}
			break;
		case D3DFMT_V8U8:
			for (UINT x = 0; x < w; ++x) {
				uint32_t p = sRow[x];
				dRow[x * 2 + 0] = (uint8_t)((int)((p >> 16) & 0xFFu) - 128);
				dRow[x * 2 + 1] = (uint8_t)((int)((p >> 8) & 0xFFu) - 128);
			}
			break;
		case D3DFMT_L16: {
			auto *d16 = reinterpret_cast<uint16_t *>(dRow);
			for (UINT x = 0; x < w; ++x) {
				uint32_t l = (sRow[x] >> 16) & 0xFFu;
				d16[x] = (uint16_t)((l << 8) | l);
			}
			break;
		}
		default:
			if (dstPitch >= (int)(w * 4u))
				memcpy(dRow, sRow, (size_t)w * 4u);
			break;
		}
	}
}

// ============================================================================
// D11Surface9
// ============================================================================

D11Surface9::D11Surface9(D3D11Device9 *dev, IUnknown *ownerContainer, ID3D11Texture2D *d3dTex,
                         ID3D11RenderTargetView *rtv, ID3D11DepthStencilView *dsv, ID3D11ShaderResourceView *srv,
                         UINT subresource, const D3DSURFACE_DESC &desc, bool needsCpuConv,
                         bool isMainBB, bool isMainDS)
	: m_dev(dev), m_owner(ownerContainer), m_tex(d3dTex), m_rtv(rtv), m_dsv(dsv), m_srv(srv),
	  m_subresource(subresource), m_desc(desc), m_needsCpuConv(needsCpuConv),
	  m_isMainBB(isMainBB), m_isMainDS(isMainDS), m_gpuWritten(isMainBB)
{
	if (!s_vtbl) s_vtbl = *(const void *const *)this;
	if (m_tex && !isMainBB && !isMainDS) m_tex->AddRef();
	if (m_rtv && !isMainBB && !isMainDS) m_rtv->AddRef();
	if (m_dsv && !isMainBB && !isMainDS) m_dsv->AddRef();
	if (m_srv && !isMainBB && !isMainDS) m_srv->AddRef();
}

D11Surface9::~D11Surface9()
{
	if (m_dev && m_dev == GetActiveD3D11Device()) {
		if (m_borrowedBuf) m_dev->ReleaseTexLockScratch(m_borrowedBuf);
		m_dev->DropTexLockScratchOwner(this);
	}
	m_borrowedBuf = nullptr;
	m_borrowedBytes = 0;
	if (m_dc) {
		DeleteDC(m_dc);
		if (m_dcBmp) DeleteObject(m_dcBmp);
		m_dc = nullptr; m_dcBmp = nullptr; m_dcBits = nullptr;
	}
	if (!m_isMainBB && !m_isMainDS) {
		SafeRel(m_srv);
		SafeRel(m_dsv);
		SafeRel(m_rtv);
		SafeRel(m_tex);
	}
}

void D11Surface9::MarkGpuWritten()
{
	m_gpuWritten = true;
	if (m_dev && m_dev == GetActiveD3D11Device())
		m_dev->DropTexLockScratchOwner(this);
}

void D11Surface9::SetDirtyCmdSeq(uint32_t seq)
{
	m_dirtyCmdSeq = seq;
	if (m_ownerTex && m_subresource == 0u)
		m_ownerTex->MarkMipGenDirty();
	else if (m_ownerCube)
		m_ownerCube->MarkMipGenDirty();
}

void D11Surface9::UpdateMainTargets(ID3D11Texture2D *tex, ID3D11RenderTargetView *rtv,
                                    ID3D11DepthStencilView *dsv, ID3D11ShaderResourceView *srv,
                                    UINT w, UINT h)
{
	if (w != m_desc.Width || h != m_desc.Height) {
		if (m_dc) {
			DeleteDC(m_dc);
			if (m_dcBmp) DeleteObject(m_dcBmp);
			m_dc = nullptr; m_dcBmp = nullptr; m_dcBits = nullptr;
		}
		m_cpuBuf.clear();
		m_cpuPitch = 0;
	}
	m_tex = tex;
	m_rtv = rtv;
	m_dsv = dsv;
	m_srv = srv;
	m_desc.Width = w;
	m_desc.Height = h;
	m_gpuWritten = m_isMainBB;
}

HRESULT STDMETHODCALLTYPE D11Surface9::QueryInterface(REFIID riid, void **ppvObj)
{
	if (!ppvObj) return E_POINTER;
	if (riid == IID_D11Surface9) {
		*ppvObj = this;
		AddRefPrivate();
		return S_OK;
	}
	if (riid == IID_IUnknown || riid == IID_IDirect3DResource9 || riid == IID_IDirect3DSurface9) {
		*ppvObj = this;
		AddRef();
		return S_OK;
	}
	*ppvObj = nullptr;
	return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE D11Surface9::AddRef()
{
	if (m_owner) return m_owner->AddRef();
	return m_refs.AddRefPublic();
}

ULONG STDMETHODCALLTYPE D11Surface9::Release()
{
	if (m_owner) return m_owner->Release();
	bool del = false;
	ULONG r = m_refs.ReleasePublic(del);
	if (del) delete this;
	return r;
}

void D11Surface9::AddRefPrivate()
{
	if (m_ownerTex)  { m_ownerTex->AddRefPrivate(); return; }
	if (m_ownerCube) { m_ownerCube->AddRefPrivate(); return; }
	m_refs.AddRefPrivate();
}

void D11Surface9::ReleasePrivate()
{
	if (m_ownerTex)  { m_ownerTex->ReleasePrivate(); return; }
	if (m_ownerCube) { m_ownerCube->ReleasePrivate(); return; }
	if (m_refs.ReleasePrivate()) delete this;
}

HRESULT STDMETHODCALLTYPE D11Surface9::GetDevice(IDirect3DDevice9 **ppDevice)
{
	if (!ppDevice || !m_dev) return D3DERR_INVALIDCALL;
	*ppDevice = m_dev;
	m_dev->AddRef();
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D11Surface9::GetContainer(REFIID riid, void **ppContainer)
{
	if (!ppContainer) return E_POINTER;
	if (m_owner) return m_owner->QueryInterface(riid, ppContainer);
	if (m_dev) return m_dev->QueryInterface(riid, ppContainer);
	*ppContainer = nullptr;
	return E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE D11Surface9::GetDesc(D3DSURFACE_DESC *pDesc)
{
	if (!pDesc) return D3DERR_INVALIDCALL;
	*pDesc = m_desc;
	return S_OK;
}

void D11Surface9::EnsureCpuBuf()
{
	const UINT pitch = CalcMipRowPitch(m_desc.Format, m_desc.Width);
	const UINT bytes = CalcMipSliceSize(m_desc.Format, m_desc.Width, m_desc.Height);
	if ((UINT)m_cpuBuf.size() != bytes) {
		m_cpuBuf.resize(bytes, 0);
	}
	m_cpuPitch = (int)pitch;
}

HRESULT STDMETHODCALLTYPE D11Surface9::LockRect(D3DLOCKED_RECT *pLockedRect, CONST RECT *pRect, DWORD Flags)
{
	if (!pLockedRect) return D3DERR_INVALIDCALL;
	D3D11Device9::ApiLockGuard apiLock(m_dev);
	const bool hadCpuBuf = !m_cpuBuf.empty();
	// Surfaces updated incrementally (sub-rect locks, D3DLOCK_NO_DIRTY_UPDATE like ID3DXFont glyph atlases,
	// or any surface re-locked after its initial upload) keep their CPU shadow resident for zero-stall updates.
	if (pRect || (Flags & D3DLOCK_NO_DIRTY_UPDATE) || (!hadCpuBuf && m_uploadedOnce)) {
		m_keepCpuShadow = true;
	}

	const bool isRT = m_isMainBB || ((m_desc.Usage & D3DUSAGE_RENDERTARGET) != 0);
	const FormatInfo fi = GetFormatInfo(m_desc.Format, false, m_desc.Width, m_desc.Height);
	const UINT pitch = CalcMipRowPitch(m_desc.Format, m_desc.Width);
	const UINT bytes = CalcMipSliceSize(m_desc.Format, m_desc.Width, m_desc.Height);
	const size_t keepLimit = fi.isBlockCompressed ? 524288u : (4u * 1024u * 1024u);

	// Fast path ONLY for large one-shot static textures whose CPU shadow would be discarded on UnlockRect
	// (bytes > keepLimit). Surfaces <= keepLimit (ID3DXFont atlases, SA-MP material texts, car plates, UI,
	// small DXT mips) stay resident in m_cpuBuf so subsequent locks NEVER trigger sync=rbSurf GPU readbacks!
	const bool canBorrowScratch =
		!hadCpuBuf && !m_uploadedOnce && !m_gpuWritten && !pRect && !m_keepCpuShadow && !isRT &&
		bytes > keepLimit &&
		!(Flags & (D3DLOCK_READONLY | D3DLOCK_NO_DIRTY_UPDATE)) &&
		!(m_desc.Usage & D3DUSAGE_DYNAMIC) &&
		m_desc.Pool != D3DPOOL_SYSTEMMEM && m_desc.Pool != D3DPOOL_SCRATCH &&
		!(m_needsCpuConv && fi.isBlockCompressed && ((m_desc.Width & 3u) != 0 || (m_desc.Height & 3u) != 0)) &&
		m_dev != nullptr && m_tex != nullptr;

	if (m_borrowedBuf && m_dev) {
		m_dev->ReleaseTexLockScratch(m_borrowedBuf);
		m_borrowedBuf = nullptr;
		m_borrowedBytes = 0;
	}

	uint8_t *basePtr = nullptr;
	// Flush any buffered UP draws before overwriting a deferred-upload texture in place
	if (m_dev && !(Flags & D3DLOCK_READONLY) && m_deferredUpload)
		m_dev->FlushUpBatch();

	if (canBorrowScratch) {
		m_borrowedBuf = m_dev->BorrowTexLockScratch(bytes);
		if (m_borrowedBuf) {
			m_borrowedBytes = bytes;
			m_cpuPitch = (int)pitch;
			basePtr = m_borrowedBuf;
		}
	}
	if (!basePtr) {
		const bool coversFull = !pRect || (pRect->left <= 0 && pRect->top <= 0 &&
		                                   pRect->right >= (LONG)m_desc.Width && pRect->bottom >= (LONG)m_desc.Height);
		const bool fullDiscard = coversFull && ((Flags & D3DLOCK_DISCARD) != 0);
		bool recoveredFromScratch = false;
		if (!hadCpuBuf && m_uploadedOnce && !m_gpuWritten && !(Flags & D3DLOCK_DISCARD) &&
		    m_dev && m_dev->TryClaimTexLockScratch(this, m_cpuBuf, bytes)) {
			m_cpuPitch = (int)pitch;
			recoveredFromScratch = true;
		}
		if (!recoveredFromScratch) {
			if ((Flags & D3DLOCK_DISCARD) && m_dev)
				m_dev->DropTexLockScratchOwner(this);
			EnsureCpuBuf();
			if (m_cpuBuf.empty()) return D3DERR_INVALIDCALL;
			// Read back from GPU ONLY when the surface was actually written on GPU (RT render/Clear/StretchRect)
			// or when a previously uploaded surface whose CPU shadow was dropped is re-locked without DISCARD.
			// Full-surface write locks of block-compressed DXT mips are always complete overwrites in D3D9 —
			// skip GPU readback to eliminate Arizona RP streaming sync=rbSurf stalls!
			const bool fullDxtOverwrite = fi.isBlockCompressed && coversFull && !(Flags & D3DLOCK_READONLY) && !m_gpuWritten;
			const bool needGpuRestore = !hadCpuBuf && m_uploadedOnce && !(Flags & D3DLOCK_DISCARD) && !fullDxtOverwrite;
			const bool needGpuReadback = (m_gpuWritten && !fullDiscard) || needGpuRestore;
			if (m_dev && m_tex && needGpuReadback) {
				m_dev->ReadbackSurfaceToCpu(this);
				m_gpuWritten = false;
			} else if (fullDiscard) {
				m_gpuWritten = false;
			}
		}
		basePtr = m_cpuBuf.data();
	}

	m_isLocked = true;
	m_lockReadOnly = (Flags & D3DLOCK_READONLY) != 0;
	if (pRect) {
		m_hasLockRect = true;
		m_lockRect = *pRect;
		if (m_lockRect.left < 0) m_lockRect.left = 0;
		if (m_lockRect.top  < 0) m_lockRect.top  = 0;
		if (m_lockRect.right  > (LONG)m_desc.Width)  m_lockRect.right  = (LONG)m_desc.Width;
		if (m_lockRect.bottom > (LONG)m_desc.Height) m_lockRect.bottom = (LONG)m_desc.Height;
	} else {
		m_hasLockRect = false;
		m_lockRect = { 0, 0, (LONG)m_desc.Width, (LONG)m_desc.Height };
	}

	size_t byteOff = 0;
	if (fi.isBlockCompressed) {
		byteOff = (size_t)(m_lockRect.top / 4) * (size_t)m_cpuPitch + (size_t)(m_lockRect.left / 4) * fi.bytesPerPixel;
	} else {
		byteOff = (size_t)m_lockRect.top * (size_t)m_cpuPitch + (size_t)m_lockRect.left * fi.bytesPerPixel;
	}
	pLockedRect->Pitch = m_cpuPitch;
	pLockedRect->pBits = basePtr + byteOff;
	return S_OK;
}

// Reusable per-thread uninitialized scratch buffer for UnlockRect packing/conversion
// (avoids per-UnlockRect heap malloc + zero-fill + free spikes AND is 100% thread-safe across CEF/loader threads).
static uint8_t *GetUnlockScratch(size_t needBytes)
{
	struct ThreadUnlockScratch {
		uint8_t *buf = nullptr;
		size_t   cap = 0;
		~ThreadUnlockScratch() { free(buf); }
	};
	thread_local ThreadUnlockScratch tl_scratch;
	if (needBytes > tl_scratch.cap) {
		size_t newCap = tl_scratch.cap ? tl_scratch.cap : (256u * 1024u);
		while (newCap < needBytes) newCap *= 2u;
		uint8_t *p = (uint8_t *)realloc(tl_scratch.buf, newCap);
		if (!p) return nullptr;
		tl_scratch.buf = p;
		tl_scratch.cap = newCap;
	}
	return tl_scratch.buf;
}

HRESULT STDMETHODCALLTYPE D11Surface9::UnlockRect()
{
	D3D11Device9::ApiLockGuard apiLock(m_dev);
	if (!m_isLocked) return S_OK;
	m_isLocked = false;
	uint8_t *borrowed = m_borrowedBuf;
	const size_t borrowedBytes = m_borrowedBytes;
	m_borrowedBuf = nullptr;
	m_borrowedBytes = 0;
	auto releaseBorrowed = [&]() {
		if (borrowed && m_dev) m_dev->ReleaseTexLockScratch(borrowed);
		borrowed = nullptr;
	};
	if (m_lockReadOnly || !m_dev || !m_tex || m_desc.Pool == D3DPOOL_SYSTEMMEM || m_desc.Pool == D3DPOOL_SCRATCH) {
		releaseBorrowed();
		return S_OK;
	}

	const uint8_t *srcMem = borrowed ? borrowed : m_cpuBuf.data();
	if (!srcMem) {
		releaseBorrowed();
		return S_OK;
	}

	RECT rc = m_hasLockRect ? m_lockRect : RECT{ 0, 0, (LONG)m_desc.Width, (LONG)m_desc.Height };
	if (rc.right <= rc.left || rc.bottom <= rc.top) {
		releaseBorrowed();
		return S_OK;
	}

	const FormatInfo fi = GetFormatInfo(m_desc.Format, (m_desc.Usage & D3DUSAGE_RENDERTARGET) != 0, m_desc.Width, m_desc.Height);
	const size_t keepLimit = fi.isBlockCompressed ? 524288u : (4u * 1024u * 1024u);

	// Coalesce repeated LockRect/UnlockRect updates to resident uncompressed surfaces (e.g. d3dx9_25
	// ID3DXFont locking a 256 KB glyph atlas 20-45 times in one frame for each new character) into
	// a single GPU upload right before the next draw/copy/flush (turns 11 MB bursts into 256 KB).
	if (!borrowed && !fi.isBlockCompressed && !m_cpuBuf.empty() && m_cpuBuf.size() <= keepLimit) {
		m_dev->QueueDeferredTexUpload(this, rc, m_autogenMips && m_subresource == 0);
		m_uploadedOnce = true;
		m_gpuWritten = false;
		return S_OK;
	}

	if (m_needsCpuConv) {
		// Convert full or sub-rect to BGRA8
		if (fi.isBlockCompressed) {
			// Full mip decode for non-4x4-aligned DXT
			rc = { 0, 0, (LONG)m_desc.Width, (LONG)m_desc.Height };
		}
		const UINT rw = (UINT)(rc.right - rc.left);
		const UINT rh = (UINT)(rc.bottom - rc.top);
		const bool fullSub = (rc.left == 0 && rc.top == 0 && rw == m_desc.Width && rh == m_desc.Height);
		uint8_t *conv = GetUnlockScratch((size_t)rw * rh * 4u);
		if (conv) {
			const uint8_t *srcBase = srcMem + (size_t)rc.top * (size_t)m_cpuPitch + (size_t)rc.left * fi.bytesPerPixel;
			ConvertSurfaceRectToBgra8(m_desc.Format, srcBase, m_cpuPitch, conv, (int)(rw * 4u), rw, rh);
			m_dev->RecordUploadTex2D(this, m_tex, m_srv, m_subresource, (UINT)rc.left, (UINT)rc.top, rw, rh,
			                         conv, rw * 4u, m_autogenMips && m_subresource == 0, fullSub, false);
		}
	} else if (fi.isBlockCompressed) {
		const bool gpuDxtAutogen = (m_autogenMips && m_subresource == 0);
		uint8_t gpuDxtFmt = 0;
		if (gpuDxtAutogen) {
			rc = { 0, 0, (LONG)m_desc.Width, (LONG)m_desc.Height };
			if (m_desc.Format == D3DFMT_DXT1) gpuDxtFmt = 1u;
			else if (m_desc.Format == D3DFMT_DXT2 || m_desc.Format == D3DFMT_DXT3) gpuDxtFmt = 2u;
			else gpuDxtFmt = 3u;
		}
		// Align to 4x4 block boundaries for D3D11 BC UpdateSubresource
		UINT x0 = ((UINT)rc.left) & ~3u;
		UINT y0 = ((UINT)rc.top)  & ~3u;
		UINT x1 = (((UINT)rc.right  + 3u) & ~3u);
		UINT y1 = (((UINT)rc.bottom + 3u) & ~3u);
		const UINT maxW = (m_desc.Width  < 4u) ? 4u : ((m_desc.Width  + 3u) & ~3u);
		const UINT maxH = (m_desc.Height < 4u) ? 4u : ((m_desc.Height + 3u) & ~3u);
		if (x1 > maxW) x1 = maxW;
		if (y1 > maxH) y1 = maxH;
		const UINT bw = x1 - x0;
		const UINT bh = y1 - y0;
		const bool fullSub = (x0 == 0 && y0 == 0 && bw >= maxW && bh >= maxH);
		const UINT rowBlocks = bw / 4u;
		const UINT colBlocks = bh / 4u;
		const UINT subPitch = rowBlocks * fi.bytesPerPixel;
		if (x0 == 0 && (UINT)m_cpuPitch == subPitch) {
			const uint8_t *srcBase = srcMem + (size_t)(y0 / 4u) * (size_t)m_cpuPitch;
			m_dev->RecordUploadTex2D(this, m_tex, m_srv, m_subresource, 0, y0, bw, bh,
			                         srcBase, subPitch, gpuDxtAutogen, fullSub, true, false, gpuDxtFmt);
		} else {
			uint8_t *packed = GetUnlockScratch((size_t)subPitch * colBlocks);
			if (packed) {
				for (UINT by = 0; by < colBlocks; ++by) {
					const uint8_t *srcRow = srcMem + (size_t)((y0 / 4u) + by) * (size_t)m_cpuPitch + (size_t)(x0 / 4u) * fi.bytesPerPixel;
					memcpy(packed + (size_t)by * subPitch, srcRow, subPitch);
				}
				m_dev->RecordUploadTex2D(this, m_tex, m_srv, m_subresource, x0, y0, bw, bh,
				                         packed, subPitch, gpuDxtAutogen, fullSub, true, false, gpuDxtFmt);
			}
		}
	} else {
		const UINT rw = (UINT)(rc.right - rc.left);
		const UINT rh = (UINT)(rc.bottom - rc.top);
		const bool fullSub = (rc.left == 0 && rc.top == 0 && rw == m_desc.Width && rh == m_desc.Height);
		const UINT subPitch = rw * fi.bytesPerPixel;
		if (rc.left == 0 && rw == m_desc.Width && (UINT)m_cpuPitch == subPitch) {
			const uint8_t *srcBase = srcMem + (size_t)rc.top * (size_t)m_cpuPitch;
			m_dev->RecordUploadTex2D(this, m_tex, m_srv, m_subresource, 0, (UINT)rc.top, rw, rh,
			                         srcBase, subPitch, m_autogenMips && m_subresource == 0, fullSub, false);
		} else {
			uint8_t *packed = GetUnlockScratch((size_t)subPitch * rh);
			if (packed) {
				for (UINT y = 0; y < rh; ++y) {
					const uint8_t *srcRow = srcMem + (size_t)(rc.top + (LONG)y) * (size_t)m_cpuPitch + (size_t)rc.left * fi.bytesPerPixel;
					memcpy(packed + (size_t)y * subPitch, srcRow, subPitch);
				}
				m_dev->RecordUploadTex2D(this, m_tex, m_srv, m_subresource, (UINT)rc.left, (UINT)rc.top, rw, rh,
				                         packed, subPitch, m_autogenMips && m_subresource == 0, fullSub, false);
			}
		}
	}
	if (borrowed && m_dev) {
		// Stash large surface pixels in our bounded 16 MB transient shadow cache so immediate
		// D3DXFilterTexture / UpdateSurface / RenderWare re-locks hit in 0 ms with ZERO rbSurf stalls!
		m_dev->StashTexLockScratch(this, borrowed, borrowedBytes);
		borrowed = nullptr;
	} else {
		releaseBorrowed();
	}
	m_uploadedOnce = true;
	m_gpuWritten = false;
	// Release CPU shadow copy for large one-shot static GPU textures right after queuing upload
	// (saves ~1-2 GB of 32-bit virtual address space in modded GTA:SA / modloader packs).
	// Keep uncompressed surfaces <=2 MB resident (ID3DXFont glyph atlases, SA-MP material texts, UI)
	// to eliminate synchronous GPU readback stalls (sync=rbSurf) when re-locked later.
	if (!m_keepCpuShadow && !m_hasLockRect && !m_dc && m_cpuBuf.size() > keepLimit &&
	    !(m_desc.Usage & D3DUSAGE_DYNAMIC) && !(m_desc.Usage & D3DUSAGE_RENDERTARGET) &&
	    !(m_needsCpuConv && fi.isBlockCompressed && ((m_desc.Width & 3u) != 0 || (m_desc.Height & 3u) != 0))) {
		std::vector<uint8_t>().swap(m_cpuBuf);
	}
	return S_OK;
}

bool D11Surface9::MergeDeferredUploadRect(const RECT &rc, bool autogenMips)
{
	if (!m_deferredUpload) {
		m_deferredUpload = true;
		m_deferredRect = rc;
		m_deferredAutogenMips = autogenMips;
		return true; // newly queued
	}
	if (rc.left   < m_deferredRect.left)   m_deferredRect.left   = rc.left;
	if (rc.top    < m_deferredRect.top)    m_deferredRect.top    = rc.top;
	if (rc.right  > m_deferredRect.right)  m_deferredRect.right  = rc.right;
	if (rc.bottom > m_deferredRect.bottom) m_deferredRect.bottom = rc.bottom;
	m_deferredAutogenMips |= autogenMips;
	return false;
}

void D11Surface9::FlushDeferredUpload()
{
	if (!m_deferredUpload) return;
	m_deferredUpload = false;
	if (!m_dev || !m_tex || m_cpuBuf.empty()) return;

	RECT rc = m_deferredRect;
	if (rc.left < 0) rc.left = 0;
	if (rc.top < 0) rc.top = 0;
	if (rc.right > (LONG)m_desc.Width) rc.right = (LONG)m_desc.Width;
	if (rc.bottom > (LONG)m_desc.Height) rc.bottom = (LONG)m_desc.Height;
	if (rc.right <= rc.left || rc.bottom <= rc.top) return;

	const FormatInfo fi = GetFormatInfo(m_desc.Format, (m_desc.Usage & D3DUSAGE_RENDERTARGET) != 0, m_desc.Width, m_desc.Height);
	const uint8_t *srcMem = m_cpuBuf.data();
	const UINT rw = (UINT)(rc.right - rc.left);
	const UINT rh = (UINT)(rc.bottom - rc.top);
	const bool fullSub = (rc.left == 0 && rc.top == 0 && rw == m_desc.Width && rh == m_desc.Height);
	const bool genMips = m_deferredAutogenMips;

	if (m_needsCpuConv) {
		uint8_t *conv = GetUnlockScratch((size_t)rw * rh * 4u);
		if (conv) {
			const uint8_t *srcBase = srcMem + (size_t)rc.top * (size_t)m_cpuPitch + (size_t)rc.left * fi.bytesPerPixel;
			ConvertSurfaceRectToBgra8(m_desc.Format, srcBase, m_cpuPitch, conv, (int)(rw * 4u), rw, rh);
			m_dev->RecordUploadTex2D(this, m_tex, m_srv, m_subresource, (UINT)rc.left, (UINT)rc.top, rw, rh,
			                         conv, rw * 4u, genMips, fullSub, false, false);
		}
	} else {
		const UINT subPitch = rw * fi.bytesPerPixel;
		if (rc.left == 0 && rw == m_desc.Width && (UINT)m_cpuPitch == subPitch) {
			const uint8_t *srcBase = srcMem + (size_t)rc.top * (size_t)m_cpuPitch;
			m_dev->RecordUploadTex2D(this, m_tex, m_srv, m_subresource, 0, (UINT)rc.top, rw, rh,
			                         srcBase, subPitch, genMips, fullSub, false, false);
		} else {
			uint8_t *packed = GetUnlockScratch((size_t)subPitch * rh);
			if (packed) {
				for (UINT y = 0; y < rh; ++y) {
					const uint8_t *srcRow = srcMem + (size_t)(rc.top + (LONG)y) * (size_t)m_cpuPitch + (size_t)rc.left * fi.bytesPerPixel;
					memcpy(packed + (size_t)y * subPitch, srcRow, subPitch);
				}
				m_dev->RecordUploadTex2D(this, m_tex, m_srv, m_subresource, (UINT)rc.left, (UINT)rc.top, rw, rh,
				                         packed, subPitch, genMips, fullSub, false, false);
			}
		}
	}
}

HRESULT STDMETHODCALLTYPE D11Surface9::GetDC(HDC *phdc)
{
	if (!phdc) return D3DERR_INVALIDCALL;
	const bool hadCpuBuf = !m_cpuBuf.empty();
	const UINT bytes = CalcMipSliceSize(m_desc.Format, m_desc.Width, m_desc.Height);
	m_keepCpuShadow = true;
	bool recovered = false;
	if (!hadCpuBuf && m_uploadedOnce && !m_gpuWritten &&
	    m_dev && m_dev->TryClaimTexLockScratch(this, m_cpuBuf, bytes)) {
		m_cpuPitch = (int)CalcMipRowPitch(m_desc.Format, m_desc.Width);
		recovered = true;
	}
	EnsureCpuBuf();
	if (!recovered && m_dev && m_tex && (m_gpuWritten || (!hadCpuBuf && m_uploadedOnce))) {
		m_dev->ReadbackSurfaceToCpu(this);
		m_gpuWritten = false;
	}
	if (!m_dc) {
		BITMAPINFO bmi = {};
		bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
		bmi.bmiHeader.biWidth = (LONG)m_desc.Width;
		bmi.bmiHeader.biHeight = -(LONG)m_desc.Height;
		bmi.bmiHeader.biPlanes = 1;
		bmi.bmiHeader.biBitCount = 32;
		bmi.bmiHeader.biCompression = BI_RGB;
		m_dc = CreateCompatibleDC(nullptr);
		m_dcBmp = CreateDIBSection(m_dc, &bmi, DIB_RGB_COLORS, &m_dcBits, nullptr, 0);
		if (!m_dc || !m_dcBmp || !m_dcBits) {
			if (m_dc) { DeleteDC(m_dc); m_dc = nullptr; }
			if (m_dcBmp) { DeleteObject(m_dcBmp); m_dcBmp = nullptr; }
			return D3DERR_INVALIDCALL;
		}
		SelectObject(m_dc, m_dcBmp);
	}
	if (m_desc.Format == D3DFMT_A8R8G8B8 || m_desc.Format == D3DFMT_X8R8G8B8)
		memcpy(m_dcBits, m_cpuBuf.data(), std::min(m_cpuBuf.size(), (size_t)m_desc.Width * m_desc.Height * 4u));
	*phdc = m_dc;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D11Surface9::ReleaseDC(HDC hdc)
{
	if (!m_dc || hdc != m_dc) return D3DERR_INVALIDCALL;
	if (m_dcBits && (m_desc.Format == D3DFMT_A8R8G8B8 || m_desc.Format == D3DFMT_X8R8G8B8)) {
		EnsureCpuBuf();
		memcpy(m_cpuBuf.data(), m_dcBits, std::min(m_cpuBuf.size(), (size_t)m_desc.Width * m_desc.Height * 4u));
		if (m_dev && m_tex && m_desc.Pool != D3DPOOL_SYSTEMMEM) {
			RECT fullRc = { 0, 0, (LONG)m_desc.Width, (LONG)m_desc.Height };
			m_dev->QueueDeferredTexUpload(this, fullRc, m_autogenMips && m_subresource == 0);
			m_uploadedOnce = true;
			m_gpuWritten = false;
		}
	}
	return S_OK;
}

// ============================================================================
// D11Texture9
// ============================================================================

D11Texture9::D11Texture9(D3D11Device9 *dev, UINT w, UINT h, UINT levels, UINT gpuMips, DWORD usage, D3DFORMAT fmt, D3DPOOL pool,
                         ID3D11Texture2D *d3dTex, ID3D11ShaderResourceView *srv, const FormatInfo &fi, bool autogenMips,
                         bool poolable)
	: m_dev(dev), m_w(w), m_h(h), m_levels(levels), m_gpuMips(gpuMips), m_usage(usage), m_fmt(fmt), m_pool(pool),
	  m_fi(fi), m_autogenMips(autogenMips), m_poolable(poolable), m_tex(d3dTex), m_srv(srv)
{
	if (!s_vtbl) s_vtbl = *(const void *const *)this;
	m_surfaces.resize(m_levels, nullptr);
}

D11Texture9::~D11Texture9()
{
	SafeRel(m_normRoughSrv);
	SafeRel(m_normRoughTex);
	for (D11Surface9 *s : m_surfaces) delete s;
	m_surfaces.clear();
	if (m_poolable && m_tex && m_srv && m_dev && m_dev == GetActiveD3D11Device() &&
	    m_dev->RecyclePooledTex2D(m_w, m_h, m_gpuMips, m_fi.texFmt, m_autogenMips, m_tex, m_srv)) {
		m_tex = nullptr;
		m_srv = nullptr;
		return;
	}
	SafeRel(m_srv);
	SafeRel(m_tex);
}

HRESULT STDMETHODCALLTYPE D11Texture9::QueryInterface(REFIID riid, void **ppvObj)
{
	if (!ppvObj) return E_POINTER;
	if (riid == IID_D11Texture9) {
		*ppvObj = this;
		AddRefPrivate();
		return S_OK;
	}
	if (riid == IID_IUnknown || riid == IID_IDirect3DResource9 || riid == IID_IDirect3DBaseTexture9 ||
	    riid == IID_IDirect3DTexture9) {
		*ppvObj = this;
		AddRef();
		return S_OK;
	}
	*ppvObj = nullptr;
	return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE D11Texture9::Release()
{
	bool del = false;
	ULONG r = m_refs.ReleasePublic(del);
	if (del) delete this;
	return r;
}

HRESULT STDMETHODCALLTYPE D11Texture9::GetDevice(IDirect3DDevice9 **ppDevice)
{
	if (!ppDevice || !m_dev) return D3DERR_INVALIDCALL;
	*ppDevice = m_dev;
	m_dev->AddRef();
	return S_OK;
}

void STDMETHODCALLTYPE D11Texture9::GenerateMipSubLevels()
{
	if (m_autogenMips && m_dev && m_srv) {
		m_mipGenDirty = false;
		m_dev->RecordGenerateMips(this, m_srv);
	}
}

D11Surface9 *D11Texture9::Surface(UINT level)
{
	if (level >= m_levels) return nullptr;
	if (m_surfaces[level]) return m_surfaces[level];
	D3D11Device9::ApiLockGuard apiLock(m_dev);
	if (!m_surfaces[level]) {
		UINT mw = m_w >> level; if (mw == 0) mw = 1;
		UINT mh = m_h >> level; if (mh == 0) mh = 1;
		D3DSURFACE_DESC sd = {};
		sd.Format = m_fmt;
		sd.Type   = D3DRTYPE_SURFACE;
		sd.Usage  = m_usage;
		sd.Pool   = m_pool;
		sd.MultiSampleType = D3DMULTISAMPLE_NONE;
		sd.Width  = mw;
		sd.Height = mh;

		ID3D11RenderTargetView *rtv = nullptr;
		ID3D11DepthStencilView *dsv = nullptr;
		if (m_tex && m_dev && m_dev->D3D11Dev()) {
			if ((m_usage & D3DUSAGE_DEPTHSTENCIL) || m_fi.isDepth) {
				if (m_fi.dsvFmt != DXGI_FORMAT_UNKNOWN) {
					D3D11_DEPTH_STENCIL_VIEW_DESC dd = {};
					dd.Format = m_fi.dsvFmt;
					dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
					dd.Texture2D.MipSlice = level;
					m_dev->D3D11Dev()->CreateDepthStencilView(m_tex, &dd, &dsv);
				}
			} else if ((m_usage & D3DUSAGE_RENDERTARGET) && m_fi.rtvFmt != DXGI_FORMAT_UNKNOWN) {
				D3D11_RENDER_TARGET_VIEW_DESC rd = {};
				rd.Format = m_fi.rtvFmt;
				rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
				rd.Texture2D.MipSlice = level;
				m_dev->D3D11Dev()->CreateRenderTargetView(m_tex, &rd, &rtv);
			}
		}
		auto *surf = new D11Surface9(m_dev, this, m_tex, rtv, dsv, m_srv, level, sd, m_fi.needsCpuConv);
		surf->m_ownerTex = this;
		surf->m_autogenMips = m_autogenMips;
		if (rtv) rtv->Release();
		if (dsv) dsv->Release();
		m_surfaces[level] = surf;
	}
	return m_surfaces[level];
}

HRESULT STDMETHODCALLTYPE D11Texture9::GetLevelDesc(UINT Level, D3DSURFACE_DESC *pDesc)
{
	if (!pDesc || Level >= m_levels) return D3DERR_INVALIDCALL;
	D11Surface9 *s = Surface(Level);
	return s ? s->GetDesc(pDesc) : D3DERR_INVALIDCALL;
}

HRESULT STDMETHODCALLTYPE D11Texture9::GetSurfaceLevel(UINT Level, IDirect3DSurface9 **ppSurfaceLevel)
{
	if (!ppSurfaceLevel || Level >= m_levels) return D3DERR_INVALIDCALL;
	D11Surface9 *s = Surface(Level);
	if (!s) return D3DERR_INVALIDCALL;
	s->AddRef();
	*ppSurfaceLevel = s;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D11Texture9::LockRect(UINT Level, D3DLOCKED_RECT *pLockedRect, CONST RECT *pRect, DWORD Flags)
{
	D11Surface9 *s = Surface(Level);
	return s ? s->LockRect(pLockedRect, pRect, Flags) : D3DERR_INVALIDCALL;
}

HRESULT STDMETHODCALLTYPE D11Texture9::UnlockRect(UINT Level)
{
	D11Surface9 *s = Surface(Level);
	return s ? s->UnlockRect() : D3DERR_INVALIDCALL;
}

// ============================================================================
// D11CubeTexture9
// ============================================================================

D11CubeTexture9::D11CubeTexture9(D3D11Device9 *dev, UINT edge, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool,
                                 ID3D11Texture2D *d3dTex, ID3D11ShaderResourceView *srv, const FormatInfo &fi, bool autogenMips)
	: m_dev(dev), m_edge(edge), m_levels(levels), m_usage(usage), m_fmt(fmt), m_pool(pool),
	  m_fi(fi), m_autogenMips(autogenMips), m_tex(d3dTex), m_srv(srv)
{
	if (!s_vtbl) s_vtbl = *(const void *const *)this;
	m_surfaces.resize((size_t)m_levels * 6u, nullptr);
}

D11CubeTexture9::~D11CubeTexture9()
{
	for (D11Surface9 *s : m_surfaces) delete s;
	m_surfaces.clear();
	SafeRel(m_srv);
	SafeRel(m_tex);
}

HRESULT STDMETHODCALLTYPE D11CubeTexture9::QueryInterface(REFIID riid, void **ppvObj)
{
	if (!ppvObj) return E_POINTER;
	if (riid == IID_D11CubeTexture9) {
		*ppvObj = this;
		AddRefPrivate();
		return S_OK;
	}
	if (riid == IID_IUnknown || riid == IID_IDirect3DResource9 || riid == IID_IDirect3DBaseTexture9 ||
	    riid == IID_IDirect3DCubeTexture9) {
		*ppvObj = this;
		AddRef();
		return S_OK;
	}
	*ppvObj = nullptr;
	return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE D11CubeTexture9::Release()
{
	bool del = false;
	ULONG r = m_refs.ReleasePublic(del);
	if (del) delete this;
	return r;
}

HRESULT STDMETHODCALLTYPE D11CubeTexture9::GetDevice(IDirect3DDevice9 **ppDevice)
{
	if (!ppDevice || !m_dev) return D3DERR_INVALIDCALL;
	*ppDevice = m_dev;
	m_dev->AddRef();
	return S_OK;
}

void STDMETHODCALLTYPE D11CubeTexture9::GenerateMipSubLevels()
{
	if (m_autogenMips && m_dev && m_srv) {
		m_mipGenDirty = false;
		m_dev->RecordGenerateMipsCube(this, m_srv);
	}
}

HRESULT STDMETHODCALLTYPE D11CubeTexture9::GetLevelDesc(UINT Level, D3DSURFACE_DESC *pDesc)
{
	if (!pDesc || Level >= m_levels) return D3DERR_INVALIDCALL;
	UINT e = m_edge >> Level; if (e == 0) e = 1;
	*pDesc = {};
	pDesc->Format = m_fmt;
	pDesc->Type = D3DRTYPE_SURFACE;
	pDesc->Usage = m_usage;
	pDesc->Pool = m_pool;
	pDesc->Width = e;
	pDesc->Height = e;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D11CubeTexture9::GetCubeMapSurface(D3DCUBEMAP_FACES FaceType, UINT Level, IDirect3DSurface9 **ppCubeMapSurface)
{
	const UINT face = (UINT)FaceType;
	if (!ppCubeMapSurface || face >= 6 || Level >= m_levels) return D3DERR_INVALIDCALL;
	const size_t idx = (size_t)face * m_levels + Level;
	D3D11Device9::ApiLockGuard apiLock(m_dev);
	if (!m_surfaces[idx]) {
		UINT e = m_edge >> Level; if (e == 0) e = 1;
		D3DSURFACE_DESC sd = {};
		sd.Format = m_fmt; sd.Type = D3DRTYPE_SURFACE; sd.Usage = m_usage; sd.Pool = m_pool; sd.Width = e; sd.Height = e;
		ID3D11RenderTargetView *rtv = nullptr;
		if (m_tex && (m_usage & D3DUSAGE_RENDERTARGET) && m_dev && m_dev->D3D11Dev()) {
			D3D11_RENDER_TARGET_VIEW_DESC rd = {};
			rd.Format = m_fi.rtvFmt;
			rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
			rd.Texture2DArray.MipSlice = Level;
			rd.Texture2DArray.FirstArraySlice = face;
			rd.Texture2DArray.ArraySize = 1;
			m_dev->D3D11Dev()->CreateRenderTargetView(m_tex, &rd, &rtv);
		}
		UINT sub = D3D11CalcSubresource(Level, face, m_levels);
		auto *surf = new D11Surface9(m_dev, this, m_tex, rtv, nullptr, m_srv, sub, sd, m_fi.needsCpuConv);
		surf->m_ownerCube = this;
		m_surfaces[idx] = surf;
		if (rtv) rtv->Release();
	}
	m_surfaces[idx]->AddRef();
	*ppCubeMapSurface = m_surfaces[idx];
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D11CubeTexture9::LockRect(D3DCUBEMAP_FACES FaceType, UINT Level, D3DLOCKED_RECT *pLockedRect, CONST RECT *pRect, DWORD Flags)
{
	IDirect3DSurface9 *s = nullptr;
	if (FAILED(GetCubeMapSurface(FaceType, Level, &s)) || !s) return D3DERR_INVALIDCALL;
	HRESULT hr = s->LockRect(pLockedRect, pRect, Flags);
	s->Release();
	return hr;
}

HRESULT STDMETHODCALLTYPE D11CubeTexture9::UnlockRect(D3DCUBEMAP_FACES FaceType, UINT Level)
{
	IDirect3DSurface9 *s = nullptr;
	if (FAILED(GetCubeMapSurface(FaceType, Level, &s)) || !s) return D3DERR_INVALIDCALL;
	HRESULT hr = s->UnlockRect();
	s->Release();
	return hr;
}

// ============================================================================
// D11VertexBuffer9 / D11IndexBuffer9
// ============================================================================

static constexpr UINT kMinTrackedVertexRange = 64u * 1024u;
static constexpr UINT kVertexCompareBlock = 512;

static bool VertexUploadBytesEqual(const uint8_t *left, const uint8_t *right, UINT bytes)
{
	for (; bytes >= 64; bytes -= 64, left += 64, right += 64) {
		const auto equal0 = _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i *>(left)),
		                                 _mm_loadu_si128(reinterpret_cast<const __m128i *>(right)));
		const auto equal1 = _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i *>(left + 16)),
		                                 _mm_loadu_si128(reinterpret_cast<const __m128i *>(right + 16)));
		const auto equal2 = _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i *>(left + 32)),
		                                 _mm_loadu_si128(reinterpret_cast<const __m128i *>(right + 32)));
		const auto equal3 = _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i *>(left + 48)),
		                                 _mm_loadu_si128(reinterpret_cast<const __m128i *>(right + 48)));
		const auto equal = _mm_and_si128(_mm_and_si128(equal0, equal1), _mm_and_si128(equal2, equal3));
		if (_mm_movemask_epi8(equal) != 0xffff) return false;
	}
	for (; bytes >= 16; bytes -= 16, left += 16, right += 16) {
		const auto equal = _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i *>(left)),
		                                _mm_loadu_si128(reinterpret_cast<const __m128i *>(right)));
		if (_mm_movemask_epi8(equal) != 0xffff) return false;
	}
	return bytes == 0 || memcmp(left, right, bytes) == 0;
}

static void TrimVertexUpload(const uint8_t *cpu, const uint8_t *baseline, UINT known, UINT &start, UINT &end)
{
	if (start >= known) {
		while (start < end) {
			const UINT count = (std::min)(end - start, kVertexCompareBlock);
			if (!VertexUploadBytesEqual(cpu + start, baseline + start, count)) break;
			start += count;
		}
	}
	const UINT knownStart = (std::max)(start, known);
	while (end > knownStart) {
		const UINT count = (std::min)(end - knownStart, kVertexCompareBlock);
		if (!VertexUploadBytesEqual(cpu + end - count, baseline + end - count, count)) break;
		end -= count;
	}
}

D11VertexBuffer9::D11VertexBuffer9(D3D11Device9 *dev, UINT length, DWORD usage, DWORD fvf, D3DPOOL pool, ID3D11Buffer *buf)
	: m_dev(dev), m_length(length), m_usage(usage), m_fvf(fvf), m_pool(pool), m_buf(buf)
{
	if (!s_vtbl) s_vtbl = *(const void *const *)this;
}

D11VertexBuffer9::~D11VertexBuffer9()
{
	if (m_buf && m_dev && m_dev == GetActiveD3D11Device() &&
	    m_dev->RecyclePooledBuffer((m_length + 15u) & ~15u, D3D11_BIND_VERTEX_BUFFER, m_buf)) {
		m_buf = nullptr;
		return;
	}
	SafeRel(m_buf);
}

HRESULT STDMETHODCALLTYPE D11VertexBuffer9::QueryInterface(REFIID riid, void **ppvObj)
{
	if (!ppvObj) return E_POINTER;
	if (riid == IID_D11VertexBuffer9) { *ppvObj = this; AddRefPrivate(); return S_OK; }
	if (riid == IID_IUnknown || riid == IID_IDirect3DResource9 || riid == IID_IDirect3DVertexBuffer9) {
		*ppvObj = this; AddRef(); return S_OK;
	}
	*ppvObj = nullptr; return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE D11VertexBuffer9::Release()
{
	bool del = false;
	ULONG r = m_refs.ReleasePublic(del);
	if (del) delete this;
	return r;
}

HRESULT STDMETHODCALLTYPE D11VertexBuffer9::GetDevice(IDirect3DDevice9 **ppDevice)
{
	if (!ppDevice || !m_dev) return D3DERR_INVALIDCALL;
	*ppDevice = m_dev; m_dev->AddRef(); return S_OK;
}

void D11VertexBuffer9::SyncPendingUpload(UINT start, UINT end)
{
	const UINT requestedStart = (std::max)(m_pendingStart, start);
	const UINT requestedEnd = (std::min)(m_pendingEnd, end);
	if (requestedStart >= requestedEnd || !m_dev || !m_buf || m_cpuBuf.empty()) {
		if (start == 0 && end >= m_length) m_pendingStart = m_pendingEnd = 0;
		return;
	}

	start = requestedStart;
	end = requestedEnd;
	if (end - start >= kMinTrackedVertexRange) {
		if (m_uploadBaseline.empty()) {
			m_uploadBaseline.resize(m_length);
			m_baselineStart = m_length;
		}
		TrimVertexUpload(m_cpuBuf.data(), m_uploadBaseline.data(), m_baselineStart, start, end);
	}
	if (start < end) {
		const uint8_t *source = m_cpuBuf.data() + start;
		m_dev->RecordUploadBuffer(this, m_buf, start, source, end - start, false, false, false);
		if (!m_uploadBaseline.empty()) {
			memcpy(m_uploadBaseline.data() + start, source, end - start);
			if (end >= m_baselineStart) m_baselineStart = (std::min)(m_baselineStart, start);
		}
	}
	if (requestedStart == m_pendingStart) m_pendingStart = requestedEnd;
	else if (requestedEnd == m_pendingEnd) m_pendingEnd = requestedStart;
}

HRESULT STDMETHODCALLTYPE D11VertexBuffer9::Lock(UINT OffsetToLock, UINT SizeToLock, void **ppbData, DWORD Flags)
{
	if (!ppbData) return D3DERR_INVALIDCALL;
	if (OffsetToLock >= m_length) return D3DERR_INVALIDCALL;
	const bool hadCpuBuf = m_cpuBuf.size() >= m_length;
	if (!hadCpuBuf && m_uploadedOnce) m_keepCpuShadow = true;
	if (!hadCpuBuf) m_cpuBuf.resize(m_length, 0);
	uint8_t *cpu = m_cpuBuf.data();
	const bool fullWrite = !(Flags & D3DLOCK_READONLY) && OffsetToLock == 0 && (SizeToLock == 0 || SizeToLock >= m_length);
	if (!hadCpuBuf && m_uploadedOnce && !(Flags & D3DLOCK_DISCARD) && !fullWrite && m_dev && m_buf) {
		m_dev->ReadbackBufferToCpu(m_buf, cpu, m_length);
	}
	UINT maxSz = m_length - OffsetToLock;
	UINT sz = (SizeToLock == 0 || SizeToLock > maxSz) ? maxSz : SizeToLock;
	m_lockOff = OffsetToLock;
	m_lockSize = sz;
	m_lockFlags = Flags;
	*ppbData = cpu + OffsetToLock;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D11VertexBuffer9::Unlock()
{
	if ((m_lockFlags & D3DLOCK_READONLY) || !m_dev || !m_buf || m_lockSize == 0 || m_cpuBuf.empty()) {
		m_lockSize = 0;
		return S_OK;
	}
	const UINT start = m_lockOff;
	const UINT end = start + m_lockSize;
	if (IsDynamic()) {
		// Always defer dynamic VB uploads until draw time: small draws (e.g. d3dx9_25 ID3DXSprite
		// SA-MP chat/3D-texts/nametags) are promoted inline into the zero-map dynamic ring/2D-batcher
		// with ZERO GetWriteWatch syscalls and ZERO UpdateSubresource calls!
		if (m_pendingStart < m_pendingEnd) {
			m_pendingStart = (std::min)(m_pendingStart, start);
			m_pendingEnd   = (std::max)(m_pendingEnd, end);
		} else {
			m_pendingStart = start;
			m_pendingEnd   = end;
		}
		m_uploadedOnce = true;
		m_lockSize = 0;
		return S_OK;
	}
	if (start < end) {
		m_dev->RecordUploadBuffer(this, m_buf, start, m_cpuBuf.data() + start, end - start,
		                          false, false, false);
	}
	m_uploadedOnce = true;
	// Keep CPU shadow for small static VBs (<= 64 KB) so partial re-locks never trigger sync=rbBuf GPU readbacks.
	if (!m_keepCpuShadow && m_pool != D3DPOOL_SYSTEMMEM && m_length > 65536u && m_lockOff == 0 && m_lockSize == m_length) {
		std::vector<uint8_t>().swap(m_cpuBuf);
	}
	m_lockSize = 0;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D11VertexBuffer9::GetDesc(D3DVERTEXBUFFER_DESC *pDesc)
{
	if (!pDesc) return D3DERR_INVALIDCALL;
	pDesc->Format = D3DFMT_VERTEXDATA;
	pDesc->Type   = D3DRTYPE_VERTEXBUFFER;
	pDesc->Usage  = m_usage;
	pDesc->Pool   = m_pool;
	pDesc->Size   = m_length;
	pDesc->FVF    = m_fvf;
	return S_OK;
}

D11IndexBuffer9::D11IndexBuffer9(D3D11Device9 *dev, UINT length, DWORD usage, D3DFORMAT fmt, D3DPOOL pool, ID3D11Buffer *buf)
	: m_dev(dev), m_length(length), m_usage(usage), m_fmt(fmt), m_pool(pool), m_buf(buf), m_cpuBuf(length, 0)
{
	if (!s_vtbl) s_vtbl = *(const void *const *)this;
}

D11IndexBuffer9::~D11IndexBuffer9()
{
	if (m_buf && m_dev && m_dev == GetActiveD3D11Device() &&
	    m_dev->RecyclePooledBuffer((m_length + 15u) & ~15u, D3D11_BIND_INDEX_BUFFER, m_buf)) {
		m_buf = nullptr;
		return;
	}
	SafeRel(m_buf);
}

HRESULT STDMETHODCALLTYPE D11IndexBuffer9::QueryInterface(REFIID riid, void **ppvObj)
{
	if (!ppvObj) return E_POINTER;
	if (riid == IID_D11IndexBuffer9) { *ppvObj = this; AddRefPrivate(); return S_OK; }
	if (riid == IID_IUnknown || riid == IID_IDirect3DResource9 || riid == IID_IDirect3DIndexBuffer9) {
		*ppvObj = this; AddRef(); return S_OK;
	}
	*ppvObj = nullptr; return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE D11IndexBuffer9::Release()
{
	bool del = false;
	ULONG r = m_refs.ReleasePublic(del);
	if (del) delete this;
	return r;
}

HRESULT STDMETHODCALLTYPE D11IndexBuffer9::GetDevice(IDirect3DDevice9 **ppDevice)
{
	if (!ppDevice || !m_dev) return D3DERR_INVALIDCALL;
	*ppDevice = m_dev; m_dev->AddRef(); return S_OK;
}

HRESULT STDMETHODCALLTYPE D11IndexBuffer9::Lock(UINT OffsetToLock, UINT SizeToLock, void **ppbData, DWORD Flags)
{
	if (!ppbData) return D3DERR_INVALIDCALL;
	if (OffsetToLock >= m_length) return D3DERR_INVALIDCALL;
	UINT maxSz = m_length - OffsetToLock;
	UINT sz = (SizeToLock == 0 || SizeToLock > maxSz) ? maxSz : SizeToLock;
	m_lockOff = OffsetToLock;
	m_lockSize = sz;
	m_lockFlags = Flags;
	*ppbData = m_cpuBuf.data() + OffsetToLock;
	return S_OK;
}

void D11IndexBuffer9::SyncPendingUpload()
{
	if (m_pendingStart >= m_pendingEnd || !m_dev || !m_buf) {
		m_pendingStart = m_pendingEnd = 0;
		return;
	}
	const UINT start = m_pendingStart;
	const UINT end = (std::min)(m_pendingEnd, m_length);
	m_pendingStart = m_pendingEnd = 0;
	if (start < end) {
		m_dev->RecordUploadBuffer(this, m_buf, start, m_cpuBuf.data() + start, end - start,
		                          false, false, false);
	}
}

HRESULT STDMETHODCALLTYPE D11IndexBuffer9::Unlock()
{
	if ((m_lockFlags & D3DLOCK_READONLY) || !m_dev || !m_buf || m_lockSize == 0) {
		m_lockSize = 0;
		return S_OK;
	}
	if (IsDynamic()) {
		const UINT start = m_lockOff;
		const UINT end = start + m_lockSize;
		if (m_pendingStart < m_pendingEnd) {
			m_pendingStart = (std::min)(m_pendingStart, start);
			m_pendingEnd   = (std::max)(m_pendingEnd, end);
		} else {
			m_pendingStart = start;
			m_pendingEnd   = end;
		}
		m_lockSize = 0;
		return S_OK;
	}
	// All D3D11 IBs use D3D11_USAGE_DEFAULT so UpdateSubresource(&box) uploads ONLY [m_lockOff, m_lockOff + m_lockSize).
	m_dev->RecordUploadBuffer(this, m_buf, m_lockOff, m_cpuBuf.data() + m_lockOff, m_lockSize,
	                          false, false, false);
	m_lockSize = 0;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D11IndexBuffer9::GetDesc(D3DINDEXBUFFER_DESC *pDesc)
{
	if (!pDesc) return D3DERR_INVALIDCALL;
	pDesc->Format = m_fmt;
	pDesc->Type   = D3DRTYPE_INDEXBUFFER;
	pDesc->Usage  = m_usage;
	pDesc->Pool   = m_pool;
	pDesc->Size   = m_length;
	return S_OK;
}

// ============================================================================
// D11VertexDecl9 & FVF Conversion
// ============================================================================

void FvfToVertexElements(DWORD fvf, std::vector<D3DVERTEXELEMENT9> &out)
{
	out.clear();
	WORD off = 0;
	auto push = [&](BYTE type, BYTE usage, BYTE idx) {
		D3DVERTEXELEMENT9 e = { 0, off, type, D3DDECLMETHOD_DEFAULT, usage, idx };
		out.push_back(e);
	};

	DWORD posMask = fvf & D3DFVF_POSITION_MASK;
	if (posMask == D3DFVF_XYZRHW) {
		push(D3DDECLTYPE_FLOAT4, D3DDECLUSAGE_POSITIONT, 0);
		off += 16;
	} else if (posMask == D3DFVF_XYZW) {
		push(D3DDECLTYPE_FLOAT4, D3DDECLUSAGE_POSITION, 0);
		off += 16;
	} else if (posMask == D3DFVF_XYZ) {
		push(D3DDECLTYPE_FLOAT3, D3DDECLUSAGE_POSITION, 0);
		off += 12;
	} else if (posMask >= D3DFVF_XYZB1 && posMask <= D3DFVF_XYZB5) {
		push(D3DDECLTYPE_FLOAT3, D3DDECLUSAGE_POSITION, 0);
		off += 12;
		int nBeta = (int)((posMask - D3DFVF_XYZB1) / 2 + 1);
		bool lastIdx = (fvf & D3DFVF_LASTBETA_UBYTE4) != 0 || (fvf & D3DFVF_LASTBETA_D3DCOLOR) != 0;
		int nWeight = lastIdx ? (nBeta - 1) : nBeta;
		if (nWeight > 0) {
			BYTE wType = (BYTE)((nWeight == 1) ? D3DDECLTYPE_FLOAT1 : (nWeight == 2) ? D3DDECLTYPE_FLOAT2 :
			             (nWeight == 3) ? D3DDECLTYPE_FLOAT3 : D3DDECLTYPE_FLOAT4);
			push(wType, D3DDECLUSAGE_BLENDWEIGHT, 0);
			off += (WORD)(nWeight * 4);
		}
		if (lastIdx) {
			push((BYTE)((fvf & D3DFVF_LASTBETA_D3DCOLOR) ? D3DDECLTYPE_D3DCOLOR : D3DDECLTYPE_UBYTE4), D3DDECLUSAGE_BLENDINDICES, 0);
			off += 4;
		}
	}

	if (fvf & D3DFVF_NORMAL)   { push(D3DDECLTYPE_FLOAT3,   D3DDECLUSAGE_NORMAL, 0); off += 12; }
	if (fvf & D3DFVF_PSIZE)    { push(D3DDECLTYPE_FLOAT1,   D3DDECLUSAGE_PSIZE,  0); off += 4; }
	if (fvf & D3DFVF_DIFFUSE)  { push(D3DDECLTYPE_D3DCOLOR, D3DDECLUSAGE_COLOR,  0); off += 4; }
	if (fvf & D3DFVF_SPECULAR) { push(D3DDECLTYPE_D3DCOLOR, D3DDECLUSAGE_COLOR,  1); off += 4; }

	UINT texCnt = (fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
	if (texCnt > 8) texCnt = 8;
	for (UINT i = 0; i < texCnt; ++i) {
		DWORD szCode = (fvf >> (16 + i * 2)) & 3u;
		BYTE t = D3DDECLTYPE_FLOAT2;
		WORD sz = 8;
		if (szCode == D3DFVF_TEXTUREFORMAT1)      { t = D3DDECLTYPE_FLOAT1; sz = 4; }
		else if (szCode == D3DFVF_TEXTUREFORMAT3) { t = D3DDECLTYPE_FLOAT3; sz = 12; }
		else if (szCode == D3DFVF_TEXTUREFORMAT4) { t = D3DDECLTYPE_FLOAT4; sz = 16; }
		push(t, D3DDECLUSAGE_TEXCOORD, (BYTE)i);
		off += sz;
	}
	out.push_back(D3DDECL_END());
}

D11VertexDecl9::D11VertexDecl9(D3D11Device9 *dev, const D3DVERTEXELEMENT9 *elems) : m_dev(dev)
{
	if (!s_vtbl) s_vtbl = *(const void *const *)this;
	if (elems) {
		for (int i = 0; i < 64 && elems[i].Stream != 0xFF; ++i)
			m_elems.push_back(elems[i]);
	}
	uint64_t h = 14695981039346656037ULL;
	for (const auto &e : m_elems) {
		const uint8_t *p = reinterpret_cast<const uint8_t *>(&e);
		for (size_t k = 0; k < sizeof(e); ++k) { h ^= p[k]; h *= 1099511628211ULL; }
		// The widest input format consumes 16 bytes. Include any padding past the stride.
		if (e.Stream < _countof(m_streamExtent))
			m_streamExtent[e.Stream] = (std::max)(m_streamExtent[e.Stream], static_cast<UINT>(e.Offset) + 16u);
		if (e.Stream != 0) m_singleStream0 = false;
		if (e.Stream < 15 && static_cast<uint8_t>(e.Stream + 1u) > m_maxStream)
			m_maxStream = static_cast<uint8_t>(e.Stream + 1u);
		if (e.Usage == D3DDECLUSAGE_POSITIONT) m_isRhw = true;
		if (e.Usage == D3DDECLUSAGE_NORMAL && e.UsageIndex == 0) m_ffpAttrMask |= (1u << 0);
		if (e.Usage == D3DDECLUSAGE_COLOR && e.UsageIndex == 0)  m_ffpAttrMask |= (1u << 1);
		if (e.Usage == D3DDECLUSAGE_COLOR && e.UsageIndex == 1)  m_ffpAttrMask |= (1u << 2);
		if (e.Usage == D3DDECLUSAGE_TEXCOORD && e.UsageIndex < 4) m_ffpAttrMask |= (1u << (3u + e.UsageIndex));
	}
	m_hash = h;
}

uint32_t D11VertexDecl9::ComputeUbyte4Mask(const std::vector<D3D9VsInputDecl> &vsInputs) const
{
	uint32_t mask = 0;
	for (const auto &vi : vsInputs) {
		if (vi.vReg >= 16) continue;
		for (const auto &e : m_elems) {
			BYTE u = (e.Usage == D3DDECLUSAGE_POSITIONT) ? D3DDECLUSAGE_POSITION : e.Usage;
			if (u == vi.usage && e.UsageIndex == vi.usageIndex) {
				if (e.Type == D3DDECLTYPE_UBYTE4) mask |= (1u << vi.vReg);
				break;
			}
		}
	}
	return mask;
}

uint32_t D11VertexDecl9::ComputeShortMask(const std::vector<D3D9VsInputDecl> &vsInputs) const
{
	// Bits 0..15 = D3DDECLTYPE_SHORT2 (only .xy scaled *32767, .zw stay 0,1)
	// Bits 16..31 = D3DDECLTYPE_SHORT4 (all .xyzw scaled *32767)
	uint32_t mask = 0;
	for (const auto &vi : vsInputs) {
		if (vi.vReg >= 16) continue;
		for (const auto &e : m_elems) {
			BYTE u = (e.Usage == D3DDECLUSAGE_POSITIONT) ? D3DDECLUSAGE_POSITION : e.Usage;
			if (u == vi.usage && e.UsageIndex == vi.usageIndex) {
				if (e.Type == D3DDECLTYPE_SHORT2) mask |= (1u << vi.vReg);
				else if (e.Type == D3DDECLTYPE_SHORT4) mask |= (1u << (vi.vReg + 16u));
				break;
			}
		}
	}
	return mask;
}

HRESULT STDMETHODCALLTYPE D11VertexDecl9::QueryInterface(REFIID riid, void **ppvObj)
{
	if (!ppvObj) return E_POINTER;
	if (riid == IID_D11VertexDecl9) { *ppvObj = this; AddRefPrivate(); return S_OK; }
	if (riid == IID_IUnknown || riid == IID_IDirect3DVertexDeclaration9) {
		*ppvObj = this; AddRef(); return S_OK;
	}
	*ppvObj = nullptr; return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE D11VertexDecl9::Release()
{
	bool del = false;
	ULONG r = m_refs.ReleasePublic(del);
	if (del) delete this;
	return r;
}

HRESULT STDMETHODCALLTYPE D11VertexDecl9::GetDevice(IDirect3DDevice9 **ppDevice)
{
	if (!ppDevice || !m_dev) return D3DERR_INVALIDCALL;
	*ppDevice = m_dev; m_dev->AddRef(); return S_OK;
}

HRESULT STDMETHODCALLTYPE D11VertexDecl9::GetDeclaration(D3DVERTEXELEMENT9 *pElement, UINT *pNumElements)
{
	if (!pNumElements) return D3DERR_INVALIDCALL;
	const UINT n = (UINT)m_elems.size() + 1u;
	*pNumElements = n;
	if (pElement) {
		if (!m_elems.empty()) memcpy(pElement, m_elems.data(), m_elems.size() * sizeof(D3DVERTEXELEMENT9));
		pElement[m_elems.size()] = D3DDECL_END();
	}
	return S_OK;
}

// ============================================================================
// D11VertexShader9 / D11PixelShader9 / D11Query9
// ============================================================================

D11VertexShader9::D11VertexShader9(D3D11Device9 *dev, const DWORD *func, size_t dwords, TranspiledShader &&compiled)
	: m_dev(dev), m_origCode(func, func + dwords), m_compiled(std::move(compiled))
{
	if (!s_vtbl) s_vtbl = *(const void *const *)this;
}

D11VertexShader9::~D11VertexShader9() { SafeRel(m_compiled.vs); SafeRel(m_compiled.ps); }

HRESULT STDMETHODCALLTYPE D11VertexShader9::QueryInterface(REFIID riid, void **ppvObj)
{
	if (!ppvObj) return E_POINTER;
	if (riid == IID_D11VertexShader9) { *ppvObj = this; AddRefPrivate(); return S_OK; }
	if (riid == IID_IUnknown || riid == IID_IDirect3DVertexShader9) {
		*ppvObj = this; AddRef(); return S_OK;
	}
	*ppvObj = nullptr; return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE D11VertexShader9::Release()
{
	bool del = false;
	ULONG r = m_refs.ReleasePublic(del);
	if (del) delete this;
	return r;
}

HRESULT STDMETHODCALLTYPE D11VertexShader9::GetDevice(IDirect3DDevice9 **ppDevice)
{
	if (!ppDevice || !m_dev) return D3DERR_INVALIDCALL;
	*ppDevice = m_dev; m_dev->AddRef(); return S_OK;
}

HRESULT STDMETHODCALLTYPE D11VertexShader9::GetFunction(void *pData, UINT *pSizeOfData)
{
	if (!pSizeOfData) return D3DERR_INVALIDCALL;
	const UINT bytes = (UINT)(m_origCode.size() * sizeof(DWORD));
	if (!pData) { *pSizeOfData = bytes; return S_OK; }
	if (*pSizeOfData < bytes) return D3DERR_INVALIDCALL;
	memcpy(pData, m_origCode.data(), bytes);
	*pSizeOfData = bytes;
	return S_OK;
}

D11PixelShader9::D11PixelShader9(D3D11Device9 *dev, const DWORD *func, size_t dwords, TranspiledShader &&compiled)
	: m_dev(dev), m_origCode(func, func + dwords), m_compiled(std::move(compiled))
{
	if (!s_vtbl) s_vtbl = *(const void *const *)this;
}

D11PixelShader9::~D11PixelShader9() { SafeRel(m_compiled.vs); SafeRel(m_compiled.ps); }

HRESULT STDMETHODCALLTYPE D11PixelShader9::QueryInterface(REFIID riid, void **ppvObj)
{
	if (!ppvObj) return E_POINTER;
	if (riid == IID_D11PixelShader9) { *ppvObj = this; AddRefPrivate(); return S_OK; }
	if (riid == IID_IUnknown || riid == IID_IDirect3DPixelShader9) {
		*ppvObj = this; AddRef(); return S_OK;
	}
	*ppvObj = nullptr; return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE D11PixelShader9::Release()
{
	bool del = false;
	ULONG r = m_refs.ReleasePublic(del);
	if (del) delete this;
	return r;
}

HRESULT STDMETHODCALLTYPE D11PixelShader9::GetDevice(IDirect3DDevice9 **ppDevice)
{
	if (!ppDevice || !m_dev) return D3DERR_INVALIDCALL;
	*ppDevice = m_dev; m_dev->AddRef(); return S_OK;
}

HRESULT STDMETHODCALLTYPE D11PixelShader9::GetFunction(void *pData, UINT *pSizeOfData)
{
	if (!pSizeOfData) return D3DERR_INVALIDCALL;
	const UINT bytes = (UINT)(m_origCode.size() * sizeof(DWORD));
	if (!pData) { *pSizeOfData = bytes; return S_OK; }
	if (*pSizeOfData < bytes) return D3DERR_INVALIDCALL;
	memcpy(pData, m_origCode.data(), bytes);
	*pSizeOfData = bytes;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE D11Query9::QueryInterface(REFIID riid, void **ppvObj)
{
	if (!ppvObj) return E_POINTER;
	if (riid == IID_IUnknown || riid == IID_IDirect3DQuery9) { *ppvObj = this; AddRef(); return S_OK; }
	*ppvObj = nullptr; return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE D11Query9::Release()
{
	bool del = false;
	ULONG r = m_refs.ReleasePublic(del);
	if (del) delete this;
	return r;
}

HRESULT STDMETHODCALLTYPE D11Query9::GetDevice(IDirect3DDevice9 **ppDevice)
{
	if (!ppDevice || !m_dev) return D3DERR_INVALIDCALL;
	*ppDevice = m_dev; m_dev->AddRef(); return S_OK;
}

DWORD STDMETHODCALLTYPE D11Query9::GetDataSize()
{
	return (m_type == D3DQUERYTYPE_TIMESTAMP || m_type == D3DQUERYTYPE_TIMESTAMPFREQ) ? sizeof(UINT64) : sizeof(DWORD);
}

HRESULT STDMETHODCALLTYPE D11Query9::GetData(void *pData, DWORD dwSize, DWORD)
{
	if (pData && dwSize > 0) {
		memset(pData, 0, dwSize);
		if (m_type == D3DQUERYTYPE_EVENT && dwSize >= sizeof(BOOL))
			*(BOOL *)pData = TRUE;
		else if (m_type == D3DQUERYTYPE_OCCLUSION && dwSize >= sizeof(DWORD))
			*(DWORD *)pData = 1024;
		else if (m_type == D3DQUERYTYPE_TIMESTAMPFREQ && dwSize >= sizeof(UINT64))
			*(UINT64 *)pData = 1000000000ULL;
		else if (m_type == D3DQUERYTYPE_TIMESTAMP && dwSize >= sizeof(UINT64)) {
			LARGE_INTEGER qpc = {};
			QueryPerformanceCounter(&qpc);
			*(UINT64 *)pData = (UINT64)qpc.QuadPart;
		}
	}
	return S_OK;
}

} // namespace d11
