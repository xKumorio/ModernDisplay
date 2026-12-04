// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
#pragma once

#include <d3d9.h>
#include <d3d11.h>
#include <stdint.h>
#include <vector>

#include "d3d11_shader_transpiler.h"

namespace d11 {

class D3D11Device9;
class D11Texture9;
class D11CubeTexture9;

// Direct3D 9 dual reference counter (matches native d3d9.dll & DXVK):
// - `pub`:   public COM refcount returned by AddRef() / Release()
// - `total`: pub + private internal refcount (device bindings, StateBlocks, FrameCmdBuffer, D3D11Executor)
// Using two 32-bit counters gives single-instruction x86 LOCK XADD on AddRefPrivate/ReleasePrivate
// instead of 64-bit LOCK CMPXCHG8B retry loops, while preserving exact public-Release() == 0 semantics.
struct DualRefCount {
	volatile LONG pub   = 1;
	volatile LONG total = 1;

	ULONG AddRefPublic()
	{
		InterlockedIncrement(&total);
		return (ULONG)InterlockedIncrement(&pub);
	}
	ULONG ReleasePublic(bool &shouldDelete)
	{
		LONG nextPub = InterlockedDecrement(&pub);
		if (nextPub < 0) {
			InterlockedIncrement(&pub);
			shouldDelete = false;
			return 0;
		}
		LONG rem = InterlockedDecrement(&total);
		shouldDelete = (rem == 0);
		return (ULONG)nextPub;
	}
	void AddRefPrivate()
	{
		InterlockedIncrement(&total);
	}
	bool ReleasePrivate()
	{
		return InterlockedDecrement(&total) == 0;
	}
};

struct FormatInfo {
	DXGI_FORMAT texFmt = DXGI_FORMAT_UNKNOWN;
	DXGI_FORMAT srvFmt = DXGI_FORMAT_UNKNOWN;
	DXGI_FORMAT rtvFmt = DXGI_FORMAT_UNKNOWN;
	DXGI_FORMAT dsvFmt = DXGI_FORMAT_UNKNOWN;
	uint32_t    bytesPerPixel = 4; // or block bytes for BC
	bool        isBlockCompressed = false;
	bool        isDepth = false;
	bool        needsCpuConv = false;
};

FormatInfo GetFormatInfo(D3DFORMAT fmt, bool isRenderTarget, UINT baseW = 4, UINT baseH = 4);
UINT CalcMipRowPitch(D3DFORMAT fmt, UINT w);
UINT CalcMipSliceSize(D3DFORMAT fmt, UINT w, UINT h);
void ConvertSurfaceRectToBgra8(D3DFORMAT srcFmt, const uint8_t *src, int srcPitch,
                               uint8_t *dstBgra, int dstPitch, UINT w, UINT h);
void ConvertBgra8ToSurfaceRect(D3DFORMAT dstFmt, const uint8_t *srcBgra, int srcPitch,
                               uint8_t *dst, int dstPitch, UINT w, UINT h);

// Base tag for fast type/retention checks
enum class ResKind : uint8_t {
	None = 0,
	Texture2D,
	CubeTexture,
	Surface,
	VertexBuffer,
	IndexBuffer,
	VertexDecl,
	VertexShader,
	PixelShader,
	StateBlock,
	Query,
};

class D11Surface9 final : public IDirect3DSurface9 {
public:
	D11Surface9(D3D11Device9 *dev, IUnknown *ownerContainer, ID3D11Texture2D *d3dTex,
	            ID3D11RenderTargetView *rtv, ID3D11DepthStencilView *dsv, ID3D11ShaderResourceView *srv,
	            UINT subresource, const D3DSURFACE_DESC &desc, bool needsCpuConv,
	            bool isMainBB = false, bool isMainDS = false);
	~D11Surface9();

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObj) override;
	ULONG   STDMETHODCALLTYPE AddRef() override;
	ULONG   STDMETHODCALLTYPE Release() override;
	void    AddRefPrivate();
	void    ReleasePrivate();

	HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **ppDevice) override;
	HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, CONST void *, DWORD, DWORD) override { return S_OK; }
	HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, void *, DWORD *) override { return D3DERR_NOTFOUND; }
	HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID) override { return S_OK; }
	DWORD   STDMETHODCALLTYPE SetPriority(DWORD) override { return 0; }
	DWORD   STDMETHODCALLTYPE GetPriority() override { return 0; }
	void    STDMETHODCALLTYPE PreLoad() override {}
	D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_SURFACE; }
	HRESULT STDMETHODCALLTYPE GetContainer(REFIID riid, void **ppContainer) override;
	HRESULT STDMETHODCALLTYPE GetDesc(D3DSURFACE_DESC *pDesc) override;
	HRESULT STDMETHODCALLTYPE LockRect(D3DLOCKED_RECT *pLockedRect, CONST RECT *pRect, DWORD Flags) override;
	HRESULT STDMETHODCALLTYPE UnlockRect() override;
	HRESULT STDMETHODCALLTYPE GetDC(HDC *phdc) override;
	HRESULT STDMETHODCALLTYPE ReleaseDC(HDC hdc) override;

	void UpdateMainTargets(ID3D11Texture2D *tex, ID3D11RenderTargetView *rtv,
	                       ID3D11DepthStencilView *dsv, ID3D11ShaderResourceView *srv,
	                       UINT w, UINT h);
	void DetachDevice() { m_dev = nullptr; }

	ID3D11Texture2D          *D3DTex() const { return m_tex; }
	ID3D11RenderTargetView   *Rtv() const { return m_rtv; }
	ID3D11DepthStencilView   *Dsv() const { return m_dsv; }
	ID3D11ShaderResourceView *Srv() const { return m_srv; }
	UINT                      Subresource() const { return m_subresource; }
	const D3DSURFACE_DESC    &Desc() const { return m_desc; }
	bool                      IsMainBackBuffer() const { return m_isMainBB; }
	bool                      IsMainDepth() const { return m_isMainDS; }
	bool                      NeedsCpuConv() const { return m_needsCpuConv; }
	bool                      HasUploadedOnce() const { return m_uploadedOnce; }
	bool                      IsGpuWritten() const { return m_gpuWritten; }
	bool                      AutogenMips() const { return m_autogenMips; }
	D11Texture9              *OwnerTex() const { return m_ownerTex; }
	D11CubeTexture9          *OwnerCube() const { return m_ownerCube; }
	void                      MarkGpuWritten();
	void                      SetDirtyCmdSeq(uint32_t seq);
	uint32_t                  DirtyCmdSeq() const { return m_dirtyCmdSeq; }
	std::vector<uint8_t>     &CpuBuf() { return m_cpuBuf; }
	int                       CpuPitch() const { return m_cpuPitch; }
	void                      EnsureCpuBuf();
	void                      FlushDeferredUpload();
	bool                      HasDeferredUpload() const { return m_deferredUpload; }
	void                      ClearDeferredUploadFlag() { m_deferredUpload = false; }
	bool                      MergeDeferredUploadRect(const RECT &rc, bool autogenMips);
	uint32_t                  m_lastRetainFrame = 0;
	inline static const void *s_vtbl = nullptr;

private:
	uint32_t                  m_dirtyCmdSeq = 0;
	bool                      m_deferredUpload = false;
	bool                      m_deferredAutogenMips = false;
	RECT                      m_deferredRect = {};
	D3D11Device9             *m_dev;
	IUnknown                 *m_owner; // non-null if owned by Texture/CubeTexture (delegates AddRef/Release)
	D11Texture9              *m_ownerTex = nullptr;
	D11CubeTexture9          *m_ownerCube = nullptr;
	DualRefCount              m_refs;
	ID3D11Texture2D          *m_tex = nullptr;
	ID3D11RenderTargetView   *m_rtv = nullptr;
	ID3D11DepthStencilView   *m_dsv = nullptr;
	ID3D11ShaderResourceView *m_srv = nullptr;
	UINT                      m_subresource = 0;
	D3DSURFACE_DESC           m_desc = {};
	bool                      m_needsCpuConv = false;
	bool                      m_isMainBB = false;
	bool                      m_isMainDS = false;
	bool                      m_autogenMips = false;
	bool                      m_uploadedOnce = false;
	bool                      m_keepCpuShadow = false;
	bool                      m_gpuWritten = false;
	std::vector<uint8_t>      m_cpuBuf;
	uint8_t                  *m_borrowedBuf = nullptr;
	size_t                    m_borrowedBytes = 0;
	int                       m_cpuPitch = 0;
	RECT                      m_lockRect = {};
	bool                      m_hasLockRect = false;
	bool                      m_lockReadOnly = false;
	bool                      m_isLocked = false;
	HDC                       m_dc = nullptr;
	HBITMAP                   m_dcBmp = nullptr;
	void                     *m_dcBits = nullptr;

	friend class D11Texture9;
	friend class D11CubeTexture9;
};

class D11Texture9 final : public IDirect3DTexture9 {
public:
	D11Texture9(D3D11Device9 *dev, UINT w, UINT h, UINT levels, UINT gpuMips, DWORD usage, D3DFORMAT fmt, D3DPOOL pool,
	            ID3D11Texture2D *d3dTex, ID3D11ShaderResourceView *srv, const FormatInfo &fi, bool autogenMips,
	            bool poolable = false);
	~D11Texture9();

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObj) override;
	ULONG   STDMETHODCALLTYPE AddRef() override { return m_refs.AddRefPublic(); }
	ULONG   STDMETHODCALLTYPE Release() override;
	void    AddRefPrivate() { m_refs.AddRefPrivate(); }
	void    ReleasePrivate() { if (m_refs.ReleasePrivate()) delete this; }

	HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **ppDevice) override;
	HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, CONST void *, DWORD, DWORD) override { return S_OK; }
	HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, void *, DWORD *) override { return D3DERR_NOTFOUND; }
	HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID) override { return S_OK; }
	DWORD   STDMETHODCALLTYPE SetPriority(DWORD) override { return 0; }
	DWORD   STDMETHODCALLTYPE GetPriority() override { return 0; }
	void    STDMETHODCALLTYPE PreLoad() override {}
	D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_TEXTURE; }
	DWORD   STDMETHODCALLTYPE SetLOD(DWORD) override { return 0; }
	DWORD   STDMETHODCALLTYPE GetLOD() override { return 0; }
	DWORD   STDMETHODCALLTYPE GetLevelCount() override { return m_levels; }
	HRESULT STDMETHODCALLTYPE SetAutoGenFilterType(D3DTEXTUREFILTERTYPE) override { return S_OK; }
	D3DTEXTUREFILTERTYPE STDMETHODCALLTYPE GetAutoGenFilterType() override { return D3DTEXF_LINEAR; }
	void    STDMETHODCALLTYPE GenerateMipSubLevels() override;
	HRESULT STDMETHODCALLTYPE GetLevelDesc(UINT Level, D3DSURFACE_DESC *pDesc) override;
	HRESULT STDMETHODCALLTYPE GetSurfaceLevel(UINT Level, IDirect3DSurface9 **ppSurfaceLevel) override;
	HRESULT STDMETHODCALLTYPE LockRect(UINT Level, D3DLOCKED_RECT *pLockedRect, CONST RECT *pRect, DWORD Flags) override;
	HRESULT STDMETHODCALLTYPE UnlockRect(UINT Level) override;
	HRESULT STDMETHODCALLTYPE AddDirtyRect(CONST RECT *) override { return S_OK; }

	ID3D11Texture2D          *D3DTex() const { return m_tex; }
	ID3D11ShaderResourceView *Srv() const { return m_srv; }
	D11Surface9              *Surface(UINT level);
	UINT                      Width() const { return m_w; }
	UINT                      Height() const { return m_h; }
	D3DFORMAT                 Format() const { return m_fmt; }
	D3DPOOL                   Pool() const { return m_pool; }
	DWORD                     Usage() const { return m_usage; }
	bool                      NeedsCpuConv() const { return m_fi.needsCpuConv; }
	bool                      AutogenMips() const { return m_autogenMips; }
	void                      MarkMipGenDirty() { if (m_autogenMips) m_mipGenDirty = true; }
	bool                      ConsumeMipGenDirty() { if (!m_mipGenDirty) return false; m_mipGenDirty = false; return true; }
	uint32_t                  m_lastRetainFrame = 0;
	inline static const void *s_vtbl = nullptr;

	// Per-texture engine PBR classification (cached once from RwTexture->name; 0xFF = unclassified)
	// Values: 0=world_default, 5=asphalt, 6=metal_weapon, 7=building_glass, 8=emissive_neon, 9=foliage
	uint8_t                   TexMatClass() const { return m_texMatClass; }
	bool                      IsTexClassified() const { return m_texMatClass != 0xFFu; }
	bool                      AllowAutoNormal() const { return m_allowAutoNormal; }
	void                      SetTexClassification(uint8_t matClass, bool allowAutoNormal) {
		m_allowAutoNormal = allowAutoNormal;
		m_texMatClass = matClass;
	}

	// Render-thread-owned GPU auto-generated tangent-space normal + roughness + cavity map
	uint8_t                   NormGenState() const { return m_normGenState; }
	void                      SetNormGenState(uint8_t st) { m_normGenState = st; }
	ID3D11ShaderResourceView *NormRoughSrv() const { return m_normRoughSrv; }
	void                      SetNormRoughRes(ID3D11Texture2D *tex, ID3D11ShaderResourceView *srv) {
		if (m_normRoughSrv) m_normRoughSrv->Release();
		if (m_normRoughTex) m_normRoughTex->Release();
		m_normRoughTex = tex;
		m_normRoughSrv = srv;
		m_normGenState = (srv != nullptr) ? 1u : 2u;
	}
	void                      InvalidateNormRough() {
		if (m_normRoughSrv) { m_normRoughSrv->Release(); m_normRoughSrv = nullptr; }
		if (m_normRoughTex) { m_normRoughTex->Release(); m_normRoughTex = nullptr; }
		m_normGenState = m_allowAutoNormal ? 0u : 2u;
	}
	void                      DetachNormRough(ID3D11Texture2D *&outTex, ID3D11ShaderResourceView *&outSrv) {
		outTex = m_normRoughTex; m_normRoughTex = nullptr;
		outSrv = m_normRoughSrv; m_normRoughSrv = nullptr;
		m_normGenState = m_allowAutoNormal ? 0u : 2u;
	}

private:
	D3D11Device9             *m_dev;
	DualRefCount              m_refs;
	UINT                      m_w, m_h, m_levels, m_gpuMips;
	DWORD                     m_usage;
	D3DFORMAT                 m_fmt;
	D3DPOOL                   m_pool;
	FormatInfo                m_fi;
	bool                      m_autogenMips;
	bool                      m_mipGenDirty = false;
	bool                      m_poolable = false;
	uint8_t                   m_texMatClass = 0xFFu;
	bool                      m_allowAutoNormal = true;
	uint8_t                   m_normGenState = 0u; // 0=pending, 1=ready, 2=skip
	ID3D11Texture2D          *m_tex = nullptr;
	ID3D11ShaderResourceView *m_srv = nullptr;
	ID3D11Texture2D          *m_normRoughTex = nullptr;
	ID3D11ShaderResourceView *m_normRoughSrv = nullptr;
	std::vector<D11Surface9 *> m_surfaces;
};

class D11CubeTexture9 final : public IDirect3DCubeTexture9 {
public:
	D11CubeTexture9(D3D11Device9 *dev, UINT edge, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool,
	                ID3D11Texture2D *d3dTex, ID3D11ShaderResourceView *srv, const FormatInfo &fi, bool autogenMips = false);
	~D11CubeTexture9();

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObj) override;
	ULONG   STDMETHODCALLTYPE AddRef() override { return m_refs.AddRefPublic(); }
	ULONG   STDMETHODCALLTYPE Release() override;
	void    AddRefPrivate() { m_refs.AddRefPrivate(); }
	void    ReleasePrivate() { if (m_refs.ReleasePrivate()) delete this; }

	HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **ppDevice) override;
	HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, CONST void *, DWORD, DWORD) override { return S_OK; }
	HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, void *, DWORD *) override { return D3DERR_NOTFOUND; }
	HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID) override { return S_OK; }
	DWORD   STDMETHODCALLTYPE SetPriority(DWORD) override { return 0; }
	DWORD   STDMETHODCALLTYPE GetPriority() override { return 0; }
	void    STDMETHODCALLTYPE PreLoad() override {}
	D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_CUBETEXTURE; }
	DWORD   STDMETHODCALLTYPE SetLOD(DWORD) override { return 0; }
	DWORD   STDMETHODCALLTYPE GetLOD() override { return 0; }
	DWORD   STDMETHODCALLTYPE GetLevelCount() override { return m_levels; }
	HRESULT STDMETHODCALLTYPE SetAutoGenFilterType(D3DTEXTUREFILTERTYPE) override { return S_OK; }
	D3DTEXTUREFILTERTYPE STDMETHODCALLTYPE GetAutoGenFilterType() override { return D3DTEXF_LINEAR; }
	void    STDMETHODCALLTYPE GenerateMipSubLevels() override;
	HRESULT STDMETHODCALLTYPE GetLevelDesc(UINT Level, D3DSURFACE_DESC *pDesc) override;
	HRESULT STDMETHODCALLTYPE GetCubeMapSurface(D3DCUBEMAP_FACES FaceType, UINT Level, IDirect3DSurface9 **ppCubeMapSurface) override;
	HRESULT STDMETHODCALLTYPE LockRect(D3DCUBEMAP_FACES FaceType, UINT Level, D3DLOCKED_RECT *pLockedRect, CONST RECT *pRect, DWORD Flags) override;
	HRESULT STDMETHODCALLTYPE UnlockRect(D3DCUBEMAP_FACES FaceType, UINT Level) override;
	HRESULT STDMETHODCALLTYPE AddDirtyRect(D3DCUBEMAP_FACES, CONST RECT *) override { return S_OK; }

	ID3D11Texture2D          *D3DTex() const { return m_tex; }
	ID3D11ShaderResourceView *Srv() const { return m_srv; }
	bool                      AutogenMips() const { return m_autogenMips; }
	void                      MarkMipGenDirty() { if (m_autogenMips) m_mipGenDirty = true; }
	bool                      ConsumeMipGenDirty() { if (!m_mipGenDirty) return false; m_mipGenDirty = false; return true; }
	uint32_t                  m_lastRetainFrame = 0;
	inline static const void *s_vtbl = nullptr;

private:
	D3D11Device9             *m_dev;
	DualRefCount              m_refs;
	UINT                      m_edge, m_levels;
	DWORD                     m_usage;
	D3DFORMAT                 m_fmt;
	D3DPOOL                   m_pool;
	FormatInfo                m_fi;
	bool                      m_autogenMips = false;
	bool                      m_mipGenDirty = false;
	ID3D11Texture2D          *m_tex = nullptr;
	ID3D11ShaderResourceView *m_srv = nullptr;
	std::vector<D11Surface9 *> m_surfaces; // 6 * m_levels
};

class D11VertexBuffer9 final : public IDirect3DVertexBuffer9 {
public:
	D11VertexBuffer9(D3D11Device9 *dev, UINT length, DWORD usage, DWORD fvf, D3DPOOL pool, ID3D11Buffer *buf);
	~D11VertexBuffer9();

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObj) override;
	ULONG   STDMETHODCALLTYPE AddRef() override { return m_refs.AddRefPublic(); }
	ULONG   STDMETHODCALLTYPE Release() override;
	void    AddRefPrivate() { m_refs.AddRefPrivate(); }
	void    ReleasePrivate() { if (m_refs.ReleasePrivate()) delete this; }

	HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **ppDevice) override;
	HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, CONST void *, DWORD, DWORD) override { return S_OK; }
	HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, void *, DWORD *) override { return D3DERR_NOTFOUND; }
	HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID) override { return S_OK; }
	DWORD   STDMETHODCALLTYPE SetPriority(DWORD) override { return 0; }
	DWORD   STDMETHODCALLTYPE GetPriority() override { return 0; }
	void    STDMETHODCALLTYPE PreLoad() override {}
	D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_VERTEXBUFFER; }
	HRESULT STDMETHODCALLTYPE Lock(UINT OffsetToLock, UINT SizeToLock, void **ppbData, DWORD Flags) override;
	HRESULT STDMETHODCALLTYPE Unlock() override;
	HRESULT STDMETHODCALLTYPE GetDesc(D3DVERTEXBUFFER_DESC *pDesc) override;

	ID3D11Buffer  *D3DBuf() const { return m_buf; }
	bool           IsDynamic() const { return (m_usage & D3DUSAGE_DYNAMIC) != 0; }
	UINT           Length() const { return m_length; }
	const uint8_t *CpuData() const { return m_cpuBuf.empty() ? nullptr : m_cpuBuf.data(); }
	bool           CanDeferUploads() const { return IsDynamic(); }
	bool           HasPendingUpload() const { return m_pendingStart < m_pendingEnd; }
	void           SyncPendingUpload(UINT start, UINT end);
	uint32_t       m_lastRetainFrame = 0;
	inline static const void *s_vtbl = nullptr;

private:
	D3D11Device9        *m_dev;
	DualRefCount         m_refs;
	UINT                 m_length;
	DWORD                m_usage;
	DWORD                m_fvf;
	D3DPOOL              m_pool;
	ID3D11Buffer        *m_buf = nullptr;
	std::vector<uint8_t> m_cpuBuf;
	UINT                 m_lockOff = 0;
	UINT                 m_lockSize = 0;
	DWORD                m_lockFlags = 0;
	bool                 m_uploadedOnce = false;
	bool                 m_keepCpuShadow = false;
	std::vector<uint8_t> m_uploadBaseline;
	UINT                 m_baselineStart = 0;
	UINT                 m_pendingStart = 0;
	UINT                 m_pendingEnd = 0;
};

class D11IndexBuffer9 final : public IDirect3DIndexBuffer9 {
public:
	D11IndexBuffer9(D3D11Device9 *dev, UINT length, DWORD usage, D3DFORMAT fmt, D3DPOOL pool, ID3D11Buffer *buf);
	~D11IndexBuffer9();

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObj) override;
	ULONG   STDMETHODCALLTYPE AddRef() override { return m_refs.AddRefPublic(); }
	ULONG   STDMETHODCALLTYPE Release() override;
	void    AddRefPrivate() { m_refs.AddRefPrivate(); }
	void    ReleasePrivate() { if (m_refs.ReleasePrivate()) delete this; }

	HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **ppDevice) override;
	HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, CONST void *, DWORD, DWORD) override { return S_OK; }
	HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, void *, DWORD *) override { return D3DERR_NOTFOUND; }
	HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID) override { return S_OK; }
	DWORD   STDMETHODCALLTYPE SetPriority(DWORD) override { return 0; }
	DWORD   STDMETHODCALLTYPE GetPriority() override { return 0; }
	void    STDMETHODCALLTYPE PreLoad() override {}
	D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_INDEXBUFFER; }
	HRESULT STDMETHODCALLTYPE Lock(UINT OffsetToLock, UINT SizeToLock, void **ppbData, DWORD Flags) override;
	HRESULT STDMETHODCALLTYPE Unlock() override;
	HRESULT STDMETHODCALLTYPE GetDesc(D3DINDEXBUFFER_DESC *pDesc) override;

	ID3D11Buffer  *D3DBuf() const { return m_buf; }
	DXGI_FORMAT    DxgiFormat() const { return (m_fmt == D3DFMT_INDEX32) ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT; }
	bool           IsIndex32() const { return m_fmt == D3DFMT_INDEX32; }
	bool           IsDynamic() const { return (m_usage & D3DUSAGE_DYNAMIC) != 0; }
	UINT           Length() const { return m_length; }
	const uint8_t *CpuData() const { return m_cpuBuf.data(); }
	bool           HasPendingUpload() const { return m_pendingStart < m_pendingEnd; }
	void           SyncPendingUpload();
	uint32_t       m_lastRetainFrame = 0;
	inline static const void *s_vtbl = nullptr;

private:
	D3D11Device9        *m_dev;
	DualRefCount         m_refs;
	UINT                 m_length;
	DWORD                m_usage;
	D3DFORMAT            m_fmt;
	D3DPOOL              m_pool;
	ID3D11Buffer        *m_buf = nullptr;
	std::vector<uint8_t> m_cpuBuf;
	UINT                 m_lockOff = 0;
	UINT                 m_lockSize = 0;
	DWORD                m_lockFlags = 0;
	bool                 m_uploadedOnce = false;
	bool                 m_keepCpuShadow = false;
	UINT                 m_pendingStart = 0;
	UINT                 m_pendingEnd = 0;
};

class D11VertexDecl9 final : public IDirect3DVertexDeclaration9 {
public:
	D11VertexDecl9(D3D11Device9 *dev, const D3DVERTEXELEMENT9 *elems);
	~D11VertexDecl9() = default;

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObj) override;
	ULONG   STDMETHODCALLTYPE AddRef() override { return m_refs.AddRefPublic(); }
	ULONG   STDMETHODCALLTYPE Release() override;
	void    AddRefPrivate() { m_refs.AddRefPrivate(); }
	void    ReleasePrivate() { if (m_refs.ReleasePrivate()) delete this; }
	HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **ppDevice) override;
	HRESULT STDMETHODCALLTYPE GetDeclaration(D3DVERTEXELEMENT9 *pElement, UINT *pNumElements) override;

	const std::vector<D3DVERTEXELEMENT9> &Elements() const { return m_elems; }
	UINT StreamExtent(UINT stream) const { return m_streamExtent[stream]; }
	uint64_t Hash() const { return m_hash; }
	uint32_t FfpAttrMask() const { return m_ffpAttrMask; }
	bool     IsRhw() const { return m_isRhw; }
	bool     IsSingleStream0() const { return m_singleStream0; }
	UINT     MaxStreamCount() const { return (UINT)m_maxStream; }
	uint32_t ComputeUbyte4Mask(const std::vector<D3D9VsInputDecl> &vsInputs) const;
	uint32_t ComputeShortMask(const std::vector<D3D9VsInputDecl> &vsInputs) const;
	uint32_t m_lastRetainFrame = 0;
	inline static const void *s_vtbl = nullptr;

private:
	D3D11Device9                  *m_dev;
	DualRefCount                   m_refs;
	std::vector<D3DVERTEXELEMENT9> m_elems;
	UINT                           m_streamExtent[16] = {};
	uint64_t                       m_hash = 0;
	uint32_t                       m_ffpAttrMask = 0;
	bool                           m_isRhw = false;
	bool                           m_singleStream0 = true;
	uint8_t                        m_maxStream = 1;
};

class D11VertexShader9 final : public IDirect3DVertexShader9 {
public:
	D11VertexShader9(D3D11Device9 *dev, const DWORD *func, size_t dwords, TranspiledShader &&compiled);
	~D11VertexShader9();

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObj) override;
	ULONG   STDMETHODCALLTYPE AddRef() override { return m_refs.AddRefPublic(); }
	ULONG   STDMETHODCALLTYPE Release() override;
	void    AddRefPrivate() { m_refs.AddRefPrivate(); }
	void    ReleasePrivate() { if (m_refs.ReleasePrivate()) delete this; }
	HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **ppDevice) override;
	HRESULT STDMETHODCALLTYPE GetFunction(void *pData, UINT *pSizeOfData) override;

	const TranspiledShader &Compiled() const { return m_compiled; }
	uint32_t m_lastRetainFrame = 0;
	inline static const void *s_vtbl = nullptr;

private:
	D3D11Device9      *m_dev;
	DualRefCount       m_refs;
	std::vector<DWORD> m_origCode;
	TranspiledShader   m_compiled;
};

class D11PixelShader9 final : public IDirect3DPixelShader9 {
public:
	D11PixelShader9(D3D11Device9 *dev, const DWORD *func, size_t dwords, TranspiledShader &&compiled);
	~D11PixelShader9();

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObj) override;
	ULONG   STDMETHODCALLTYPE AddRef() override { return m_refs.AddRefPublic(); }
	ULONG   STDMETHODCALLTYPE Release() override;
	void    AddRefPrivate() { m_refs.AddRefPrivate(); }
	void    ReleasePrivate() { if (m_refs.ReleasePrivate()) delete this; }
	HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **ppDevice) override;
	HRESULT STDMETHODCALLTYPE GetFunction(void *pData, UINT *pSizeOfData) override;

	const TranspiledShader &Compiled() const { return m_compiled; }
	uint32_t m_lastRetainFrame = 0;
	inline static const void *s_vtbl = nullptr;

private:
	D3D11Device9      *m_dev;
	DualRefCount       m_refs;
	std::vector<DWORD> m_origCode;
	TranspiledShader   m_compiled;
};

class D11Query9 final : public IDirect3DQuery9 {
public:
	D11Query9(D3D11Device9 *dev, D3DQUERYTYPE type) : m_dev(dev), m_type(type) {}
	~D11Query9() = default;

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObj) override;
	ULONG   STDMETHODCALLTYPE AddRef() override { return m_refs.AddRefPublic(); }
	ULONG   STDMETHODCALLTYPE Release() override;
	void    AddRefPrivate() { m_refs.AddRefPrivate(); }
	void    ReleasePrivate() { if (m_refs.ReleasePrivate()) delete this; }
	HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **ppDevice) override;
	D3DQUERYTYPE STDMETHODCALLTYPE GetType() override { return m_type; }
	DWORD   STDMETHODCALLTYPE GetDataSize() override;
	HRESULT STDMETHODCALLTYPE Issue(DWORD) override { return S_OK; }
	HRESULT STDMETHODCALLTYPE GetData(void *pData, DWORD dwSize, DWORD dwGetDataFlags) override;

private:
	D3D11Device9 *m_dev;
	DualRefCount  m_refs;
	D3DQUERYTYPE  m_type;
};

// Build canonical D3DVERTEXELEMENT9 array from a D3DFVF bitmask.
void FvfToVertexElements(DWORD fvf, std::vector<D3DVERTEXELEMENT9> &out);

// Safe interface tag extraction for our native D3D11 COM wrappers
extern const GUID IID_D11Texture9;
extern const GUID IID_D11CubeTexture9;
extern const GUID IID_D11Surface9;
extern const GUID IID_D11VertexBuffer9;
extern const GUID IID_D11IndexBuffer9;
extern const GUID IID_D11VertexDecl9;
extern const GUID IID_D11VertexShader9;
extern const GUID IID_D11PixelShader9;

inline D11Texture9      *AsD11Texture(IDirect3DBaseTexture9 *p) { if (!p) return nullptr; if (*(const void *const *)p == D11Texture9::s_vtbl) return static_cast<D11Texture9 *>(p); D11Texture9 *r = nullptr; if (SUCCEEDED(p->QueryInterface(IID_D11Texture9, (void **)&r)) && r) { r->ReleasePrivate(); return r; } return nullptr; }
inline D11CubeTexture9  *AsD11Cube(IDirect3DBaseTexture9 *p)    { if (!p) return nullptr; if (*(const void *const *)p == D11CubeTexture9::s_vtbl) return static_cast<D11CubeTexture9 *>(p); D11CubeTexture9 *r = nullptr; if (SUCCEEDED(p->QueryInterface(IID_D11CubeTexture9, (void **)&r)) && r) { r->ReleasePrivate(); return r; } return nullptr; }
inline D11Surface9      *AsD11Surface(IDirect3DSurface9 *p)     { if (!p) return nullptr; if (*(const void *const *)p == D11Surface9::s_vtbl) return static_cast<D11Surface9 *>(p); D11Surface9 *r = nullptr; if (SUCCEEDED(p->QueryInterface(IID_D11Surface9, (void **)&r)) && r) { r->ReleasePrivate(); return r; } return nullptr; }
inline D11VertexBuffer9 *AsD11VB(IDirect3DVertexBuffer9 *p)     { if (!p) return nullptr; if (*(const void *const *)p == D11VertexBuffer9::s_vtbl) return static_cast<D11VertexBuffer9 *>(p); D11VertexBuffer9 *r = nullptr; if (SUCCEEDED(p->QueryInterface(IID_D11VertexBuffer9, (void **)&r)) && r) { r->ReleasePrivate(); return r; } return nullptr; }
inline D11IndexBuffer9  *AsD11IB(IDirect3DIndexBuffer9 *p)      { if (!p) return nullptr; if (*(const void *const *)p == D11IndexBuffer9::s_vtbl) return static_cast<D11IndexBuffer9 *>(p); D11IndexBuffer9 *r = nullptr; if (SUCCEEDED(p->QueryInterface(IID_D11IndexBuffer9, (void **)&r)) && r) { r->ReleasePrivate(); return r; } return nullptr; }
inline D11VertexDecl9   *AsD11VDecl(IDirect3DVertexDeclaration9 *p) { if (!p) return nullptr; if (*(const void *const *)p == D11VertexDecl9::s_vtbl) return static_cast<D11VertexDecl9 *>(p); D11VertexDecl9 *r = nullptr; if (SUCCEEDED(p->QueryInterface(IID_D11VertexDecl9, (void **)&r)) && r) { r->ReleasePrivate(); return r; } return nullptr; }
inline D11VertexShader9 *AsD11VS(IDirect3DVertexShader9 *p)     { if (!p) return nullptr; if (*(const void *const *)p == D11VertexShader9::s_vtbl) return static_cast<D11VertexShader9 *>(p); D11VertexShader9 *r = nullptr; if (SUCCEEDED(p->QueryInterface(IID_D11VertexShader9, (void **)&r)) && r) { r->ReleasePrivate(); return r; } return nullptr; }
inline D11PixelShader9  *AsD11PS(IDirect3DPixelShader9 *p)      { if (!p) return nullptr; if (*(const void *const *)p == D11PixelShader9::s_vtbl) return static_cast<D11PixelShader9 *>(p); D11PixelShader9 *r = nullptr; if (SUCCEEDED(p->QueryInterface(IID_D11PixelShader9, (void **)&r)) && r) { r->ReleasePrivate(); return r; } return nullptr; }

// Single-atomic private-ref acquisition (fast vtable check skips virtual QueryInterface & 16-byte GUID compare)
inline D11Texture9      *AcquireD11Texture(IDirect3DBaseTexture9 *p)     { if (!p) return nullptr; if (*(const void *const *)p == D11Texture9::s_vtbl) { auto *t = static_cast<D11Texture9 *>(p); t->AddRefPrivate(); return t; } D11Texture9 *r = nullptr; return (SUCCEEDED(p->QueryInterface(IID_D11Texture9, (void **)&r)) && r) ? r : nullptr; }
inline D11CubeTexture9  *AcquireD11Cube(IDirect3DBaseTexture9 *p)        { if (!p) return nullptr; if (*(const void *const *)p == D11CubeTexture9::s_vtbl) { auto *t = static_cast<D11CubeTexture9 *>(p); t->AddRefPrivate(); return t; } D11CubeTexture9 *r = nullptr; return (SUCCEEDED(p->QueryInterface(IID_D11CubeTexture9, (void **)&r)) && r) ? r : nullptr; }
inline D11VertexBuffer9 *AcquireD11VB(IDirect3DVertexBuffer9 *p)         { if (!p) return nullptr; if (*(const void *const *)p == D11VertexBuffer9::s_vtbl) { auto *t = static_cast<D11VertexBuffer9 *>(p); t->AddRefPrivate(); return t; } D11VertexBuffer9 *r = nullptr; return (SUCCEEDED(p->QueryInterface(IID_D11VertexBuffer9, (void **)&r)) && r) ? r : nullptr; }
inline D11IndexBuffer9  *AcquireD11IB(IDirect3DIndexBuffer9 *p)          { if (!p) return nullptr; if (*(const void *const *)p == D11IndexBuffer9::s_vtbl) { auto *t = static_cast<D11IndexBuffer9 *>(p); t->AddRefPrivate(); return t; } D11IndexBuffer9 *r = nullptr; return (SUCCEEDED(p->QueryInterface(IID_D11IndexBuffer9, (void **)&r)) && r) ? r : nullptr; }
inline D11VertexDecl9   *AcquireD11VDecl(IDirect3DVertexDeclaration9 *p) { if (!p) return nullptr; if (*(const void *const *)p == D11VertexDecl9::s_vtbl) { auto *t = static_cast<D11VertexDecl9 *>(p); t->AddRefPrivate(); return t; } D11VertexDecl9 *r = nullptr; return (SUCCEEDED(p->QueryInterface(IID_D11VertexDecl9, (void **)&r)) && r) ? r : nullptr; }
inline D11VertexShader9 *AcquireD11VS(IDirect3DVertexShader9 *p)         { if (!p) return nullptr; if (*(const void *const *)p == D11VertexShader9::s_vtbl) { auto *t = static_cast<D11VertexShader9 *>(p); t->AddRefPrivate(); return t; } D11VertexShader9 *r = nullptr; return (SUCCEEDED(p->QueryInterface(IID_D11VertexShader9, (void **)&r)) && r) ? r : nullptr; }
inline D11PixelShader9  *AcquireD11PS(IDirect3DPixelShader9 *p)          { if (!p) return nullptr; if (*(const void *const *)p == D11PixelShader9::s_vtbl) { auto *t = static_cast<D11PixelShader9 *>(p); t->AddRefPrivate(); return t; } D11PixelShader9 *r = nullptr; return (SUCCEEDED(p->QueryInterface(IID_D11PixelShader9, (void **)&r)) && r) ? r : nullptr; }

inline void PrivAddRef(IDirect3DBaseTexture9 *p)       { if (!p) return; if (auto *t = AsD11Texture(p)) t->AddRefPrivate(); else if (auto *c = AsD11Cube(p)) c->AddRefPrivate(); else p->AddRef(); }
inline void PrivRelease(IDirect3DBaseTexture9 *p)      { if (!p) return; if (auto *t = AsD11Texture(p)) t->ReleasePrivate(); else if (auto *c = AsD11Cube(p)) c->ReleasePrivate(); else p->Release(); }
inline void PrivAddRef(IDirect3DSurface9 *p)           { if (!p) return; if (auto *s = AsD11Surface(p)) s->AddRefPrivate(); else p->AddRef(); }
inline void PrivRelease(IDirect3DSurface9 *p)          { if (!p) return; if (auto *s = AsD11Surface(p)) s->ReleasePrivate(); else p->Release(); }
inline void PrivAddRef(IDirect3DVertexBuffer9 *p)      { if (!p) return; if (auto *b = AsD11VB(p)) b->AddRefPrivate(); else p->AddRef(); }
inline void PrivRelease(IDirect3DVertexBuffer9 *p)     { if (!p) return; if (auto *b = AsD11VB(p)) b->ReleasePrivate(); else p->Release(); }
inline void PrivAddRef(IDirect3DIndexBuffer9 *p)       { if (!p) return; if (auto *b = AsD11IB(p)) b->AddRefPrivate(); else p->AddRef(); }
inline void PrivRelease(IDirect3DIndexBuffer9 *p)      { if (!p) return; if (auto *b = AsD11IB(p)) b->ReleasePrivate(); else p->Release(); }
inline void PrivAddRef(IDirect3DVertexDeclaration9 *p) { if (!p) return; if (auto *d = AsD11VDecl(p)) d->AddRefPrivate(); else p->AddRef(); }
inline void PrivRelease(IDirect3DVertexDeclaration9 *p){ if (!p) return; if (auto *d = AsD11VDecl(p)) d->ReleasePrivate(); else p->Release(); }
inline void PrivAddRef(IDirect3DVertexShader9 *p)      { if (!p) return; if (auto *v = AsD11VS(p)) v->AddRefPrivate(); else p->AddRef(); }
inline void PrivRelease(IDirect3DVertexShader9 *p)     { if (!p) return; if (auto *v = AsD11VS(p)) v->ReleasePrivate(); else p->Release(); }
inline void PrivAddRef(IDirect3DPixelShader9 *p)       { if (!p) return; if (auto *s = AsD11PS(p)) s->AddRefPrivate(); else p->AddRef(); }
inline void PrivRelease(IDirect3DPixelShader9 *p)      { if (!p) return; if (auto *s = AsD11PS(p)) s->ReleasePrivate(); else p->Release(); }

template <typename T>
inline void SafePrivRel(T *&p) { if (p) { PrivRelease(p); p = nullptr; } }

} // namespace d11
