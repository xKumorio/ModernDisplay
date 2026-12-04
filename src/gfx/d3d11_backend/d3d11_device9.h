// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
#pragma once

#include <d3d9.h>
#include <d3d11.h>
#include <stdint.h>
#include <unordered_map>
#include <vector>

#include "../d3d9_proxy.h"
#include "../d3d11_presenter.h"
#include "../trilogy/trilogy_pipeline.h"
#include "../../core/frame_pacer.h"
#include "d3d11_resources9.h"
#include "d3d11_cmd_stream.h"

namespace d11 {

class D11SwapChain9;
class D11StateBlock9;

// Complete Native D3D11 implementation of IDirect3DDevice9 for GTA:SA + SA-MP + ImGui + Mods.
// Main thread records zero-overhead binary commands into a double-buffered FrameCmdBuffer;
// D3D11Presenter's dedicated render thread replays them exclusively on ID3D11DeviceContext
// and immediately executes ModernDisplay's post-processing + DXGI Flip Present.
class D3D11Device9 final : public IDirect3DDevice9 {
public:
	D3D11Device9(IDirect3D9 *parentD3D, HWND gameHwnd, const D3DPRESENT_PARAMETERS &pp,
	             UINT adapter, D3DDEVTYPE devType, DWORD behaviorFlags, LUID luid, bool hasLuid);
	~D3D11Device9();

	bool Initialize();

	// IUnknown
	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObj) override;
	ULONG   STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&m_ref); }
	ULONG   STDMETHODCALLTYPE Release() override;

	// IDirect3DDevice9
	HRESULT STDMETHODCALLTYPE TestCooperativeLevel() override { return S_OK; }
	UINT    STDMETHODCALLTYPE GetAvailableTextureMem() override { return 1024u * 1024u * 1024u; }
	HRESULT STDMETHODCALLTYPE EvictManagedResources() override { return S_OK; }
	HRESULT STDMETHODCALLTYPE GetDirect3D(IDirect3D9 **ppD3D9) override;
	HRESULT STDMETHODCALLTYPE GetDeviceCaps(D3DCAPS9 *pCaps) override;
	HRESULT STDMETHODCALLTYPE GetDisplayMode(UINT iSwapChain, D3DDISPLAYMODE *pMode) override;
	HRESULT STDMETHODCALLTYPE GetCreationParameters(D3DDEVICE_CREATION_PARAMETERS *pParameters) override;
	HRESULT STDMETHODCALLTYPE SetCursorProperties(UINT XHotSpot, UINT YHotSpot, IDirect3DSurface9 *pCursorBitmap) override;
	void    STDMETHODCALLTYPE SetCursorPosition(int X, int Y, DWORD Flags) override;
	BOOL    STDMETHODCALLTYPE ShowCursor(BOOL bShow) override;
	HRESULT STDMETHODCALLTYPE CreateAdditionalSwapChain(D3DPRESENT_PARAMETERS *pPP, IDirect3DSwapChain9 **pSwapChain) override;
	HRESULT STDMETHODCALLTYPE GetSwapChain(UINT iSwapChain, IDirect3DSwapChain9 **pSwapChain) override;
	UINT    STDMETHODCALLTYPE GetNumberOfSwapChains() override { return 1; }
	HRESULT STDMETHODCALLTYPE Reset(D3DPRESENT_PARAMETERS *pPresentationParameters) override;
	HRESULT STDMETHODCALLTYPE Present(CONST RECT *pSourceRect, CONST RECT *pDestRect, HWND hDestWindowOverride, CONST RGNDATA *pDirtyRegion) override;
	HRESULT STDMETHODCALLTYPE GetBackBuffer(UINT iSwapChain, UINT iBackBuffer, D3DBACKBUFFER_TYPE Type, IDirect3DSurface9 **ppBackBuffer) override;
	HRESULT STDMETHODCALLTYPE GetRasterStatus(UINT iSwapChain, D3DRASTER_STATUS *pRasterStatus) override;
	HRESULT STDMETHODCALLTYPE SetDialogBoxMode(BOOL) override { return S_OK; }
	void    STDMETHODCALLTYPE SetGammaRamp(UINT iSwapChain, DWORD Flags, CONST D3DGAMMARAMP *pRamp) override;
	void    STDMETHODCALLTYPE GetGammaRamp(UINT iSwapChain, D3DGAMMARAMP *pRamp) override;
	HRESULT STDMETHODCALLTYPE CreateTexture(UINT Width, UINT Height, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DTexture9 **ppTexture, HANDLE *pSharedHandle) override;
	HRESULT STDMETHODCALLTYPE CreateVolumeTexture(UINT, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DVolumeTexture9 **, HANDLE *) override { return D3DERR_NOTAVAILABLE; }
	HRESULT STDMETHODCALLTYPE CreateCubeTexture(UINT EdgeLength, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DCubeTexture9 **ppCubeTexture, HANDLE *pSharedHandle) override;
	HRESULT STDMETHODCALLTYPE CreateVertexBuffer(UINT Length, DWORD Usage, DWORD FVF, D3DPOOL Pool, IDirect3DVertexBuffer9 **ppVertexBuffer, HANDLE *pSharedHandle) override;
	HRESULT STDMETHODCALLTYPE CreateIndexBuffer(UINT Length, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DIndexBuffer9 **ppIndexBuffer, HANDLE *pSharedHandle) override;
	HRESULT STDMETHODCALLTYPE CreateRenderTarget(UINT Width, UINT Height, D3DFORMAT Format, D3DMULTISAMPLE_TYPE MultiSample, DWORD MultisampleQuality, BOOL Lockable, IDirect3DSurface9 **ppSurface, HANDLE *pSharedHandle) override;
	HRESULT STDMETHODCALLTYPE CreateDepthStencilSurface(UINT Width, UINT Height, D3DFORMAT Format, D3DMULTISAMPLE_TYPE MultiSample, DWORD MultisampleQuality, BOOL Discard, IDirect3DSurface9 **ppSurface, HANDLE *pSharedHandle) override;
	HRESULT STDMETHODCALLTYPE UpdateSurface(IDirect3DSurface9 *pSourceSurface, CONST RECT *pSourceRect, IDirect3DSurface9 *pDestinationSurface, CONST POINT *pDestPoint) override;
	HRESULT STDMETHODCALLTYPE UpdateTexture(IDirect3DBaseTexture9 *pSourceTexture, IDirect3DBaseTexture9 *pDestinationTexture) override;
	HRESULT STDMETHODCALLTYPE GetRenderTargetData(IDirect3DSurface9 *pRenderTarget, IDirect3DSurface9 *pDestSurface) override;
	HRESULT STDMETHODCALLTYPE GetFrontBufferData(UINT iSwapChain, IDirect3DSurface9 *pDestSurface) override;
	HRESULT STDMETHODCALLTYPE StretchRect(IDirect3DSurface9 *pSourceSurface, CONST RECT *pSourceRect, IDirect3DSurface9 *pDestSurface, CONST RECT *pDestRect, D3DTEXTUREFILTERTYPE Filter) override;
	HRESULT STDMETHODCALLTYPE ColorFill(IDirect3DSurface9 *pSurface, CONST RECT *pRect, D3DCOLOR color) override;
	HRESULT STDMETHODCALLTYPE CreateOffscreenPlainSurface(UINT Width, UINT Height, D3DFORMAT Format, D3DPOOL Pool, IDirect3DSurface9 **ppSurface, HANDLE *pSharedHandle) override;
	HRESULT STDMETHODCALLTYPE SetRenderTarget(DWORD RenderTargetIndex, IDirect3DSurface9 *pRenderTarget) override;
	HRESULT STDMETHODCALLTYPE GetRenderTarget(DWORD RenderTargetIndex, IDirect3DSurface9 **ppRenderTarget) override;
	HRESULT STDMETHODCALLTYPE SetDepthStencilSurface(IDirect3DSurface9 *pNewZStencil) override;
	HRESULT STDMETHODCALLTYPE GetDepthStencilSurface(IDirect3DSurface9 **ppZStencilSurface) override;
	HRESULT STDMETHODCALLTYPE BeginScene() override;
	HRESULT STDMETHODCALLTYPE EndScene() override;
	HRESULT STDMETHODCALLTYPE Clear(DWORD Count, CONST D3DRECT *pRects, DWORD Flags, D3DCOLOR Color, float Z, DWORD Stencil) override;
	HRESULT STDMETHODCALLTYPE SetTransform(D3DTRANSFORMSTATETYPE State, CONST D3DMATRIX *pMatrix) override;
	HRESULT STDMETHODCALLTYPE GetTransform(D3DTRANSFORMSTATETYPE State, D3DMATRIX *pMatrix) override;
	HRESULT STDMETHODCALLTYPE MultiplyTransform(D3DTRANSFORMSTATETYPE State, CONST D3DMATRIX *pMatrix) override;
	HRESULT STDMETHODCALLTYPE SetViewport(CONST D3DVIEWPORT9 *pViewport) override;
	HRESULT STDMETHODCALLTYPE GetViewport(D3DVIEWPORT9 *pViewport) override;
	HRESULT STDMETHODCALLTYPE SetMaterial(CONST D3DMATERIAL9 *pMaterial) override;
	HRESULT STDMETHODCALLTYPE GetMaterial(D3DMATERIAL9 *pMaterial) override;
	HRESULT STDMETHODCALLTYPE SetLight(DWORD Index, CONST D3DLIGHT9 *pLight) override;
	HRESULT STDMETHODCALLTYPE GetLight(DWORD Index, D3DLIGHT9 *pLight) override;
	HRESULT STDMETHODCALLTYPE LightEnable(DWORD Index, BOOL Enable) override;
	HRESULT STDMETHODCALLTYPE GetLightEnable(DWORD Index, BOOL *pEnable) override;
	HRESULT STDMETHODCALLTYPE SetClipPlane(DWORD Index, CONST float *pPlane) override;
	HRESULT STDMETHODCALLTYPE GetClipPlane(DWORD Index, float *pPlane) override;
	HRESULT STDMETHODCALLTYPE SetRenderState(D3DRENDERSTATETYPE State, DWORD Value) override;
	HRESULT STDMETHODCALLTYPE GetRenderState(D3DRENDERSTATETYPE State, DWORD *pValue) override;
	HRESULT STDMETHODCALLTYPE CreateStateBlock(D3DSTATEBLOCKTYPE Type, IDirect3DStateBlock9 **ppSB) override;
	HRESULT STDMETHODCALLTYPE BeginStateBlock() override;
	HRESULT STDMETHODCALLTYPE EndStateBlock(IDirect3DStateBlock9 **ppSB) override;
	HRESULT STDMETHODCALLTYPE SetClipStatus(CONST D3DCLIPSTATUS9 *) override { return S_OK; }
	HRESULT STDMETHODCALLTYPE GetClipStatus(D3DCLIPSTATUS9 *) override { return S_OK; }
	HRESULT STDMETHODCALLTYPE GetTexture(DWORD Stage, IDirect3DBaseTexture9 **ppTexture) override;
	HRESULT STDMETHODCALLTYPE SetTexture(DWORD Stage, IDirect3DBaseTexture9 *pTexture) override;
	HRESULT STDMETHODCALLTYPE GetTextureStageState(DWORD Stage, D3DTEXTURESTAGESTATETYPE Type, DWORD *pValue) override;
	HRESULT STDMETHODCALLTYPE SetTextureStageState(DWORD Stage, D3DTEXTURESTAGESTATETYPE Type, DWORD Value) override;
	HRESULT STDMETHODCALLTYPE GetSamplerState(DWORD Sampler, D3DSAMPLERSTATETYPE Type, DWORD *pValue) override;
	HRESULT STDMETHODCALLTYPE SetSamplerState(DWORD Sampler, D3DSAMPLERSTATETYPE Type, DWORD Value) override;
	HRESULT STDMETHODCALLTYPE ValidateDevice(DWORD *pNumPasses) override { if (pNumPasses) *pNumPasses = 1; return S_OK; }
	HRESULT STDMETHODCALLTYPE SetPaletteEntries(UINT, CONST PALETTEENTRY *) override { return S_OK; }
	HRESULT STDMETHODCALLTYPE GetPaletteEntries(UINT, PALETTEENTRY *) override { return S_OK; }
	HRESULT STDMETHODCALLTYPE SetCurrentTexturePalette(UINT) override { return S_OK; }
	HRESULT STDMETHODCALLTYPE GetCurrentTexturePalette(UINT *pNumber) override { if (pNumber) *pNumber = 0; return S_OK; }
	HRESULT STDMETHODCALLTYPE SetScissorRect(CONST RECT *pRect) override;
	HRESULT STDMETHODCALLTYPE GetScissorRect(RECT *pRect) override;
	HRESULT STDMETHODCALLTYPE SetSoftwareVertexProcessing(BOOL) override { return S_OK; }
	BOOL    STDMETHODCALLTYPE GetSoftwareVertexProcessing() override { return FALSE; }
	HRESULT STDMETHODCALLTYPE SetNPatchMode(float) override { return S_OK; }
	float   STDMETHODCALLTYPE GetNPatchMode() override { return 0.0f; }
	HRESULT STDMETHODCALLTYPE DrawPrimitive(D3DPRIMITIVETYPE PrimitiveType, UINT StartVertex, UINT PrimitiveCount) override;
	HRESULT STDMETHODCALLTYPE DrawIndexedPrimitive(D3DPRIMITIVETYPE Type, INT BaseVertexIndex, UINT MinVertexIndex, UINT NumVertices, UINT startIndex, UINT primCount) override;
	HRESULT STDMETHODCALLTYPE DrawPrimitiveUP(D3DPRIMITIVETYPE PrimitiveType, UINT PrimitiveCount, CONST void *pVertexStreamZeroData, UINT VertexStreamZeroStride) override;
	HRESULT STDMETHODCALLTYPE DrawIndexedPrimitiveUP(D3DPRIMITIVETYPE PrimitiveType, UINT MinVertexIndex, UINT NumVertices, UINT PrimitiveCount, CONST void *pIndexData, D3DFORMAT IndexDataFormat, CONST void *pVertexStreamZeroData, UINT VertexStreamZeroStride) override;
	HRESULT STDMETHODCALLTYPE ProcessVertices(UINT, UINT, UINT, IDirect3DVertexBuffer9 *, IDirect3DVertexDeclaration9 *, DWORD) override { return S_OK; }
	HRESULT STDMETHODCALLTYPE CreateVertexDeclaration(CONST D3DVERTEXELEMENT9 *pVertexElements, IDirect3DVertexDeclaration9 **ppDecl) override;
	HRESULT STDMETHODCALLTYPE SetVertexDeclaration(IDirect3DVertexDeclaration9 *pDecl) override;
	HRESULT STDMETHODCALLTYPE GetVertexDeclaration(IDirect3DVertexDeclaration9 **ppDecl) override;
	HRESULT STDMETHODCALLTYPE SetFVF(DWORD FVF) override;
	HRESULT STDMETHODCALLTYPE GetFVF(DWORD *pFVF) override;
	HRESULT STDMETHODCALLTYPE CreateVertexShader(CONST DWORD *pFunction, IDirect3DVertexShader9 **ppShader) override;
	HRESULT STDMETHODCALLTYPE SetVertexShader(IDirect3DVertexShader9 *pShader) override;
	HRESULT STDMETHODCALLTYPE GetVertexShader(IDirect3DVertexShader9 **ppShader) override;
	HRESULT STDMETHODCALLTYPE SetVertexShaderConstantF(UINT StartRegister, CONST float *pConstantData, UINT Vector4fCount) override;
	HRESULT STDMETHODCALLTYPE GetVertexShaderConstantF(UINT StartRegister, float *pConstantData, UINT Vector4fCount) override;
	HRESULT STDMETHODCALLTYPE SetVertexShaderConstantI(UINT StartRegister, CONST int *pConstantData, UINT Vector4iCount) override;
	HRESULT STDMETHODCALLTYPE GetVertexShaderConstantI(UINT StartRegister, int *pConstantData, UINT Vector4iCount) override;
	HRESULT STDMETHODCALLTYPE SetVertexShaderConstantB(UINT StartRegister, CONST BOOL *pConstantData, UINT BoolCount) override;
	HRESULT STDMETHODCALLTYPE GetVertexShaderConstantB(UINT StartRegister, BOOL *pConstantData, UINT BoolCount) override;
	HRESULT STDMETHODCALLTYPE SetStreamSource(UINT StreamNumber, IDirect3DVertexBuffer9 *pStreamData, UINT OffsetInBytes, UINT Stride) override;
	HRESULT STDMETHODCALLTYPE GetStreamSource(UINT StreamNumber, IDirect3DVertexBuffer9 **ppStreamData, UINT *pOffsetInBytes, UINT *pStride) override;
	HRESULT STDMETHODCALLTYPE SetStreamSourceFreq(UINT, UINT) override { return S_OK; }
	HRESULT STDMETHODCALLTYPE GetStreamSourceFreq(UINT, UINT *pSetting) override { if (pSetting) *pSetting = 1; return S_OK; }
	HRESULT STDMETHODCALLTYPE SetIndices(IDirect3DIndexBuffer9 *pIndexData) override;
	HRESULT STDMETHODCALLTYPE GetIndices(IDirect3DIndexBuffer9 **ppIndexData) override;
	HRESULT STDMETHODCALLTYPE CreatePixelShader(CONST DWORD *pFunction, IDirect3DPixelShader9 **ppShader) override;
	HRESULT STDMETHODCALLTYPE SetPixelShader(IDirect3DPixelShader9 *pShader) override;
	HRESULT STDMETHODCALLTYPE GetPixelShader(IDirect3DPixelShader9 **ppShader) override;
	HRESULT STDMETHODCALLTYPE SetPixelShaderConstantF(UINT StartRegister, CONST float *pConstantData, UINT Vector4fCount) override;
	HRESULT STDMETHODCALLTYPE GetPixelShaderConstantF(UINT StartRegister, float *pConstantData, UINT Vector4fCount) override;
	HRESULT STDMETHODCALLTYPE SetPixelShaderConstantI(UINT StartRegister, CONST int *pConstantData, UINT Vector4iCount) override;
	HRESULT STDMETHODCALLTYPE GetPixelShaderConstantI(UINT StartRegister, int *pConstantData, UINT Vector4iCount) override;
	HRESULT STDMETHODCALLTYPE SetPixelShaderConstantB(UINT StartRegister, CONST BOOL *pConstantData, UINT BoolCount) override;
	HRESULT STDMETHODCALLTYPE GetPixelShaderConstantB(UINT StartRegister, BOOL *pConstantData, UINT BoolCount) override;
	HRESULT STDMETHODCALLTYPE DrawRectPatch(UINT, CONST float *, CONST D3DRECTPATCH_INFO *) override { return S_OK; }
	HRESULT STDMETHODCALLTYPE DrawTriPatch(UINT, CONST float *, CONST D3DTRIPATCH_INFO *) override { return S_OK; }
	HRESULT STDMETHODCALLTYPE DeletePatch(UINT) override { return S_OK; }
	HRESULT STDMETHODCALLTYPE CreateQuery(D3DQUERYTYPE Type, IDirect3DQuery9 **ppQuery) override;

	// Resource command helpers called by D11* resources
	void RecordUploadBuffer(D11VertexBuffer9 *owner, ID3D11Buffer *buf, uint32_t offset, const void *data, uint32_t size,
	                        bool isDynamic, bool discard, bool noOverwrite);
	void RecordUploadBuffer(D11IndexBuffer9 *owner, ID3D11Buffer *buf, uint32_t offset, const void *data, uint32_t size,
	                        bool isDynamic, bool discard, bool noOverwrite);
	void RecordUploadTex2D(D11Surface9 *owner, ID3D11Texture2D *tex, ID3D11ShaderResourceView *srv,
	                       uint32_t subres, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
	                       const void *data, uint32_t rowPitch, bool genMips, bool fullSubres = false,
	                       bool isBlockCompressed = false, bool flushUp = true, uint8_t gpuDxtFmt = 0);
	void QueueDeferredTexUpload(D11Surface9 *surf, const RECT &rc, bool genMips);
	inline void FlushDeferredTexUploads() { if (!m_deferredTexUploads.empty()) FlushDeferredTexUploadsSlow(); }
	void FlushDeferredTexUploadsSlow();
	void DiscardDeferredTexUploads();
	void RecordGenerateMips(D11Texture9 *owner, ID3D11ShaderResourceView *srv);
	void RecordGenerateMipsCube(D11CubeTexture9 *owner, ID3D11ShaderResourceView *srv);
	bool ReadbackSurfaceToCpu(D11Surface9 *surf);
	bool ReadbackBufferToCpu(ID3D11Buffer *buf, uint8_t *dst, UINT bytes);

	void SetEntityMaterialTag(uint8_t tag);
	uint8_t EntityMaterialTag() const { return m_curMatTag; }
	DWORD MainThreadId() const { return m_mainThreadId; }

	// Recursive device API lock (serializes cross-thread CEF / async asset loader calls against MainThread
	// command-buffer recording & FinishPresent slot flips; never taken by the D3D11 Render Thread -> zero deadlock).
	struct ApiLockGuard {
		CRITICAL_SECTION *cs = nullptr;
		explicit ApiLockGuard(D3D11Device9 *dev) {
			if (dev) {
				cs = &dev->m_apiLock;
				EnterCriticalSection(cs);
			}
		}
		~ApiLockGuard() {
			if (cs) LeaveCriticalSection(cs);
		}
		ApiLockGuard(const ApiLockGuard &) = delete;
		ApiLockGuard &operator=(const ApiLockGuard &) = delete;
	};

	// Persistent 4-slot / 16 MB transient shadow scratch ring for large one-shot texture LockRect/UnlockRect:
	// eliminates VirtualAlloc/VirtualFree TLB shootdowns AND prevents sync=rbSurf GPU readback stalls when
	// D3DXFilterTexture / UpdateSurface / RenderWare re-locks a large texture right after UnlockRect!
	uint8_t *BorrowTexLockScratch(size_t bytes);
	void     StashTexLockScratch(D11Surface9 *owner, uint8_t *ptr, size_t validBytes);
	void     ReleaseTexLockScratch(uint8_t *ptr);
	bool     TryClaimTexLockScratch(D11Surface9 *owner, std::vector<uint8_t> &dst, size_t expectedBytes);
	void     DropTexLockScratchOwner(D11Surface9 *owner);

	// Thread-safe LRU GPU resource pool (eliminates driver/kernel alloc spikes on streaming)
	bool AcquirePooledTex2D(UINT w, UINT h, UINT mips, DXGI_FORMAT fmt, bool autogen,
	                        ID3D11Texture2D *&outTex, ID3D11ShaderResourceView *&outSrv);
	bool RecyclePooledTex2D(UINT w, UINT h, UINT mips, DXGI_FORMAT fmt, bool autogen,
	                        ID3D11Texture2D *tex, ID3D11ShaderResourceView *srv);
	bool AcquirePooledBuffer(UINT byteWidth, UINT bindFlags, ID3D11Buffer *&outBuf);
	bool RecyclePooledBuffer(UINT byteWidth, UINT bindFlags, ID3D11Buffer *buf);
	void DrainResourcePool(bool shuttingDown);

	// Bottom-of-chain entry points for d3d9.dll detour bridge (MoonLoader/mimgui/SAMPFUNCS overlays)
	HRESULT FinishPresent();
	HRESULT EndSceneInternal();
	HRESULT ResetInternal(D3DPRESENT_PARAMETERS *pPP);

	// Bridge hooks for main.cpp & d3d9_proxy.cpp
	HWND GameHwnd() const { return m_gameHwnd; }
	bool GetGameSize(UINT &w, UINT &h) const { w = m_pp.BackBufferWidth; h = m_pp.BackBufferHeight; return w > 0 && h > 0; }
	bool NeedsVirtualMapping() const;
	void MapClientToGame(LONG &x, LONG &y) const;
	void MapGameToClient(LONG &x, LONG &y) const;
	bool IsDeactivating() const { return m_deactivating; }
	UINT RefreshHz() const { return m_refreshHz; }
	void MarkInputSampled();
	void OnBefore2dStuff();
	DisplayTelemetry SnapshotTelemetry() const { return m_presenter.SnapshotTelemetry(true, m_refreshHz); }
	ID3D11Device *D3D11Dev() const { return m_presenter.Device(); }
	const D3DPRESENT_PARAMETERS &PresentParams() const { return m_pp; }

	// StateBlock support
	struct StateSnapshot {
		uint64_t rsMask[4] = {};
		DWORD    rsVal[256] = {};
		uint64_t tssMask[8] = {};
		DWORD    tssVal[8][36] = {};
		uint32_t ssMask[16] = {};
		DWORD    ssVal[16][16] = {};
		uint16_t texMask = 0;
		IDirect3DBaseTexture9 *tex[16] = {};
		uint8_t  transformMask = 0; // bit 0=View,1=Proj,2..5=Tex0..3,6=World
		D3DMATRIX transforms[7] = {};
		bool     hasMat = false;
		D3DMATERIAL9 mat = {};
		bool     hasVp = false;
		D3DVIEWPORT9 vp = {};
		bool     hasScissor = false;
		RECT     scissor = {};
		bool     hasVS = false;
		IDirect3DVertexShader9 *vs = nullptr;
		bool     hasPS = false;
		IDirect3DPixelShader9  *ps = nullptr;
		bool     hasFVF = false;
		DWORD    fvf = 0;
		bool     hasVDecl = false;
		IDirect3DVertexDeclaration9 *vdecl = nullptr;
		bool     useFvf = true;
		bool     hasIB = false;
		IDirect3DIndexBuffer9 *ib = nullptr;
		uint16_t streamMask = 0;
		struct SBStream { IDirect3DVertexBuffer9 *vb = nullptr; UINT off = 0, stride = 0; } streams[16] = {};
		uint32_t lightRecorded = 0;
		D3DLIGHT9 lights[32] = {};
		bool     hasLightOn = false;
		uint32_t lightOnRecorded = 0;
		uint32_t lightOnMask = 0;
	};
	void CaptureStateBlock(StateSnapshot &sb, bool fullCapture);
	void ApplyStateBlock(const StateSnapshot &sb);
	inline void FlushUpBatch() { if (m_upPrimCount) FlushUpBatchSlow(); }

private:
	void InitDefaultState();
	double ComputeTargetFps() const;
	bool CreateGameTargets(UINT w, UINT h);
	void ReleaseGameTargets();
	void FlushUpBatchSlow();
	void RetainBoundTextures(FrameCmdBuffer &cb);
	struct BoundTexPin {
		D3D11Device9 *dev = nullptr;
		uint16_t      mask = 0;
		explicit BoundTexPin(D3D11Device9 *d);
		~BoundTexPin();
		BoundTexPin(const BoundTexPin &) = delete;
		BoundTexPin &operator=(const BoundTexPin &) = delete;
	};
	bool TryPromoteDynamicDraw(D3DPRIMITIVETYPE type, UINT startVertex, UINT primCount);
	void CaptureMainSceneCameraOnDraw(bool isRhw);
	bool TryPromoteDynamicDrawIndexed(D3DPRIMITIVETYPE type, INT baseVertex, UINT startIndex, UINT primCount);
	void SyncVertexStreams(int64_t first, UINT count);
	void SyncIndexedVertexStreams(D3DPRIMITIVETYPE type, INT baseVertex, UINT startIndex, UINT primCount);
	void CommitDirtyStateBeforeDraw(bool isUpDraw);
	void EnsureArenaRoom(uint32_t neededBytes, bool flushUp = true);
	void FlushPendingCmdsSync(bool flushUp = true);
	void SyncGtaRenderResolution(UINT w, UINT h, bool windowed);
	void ReadGtaCameraParams(FrameCameraParams &out) const;
	void ApplyBorderless(bool force);
	void ApplyWindowed(UINT gameW, UINT gameH, bool forceStyle);
	void RecoverTaskbarPresence(bool forceAddTab = false);
	void ApplyD3DCursor(bool forceIgnorePos = false);
	void HookWindowProc();
	void UnhookWindowProc();
	D11VertexDecl9 *GetOrCreateFvfDecl(DWORD fvf);

	static PrePresentResult ExecuteFrameCallback(void *user, int slot, ID3D11DeviceContext *ctx, const FrameCameraParams &cam);
	static void After3DCallback(void *user, int slot, ID3D11DeviceContext *ctx, const ExecuteResult &execRes);
	static LRESULT CALLBACK BorderlessWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

	IDirect3D9             *m_parentD3D = nullptr;
	HWND                    m_gameHwnd = nullptr;
	D3DPRESENT_PARAMETERS   m_pp = {};
	UINT                    m_adapter = 0;
	D3DDEVTYPE              m_devType = D3DDEVTYPE_HAL;
	DWORD                   m_behaviorFlags = 0;
	LUID                    m_luid = {};
	bool                    m_hasLuid = false;
	DWORD                   m_mainThreadId = 0;
	volatile LONG           m_ref = 1;

	D3D11Presenter          m_presenter;
	D3D11Executor           m_executor;
	TrilogyPipeline         m_trilogy;
	const FrameCameraParams *m_execCam = nullptr;
	FrameCmdBuffer          m_cmdBuf[2];
	int                     m_writeSlot = 0;
	int                     m_frontSlot = 0;
	bool                    m_hasPresented = false;
	bool                    m_inPresent = false;
	bool                    m_inReset = false;
	bool                    m_inEndScene = false;
	uint32_t                m_frameSeq = 1;

	// Native double-buffered D3D11 game targets (zero copies between D3D9 and D3D11!)
	ID3D11Texture2D          *m_colorTex[2] = {};
	ID3D11RenderTargetView   *m_colorRtv[2] = {};
	ID3D11RenderTargetView   *m_hudWeightRtv[2] = {};
	ID3D11ShaderResourceView *m_hudWeightSrv[2] = {};
	ID3D11Texture2D          *m_matMaskTex[2] = {};
	ID3D11RenderTargetView   *m_matMaskRtv[2] = {};
	ID3D11ShaderResourceView *m_matMaskSrv[2] = {};
	uint8_t                   m_curMatTag = 0;
	ID3D11ShaderResourceView *m_colorSrv[2] = {};
	ID3D11Texture2D          *m_world3dTex[2] = {};
	ID3D11ShaderResourceView *m_world3dSrv[2] = {};
	ID3D11Texture2D          *m_depthTex[2] = {};
	ID3D11DepthStencilView   *m_depthDsv[2] = {};
	ID3D11ShaderResourceView *m_depthDirectSrv[2] = {};
	ID3D11Texture2D          *m_depthSnapTex[2] = {};
	ID3D11ShaderResourceView *m_depthSnapSrv[2] = {};
	ID3D11Texture2D          *m_actorTex[2] = {};
	ID3D11ShaderResourceView *m_actorSrv[2] = {};

	// Native D3D11 Hardware MSAA 3D targets (resolved cleanly at Snapshot3D before 2D HUD)
	UINT                      m_activeMsaaSamples = 1;
	int                       m_appliedMsaaCfg = 0;
	ID3D11Texture2D          *m_msaaColorTex[2] = {};
	ID3D11RenderTargetView   *m_msaaColorRtv[2] = {};
	ID3D11ShaderResourceView *m_msaaColorSrv[2] = {};
	ID3D11Texture2D          *m_msaaDepthTex[2] = {};
	ID3D11DepthStencilView   *m_msaaDepthDsv[2] = {};
	ID3D11ShaderResourceView *m_msaaDepthSrv[2] = {};
	ID3D11Texture2D          *m_msaaMatMaskTex[2] = {};
	ID3D11RenderTargetView   *m_msaaMatMaskRtv[2] = {};
	ID3D11ShaderResourceView *m_msaaMatMaskSrv[2] = {};

	D11Surface9              *m_mainBBSurf = nullptr;
	D11Surface9              *m_mainDSSurf = nullptr;
	D11SwapChain9            *m_swapChain9 = nullptr;

	// Current logical D3D9 state on GTA main thread
	IDirect3DSurface9        *m_curRT[4] = {};
	IDirect3DSurface9        *m_curDS = nullptr;
	bool                      m_rt0IsBackBuffer = true;
	D3DVIEWPORT9              m_curVp = {};
	RECT                      m_curScissor = {};
	DWORD                     m_rs[256] = {};
	DWORD                     m_tss[8][36] = {};
	DWORD                     m_ss[16][16] = {};
	IDirect3DBaseTexture9    *m_tex[16] = {};
	D11Texture9              *m_texNative2D[16] = {};
	D11CubeTexture9          *m_texNativeCube[16] = {};
	uint16_t                  m_boundTexMask = 0;
	D3DMATRIX                 m_transforms[7] = {}; // 0=View,1=Proj,2..5=Tex0..3,6=World
	D3DMATERIAL9              m_mat = {};
	D3DLIGHT9                 m_lights[32] = {};
	bool                      m_lightOn[32] = {};
	uint32_t                  m_lightInitMask = 0;
	float                     m_clipPlanes[6][4] = {};
	IDirect3DVertexShader9   *m_vs = nullptr;
	D11VertexShader9         *m_vsNative = nullptr;
	IDirect3DPixelShader9    *m_ps = nullptr;
	D11PixelShader9          *m_psNative = nullptr;
	IDirect3DVertexDeclaration9 *m_vdecl = nullptr;
	D11VertexDecl9           *m_vdeclNative = nullptr;
	DWORD                     m_fvf = 0;
	bool                      m_useFvf = true;
	IDirect3DIndexBuffer9    *m_ib = nullptr;
	D11IndexBuffer9          *m_ibNative = nullptr;
	struct StreamState {
		IDirect3DVertexBuffer9 *vb = nullptr;
		UINT offset = 0;
		UINT stride = 0;
		D11VertexBuffer9 *native = nullptr;
	};
	StreamState               m_streams[16] = {};
	uint16_t                  m_deferredStreams = 0;
	float                     m_vsConstF[256][4] = {};
	float                     m_psConstF[256][4] = {};
	int                       m_vsConstI[16][4] = {};
	int                       m_psConstI[16][4] = {};
	uint32_t                  m_vsConstB[16] = {};
	uint32_t                  m_psConstB[16] = {};
	D3DGAMMARAMP              m_gamma = {};

	// Dirty state tracking (lazy commit: only emits changed state to CmdBuffer right before Draw!)
	enum DirtyBit : uint32_t {
		kDirtyTargets   = 1u << 0,
		kDirtyVp        = 1u << 1,
		kDirtyScissor   = 1u << 2,
		kDirtyRS        = 1u << 3,
		kDirtyTSS       = 1u << 4,
		kDirtySS        = 1u << 5,
		kDirtyTex       = 1u << 6,
		kDirtyTransform = 1u << 7,
		kDirtyMat       = 1u << 8,
		kDirtyLight     = 1u << 9,
		kDirtyLightEn   = 1u << 10,
		kDirtyVS        = 1u << 11,
		kDirtyPS        = 1u << 12,
		kDirtyVsConstF  = 1u << 13,
		kDirtyPsConstF  = 1u << 14,
		kDirtyVsI       = 1u << 15,
		kDirtyVsB       = 1u << 16,
		kDirtyPsI       = 1u << 17,
		kDirtyPsB       = 1u << 18,
		kDirtyVDecl     = 1u << 19,
		kDirtyStream    = 1u << 20,
		kDirtyIB        = 1u << 21,
		kDirtyUpSkip    = kDirtyStream | kDirtyIB,
	};
	uint32_t m_dirtyAny = 0;
	uint64_t m_dirtyRs[4] = {};
	uint64_t m_dirtyTss[8] = {};
	uint32_t m_dirtySs[16] = {};
	uint8_t  m_dirtyRsMask = 0;
	uint8_t  m_dirtyTssMask = 0;
	uint16_t m_dirtySsMask = 0;
	uint16_t m_dirtyTex = 0;
	uint8_t  m_dirtyTransform = 0;
	bool     m_dirtyMat = true;
	uint32_t m_dirtyLight = 0;
	uint32_t m_dirtyLightEn = 0;
	bool     m_dirtyVS = true;
	bool     m_dirtyPS = true;
	bool     m_dirtyVDecl = true;
	bool     m_dirtyIB = true;
	uint16_t m_dirtyStream = 0;
	bool     m_dirtyTargets = true;
	bool     m_dirtyVp = true;
	bool     m_dirtyScissor = true;
	int      m_vsConstFLoMin = 16,  m_vsConstFLoMax = -1; // c0..c15 (per-object / viewproj / lights)
	int      m_vsConstFHiMin = 256, m_vsConstFHiMax = -1; // c16..c255 (skinning bones / custom)
	int      m_psConstFMin = 256,   m_psConstFMax = -1;
	bool     m_dirtyVsI = false, m_dirtyPsI = false;
	bool     m_dirtyVsB = false, m_dirtyPsB = false;

	// StateBlock recording
	bool           m_recordingSB = false;
	StateSnapshot  m_recSnap = {};

	// FVF -> D11VertexDecl9 cache
	std::unordered_map<DWORD, D11VertexDecl9 *> m_fvfCache;

	// Consecutive TRIANGLELIST UP-draw coalescing buffer (chat glyphs, nametags, ImGui, 3D text)
	static constexpr UINT kUpBatchMaxBytes   = 65536u;
	static constexpr UINT kUpBatchMaxIndices = 16384u;
	uint8_t  m_upVertBuf[kUpBatchMaxBytes];
	uint16_t m_upIdxBuf[kUpBatchMaxIndices];
	UINT     m_upVertBytes = 0;
	UINT     m_upVertCount = 0;
	UINT     m_upIdxCount  = 0;
	UINT     m_upPrimCount = 0;
	UINT     m_upStride    = 0;
	bool     m_upIndexed   = false;

	// Scene / Window / Reflex / Rain / Pacer state
	bool             m_borderless = true;
	bool             m_appliedBorderlessStyle = false;
	bool             m_inOwnResize = false;
	bool             m_inSizeMove = false;
	bool             m_closing = false;
	bool             m_isMinimized = false;
	bool             m_isForeground = true;
	bool             m_everActivated = false;
	bool             m_deactivating = false;
	bool             m_hasDesktopCursor = false;
	POINT            m_desktopCursor = {};
	HCURSOR          m_hD3dCursor = nullptr;
	bool             m_d3dCursorVisible = false;
	bool             m_hasUserWinRect = false;
	RECT             m_userWinRect = {};
	bool             m_hasWantWinRect = false;
	RECT             m_wantWinRect = {};
	DWORD            m_modeGuardUntil = 0;
	DWORD            m_pendingWinResizeTick = 0;
	DWORD            m_lastWinSyncTick = 0;
	UINT             m_cachedClientW = 0;
	UINT             m_cachedClientH = 0;
	UINT             m_logicalBaseW = 0;
	UINT             m_logicalBaseH = 0;
	UINT             m_fullscreenW = 0;
	UINT             m_fullscreenH = 0;
	UINT             m_refreshHz = 60;
	UINT             m_startupFrames = 0;
	DWORD            m_initTick = 0;
	DWORD            m_lastAltEnterTick = 0;
	DWORD            m_lastAltEnterFlipTick = 0;
	bool             m_pendingForceWindowed = false;
	bool             m_pendingActivateRefresh = false;
	bool             m_forceWinInverted = false;
	bool             m_startupBorderlessInvert = false;
	bool             m_lastCallerWindowed = false;
	bool             m_hasSavedRwMode = false;
	int              m_savedRwModeIdx = -1;
	DWORD            m_savedRwModeFlags = 0;
	WNDPROC          m_prevWndProc = nullptr;
	bool             m_isUnicodeWnd = false;
	LONG             m_cfgSeq = 0;

	uint64_t         m_curFrameId = 0;
	int64_t          m_curInputQpc = 0;
	double           m_curTargetFps = 0.0;
	int64_t          m_curTargetPresentQpc = 0;
	int64_t          m_profFrameStartQpc = 0;
	int64_t          m_profBefore2dQpc = 0;
	int64_t          m_profLastPresentExitQpc = 0;
	float            m_profLastWaitSlotMs = 0.0f;
	bool             m_inputSampledThisFrame = false;
	bool             m_renderStartedThisFrame = false;
	bool             m_frontEndFrame = false;
	HANDLE           m_mmcssGame = nullptr;
	bool             m_captured3dThisFrame = false;
	uint32_t         m_scene3dDrawsThisFrame = 0;
	uint32_t         m_scene3dDrawsOnCurDs = 0;
	bool             m_has3dMaskThisFrame = false;
	bool             m_hasDepthThisFrame = false;
	bool             m_hasCameraParamsThisFrame = false;
	bool             m_hasSceneMats = false;
	bool             m_hasSceneViewThisFrame = false;
	bool             m_hasSceneProjThisFrame = false;
	bool             m_hasSceneDrawMats = false;
	bool             m_hizBegunThisFrame = false;
	D3DMATRIX        m_sceneViewMat = {};
	D3DMATRIX        m_sceneProjMat = {};
	FrameCameraParams m_curCamParams = {};

	// Thread-safe LRU GPU resource pool
	struct PooledTex {
		UINT                     w = 0, h = 0, mips = 0;
		DXGI_FORMAT              fmt = DXGI_FORMAT_UNKNOWN;
		bool                     autogen = false;
		uint32_t                 estBytes = 0;
		ID3D11Texture2D         *tex = nullptr;
		ID3D11ShaderResourceView *srv = nullptr;
	};
	struct PooledBuf {
		UINT          byteWidth = 0;
		UINT          bindFlags = 0;
		ID3D11Buffer *buf = nullptr;
	};
	SRWLOCK                m_poolLock = SRWLOCK_INIT;
	CRITICAL_SECTION       m_apiLock = {};
	bool                   m_poolShuttingDown = false;
	std::vector<PooledTex> m_texPool;
	size_t                 m_texPoolBytes = 0;
	std::vector<PooledBuf> m_bufPool;
	size_t                 m_bufPoolBytes = 0;
	uint8_t                m_autogenFmtCache[128] = {}; // 0=unknown, 1=no, 2=yes
	struct TexLockScratchSlot {
		uint8_t     *buf = nullptr;
		size_t       cap = 0;
		size_t       validBytes = 0;
		D11Surface9 *owner = nullptr;
		uint32_t     lruSeq = 0;
		bool         inUse = false;
	};
	static constexpr int    kTexScratchSlots    = 16;
	static constexpr size_t kTexScratchMaxBytes = 32u * 1024u * 1024u;
	SRWLOCK                 m_texScratchLock = SRWLOCK_INIT;
	TexLockScratchSlot      m_texScratch[kTexScratchSlots];
	uint32_t                m_texScratchSeq = 0;

	// Coalesced deferred uploads for resident <=2 MB surfaces (collapses 40+ ID3DXFont glyph unlocks into 1 upload)
	std::vector<D11Surface9 *> m_deferredTexUploads;

	// Pooled staging textures for fast zero-allocation ReadbackSurfaceToCpu (owned/used strictly on Render Thread)
	struct PooledStagingTex {
		UINT             w = 0, h = 0;
		DXGI_FORMAT      fmt = DXGI_FORMAT_UNKNOWN;
		ID3D11Texture2D *tex = nullptr;
	};
	std::vector<PooledStagingTex> m_stagingPool;
};

D3D11Device9 *GetActiveD3D11Device();
void SetD11EntityMaterialTag(uint8_t tag);
uint8_t GetD11EntityMaterialTag();
void TagD11TextureByName(void *d3d9Tex, const char *rwName);
void NotifyGtaGunshot(float x, float y, float z, float dx, float dy, float dz);
void SetD3D11RawWindowFns(SetCursorPos_t setCur, GetClientRect_t getCr,
                          ScreenToClient_t stc = nullptr, ClientToScreen_t cts = nullptr);
void SetD3D11DetourEntries(void *presentEntry, void *resetEntry, void *endSceneEntry);
IDirect3DDevice9 *CreateNativeD3D11Device9(IDirect3D9 *parentD3D, HWND gameHwnd,
                                           D3DPRESENT_PARAMETERS *pPP, UINT adapter,
                                           D3DDEVTYPE devType, DWORD behaviorFlags,
                                           LUID luid, bool hasLuid);

} // namespace d11
