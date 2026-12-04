// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
#pragma once

#include <d3d9.h>
#include <d3d11.h>
#include <d3d11_1.h>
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
	SetMaterialTag,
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
		m_cmdCap = 512u * 1024u;
		m_cmdData = (uint8_t *)malloc(m_cmdCap);
		if (!m_cmdData) m_cmdCap = 0;
		m_arenaCap = 4u * 1024u * 1024u;
		m_arena = (uint8_t *)malloc(m_arenaCap);
		if (!m_arena) m_arenaCap = 0;
		m_retained.reserve(1024);
	}

	~FrameCmdBuffer()
	{
		ReleaseRetained();
		if (m_cmdData) { free(m_cmdData); m_cmdData = nullptr; }
		m_cmdBytes = 0;
		m_cmdCap = 0;
		if (m_arena) { free(m_arena); m_arena = nullptr; }
		m_arenaBytes = 0;
		m_arenaCap = 0;
	}

	FrameCmdBuffer(const FrameCmdBuffer &) = delete;
	FrameCmdBuffer &operator=(const FrameCmdBuffer &) = delete;

	void Reset(uint32_t newSeq)
	{
		ReleaseRetained();
		const size_t prevBytes = m_arenaBytes;
		m_cmdBytes = 0;
		m_arenaBytes = 0;
		if (prevBytes > 16u * 1024u * 1024u) {
			m_arenaIdleFrames = 0;
		} else if (m_arenaCap > 16u * 1024u * 1024u) {
			// Keep expanded arena across periodic texture-streaming bursts (avoids repeated 8->16->32->64 MB
			// realloc + OS page-fault spikes), shrinking back to 8 MB after sustained calm (~8-10 s) or >64 MB.
			++m_arenaIdleFrames;
			if (m_arenaCap > 96u * 1024u * 1024u || m_arenaIdleFrames >= 1200u) {
				free(m_arena);
				m_arenaCap = 8u * 1024u * 1024u;
				m_arena = (uint8_t *)malloc(m_arenaCap);
				if (!m_arena) m_arenaCap = 0;
				m_arenaIdleFrames = 0;
			}
		}
		if (m_cmdCap > 8u * 1024u * 1024u) {
			free(m_cmdData);
			m_cmdCap = 512u * 1024u;
			m_cmdData = (uint8_t *)malloc(m_cmdCap);
			if (!m_cmdData) m_cmdCap = 0;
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
		if (needBytes <= 16u * 1024u * 1024u) {
			while (newCap < needBytes) newCap *= 2u;
		} else {
			// Above 16 MB grow in 8 MB steps (capped smoothly to 32-bit VAS) instead of doubling 32 -> 64 MB.
			constexpr size_t kStep = 8u * 1024u * 1024u;
			newCap = (needBytes + kStep - 1u) & ~(kStep - 1u);
		}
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
		if (end <= m_arenaCap && m_arena) {
			m_arenaBytes = end;
			if (src && bytes > 0)
				memcpy(m_arena + alignedOff, src, bytes);
			return alignedOff;
		}
		return ~0u;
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

	void GrowCmds(size_t needBytes)
	{
		if (needBytes <= m_cmdCap) return;
		size_t newCap = m_cmdCap ? m_cmdCap : (512u * 1024u);
		while (newCap < needBytes) newCap *= 2u;
		uint8_t *p = (uint8_t *)realloc(m_cmdData, newCap);
		if (p) {
			m_cmdData = p;
			m_cmdCap = newCap;
		}
	}

	template <typename T>
	void Emit(CmdOp op, const T &payload)
	{
		static_assert(sizeof(CmdHeader) + sizeof(T) <= 65535, "Command too large");
		const size_t off = m_cmdBytes;
		const uint16_t total = (uint16_t)(sizeof(CmdHeader) + sizeof(T));
		const size_t end = off + total;
		if (end > m_cmdCap) GrowCmds(end);
		if (end <= m_cmdCap) {
			uint8_t *dst = m_cmdData + off;
			CmdHeader hdr = { op, 0, total };
			memcpy(dst, &hdr, sizeof(hdr));
			memcpy(dst + sizeof(hdr), &payload, sizeof(T));
			m_cmdBytes = end;
		}
	}

	const uint8_t *CmdData() const { return m_cmdData; }
	size_t         CmdSize() const { return m_cmdBytes; }
	const uint8_t *ArenaData() const { return m_arena; }
	uint8_t       *ArenaMut(uint32_t off) { return (m_arena && off < m_arenaBytes) ? (m_arena + off) : nullptr; }
	size_t         ArenaSize() const { return m_arenaBytes; }
	bool           Empty() const { return m_cmdBytes == 0; }

private:
	uint8_t                 *m_cmdData = nullptr;
	size_t                   m_cmdBytes = 0;
	size_t                   m_cmdCap = 0;
	uint8_t                 *m_arena = nullptr;
	size_t                   m_arenaBytes = 0;
	size_t                   m_arenaCap = 0;
	uint32_t                 m_arenaIdleFrames = 0;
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
	D11Texture9              *ownerTex;
	uint32_t                  subres;
	uint32_t                  x, y, w, h;
	uint32_t                  rowPitch;
	uint32_t                  arenaOff;
	uint8_t                   genMips;
	uint8_t                   fullSubres;
	uint8_t                   gpuDxtFmt; // 0 = direct upload, 1 = BC1->BGRA8 GPU blit, 2 = BC2, 3 = BC3
	uint8_t                   pad;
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
struct PaySetTexture { uint32_t stage; ID3D11Texture2D *tex; ID3D11ShaderResourceView *srv; D11Texture9 *texObj; };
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

struct PaySetMaterialTag {
	uint8_t tag; // 0 = world, 1 = vehicle, 2 = ped
	uint8_t pad[3];
};

struct CsmCameraInput {
	float viewMat[16]    = {};
	float projMat[16]    = {};
	float viewProj[16]   = {};
	float sunDirWorld[3] = {};
	float skyTop[3]      = { 0.35f, 0.55f, 0.85f };
	float skyBot[3]      = { 0.65f, 0.78f, 0.92f };
	float probePos[3]    = {}; // Live 360 HDR cubemap probe center (player/car world pos)
	float rain           = 0.0f;
	float wind           = 0.0f;
	float timeSec        = 0.0f;
	float clockHours     = 12.0f;
	float fogStart       = 10.0f;
	float farZ           = 1000.0f;
	float planarGroundZ  = 0.0f;
	bool  planarEnabled  = false;
	bool  envCubeEnabled = false;
	bool  hasViewProj    = false;
	bool  inInterior     = false;
	bool  frontEnd       = false; // true on ESC pause/main menu (skip MSAA/16xAF/CSM!)
	bool  isMoonLight    = false; // true at night (2 cascades up to 85m, ShadowAmount=0.50)
	int   quality        = 0;     // 0=off, 1=1024, 2=2048, 3=4096, 4=8192
	int   jitterPhases   = 0;     // 0=off, 4=Trilogy 4-phase Halton(2,3) subpixel jitter (3D-only)
	UINT  renderW        = 0;
	UINT  renderH        = 0;
};

struct ExecuteResult {
	bool hudCoverage    = false;
	bool useDirectDepth = false;
	bool hasHudDraws    = true;
	bool msaaActive     = false;
	bool jitterActive   = false;
	float jitterX       = 0.0f;
	float jitterY       = 0.0f;
	ID3D11ShaderResourceView *csmSrv = nullptr;
	float csmLightVP[3][16] = {};
	float csmWorldTexel[3]  = {};
	float csmInvRes         = 0.0f;
	float csmSplitDist[3]   = { 18.0f, 56.0f, 155.0f };
	int   csmCascadeCount   = 0;
	bool  csmIsMoon         = false;
	bool  csmValid          = false;
	ID3D11ShaderResourceView *planarSrv = nullptr;
	float planarGroundZ     = 0.0f;
	bool  planarValid       = false;
	ID3D11ShaderResourceView *envCubeSrv = nullptr;
	bool  envCubeValid      = false;
};

// D3D11 Render-Thread Executor: Two-Phase CB1-Ring + Front-to-Back Opaque/Cutout Sorting + Auto GPU Instancing +
// Specialized FFP Pixel Shaders + Multi-Texture 2D Batching + CB Dedup + Zero-Copy Arena Ring + Lazy Snapshots + CSM.
class D3D11Executor {
public:
	bool Init(ID3D11Device *dev);
	void Shutdown();

	void BindSlotTargets(ID3D11Texture2D *const colorTex[2], ID3D11Texture2D *const world3dTex[2],
	                     ID3D11Texture2D *const depthTex[2], ID3D11Texture2D *const depthSnapTex[2],
	                     ID3D11Texture2D *const actorTex[2], ID3D11RenderTargetView *const hudRtv[2],
	                     bool hasDirectDepth = false, ID3D11RenderTargetView *const matMaskRtv[2] = nullptr);
	void BindMsaaSlotTargets(ID3D11Texture2D *const msaaColorTex[2], ID3D11RenderTargetView *const msaaColorRtv[2],
	                         ID3D11ShaderResourceView *const msaaColorSrv[2],
	                         ID3D11DepthStencilView *const msaaDepthDsv[2], ID3D11ShaderResourceView *const msaaDepthSrv[2],
	                         ID3D11RenderTargetView *const msaaMatMaskRtv[2], ID3D11ShaderResourceView *const msaaMatMaskSrv[2],
	                         ID3D11RenderTargetView *const colorRtv[2],
	                         ID3D11DepthStencilView *const depthDsv[2], UINT msaaSamples, UINT msaaW, UINT msaaH);

	using After3DFn = void (*)(void *user, int slot, ID3D11DeviceContext *ctx, const ExecuteResult &execRes);
	void SetAfter3DCallback(After3DFn fn, void *user) { m_after3dFn = fn; m_after3dUser = user; }

	// Replays all commands in cmd onto ctx (always called on the D3D11 Render Thread!)
	ExecuteResult Execute(ID3D11DeviceContext *ctx, const FrameCmdBuffer &cmd, int profSlot = -1,
	                      const CsmCameraInput *csmCam = nullptr);

	// Reset cached D3D11 context bindings at frame start (since D3D11Presenter modifies m_ctx between frames!)
	void ResetContextCache();
	// Releases all AddRef'd resource references held across frames (called on Reset & Shutdown after DrainAsync)
	void ClearBoundResources();

private:
	static constexpr UINT kCbRingBytes        = 4 * 1024 * 1024; // 4 MB D3D11.1 CB1 ring (16384 x 256B slices)
	static constexpr UINT kRingVbBytes        = 8 * 1024 * 1024; // 8 MB dynamic UP vertex ring
	static constexpr UINT kRingIbBytes        = 2 * 1024 * 1024; // 2 MB dynamic UP / fan / 2D batch index ring
	static constexpr UINT kInstMaxCount       = 16384;           // 16384 x 176B = 2.88 MB instancing StructuredBuffer
	static constexpr UINT kBatchSlotMaxVerts = 262144;          // 262144 x 4B = 1 MB 2D batch texSlot stream
	static constexpr UINT kFanMaxPrims       = 65535;
	static constexpr UINT kOpaqueRunMaxDraws = 1024;

	struct CbSlice {
		uint32_t byteOff  = 0xFFFFFFFFu;
		uint32_t byteSize = 0; // multiple of 256
		bool Valid() const { return byteOff != 0xFFFFFFFFu && byteSize > 0; }
		bool operator==(const CbSlice &o) const { return byteOff == o.byteOff && byteSize == o.byteSize; }
	};

	struct GpuLightCB {
		float posType[4];
		float dirRange[4];
		float diffuse[4];
		float ambient[4];
		float specular[4];
		float attenSpot[4];
		float spotExtra[4];
	};

	struct FfpVsDrawCBData {
		float    mWorld[16];
		float    mWV[16];
		float    mWorldInvT0[4]; // .w carries asfloat(baseInst) for instanced draws
		float    mWorldInvT1[4];
		float    mWorldInvT2[4];
		float    matDiffuse[4];
		float    matAmbient[4];
		float    matSpecular[4]; // .w = power
		float    matEmissive[4];
		uint32_t flags[4];
	};

	struct FfpInstanceData {
		float mWorld[16];
		float mWV[16];
		float mWorldInvT0[4];
		float mWorldInvT1[4];
		float mWorldInvT2[4];
	};

	struct BoundCbState {
		ID3D11Buffer *buf        = nullptr;
		UINT          firstConst = 0xFFFFFFFFu;
		UINT          numConsts  = 0;
	};

	struct BoundVbState {
		ID3D11Buffer *vb     = nullptr;
		UINT          stride = 0;
		UINT          offset = 0xFFFFFFFFu;
	};

	enum class ReplayKind : uint8_t {
		UploadBuffer,
		UploadTex2D,
		GenerateMips,
		SetTargets,
		SetViewport,
		SetScissor,
		Clear,
		StretchRect,
		Snapshot3D,
		CopyActorSlot,
		Draw,
		DrawIndexed,
		DrawInstanced,
	};

	struct DrawStatePacket {
		ID3D11BlendState        *blend = nullptr;
		float                    blendFactor[4] = {};
		ID3D11DepthStencilState *depth = nullptr;
		UINT                     stencilRef = 0;
		ID3D11RasterizerState   *rast = nullptr;
		ID3D11InputLayout       *il = nullptr;
		ID3D11VertexShader      *vs = nullptr;
		ID3D11PixelShader       *ps = nullptr;

		bool    customVS = false;
		bool    customPS = false;
		bool    usesInstancing = false;
		bool    usesBatchSlot = false;
		bool    usesFfpTexCb = false;
		CbSlice vsCb0, vsCb1, vsCb2, vsMetaCb;
		CbSlice psCb0, psCb1, psCb2, psMetaCb;

		uint32_t                  smpMask = 0;
		uint32_t                  srvMask = 0;
		ID3D11SamplerState       *smp[16] = {};
		ID3D11ShaderResourceView *srv[16] = {};
		ID3D11Texture2D          *srvTex[16] = {};

		uint8_t       streamCount = 0;
		ID3D11Buffer *vbs[15] = {};
		UINT          vbStrides[15] = {};
		UINT          vbOffsets[15] = {};
		UINT          batchSlotByteOff = 0;

		ID3D11Buffer            *ib = nullptr;
		DXGI_FORMAT              ibFmt = DXGI_FORMAT_UNKNOWN;
		UINT                     ibOff = 0;
		D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
	};

	struct ReplayOp {
		ReplayKind kind = ReplayKind::Draw;
		union {
			PayUploadBuffer  upBuf;
			PayUploadTex2D   upTex;
			PayGenerateMips  genMips;
			PaySetTargets    targets;
			PaySetViewport   vp;
			PaySetScissor    scissor;
			PayClear         clear;
			PayStretchRect   stretch;
			PaySnapshot3D    snap;
			PayCopyActorSlot actor;
			struct {
				UINT drawStateIdx;
				UINT count;
				UINT start;
				INT  baseVertex;
				UINT instanceCount;
			} draw;
		} u = {};
		bool clearScissorEnable = false;
	};

	struct OpaqueDrawItem {
		uint8_t         depthBucket = 0;
		uint64_t        psoKey = 0;
		uint64_t        meshKey = 0;
		uint64_t        matKey = 0;

		ID3D11BlendState        *blend = nullptr;
		float                    blendFactor[4] = {};
		ID3D11DepthStencilState *depth = nullptr;
		UINT                     stencilRef = 0;
		ID3D11RasterizerState   *rast = nullptr;
		ID3D11InputLayout       *il = nullptr;
		ID3D11PixelShader       *ps = nullptr;

		CbSlice frameCb, psCb, texCb;
		bool    usesTexCb = false;
		FfpVsDrawCBData drawCb = {};

		uint32_t                  smpMask = 0;
		ID3D11SamplerState       *smp[4] = {};
		ID3D11ShaderResourceView *srv[4] = {};
		ID3D11Texture2D          *srvTex[4] = {};
		ID3D11ShaderResourceView *normRoughSrv = nullptr;

		ID3D11Buffer            *vb0 = nullptr;
		UINT                     vbStride = 0;
		UINT                     vbOff = 0;
		ID3D11Buffer            *ib = nullptr;
		DXGI_FORMAT              ibFmt = DXGI_FORMAT_R16_UINT;
		D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
		UINT                     indexCount = 0;
		UINT                     startIndex = 0;
		INT                      baseVertex = 0;
		uint32_t                 alphaRefBits = 0;
	};

	struct Batch2DState {
		bool                     active = false;
		uint32_t                 subDraws = 0;
		ID3D11BlendState        *blend = nullptr;
		float                    blendFactor[4] = {};
		ID3D11DepthStencilState *depth = nullptr;
		UINT                     stencilRef = 0;
		ID3D11RasterizerState   *rast = nullptr;
		D11VertexDecl9          *vdecl = nullptr;
		UINT                     stride = 0;
		ID3D11SamplerState      *smp0 = nullptr;
		uint32_t                 alphaFunc = 0;
		uint32_t                 alphaRefBits = 0;
		uint32_t                 effectiveAOp = 4u; // 4=MODULATE, 2=SELECTARG1(TEX), 0=DIFFUSE
		CbSlice                  frameCb;
		CbSlice                  drawCb;
		uint32_t                 srvCount = 0;
		ID3D11ShaderResourceView *srvs[8] = {};
		ID3D11Texture2D          *srvTex[8] = {};
		std::vector<uint8_t>     verts;
		std::vector<uint32_t>    slots;
		std::vector<uint32_t>    indices;
		uint32_t                 vertCount = 0;
	};

	// Phase 1 state resolution (CPU-only, zero ctx calls!)
	ID3D11BlendState        *ResolveBlendState();
	ID3D11DepthStencilState *ResolveDepthState();
	ID3D11RasterizerState   *ResolveRastState();
	ID3D11SamplerState      *ResolveSampler(UINT s);
	ID3D11InputLayout       *ResolveInputLayout(bool batch2d, bool forceFfp3d = false);
	ID3D11PixelShader       *SelectFfpPixelShader(uint32_t boundMask, uint32_t activeStages, uint32_t projMask, bool isRhw, uint32_t &outSmpMask) const;

	void BuildFfpVsDrawCB(FfpVsDrawCBData &out, bool isRhw);
	void EnsureFfpFrameCbSlice();
	void EnsureFfpDrawCbSlice(bool isRhw);
	void EnsureFfpTexCbSlice();
	void EnsureFfpPsCbSlice(uint32_t boundMask, bool isRhw, uint32_t &outActiveStages, uint32_t &outProjMask);
	void EnsureCustomVsCbSlices();
	void EnsureCustomPsCbSlices();
	void ResolveSrvHazard(UINT s, ID3D11ShaderResourceView *&outSrv, ID3D11Texture2D *&outTex) const;

	CbSlice AllocCbSlice(const void *data, uint32_t dataBytes);
	CbSlice AllocCbSliceDedup(const void *data, uint32_t dataBytes);
	UINT    AllocStagingVB(const void *data, UINT bytes);
	UINT    AllocArenaVB(UINT arenaOff, UINT bytes);
	UINT    AllocStagingIB(const void *data, UINT bytes);
	UINT    AllocArenaIB(UINT arenaOff, UINT bytes);
	UINT    AllocStagingBatchSlots(const uint32_t *slots, UINT count);

	bool    OpaqueRunUsesBuf(ID3D11Buffer *buf) const;
	bool    OpaqueRunUsesTex(ID3D11Texture2D *tex) const;
	bool    OpaqueRunUsesSrv(ID3D11ShaderResourceView *srv) const;
	bool    Batch2dUsesTex(ID3D11Texture2D *tex) const;
	bool    Batch2dUsesSrv(ID3D11ShaderResourceView *srv) const;

	void BeginChunk();
	void FlushOpaqueRun(ID3D11DeviceContext *ctx, ID3D11DeviceContext1 *ctx1, const uint8_t *arena, uint32_t &profDraws, uint32_t &profUpBuf, uint32_t &profUpTex);
	void Flush2dBatch(ID3D11DeviceContext *ctx, ID3D11DeviceContext1 *ctx1, const uint8_t *arena, uint32_t &profDraws, uint32_t &profUpBuf, uint32_t &profUpTex);
	void FlushChunk(ID3D11DeviceContext *ctx, ID3D11DeviceContext1 *ctx1, const uint8_t *arena, uint32_t &profDraws, uint32_t &profUpBuf, uint32_t &profUpTex, bool isFinal = false);
	void FlushAllPending(ID3D11DeviceContext *ctx, ID3D11DeviceContext1 *ctx1, const uint8_t *arena, uint32_t &profDraws, uint32_t &profUpBuf, uint32_t &profUpTex);

	bool TryAppend2dBatch(D3DPRIMITIVETYPE type, UINT primCount, UINT vertCount, UINT stride,
	                      const uint8_t *vertData, const void *idxData, UINT idxCount, bool idx32,
	                      ID3D11DeviceContext *ctx, ID3D11DeviceContext1 *ctx1, const uint8_t *arena,
	                      uint32_t &profDraws, uint32_t &profUpBuf, uint32_t &profUpTex);
	bool TryAppendOpaque3D(const PayDrawIndexed &p, ID3D11DeviceContext *ctx, ID3D11DeviceContext1 *ctx1,
	                       const uint8_t *arena, uint32_t &profDraws, uint32_t &profUpBuf, uint32_t &profUpTex);
	void CaptureDrawState(DrawStatePacket &pkt, bool isUpDraw);

	// Phase 2 GPU replay helpers
	void BindVsCbSlice(ID3D11DeviceContext *ctx, ID3D11DeviceContext1 *ctx1, UINT slot, const CbSlice &sl, ID3D11Buffer *fallbackBuf);
	void BindPsCbSlice(ID3D11DeviceContext *ctx, ID3D11DeviceContext1 *ctx1, UINT slot, const CbSlice &sl, ID3D11Buffer *fallbackBuf);
	void ApplyDrawStatePacket(ID3D11DeviceContext *ctx, ID3D11DeviceContext1 *ctx1, const DrawStatePacket &pkt);
	void ExecuteClear(ID3D11DeviceContext *ctx, const PayClear &p, bool scissorEnable, const uint8_t *arena);
	void ExecuteStretchRect(ID3D11DeviceContext *ctx, const PayStretchRect &p);
	void BindReplayTargets(ID3D11DeviceContext *ctx);
	void ApplyReplayViewportAndScissor(ID3D11DeviceContext *ctx);
	bool ShouldUseMsaaForPhase1() const;
	bool ShouldUseMsaaForReplay() const;
	bool ShouldUseA2c() const;
	bool ShouldApplyJitter() const;
	void BuildJitteredProj(float outProj[16]) const;
	void ResolveMsaaColorOnly(ID3D11DeviceContext *ctx, int slot);
	void ResolveMsaaTargets(ID3D11DeviceContext *ctx, int slot);

	bool GrowRingVB(UINT needBytes);
	bool GrowRingIB(UINT needBytes);
	void ReleaseDeferredFrameRefs();

	// Render-Thread 2-Cascade Sun Shadow Maps (CSM — 0% game CPU)
	struct CsmDrawItem {
		ID3D11InputLayout        *il = nullptr;
		ID3D11Buffer             *vb0 = nullptr;
		UINT                      vbStride = 0;
		UINT                      vbOff = 0;
		ID3D11Buffer             *ib = nullptr;
		DXGI_FORMAT               ibFmt = DXGI_FORMAT_R16_UINT;
		D3D11_PRIMITIVE_TOPOLOGY  topo = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
		UINT                      indexCount = 0;
		UINT                      startIndex = 0;
		INT                       baseVertex = 0;
		UINT                      baseWorld = 0;
		UINT                      instCount = 1;
		ID3D11ShaderResourceView *srv0 = nullptr;
		ID3D11SamplerState       *smp0 = nullptr;
		uint32_t                  alphaRefBits = 0;
		uint32_t                  planarFlags = 0;
		float                     matDiff[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
		float                     matEmis[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		float                     matAmb[4]  = { 0.0f, 0.0f, 0.0f, 0.0f };
		bool                      isCutout = false;
		bool                      isSkinned = false;
		ID3D11VertexShader       *skinVS = nullptr;
		UINT                      skinConstOff = 0; // float4 offset into m_csmSkinConsts
		UINT                      skinConstCount = 0;
		uint32_t                  skinUbyte4Mask = 0;
		uint32_t                  skinShortMask = 0;
	};
	void EnsureCachedInvVP();
	bool EnsureCsmTargets(UINT res);
	void ReleaseCsmTargets();
	void RenderCsmShadowMaps(ID3D11DeviceContext *ctx, ID3D11DeviceContext1 *ctx1,
	                         const CsmCameraInput &cam, ExecuteResult &outRes);
	bool EnsurePlanarTargets(UINT w, UINT h);
	void ReleasePlanarTargets();
	void RenderPlanarReflection(ID3D11DeviceContext *ctx, ID3D11DeviceContext1 *ctx1,
	                            const CsmCameraInput &cam, ExecuteResult &outRes);
	bool EnsureEnvCubeTargets();
	void ReleaseEnvCubeTargets();
	void RenderEnvCubemapFace(ID3D11DeviceContext *ctx, ID3D11DeviceContext1 *ctx1,
	                          const CsmCameraInput &cam, ExecuteResult &outRes);
	void GeneratePendingAutoNormals(ID3D11DeviceContext *ctx);

	ID3D11Device *m_dev = nullptr;
	bool          m_hasCbOffsetting = false;
	After3DFn     m_after3dFn = nullptr;
	void         *m_after3dUser = nullptr;

	// Precompiled FFP + Specialized + Utility shaders
	ID3D11VertexShader *m_ffp3dVS      = nullptr;
	ID3D11VertexShader *m_ffp3dInstVS  = nullptr;
	ID3D11VertexShader *m_ffp2dVS      = nullptr;
	ID3D11VertexShader *m_ffp2dBatchVS = nullptr;
	ID3D11PixelShader  *m_ffpPS        = nullptr;
	ID3D11PixelShader  *m_ffp1TexFastPS  = nullptr;
	ID3D11PixelShader  *m_ffp1TexFogAtPS = nullptr;
	ID3D11PixelShader  *m_ffpNoTexPS     = nullptr;
	ID3D11PixelShader  *m_ffp2dBatchPS   = nullptr;
	ID3D11VertexShader *m_blitVS       = nullptr;
	ID3D11PixelShader  *m_blitPS       = nullptr;
	ID3D11VertexShader *m_clearVS      = nullptr;
	ID3D11PixelShader  *m_clearPS      = nullptr;
	ID3D11PixelShader  *m_msaaResolvePS = nullptr;
	ID3D11Buffer       *m_msaaResolveCB = nullptr;
	ID3D11DepthStencilState *m_msaaResolveDs = nullptr;

	// D3D11.1 CB1 Ring Buffer + Legacy Fallback CBs
	ID3D11Buffer *m_cbRing        = nullptr;
	UINT          m_cbRingCap     = 0;
	ID3D11Buffer *m_ffpVsFrameCB  = nullptr;
	ID3D11Buffer *m_ffpVsDrawCB   = nullptr;
	ID3D11Buffer *m_ffpVsTexCB    = nullptr;
	ID3D11Buffer *m_ffpPsCB       = nullptr;
	ID3D11Buffer *m_customVsCB    = nullptr;
	ID3D11Buffer *m_customPsCB    = nullptr;
	ID3D11Buffer *m_customICb     = nullptr;
	ID3D11Buffer *m_customBCb     = nullptr;
	ID3D11Buffer *m_customPsICb   = nullptr;
	ID3D11Buffer *m_customPsBCb   = nullptr;
	ID3D11Buffer *m_vsMetaCB      = nullptr;
	ID3D11Buffer *m_psMetaCB      = nullptr;
	ID3D11Buffer *m_utilCB        = nullptr;

	// Instancing StructuredBuffer + 2D Batch Slot VB + Ring VB/IB + Utility resources
	ID3D11Buffer             *m_instBuf     = nullptr;
	ID3D11ShaderResourceView *m_instSrv     = nullptr;
	UINT                      m_instCap     = 0;
	ID3D11Buffer             *m_batchSlotVB = nullptr;
	UINT                      m_batchSlotCap = 0;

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

	UINT m_ringVbCap = 0;
	UINT m_ringIbCap = 0;

	// Slot target textures for fast GPU-side Snapshot3D / CopyActorSlot
	ID3D11Texture2D        *m_slotColorTex[2]     = {};
	ID3D11Texture2D        *m_slot3dTex[2]        = {};
	ID3D11Texture2D        *m_slotDepthTex[2]     = {};
	ID3D11Texture2D        *m_slotDepthSnapTex[2] = {};
	ID3D11Texture2D        *m_slotActorTex[2]     = {};
	ID3D11RenderTargetView *m_slotHudRtv[2]       = {};
	bool                    m_slotDirectDepthOk   = false;
	ID3D11Texture2D          *m_slotMsaaColorTex[2]   = {};
	ID3D11RenderTargetView   *m_slotMsaaColorRtv[2]   = {};
	ID3D11ShaderResourceView *m_slotMsaaColorSrv[2]   = {};
	ID3D11DepthStencilView   *m_slotMsaaDepthDsv[2]   = {};
	ID3D11ShaderResourceView *m_slotMsaaDepthSrv[2]   = {};
	ID3D11RenderTargetView   *m_slotMsaaMatMaskRtv[2] = {};
	ID3D11ShaderResourceView *m_slotMsaaMatMaskSrv[2] = {};
	ID3D11RenderTargetView   *m_slotColorRtv[2]       = {};
	ID3D11DepthStencilView   *m_slotDepthDsv[2]       = {};
	UINT                      m_slotMsaaSamples       = 1;
	UINT                      m_slotMsaaW             = 0;
	UINT                      m_slotMsaaH             = 0;
	int                       m_execSlot              = -1;
	int                       m_midFrameActiveSlot    = -1;
	bool                      m_execFrontEnd          = false;
	bool                      m_msaaActive            = false;
	bool                      m_repResolvedMsaa       = false;
	bool                      m_repEverUsedMsaa       = false;
	ID3D11Texture2D          *m_repSceneIntzDepth     = nullptr;
	int                       m_extIntzFramesLeft     = 0;
	uint32_t                  m_jitterPhase           = 0;
	bool                      m_execJitterActive      = false;
	float                     m_execJitterPxX         = 0.0f;
	float                     m_execJitterPxY         = 0.0f;
	float                     m_execJitterNdcX        = 0.0f;
	float                     m_execJitterNdcY        = 0.0f;

	// Phase 1 logical HUD & lazy-snapshot tracking state
	ID3D11Texture2D        *m_after3dColor = nullptr;
	ID3D11RenderTargetView *m_hudRtv = nullptr;
	bool                    m_hudCoverageValid = false;
	bool                    m_sawSnapshot = false;
	bool                    m_snapFlushedEarly = false;
	int                     m_snapSlot = -1;
	size_t                  m_snapOpIdx = (size_t)-1;
	bool                    m_post3dWroteColor = false;
	bool                    m_post3dWroteDepth = false;

	// Phase 2 replay target state
	ID3D11RenderTargetView *m_repRtv[4] = {};
	ID3D11Texture2D        *m_repRtTex[4] = {};
	ID3D11DepthStencilView *m_repDsv = nullptr;
	ID3D11Texture2D        *m_repDsTex = nullptr;
	UINT                    m_repRtW = 1, m_repRtH = 1;
	D3D11_VIEWPORT          m_repVp = { 0, 0, 1, 1, 0, 1 };
	D3D11_RECT              m_repScissor = { 0, 0, 1, 1 };
	ID3D11Texture2D        *m_repAfter3dColor = nullptr;
	ID3D11RenderTargetView *m_repHudRtv = nullptr;
	ID3D11RenderTargetView *m_slotMatMaskRtv[2] = {};
	ID3D11RenderTargetView *m_repMatMaskRtv = nullptr;
	ID3D11Texture2D        *m_repMatMaskColor = nullptr;
	uint8_t                 m_matTag = 0;

	// PSO Caches
	std::unordered_map<uint64_t, ID3D11BlendState *>        m_blendCache;
	std::unordered_map<uint64_t, ID3D11DepthStencilState *> m_depthCache;
	std::unordered_map<uint64_t, ID3D11RasterizerState *>   m_rastCache;
	std::unordered_map<uint64_t, ID3D11SamplerState *>      m_samplerCache;
	std::unordered_map<uint64_t, ID3D11InputLayout *>       m_layoutCache;

	// Phase 1 Staging Buffers, CB Dedup Cache & Replay Lists (reused across frames -> zero steady-state allocs)
	static constexpr uint32_t kCbDedupSlots = 128u;
	struct CbDedupEntry {
		uint64_t hash = 0;
		CbSlice  slice;
	};
	struct StagingCopySpan {
		UINT dstOff;
		UINT srcOff;
		UINT bytes;
		bool fromArena;
	};
	CbDedupEntry                 m_cbDedup[kCbDedupSlots] = {};
	std::vector<uint8_t>         m_cbStaging;
	std::vector<uint8_t>         m_vbStaging;
	std::vector<uint8_t>         m_ibStaging;
	std::vector<StagingCopySpan> m_vbSpans;
	std::vector<StagingCopySpan> m_ibSpans;
	UINT                         m_vbCursor = 0;
	UINT                         m_ibCursor = 0;
	std::vector<FfpInstanceData> m_instStaging;
	std::vector<uint32_t>        m_batchSlotStaging;
	std::vector<DrawStatePacket> m_drawStates;
	std::vector<ReplayOp>        m_ops;
	std::vector<OpaqueDrawItem>  m_opaqueRun;
	std::vector<uint32_t>        m_opaqueOrder;
	std::vector<ID3D11Buffer *>  m_opaqueUsedBufs;
	Batch2DState                 m_2dBatch;

	// Deferred COM/private releases held until end of Execute() so ReplayOps stay valid
	std::vector<IUnknown *>                  m_deferredComRel;
	std::vector<FrameCmdBuffer::RetainedRef> m_deferredPrivRel;

	// Shadowed logical D3D9 state on Render Thread
	uint32_t     m_profCbMaps = 0;
	uint32_t     m_profPsoCreates = 0;
	bool         m_profActive = false;
	uint32_t     m_profPedDraws = 0;
	uint32_t     m_profAlphaTestDraws = 0;
	uint32_t     m_profAlphaBlendDraws = 0;
	uint32_t     m_profZWriteOffDraws = 0;
	uint32_t     m_profInstBatches = 0;
	uint32_t     m_profInstInstances = 0;
	uint32_t     m_profFfpMaxLights = 0;
	DWORD        m_rs[256] = {};
	DWORD        m_tss[8][36] = {};
	DWORD        m_ss[16][16] = {};
	ID3D11Texture2D          *m_texRes[16] = {};
	ID3D11ShaderResourceView *m_texSrv[16] = {};
	D11Texture9              *m_texObj[16] = {};
	float        m_matView[16] = {};
	float        m_matProj[16] = {};
	float        m_matWorld[16] = {};
	bool         m_worldIsIdentity = true;
	float        m_matTex[4][16] = {};
	D3DMATERIAL9 m_mat = {};
	D3DLIGHT9    m_lights[32] = {};
	GpuLightCB   m_gpuLights[32] = {};
	bool         m_lightOn[32] = {};
	D11VertexShader9 *m_vs = nullptr;
	D11PixelShader9  *m_ps = nullptr;
	D11VertexDecl9   *m_vdecl = nullptr;
	float        m_vsConstF[256][4] = {};
	float        m_psConstF[256][4] = {};
	int          m_vsConstI[16][4] = {};
	int          m_psConstI[16][4] = {};
	uint32_t     m_vsConstB[16] = {};
	uint32_t     m_psConstB[16] = {};
	bool         m_hasNonZeroVsI = false;
	bool         m_hasNonZeroVsB = false;
	bool         m_hasNonZeroPsI = false;
	bool         m_hasNonZeroPsB = false;

	struct StreamBind {
		ID3D11Buffer *vb = nullptr;
		UINT          offset = 0;
		UINT          stride = 0;
	};
	StreamBind       m_streams[16] = {};
	D11IndexBuffer9 *m_ibObj = nullptr;
	ID3D11Buffer    *m_ib = nullptr;
	DXGI_FORMAT      m_ibFmt = DXGI_FORMAT_R16_UINT;
	const uint8_t   *m_ibCpu = nullptr;
	uint32_t         m_ibBytes = 0;

	ID3D11RenderTargetView *m_curRtv[4] = {};
	ID3D11Texture2D        *m_curRtTex[4] = {};
	ID3D11DepthStencilView *m_curDsv = nullptr;
	ID3D11Texture2D        *m_curDsTex = nullptr;
	UINT           m_curRtW = 1, m_curRtH = 1;
	D3D11_VIEWPORT m_curVp = { 0, 0, 1, 1, 0, 1 };
	D3D11_RECT     m_curScissor = { 0, 0, 1, 1 };

	// Phase 1 resolved PSO cache & dirty flags
	ID3D11BlendState        *m_curBlend = nullptr;
	float                    m_curBlendFactor[4] = { 1, 1, 1, 1 };
	ID3D11DepthStencilState *m_curDepth = nullptr;
	UINT                     m_curStencilRef = 0;
	ID3D11RasterizerState   *m_curRast = nullptr;
	ID3D11SamplerState      *m_curSmp[16] = {};
	ID3D11InputLayout       *m_curIl = nullptr;
	ID3D11InputLayout       *m_curBatchIl = nullptr;

	bool     m_dirtyBlend = true;
	bool     m_dirtyDepth = true;
	bool     m_dirtyRast  = true;
	uint32_t m_dirtySamplers = 0xFFFFu;
	bool     m_dirtyLayout = true;
	bool     m_dirtyBatchLayout = true;

	bool m_dirtyFfpFrame  = true;
	bool m_dirtyFfpDraw   = true;
	bool m_dirtyFfpTex    = true;
	bool m_dirtyFfpPs     = true;
	bool m_dirtyCustomVsF = true;
	bool m_dirtyCustomPsF = true;
	bool m_dirtyCustomVsI = true;
	bool m_dirtyCustomVsB = true;
	bool m_dirtyCustomPsI = true;
	bool m_dirtyCustomPsB = true;
	bool m_dirtyVsMeta    = true;
	bool m_dirtyPsMeta    = true;
	bool   m_dirtyInvVP       = true;
	bool   m_hasCachedInvVP   = false;
	double m_cachedInvP[16]   = {};
	double m_cachedInvV[16]   = {};
	float  m_cachedInvVP[16]  = {};
	bool   m_hasExecSceneInvVP = false;
	double m_execSceneInvP[16] = {};
	double m_execSceneInvV[16] = {};

	CbSlice  m_curFfpFrameSlice;
	CbSlice  m_curFfpDrawSlice;
	CbSlice  m_curFfpTexSlice;
	CbSlice  m_curFfpPsSlice;
	uint32_t m_curFfpPsBoundMask = 0xFFFFFFFFu;
	uint32_t m_curFfpPsActiveStages = 0;
	uint32_t m_curFfpPsProjMask = 0;
	bool     m_curFfpPsIsRhw = false;
	bool     m_curFfpPsHasAutoNorm = false;
	uint32_t m_curFfpTtfPack = 0;
	CbSlice  m_curCustomVsFSlice;
	CbSlice  m_curCustomVsISlice;
	CbSlice  m_curCustomVsBSlice;
	CbSlice  m_curCustomPsFSlice;
	CbSlice  m_curCustomPsISlice;
	CbSlice  m_curCustomPsBSlice;
	CbSlice  m_curVsMetaSlice;
	CbSlice  m_curPsMetaSlice;

	// Phase 2 currently bound D3D11 context state (eliminates redundant D3D11 driver calls!)
	ID3D11VertexShader       *m_boundVS = nullptr;
	ID3D11PixelShader        *m_boundPS = nullptr;
	ID3D11InputLayout        *m_boundIL = nullptr;
	ID3D11BlendState         *m_boundBlend = nullptr;
	float                     m_boundBlendFactor[4] = { -1, -1, -1, -1 };
	ID3D11DepthStencilState  *m_boundDepth = nullptr;
	UINT                      m_boundStencilRef = 0xFFFFFFFFu;
	ID3D11RasterizerState    *m_boundRast = nullptr;
	ID3D11SamplerState       *m_boundSmp[16] = {};
	ID3D11ShaderResourceView *m_boundSrv[16] = {};
	ID3D11Texture2D          *m_boundSrvTex[16] = {};
	ID3D11ShaderResourceView *m_boundVsSrv0 = nullptr;
	BoundCbState              m_boundVsCb[16] = {};
	BoundCbState              m_boundPsCb[16] = {};
	BoundVbState              m_boundVb[16] = {};
	D3D11_PRIMITIVE_TOPOLOGY  m_boundTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
	ID3D11Buffer             *m_boundIb = nullptr;
	DXGI_FORMAT               m_boundIbFmt = DXGI_FORMAT_UNKNOWN;
	UINT                      m_boundIbOff = 0xFFFFFFFFu;
	bool                      m_dummyBound = false;
	std::vector<uint16_t>     m_fanScratch16;
	std::vector<uint32_t>     m_fanScratch32;
	ID3D11Texture2D          *m_stretchTmpTex = nullptr;
	ID3D11RenderTargetView   *m_stretchTmpRtv = nullptr;
	UINT                      m_stretchTmpW = 0;
	UINT                      m_stretchTmpH = 0;
	DXGI_FORMAT               m_stretchTmpFmt = DXGI_FORMAT_UNKNOWN;

	// Cascaded Shadow Maps (CSM) Render-Thread resources
	static constexpr UINT     kCsmMaxWorlds = 32768u;
	static constexpr UINT     kCsmDrawCbMax = 4096u;
	ID3D11VertexShader       *m_csmInstVS = nullptr;
	ID3D11PixelShader        *m_csmCutoutPS = nullptr;
	ID3D11RasterizerState    *m_csmRast = nullptr;
	ID3D11DepthStencilState  *m_csmDsState = nullptr;
	ID3D11Buffer             *m_csmFrameCB = nullptr;
	ID3D11Buffer             *m_csmDrawCB = nullptr; // CB1-offsettable ring of 256B CsmDrawInfo slices
	ID3D11Buffer             *m_csmWorldBuf = nullptr;
	ID3D11ShaderResourceView *m_csmWorldSrv = nullptr;
	ID3D11Texture2D          *m_csmTex = nullptr;
	ID3D11DepthStencilView   *m_csmDsv[3] = {};
	ID3D11ShaderResourceView *m_csmSrv = nullptr;
	UINT                      m_csmRes = 0;
	const CsmCameraInput     *m_execCsmCam = nullptr;
	ExecuteResult            *m_execResPtr = nullptr;
	bool                      m_csmRecording = false;
	bool                      m_planarRecording = false;
	bool                      m_envCubeRecording = false;
	bool                      m_worldRecActive = false;
	int                       m_csmSlot = -1;
	std::vector<CsmDrawItem>  m_csmDraws;
	std::vector<float>        m_csmWorlds;     // 16 floats per instance world matrix
	std::vector<float>        m_csmSkinConsts; // 4 floats per D3D9 VS const register
	std::vector<uint8_t>      m_csmDrawCbStaging;

	// Render-Thread True 3D Planar World Reflection pass (half-res color+depth, hardware SV_ClipDistance0)
	ID3D11VertexShader       *m_planarVS = nullptr;
	ID3D11PixelShader        *m_planarPS = nullptr;
	ID3D11PixelShader        *m_planarSkinPS = nullptr;
	ID3D11RasterizerState    *m_planarRast = nullptr;
	ID3D11Buffer             *m_planarFrameCB = nullptr;
	ID3D11Buffer             *m_planarDrawCB = nullptr;
	ID3D11Texture2D          *m_planarTex = nullptr;
	ID3D11RenderTargetView   *m_planarRtv = nullptr;
	ID3D11ShaderResourceView *m_planarSrv = nullptr;
	ID3D11Texture2D          *m_planarDepthTex = nullptr;
	ID3D11DepthStencilView   *m_planarDsv = nullptr;
	UINT                      m_planarW = 0;
	UINT                      m_planarH = 0;
	std::vector<uint8_t>      m_planarDrawCbStaging;

	// Render-Thread Live 360 Dynamic HDR Cubemap (1 face/frame amortized, 256x256 RGBA16F 9-mip TextureCube)
	static constexpr UINT     kEnvCubeSize = 256u;
	ID3D11VertexShader       *m_envCubeSkyVS = nullptr;
	ID3D11PixelShader        *m_envCubeSkyPS = nullptr;
	ID3D11VertexShader       *m_envCubeWorldVS = nullptr;
	ID3D11PixelShader        *m_envCubeWorldPS = nullptr;
	ID3D11RasterizerState    *m_envCubeRast = nullptr;
	ID3D11Buffer             *m_envCubeFrameCB = nullptr;
	ID3D11Buffer             *m_envCubeDrawCB = nullptr;
	ID3D11Texture2D          *m_envCubeTex = nullptr;
	ID3D11RenderTargetView   *m_envCubeFaceRtv[6] = {};
	ID3D11ShaderResourceView *m_envCubeSrv = nullptr;
	ID3D11Texture2D          *m_envCubeDepthTex = nullptr;
	ID3D11DepthStencilView   *m_envCubeDsv = nullptr;
	UINT                      m_envCubeFace = 0;
	bool                      m_envCubeWarmed = false;
	float                     m_envCubeLastPos[3] = {};
	std::vector<uint8_t>      m_envCubeDrawCbStaging;

	// Render-Thread GPU Auto-Generated Normal + Roughness + Cavity Map Compute Pipeline
	ID3D11ComputeShader      *m_genPbrCS = nullptr;
	ID3D11Buffer             *m_genPbrCB = nullptr;
	ID3D11SamplerState       *m_genPbrSmp = nullptr;
	std::vector<D11Texture9 *> m_pendingNormGen;
};

} // namespace d11
