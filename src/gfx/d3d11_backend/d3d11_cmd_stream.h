// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
#pragma once

#include <d3d9.h>
#include <d3d11.h>
#include <stdint.h>
#include <string.h>
#include <unordered_map>
#include <vector>

#include "d3d11_resources9.h"

namespace d11 {

enum class CmdOp : uint8_t {
	UploadBuffer = 1,
	UploadTex2D,
	GenerateMips,
	SetTargets,
	SetViewport,
	SetScissor,
	Clear,
	StretchRect,
	SetRS,
	SetTSS,
	SetSampler,
	SetTexture,
	SetTransform,
	SetMaterial,
	SetLight,
	LightEnable,
	SetVS,
	SetPS,
	SetVSConstF,
	SetPSConstF,
	SetVSConstI,
	SetPSConstI,
	SetVSConstB,
	SetPSConstB,
	SetStream,
	SetIndices,
	SetVDecl,
	DrawPrim,
	DrawIndexed,
	DrawUP,
	DrawIndexedUP,
	Snapshot3D,
	CopyActorSlot,
};

struct alignas(4) CmdHeader {
	CmdOp    op;
	uint8_t  pad0;
	uint16_t size; // total bytes including header
};

// Frame-local double-buffered command stream + linear 16-byte-aligned staging upload arena.
// Written exclusively by GTA main thread; replayed & cleared exclusively by D3D11 Render Thread.
class FrameCmdBuffer {
public:
	FrameCmdBuffer()
	{
		m_cmds.reserve(512 * 1024);
		m_arenaCap = 4u * 1024u * 1024u;
		m_arena = (uint8_t *)malloc(m_arenaCap);
		if (!m_arena) m_arenaCap = 0;
		m_retained.reserve(1024);
	}

	~FrameCmdBuffer()
	{
		ReleaseRetained();
		if (m_arena) { free(m_arena); m_arena = nullptr; }
		m_arenaBytes = 0;
		m_arenaCap = 0;
	}

	FrameCmdBuffer(const FrameCmdBuffer &) = delete;
	FrameCmdBuffer &operator=(const FrameCmdBuffer &) = delete;

	void Reset(uint32_t newSeq)
	{
		ReleaseRetained();
		m_cmdBytes = 0;
		m_arenaBytes = 0;
		if (m_arenaCap > 32u * 1024u * 1024u) {
			free(m_arena);
			m_arenaCap = 4u * 1024u * 1024u;
			m_arena = (uint8_t *)malloc(m_arenaCap);
			if (!m_arena) m_arenaCap = 0;
		}
		if (m_cmds.capacity() > 8u * 1024u * 1024u) {
			std::vector<uint8_t>().swap(m_cmds);
			m_cmds.reserve(512u * 1024u);
		}
		m_frameSeq = newSeq;
	}

	struct RetainedRef {
		void  *ptr;
		void (*releaseFn)(void *);
	};

	void ReleaseRetained()
	{
		for (const auto &r : m_retained)
			if (r.ptr && r.releaseFn) r.releaseFn(r.ptr);
		m_retained.clear();
	}

	template <typename T>
	void Retain(T *obj)
	{
		if (!obj) return;
		if (obj->m_lastRetainFrame != m_frameSeq) {
			obj->m_lastRetainFrame = m_frameSeq;
			obj->AddRefPrivate();
			m_retained.push_back({ obj, [](void *p) { static_cast<T *>(p)->ReleasePrivate(); } });
		}
	}

	template <typename T>
	void RetainPriv(T *obj)
	{
		if (!obj) return;
		obj->AddRefPrivate();
		m_retained.push_back({ obj, [](void *p) { static_cast<T *>(p)->ReleasePrivate(); } });
	}

	void RetainRaw(IUnknown *obj)
	{
		if (!obj) return;
		obj->AddRef();
		m_retained.push_back({ obj, [](void *p) { static_cast<IUnknown *>(p)->Release(); } });
	}

	void GrowArena(size_t needBytes)
	{
		if (needBytes <= m_arenaCap) return;
		size_t newCap = m_arenaCap ? m_arenaCap : (4u * 1024u * 1024u);
		while (newCap < needBytes) newCap *= 2u;
		uint8_t *p = (uint8_t *)realloc(m_arena, newCap);
		if (p) {
			m_arena = p;
			m_arenaCap = newCap;
		}
	}

	uint32_t AllocArena(const void *src, uint32_t bytes)
	{
		const uint32_t alignedOff = (uint32_t)((m_arenaBytes + 15u) & ~15u);
		const size_t end = (size_t)alignedOff + bytes;
		if (end > m_arenaCap) GrowArena(end);
		if (end <= m_arenaCap) {
			m_arenaBytes = end;
			if (src && bytes > 0)
				memcpy(m_arena + alignedOff, src, bytes);
		}
		return alignedOff;
	}

	uint8_t *ReserveArena(uint32_t bytes, uint32_t &outOff)
	{
		outOff = (uint32_t)((m_arenaBytes + 15u) & ~15u);
		const size_t end = (size_t)outOff + bytes;
		if (end > m_arenaCap) GrowArena(end);
		if (end <= m_arenaCap) {
			m_arenaBytes = end;
			return m_arena + outOff;
		}
		return nullptr;
	}

	template <typename T>
	void Emit(CmdOp op, const T &payload)
	{
		static_assert(sizeof(CmdHeader) + sizeof(T) <= 65535, "Command too large");
		const size_t off = m_cmdBytes;
		const uint16_t total = (uint16_t)(sizeof(CmdHeader) + sizeof(T));
		const size_t end = off + total;
		// Both copies overwrite the entire record. Reuse storage from this slot's previous frame.
		if (end > m_cmds.size()) m_cmds.resize(end);
		CmdHeader hdr = { op, 0, total };
		memcpy(m_cmds.data() + off, &hdr, sizeof(hdr));
		memcpy(m_cmds.data() + off + sizeof(hdr), &payload, sizeof(T));
		m_cmdBytes = end;
	}

	const uint8_t *CmdData() const { return m_cmds.data(); }
	size_t         CmdSize() const { return m_cmdBytes; }
	const uint8_t *ArenaData() const { return m_arena; }
	size_t         ArenaSize() const { return m_arenaBytes; }
	bool           Empty() const { return m_cmdBytes == 0; }

private:
	std::vector<uint8_t>     m_cmds;
	size_t                   m_cmdBytes = 0;
	uint8_t                 *m_arena = nullptr;
	size_t                   m_arenaBytes = 0;
	size_t                   m_arenaCap = 0;
	std::vector<RetainedRef> m_retained;
	uint32_t                 m_frameSeq = 1;
};

// Command Payloads
struct PayUploadBuffer {
	ID3D11Buffer *buf;
	uint32_t      offset;
	uint32_t      size;
	uint32_t      arenaOff;
	uint8_t       isDynamic;
	uint8_t       discard;
	uint8_t       noOverwrite;
	uint8_t       pad;
};

struct PayUploadTex2D {
	ID3D11Texture2D          *tex;
	ID3D11ShaderResourceView *srv;
	uint32_t                  subres;
	uint32_t                  x, y, w, h;
	uint32_t                  rowPitch;
	uint32_t                  arenaOff;
	uint8_t                   genMips;
	uint8_t                   fullSubres;
	uint8_t                   pad[2];
};

struct PayGenerateMips {
	ID3D11ShaderResourceView *srv;
};

struct PaySetTargets {
	ID3D11RenderTargetView *rtv[4];
	ID3D11Texture2D        *rtTex[4];
	ID3D11DepthStencilView *dsv;
	ID3D11Texture2D        *dsTex;
	uint32_t                rtW, rtH;
};

struct PaySetViewport {
	D3D11_VIEWPORT vp;
};

struct PaySetScissor {
	D3D11_RECT rc;
};

struct PayClear {
	uint32_t flags;
	float    rgba[4];
	float    z;
	uint8_t  stencil;
	uint8_t  fullTarget;
	uint16_t rectCount;
	uint32_t arenaOff;
};

struct PayStretchRect {
	ID3D11Texture2D          *srcTex;
	ID3D11ShaderResourceView *srcSrv;
	uint32_t                  srcSub;
	uint32_t                  srcW, srcH;
	RECT                      srcRc;
	ID3D11Texture2D          *dstTex;
	ID3D11RenderTargetView   *dstRtv;
	uint32_t                  dstSub;
	uint32_t                  dstW, dstH;
	RECT                      dstRc;
	uint8_t                   linear;
	uint8_t                   sameFmt;
	uint8_t                   pad[2];
};

struct PaySetRS      { uint32_t state; DWORD val; };
struct PaySetTSS     { uint32_t stage; uint32_t type; DWORD val; };
struct PaySetSampler { uint32_t sampler; uint32_t type; DWORD val; };
struct PaySetTexture { uint32_t stage; ID3D11Texture2D *tex; ID3D11ShaderResourceView *srv; };
struct PaySetTransform { uint32_t slot; float m[16]; }; // 0=View,1=Proj,2..5=Tex0..3,6=World
struct PaySetMaterial  { D3DMATERIAL9 mat; };
struct PaySetLight     { uint32_t idx; D3DLIGHT9 light; };
struct PayLightEnable  { uint32_t idx; uint8_t enable; uint8_t pad[3]; };
struct PaySetVS        { D11VertexShader9 *vs; };
struct PaySetPS        { D11PixelShader9 *ps; };
struct PaySetConstF    { uint32_t startReg; uint32_t count; uint32_t arenaOff; };
struct PaySetConstI    { uint32_t startReg; uint32_t count; uint32_t arenaOff; };
struct PaySetConstB    { uint32_t startReg; uint32_t count; uint32_t arenaOff; };
struct PaySetStream    { uint32_t stream; ID3D11Buffer *vb; uint32_t offset; uint32_t stride; };
struct PaySetIndices   { D11IndexBuffer9 *ibObj; ID3D11Buffer *ib; DXGI_FORMAT fmt; const uint8_t *cpuIdx; uint32_t ibBytes; };
struct PaySetVDecl     { D11VertexDecl9 *decl; };

struct PayDrawPrim {
	D3DPRIMITIVETYPE type;
	UINT             startVertex;
	UINT             primCount;
};

struct PayDrawIndexed {
	D3DPRIMITIVETYPE type;
	INT              baseVertex;
	UINT             minVertex;
	UINT             numVertices;
	UINT             startIndex;
	UINT             primCount;
	uint32_t         fanArenaOff;
	uint8_t          fanIs32;
	uint8_t          fanHasSnap;
	uint8_t          pad[2];
};

struct PayDrawUP {
	D3DPRIMITIVETYPE type;
	UINT             primCount;
	UINT             vertCount;
	UINT             stride;
	uint32_t         arenaOff;
};

struct PayDrawIndexedUP {
	D3DPRIMITIVETYPE type;
	UINT             numVertices;
	UINT             primCount;
	UINT             idxCount;
	UINT             stride;
	uint32_t         vArenaOff;
	uint32_t         iArenaOff;
	uint8_t          idx32;
	uint8_t          pad[3];
};

struct PaySnapshot3D {
	int     slot;
	uint8_t copyColor;
	uint8_t copyDepth;
	uint8_t trackHud;
	uint8_t pad;
};

struct PayCopyActorSlot {
	ID3D11Texture2D *srcTex;
	int              slot;
};

// D3D11 Render-Thread Executor: owns PSO caches, ring dynamic VB/IB, FFP shaders & executes FrameCmdBuffer on m_ctx.
class D3D11Executor {
public:
	bool Init(ID3D11Device *dev);
	void Shutdown();

	void BindSlotTargets(ID3D11Texture2D *const colorTex[2], ID3D11Texture2D *const world3dTex[2],
	                     ID3D11Texture2D *const depthTex[2], ID3D11Texture2D *const depthSnapTex[2],
	                     ID3D11Texture2D *const actorTex[2], ID3D11RenderTargetView *const hudRtv[2]);

	// Replays all commands in cmd onto ctx (always called on the D3D11 Render Thread!)
	bool Execute(ID3D11DeviceContext *ctx, const FrameCmdBuffer &cmd, int profSlot = -1);

	// Reset cached D3D11 context bindings at frame start (since D3D11Presenter modifies m_ctx between frames!)
	void ResetContextCache();
	// Releases all AddRef'd resource references held across frames (called on Reset & Shutdown after DrainAsync)
	void ClearBoundResources();

private:
	static constexpr UINT kRingVbBytes = 8 * 1024 * 1024;  // 8 MB dynamic UP vertex ring
	static constexpr UINT kRingIbBytes = 2 * 1024 * 1024;  // 2 MB dynamic UP / fan index ring
	static constexpr UINT kFanMaxPrims = 65535;

	void ApplyDrawState(ID3D11DeviceContext *ctx, bool isUpDraw);
	void EnsureBlendState(ID3D11DeviceContext *ctx);
	void EnsureDepthState(ID3D11DeviceContext *ctx);
	void EnsureRastState(ID3D11DeviceContext *ctx);
	void EnsureSamplers(ID3D11DeviceContext *ctx, uint32_t mask);
	void EnsureInputLayout(ID3D11DeviceContext *ctx);
	void UploadFfpVsCB(ID3D11DeviceContext *ctx);
	void UploadFfpPsCB(ID3D11DeviceContext *ctx);
	void UploadCustomVsCB(ID3D11DeviceContext *ctx);
	void UploadCustomPsCB(ID3D11DeviceContext *ctx);

	UINT AppendRingVB(ID3D11DeviceContext *ctx, const void *data, UINT bytes);
	UINT AppendRingIB(ID3D11DeviceContext *ctx, const void *data, UINT bytes);

	void ExecuteClear(ID3D11DeviceContext *ctx, const PayClear &p, const uint8_t *arena);
	void ExecuteStretchRect(ID3D11DeviceContext *ctx, const PayStretchRect &p);
	void BindDrawTargets(ID3D11DeviceContext *ctx);

	ID3D11Device *m_dev = nullptr;

	// Precompiled FFP + Utility shaders
	ID3D11VertexShader *m_ffp3dVS = nullptr;
	ID3D11VertexShader *m_ffp2dVS = nullptr;
	ID3D11PixelShader  *m_ffpPS   = nullptr;
	ID3D11VertexShader *m_blitVS  = nullptr;
	ID3D11PixelShader  *m_blitPS  = nullptr;
	ID3D11VertexShader *m_clearVS = nullptr;
	ID3D11PixelShader  *m_clearPS = nullptr;

	// Constant buffers
	ID3D11Buffer *m_ffpVsCB    = nullptr;
	ID3D11Buffer *m_ffpPsCB    = nullptr;
	ID3D11Buffer *m_customVsCB = nullptr;
	ID3D11Buffer *m_customPsCB = nullptr;
	ID3D11Buffer *m_customICb   = nullptr;
	ID3D11Buffer *m_customBCb   = nullptr;
	ID3D11Buffer *m_customPsICb = nullptr;
	ID3D11Buffer *m_customPsBCb = nullptr;
	ID3D11Buffer *m_vsMetaCB    = nullptr;
	ID3D11Buffer *m_psMetaCB    = nullptr;
	ID3D11Buffer *m_utilCB      = nullptr;

	// Utility & ring buffers
	ID3D11Buffer             *m_ringVB   = nullptr;
	ID3D11Buffer             *m_ringIB   = nullptr;
	ID3D11Buffer             *m_fanIB    = nullptr;
	ID3D11Buffer             *m_dummyVB  = nullptr; // 16-byte zero buffer for slot 15 missing semantics
	ID3D11Texture2D          *m_whiteTex = nullptr;
	ID3D11ShaderResourceView *m_whiteSrv = nullptr;
	ID3D11SamplerState       *m_utilSmpPoint    = nullptr;
	ID3D11SamplerState       *m_utilSmpLinear   = nullptr;
	ID3D11RasterizerState    *m_utilRast        = nullptr;
	ID3D11RasterizerState    *m_utilRastScissor = nullptr;
	ID3D11BlendState         *m_utilBlendAll    = nullptr;
	ID3D11BlendState         *m_utilBlendNone   = nullptr;
	ID3D11DepthStencilState  *m_utilDsOff       = nullptr;

	UINT m_ringVbPos = 0;
	UINT m_ringIbPos = 0;
	UINT m_ringVbCap = 0;
	UINT m_ringIbCap = 0;

	// Slot target textures for fast GPU-side Snapshot3D / CopyActorSlot
	ID3D11Texture2D *m_slotColorTex[2]     = {};
	ID3D11Texture2D *m_slot3dTex[2]        = {};
	ID3D11Texture2D *m_slotDepthTex[2]     = {};
	ID3D11Texture2D *m_slotDepthSnapTex[2] = {};
	ID3D11Texture2D *m_slotActorTex[2]     = {};
	ID3D11RenderTargetView *m_slotHudRtv[2] = {};
	ID3D11Texture2D *m_after3dColor = nullptr;
	ID3D11RenderTargetView *m_hudRtv = nullptr;
	bool m_hudCoverageValid = false;

	// PSO Caches
	std::unordered_map<uint64_t, ID3D11BlendState *>        m_blendCache;
	std::unordered_map<uint64_t, ID3D11DepthStencilState *> m_depthCache;
	std::unordered_map<uint64_t, ID3D11RasterizerState *>   m_rastCache;
	std::unordered_map<uint64_t, ID3D11SamplerState *>      m_samplerCache;
	std::unordered_map<uint64_t, ID3D11InputLayout *>       m_layoutCache;

	// Shadowed logical D3D9 state on Render Thread
	uint32_t     m_profCbMaps = 0;
	uint32_t     m_profPsoCreates = 0;
	DWORD        m_rs[256] = {};
	DWORD        m_tss[8][36] = {};
	DWORD        m_ss[16][16] = {};
	ID3D11Texture2D          *m_texRes[16] = {};
	ID3D11ShaderResourceView *m_texSrv[16] = {};
	float        m_matView[16] = {};
	float        m_matProj[16] = {};
	float        m_matWorld[16] = {};
	float        m_matTex[4][16] = {};
	D3DMATERIAL9 m_mat = {};
	D3DLIGHT9    m_lights[8] = {};
	bool         m_lightOn[8] = {};
	D11VertexShader9 *m_vs = nullptr;
	D11PixelShader9  *m_ps = nullptr;
	D11VertexDecl9   *m_vdecl = nullptr;
	float        m_vsConstF[256][4] = {};
	float        m_psConstF[256][4] = {};
	int          m_vsConstI[16][4] = {};
	int          m_psConstI[16][4] = {};
	uint32_t     m_vsConstB[16] = {};
	uint32_t     m_psConstB[16] = {};

	struct StreamBind {
		ID3D11Buffer *vb = nullptr;
		UINT          offset = 0;
		UINT          stride = 0;
	};
	StreamBind   m_streams[16] = {};
	D11IndexBuffer9 *m_ibObj = nullptr;
	ID3D11Buffer *m_ib = nullptr;
	DXGI_FORMAT  m_ibFmt = DXGI_FORMAT_R16_UINT;
	const uint8_t *m_ibCpu = nullptr;
	uint32_t     m_ibBytes = 0;

	ID3D11RenderTargetView *m_curRtv[4] = {};
	ID3D11Texture2D        *m_curRtTex[4] = {};
	ID3D11DepthStencilView *m_curDsv = nullptr;
	ID3D11Texture2D        *m_curDsTex = nullptr;
	UINT         m_curRtW = 1, m_curRtH = 1;
	D3D11_VIEWPORT m_curVp = { 0, 0, 1, 1, 0, 1 };
	D3D11_RECT   m_curScissor = { 0, 0, 1, 1 };

	// Dirty flags
	bool m_dirtyBlend = true;
	bool m_dirtyDepth = true;
	bool m_dirtyRast  = true;
	uint32_t m_dirtySamplers = 0xFFFFu;
	bool m_dirtyFfpVs = true;
	bool m_dirtyFfpPs = true;
	bool m_dirtyCustomVsF = true;
	bool m_dirtyCustomPsF = true;
	bool m_dirtyCustomIB = true;
	bool m_dirtyVsMeta = true;
	bool m_dirtyPsMeta = true;
	bool m_dirtyLayout = true;

	// Currently bound D3D11 context state (eliminates redundant D3D11 calls!)
	ID3D11VertexShader      *m_boundVS = nullptr;
	ID3D11PixelShader       *m_boundPS = nullptr;
	ID3D11InputLayout       *m_boundIL = nullptr;
	ID3D11BlendState        *m_boundBlend = nullptr;
	float                    m_boundBlendFactor[4] = { -1, -1, -1, -1 };
	ID3D11DepthStencilState *m_boundDepth = nullptr;
	UINT                     m_boundStencilRef = 0xFFFFFFFFu;
	ID3D11RasterizerState   *m_boundRast = nullptr;
	ID3D11SamplerState      *m_boundSmp[16] = {};
	ID3D11ShaderResourceView *m_boundSrv[16] = {};
	ID3D11Texture2D         *m_boundSrvTex[16] = {};
	D3D11_PRIMITIVE_TOPOLOGY m_boundTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
	ID3D11Buffer            *m_boundIb = nullptr;
	DXGI_FORMAT              m_boundIbFmt = DXGI_FORMAT_UNKNOWN;
	UINT                     m_boundIbOff = 0xFFFFFFFFu;
	bool                     m_dummyBound = false;
	std::vector<uint16_t>    m_fanScratch16;
	std::vector<uint32_t>    m_fanScratch32;
};

} // namespace d11
