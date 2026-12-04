// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
#include "hiz_culler.h"
#include "../core/config.h"
#include "../core/log.h"
#include "../core/patch.h"

#include <emmintrin.h>
#include <math.h>
#include <string.h>

namespace d11 {
void SetD11EntityMaterialTag(uint8_t tag);
uint8_t GetD11EntityMaterialTag();
void TagD11TextureByName(void *d3d9Tex, const char *rwName);
void NotifyGtaGunshot(float x, float y, float z, float dx, float dy, float dz);
} // namespace d11

namespace {

static constexpr UINT kMipW[kHiZLevels] = { 128, 64, 32, 16, 8, 4, 2 };
static constexpr UINT kMipH[kHiZLevels] = {  72, 36, 18,  9, 5, 3, 2 };
static constexpr UINT kMipOff[kHiZLevels] = {
	0,
	128 * 72,
	128 * 72 + 64 * 36,
	128 * 72 + 64 * 36 + 32 * 18,
	128 * 72 + 64 * 36 + 32 * 18 + 16 * 9,
	128 * 72 + 64 * 36 + 32 * 18 + 16 * 9 + 8 * 5,
	128 * 72 + 64 * 36 + 32 * 18 + 16 * 9 + 8 * 5 + 4 * 3,
};
static constexpr UINT kTotalTexels = 128 * 72 + 64 * 36 + 32 * 18 + 16 * 9 + 8 * 5 + 4 * 3 + 2 * 2;

struct HiZPyramid {
	HiZFrameMeta meta;
	float        texels[kTotalTexels];
};

// Triple-buffered pyramid transfer (render thread publishes -> main thread snapshots once/frame under SRWLOCK).
SRWLOCK          g_pyrLock = SRWLOCK_INIT;
HiZPyramid       g_pyr[3] = {};
int              g_publishedIdx = -1;
int              g_mainReadIdx = -1;
int              g_renderWriteIdx = 0;

// FLA-safe ms_modelInfoPtrs pointer read directly from CEntity::GetColModel (0x535329) at hook install time.
const BYTE *const *g_modelInfoPtrs = nullptr;
BYTE              *g_trampoline = nullptr;
BYTE              *g_atomicTrampoline = nullptr;
BYTE              *g_vehTrampoline = nullptr;
BYTE              *g_waterTrampoline = nullptr;
BYTE              *g_weaponTrampoline = nullptr;
BYTE              *g_gunshotTrampoline = nullptr;
BYTE              *g_rwTexNameTrampoline = nullptr;
BYTE              *g_rwSetTexTrampoline = nullptr;

// Active main-thread per-frame culling state (touched strictly on the GTA main thread).
const HiZPyramid *g_activePyr       = nullptr;
bool              g_frameActive     = false;
bool              g_paused          = false;
bool              g_zTestEnabled    = true;
bool              g_mainCamActive   = true;
int               g_inRenderOneDepth = 0;
bool              g_canClampLeft    = false;
bool              g_canClampRight   = false;
bool              g_canClampTop     = false;
bool              g_canClampBottom  = false;
float             g_curCamPos[3]    = {};
float             g_frameExtraPad   = 0.0f;
const void       *g_localPed        = nullptr;
const void       *g_localVeh        = nullptr;
const BYTE       *g_localPedRwObj   = nullptr;
const BYTE       *g_localVehRwObj   = nullptr;
bool              g_hookInstalled   = false;
bool              g_atomicHooked    = false;
bool              g_fxHooked        = false;
bool              g_vehHooked       = false;
bool              g_waterHooked     = false;
bool              g_weaponHooked    = false;
bool              g_gunshotHooked   = false;
bool              g_rwTexNameHooked = false;
bool              g_rwSetTexHooked  = false;
bool              g_loggedActive    = false;

// Counters (main thread writes, UI/profiler reads).
uint32_t          g_frameTested     = 0;
uint32_t          g_frameCulled     = 0;
uint32_t          g_lastTested      = 0;
uint32_t          g_lastCulled      = 0;
uint64_t          g_totalTested     = 0;
uint64_t          g_totalCulled     = 0;
uint64_t          g_testedByType[5] = {};
uint64_t          g_culledByType[5] = {};
uint64_t          g_testedAtomic    = 0;
uint64_t          g_culledAtomic    = 0;
uint64_t          g_testedFx        = 0;
uint64_t          g_culledFx        = 0;
uint64_t          g_skipMinDist     = 0;
uint64_t          g_skipUninst      = 0;
uint64_t          g_skipNearPlane   = 0;
uint64_t          g_skipNearEdge    = 0;
uint32_t          g_activeFrames    = 0;
uint32_t          g_skipMotion      = 0;

struct FxSphere {
	float    x, y, z;
	float    radius;
	uint32_t planeId;
};

typedef void(__cdecl *RenderOneNonRoad_t)(void *entity);
RenderOneNonRoad_t g_origRenderOneNonRoad = nullptr;

typedef void *(__cdecl *AtomicRender_t)(void *atomic);
AtomicRender_t g_origAtomicRender = nullptr;

typedef int(__thiscall *FxFrustumIsCollision_t)(void *frustumInfo, const FxSphere *sphere);
FxFrustumIsCollision_t g_origFxIsCollision = nullptr;

typedef void(__thiscall *VehicleRender_t)(void *veh);
VehicleRender_t g_origVehicleRender = nullptr;

typedef void(__cdecl *RenderWater_t)();
RenderWater_t g_origRenderWater = nullptr;

typedef void *(__cdecl *RenderWeaponCB_t)(void *atomic);
RenderWeaponCB_t g_origRenderWeaponCB = nullptr;

typedef void(__thiscall *TriggerGunshot_t)(void *fx, void *entity, const float *pos, const float *dir, bool doFlash);
TriggerGunshot_t g_origTriggerGunshot = nullptr;

typedef void *(__cdecl *RwTextureSetName_t)(void *rwTex, const char *name);
RwTextureSetName_t g_origRwTextureSetName = nullptr;

typedef int(__cdecl *RwD3D9SetTexture_t)(void *rwTex, uint32_t stage);
RwD3D9SetTexture_t g_origRwD3D9SetTexture = nullptr;

static bool IsGtaSaUs10()
{
	static int s_ok = -1;
	if (s_ok >= 0) return s_ok != 0;
	bool ok = false;
	__try {
		if (*(const DWORD *)0x0082457C == 0x94BFu || *(const DWORD *)0x008245BC == 0x94BFu)
			ok = true;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		ok = false;
	}
	s_ok = ok ? 1 : 0;
	return ok;
}

static inline bool IsFiniteFloat(float v)
{
	uint32_t bits = 0;
	memcpy(&bits, &v, 4);
	return (bits & 0x7F800000u) != 0x7F800000u;
}

// Mirrors RenderWare _D3D9AtomicAllInOneNode (0x00757600) instancing readiness checks.
// Never cull an entity whose RenderWare geometry has not yet been instanced into D3D9 VBs/IBs
// (or was locked/modified since last instance): SA-MP SetObjectMaterial (samp.dll) and game
// pipelines rely on the first render pass to create repEntry with original prelit flags before
// subsequent passes mutate geometry flags (e.g. clearing rpGEOMETRYPRELIT).
static inline bool IsAtomicInstanced(const BYTE *atomic, bool &hasRenderableMesh)
{
	if (!atomic || atomic[0] != 1u /* rpATOMIC */) return false;
	const BYTE *geom = *reinterpret_cast<const BYTE *const *>(atomic + 0x18);
	if (!geom) return true;
	const int32_t numVerts = *reinterpret_cast<const int32_t *>(geom + 0x14);
	if (numVerts <= 0) return true;
	const BYTE *mesh = *reinterpret_cast<const BYTE *const *>(geom + 0x54);
	if (!mesh) return true;
	const uint16_t numMeshes = *reinterpret_cast<const uint16_t *>(mesh + 4);
	if (numMeshes == 0u) return true;

	hasRenderableMesh = true;
	const uint32_t geomFlags = *reinterpret_cast<const uint32_t *>(geom + 8);
	const int32_t  numMorphs = *reinterpret_cast<const int32_t *>(geom + 0x18);
	const BYTE *rep = ((geomFlags & 0x01000000u /* rpGEOMETRYNATIVE */) || numMorphs == 1)
	    ? *reinterpret_cast<const BYTE *const *>(geom + 0x58)
	    : *reinterpret_cast<const BYTE *const *>(atomic + 0x14);
	if (!rep) return false;

	if ((geomFlags & 0x01000000u) == 0u) {
		const uint16_t meshSerial = *reinterpret_cast<const uint16_t *>(mesh + 6);
		const uint32_t repSerial  = *reinterpret_cast<const uint32_t *>(rep + 0x18);
		if (repSerial != (uint32_t)meshSerial) return false;
		const uint16_t lockedSince = *reinterpret_cast<const uint16_t *>(geom + 0x0C);
		if (lockedSince != 0u) return false;
	}
	return true;
}

static inline bool IsRwObjectInstanced(const BYTE *rwObj, uint8_t entityType)
{
	if (!rwObj) return false;
	if (rwObj[0] == 1u /* rpATOMIC */) {
		bool hasMesh = false;
		return IsAtomicInstanced(rwObj, hasMesh);
	}
	if (rwObj[0] == 2u /* rpCLUMP */) {
		const BYTE *head = rwObj + 0x08;
		int visited = 0;
		int instancedCount = 0;
		int renderableCount = 0;
		for (const BYTE *link = *reinterpret_cast<const BYTE *const *>(head);
		     link && link != head && visited < 128;
		     link = *reinterpret_cast<const BYTE *const *>(link), ++visited) {
			const BYTE *atomic = link - 0x40;
			if ((atomic[2] & 0x04u /* rpATOMICRENDER */) == 0u)
				continue;
			bool hasMesh = false;
			const bool ok = IsAtomicInstanced(atomic, hasMesh);
			if (!hasMesh) continue;
			++renderableCount;
			if (ok) {
				++instancedCount;
			} else if (entityType != 2u) {
				// Buildings, peds, and objects (incl. SA-MP SetObjectMaterial): every renderable atomic must be instanced
				return false;
			} else {
				// Vehicles keep unused _vlo / hi-LOD atomics un-instanced depending on distance,
				// but never cull a vehicle with a freshly locked/deformed geometry.
				const BYTE *geom = *reinterpret_cast<const BYTE *const *>(atomic + 0x18);
				if (geom && *reinterpret_cast<const uint16_t *>(geom + 0x0C) != 0u)
					return false;
			}
		}
		if (renderableCount == 0) return true;
		return (entityType == 2u) ? (instancedCount > 0) : (instancedCount == renderableCount);
	}
	return false;
}

static inline void BuildCpuMips(float *texels)
{
	for (int lvl = 1; lvl < kHiZLevels; ++lvl) {
		const UINT sw = kMipW[lvl - 1];
		const UINT sh = kMipH[lvl - 1];
		const UINT dw = kMipW[lvl];
		const UINT dh = kMipH[lvl];
		const float *src = texels + kMipOff[lvl - 1];
		float       *dst = texels + kMipOff[lvl];
		const bool oddX = (sw & 1u) != 0;
		const bool oddY = (sh & 1u) != 0;

		for (UINT y = 0; y < dh; ++y) {
			const UINT sy0 = y * 2u;
			const UINT sy1 = (sy0 + 1u < sh) ? (sy0 + 1u) : (sh - 1u);
			const bool extraY = oddY && (y + 1u == dh) && (sy1 + 1u < sh);
			const float *r0 = src + sy0 * sw;
			const float *r1 = src + sy1 * sw;
			const float *r2 = extraY ? (src + (sy1 + 1u) * sw) : nullptr;
			float *outRow = dst + y * dw;

			for (UINT x = 0; x < dw; ++x) {
				const UINT sx0 = x * 2u;
				const UINT sx1 = (sx0 + 1u < sw) ? (sx0 + 1u) : (sw - 1u);
				float m = r0[sx0];
				if (r0[sx1] > m) m = r0[sx1];
				if (r1[sx0] > m) m = r1[sx0];
				if (r1[sx1] > m) m = r1[sx1];
				const bool extraX = oddX && (x + 1u == dw) && (sx1 + 1u < sw);
				if (extraX) {
					if (r0[sx1 + 1u] > m) m = r0[sx1 + 1u];
					if (r1[sx1 + 1u] > m) m = r1[sx1 + 1u];
				}
				if (r2) {
					if (r2[sx0] > m) m = r2[sx0];
					if (r2[sx1] > m) m = r2[sx1];
					if (extraX && r2[sx1 + 1u] > m) m = r2[sx1 + 1u];
				}
				outRow[x] = m;
			}
		}
	}
}

static void Mul4x4(const float a[16], const float b[16], float out[16])
{
	for (int r = 0; r < 4; ++r) {
		for (int c = 0; c < 4; ++c) {
			out[r * 4 + c] = a[r * 4 + 0] * b[0 * 4 + c] +
			                 a[r * 4 + 1] * b[1 * 4 + c] +
			                 a[r * 4 + 2] * b[2 * 4 + c] +
			                 a[r * 4 + 3] * b[3 * 4 + c];
		}
	}
}

static bool Invert4x4(const float m[16], float inv[16])
{
	float a[16];
	a[0]  =  m[5]*m[10]*m[15] - m[5]*m[11]*m[14] - m[9]*m[6]*m[15] + m[9]*m[7]*m[14] + m[13]*m[6]*m[11] - m[13]*m[7]*m[10];
	a[4]  = -m[4]*m[10]*m[15] + m[4]*m[11]*m[14] + m[8]*m[6]*m[15] - m[8]*m[7]*m[14] - m[12]*m[6]*m[11] + m[12]*m[7]*m[10];
	a[8]  =  m[4]*m[9]*m[15]  - m[4]*m[11]*m[13] - m[8]*m[5]*m[15] + m[8]*m[7]*m[13] + m[12]*m[5]*m[11] - m[12]*m[7]*m[9];
	a[12] = -m[4]*m[9]*m[14]  + m[4]*m[10]*m[13] + m[8]*m[5]*m[14] - m[8]*m[6]*m[13] - m[12]*m[5]*m[10] + m[12]*m[6]*m[9];

	a[1]  = -m[1]*m[10]*m[15] + m[1]*m[11]*m[14] + m[9]*m[2]*m[15] - m[9]*m[3]*m[14] - m[13]*m[2]*m[11] + m[13]*m[3]*m[10];
	a[5]  =  m[0]*m[10]*m[15] - m[0]*m[11]*m[14] - m[8]*m[2]*m[15] + m[8]*m[3]*m[14] + m[12]*m[2]*m[11] - m[12]*m[3]*m[10];
	a[9]  = -m[0]*m[9]*m[15]  + m[0]*m[11]*m[13] + m[8]*m[1]*m[15] - m[8]*m[3]*m[13] - m[12]*m[1]*m[11] + m[12]*m[3]*m[9];
	a[13] =  m[0]*m[9]*m[14]  - m[0]*m[10]*m[13] - m[8]*m[1]*m[14] + m[8]*m[2]*m[13] + m[12]*m[1]*m[10] - m[12]*m[2]*m[9];

	a[2]  =  m[1]*m[6]*m[15] - m[1]*m[7]*m[14] - m[5]*m[2]*m[15] + m[5]*m[3]*m[14] + m[13]*m[2]*m[7] - m[13]*m[3]*m[6];
	a[6]  = -m[0]*m[6]*m[15] + m[0]*m[7]*m[14] + m[4]*m[2]*m[15] - m[4]*m[3]*m[14] - m[12]*m[2]*m[7] + m[12]*m[3]*m[6];
	a[10] =  m[0]*m[5]*m[15] - m[0]*m[7]*m[13] - m[4]*m[1]*m[15] + m[4]*m[3]*m[13] + m[12]*m[1]*m[7] - m[12]*m[3]*m[5];
	a[14] = -m[0]*m[5]*m[14] + m[0]*m[6]*m[13] + m[4]*m[1]*m[14] - m[4]*m[2]*m[13] - m[12]*m[1]*m[6] + m[12]*m[2]*m[5];

	a[3]  = -m[1]*m[6]*m[11] + m[1]*m[7]*m[10] + m[5]*m[2]*m[11] - m[5]*m[3]*m[10] - m[9]*m[2]*m[7] + m[9]*m[3]*m[6];
	a[7]  =  m[0]*m[6]*m[11] - m[0]*m[7]*m[10] - m[4]*m[2]*m[11] + m[4]*m[3]*m[10] + m[8]*m[2]*m[7] - m[8]*m[3]*m[6];
	a[11] = -m[0]*m[5]*m[11] + m[0]*m[7]*m[9]  + m[4]*m[1]*m[11] - m[4]*m[3]*m[9]  - m[8]*m[1]*m[7] + m[8]*m[3]*m[5];
	a[15] =  m[0]*m[5]*m[10] - m[0]*m[6]*m[9]  - m[4]*m[1]*m[10] + m[4]*m[2]*m[9]  + m[8]*m[1]*m[6] - m[8]*m[2]*m[5];

	const float det = m[0] * a[0] + m[1] * a[4] + m[2] * a[8] + m[3] * a[12];
	if (fabsf(det) < 1e-10f || !IsFiniteFloat(det)) return false;
	const float invDet = 1.0f / det;
	for (int i = 0; i < 16; ++i) inv[i] = a[i] * invDet;
	return true;
}

// Fast SSE2 minimax sin/cos (~2e-7 max error on [-pi, pi], ~12 cycles vs ~140 cycles for CRT sinf+cosf).
static inline void FastSinCos(float x, float &outSin, float &outCos)
{
	if (x == 0.0f) {
		outSin = 0.0f;
		outCos = 1.0f;
		return;
	}
	if (!(x > -1e6f && x < 1e6f)) {
		outSin = 0.0f;
		outCos = 1.0f;
		return;
	}
	static constexpr float kInvTwoPi = 0.15915494309189533577f;
	static constexpr float kTwoPi    = 6.28318530717958647692f;
	static constexpr float kPi       = 3.14159265358979323846f;
	static constexpr float kHalfPi   = 1.57079632679489661923f;

	const int qi = _mm_cvtss_si32(_mm_set_ss(x * kInvTwoPi));
	float r = x - (float)qi * kTwoPi;
	float cosSign = 1.0f;
	if (r > kHalfPi) {
		r = kPi - r;
		cosSign = -1.0f;
	} else if (r < -kHalfPi) {
		r = -kPi - r;
		cosSign = -1.0f;
	}
	const float r2 = r * r;
	outSin = r * (1.0f + r2 * (-0.1666665668f + r2 * (0.0083330251f + r2 * (-0.0001980741f + r2 * 0.0000026019f))));
	outCos = cosSign * (1.0f + r2 * (-0.4999999963f + r2 * (0.0416666418f + r2 * (-0.0013888397f + r2 * 0.0000247609f))));
}

// Conservative SSE2 test of 8 clip-space box corners against the active Hi-Z pyramid.
// Packs all 8 W lanes into 2 vectors: 1 branchless near-plane test + 2 divps (4x fewer divides than per-corner divps).
// Uses exact per-edge reprojection clamping (g_canClampLeft/Right/Top/Bottom) so boxes extending
// off-screen along non-expanding edges are safely clamped to [0,1] without any pop-in risk.
static inline bool TestClipBoxAgainstHiZPyr(const HiZPyramid *pyr, const __m128 corners[8], bool allowEdgeClamp)
{
	const __m128 t01 = _mm_unpackhi_ps(corners[0], corners[1]); // [z0, z1, w0, w1]
	const __m128 t23 = _mm_unpackhi_ps(corners[2], corners[3]); // [z2, z3, w2, w3]
	const __m128 w0123 = _mm_movehl_ps(t23, t01);               // [w0, w1, w2, w3]

	const __m128 t45 = _mm_unpackhi_ps(corners[4], corners[5]); // [z4, z5, w4, w5]
	const __m128 t67 = _mm_unpackhi_ps(corners[6], corners[7]); // [z6, z7, w6, w7]
	const __m128 w4567 = _mm_movehl_ps(t67, t45);               // [w4, w5, w6, w7]

	const __m128 vMinW = _mm_set1_ps(pyr->meta.nearZ + 2.5f);
	// Reject if any corner has w <= minW or NaN (cmpgt is false for NaN too)
	const __m128 okMask = _mm_and_ps(_mm_cmpgt_ps(w0123, vMinW), _mm_cmpgt_ps(w4567, vMinW));
	if (_mm_movemask_ps(okMask) != 0xF) {
		++g_skipNearPlane;
		return false;
	}

	const __m128 vOne = _mm_set1_ps(1.0f);
	const __m128 inv0123 = _mm_div_ps(vOne, w0123);
	const __m128 inv4567 = _mm_div_ps(vOne, w4567);

	const __m128 n0 = _mm_mul_ps(corners[0], _mm_shuffle_ps(inv0123, inv0123, _MM_SHUFFLE(0, 0, 0, 0)));
	const __m128 n1 = _mm_mul_ps(corners[1], _mm_shuffle_ps(inv0123, inv0123, _MM_SHUFFLE(1, 1, 1, 1)));
	const __m128 n2 = _mm_mul_ps(corners[2], _mm_shuffle_ps(inv0123, inv0123, _MM_SHUFFLE(2, 2, 2, 2)));
	const __m128 n3 = _mm_mul_ps(corners[3], _mm_shuffle_ps(inv0123, inv0123, _MM_SHUFFLE(3, 3, 3, 3)));
	__m128 ndcMin = _mm_min_ps(_mm_min_ps(n0, n1), _mm_min_ps(n2, n3));
	__m128 ndcMax = _mm_max_ps(_mm_max_ps(n0, n1), _mm_max_ps(n2, n3));

	const __m128 n4 = _mm_mul_ps(corners[4], _mm_shuffle_ps(inv4567, inv4567, _MM_SHUFFLE(0, 0, 0, 0)));
	const __m128 n5 = _mm_mul_ps(corners[5], _mm_shuffle_ps(inv4567, inv4567, _MM_SHUFFLE(1, 1, 1, 1)));
	const __m128 n6 = _mm_mul_ps(corners[6], _mm_shuffle_ps(inv4567, inv4567, _MM_SHUFFLE(2, 2, 2, 2)));
	const __m128 n7 = _mm_mul_ps(corners[7], _mm_shuffle_ps(inv4567, inv4567, _MM_SHUFFLE(3, 3, 3, 3)));
	ndcMin = _mm_min_ps(ndcMin, _mm_min_ps(_mm_min_ps(n4, n5), _mm_min_ps(n6, n7)));
	ndcMax = _mm_max_ps(ndcMax, _mm_max_ps(_mm_max_ps(n4, n5), _mm_max_ps(n6, n7)));

	alignas(16) float mn[4], mx[4];
	_mm_store_ps(mn, ndcMin);
	_mm_store_ps(mx, ndcMax);

	// Convert NDC [-1,1] -> D3D11 UV [0,1] (top-left origin: u = 0.5 + 0.5*x, v = 0.5 - 0.5*y)
	float u0 = mn[0] * 0.5f + 0.5f;
	float u1 = mx[0] * 0.5f + 0.5f;
	float v0 = 0.5f - mx[1] * 0.5f;
	float v1 = 0.5f - mn[1] * 0.5f;

	// Box completely outside the Hi-Z viewport: no depth coverage available — stay visible.
	if (u1 <= 0.005f || u0 >= 0.995f || v1 <= 0.005f || v0 >= 0.995f) {
		++g_skipNearEdge;
		return false;
	}
	// Clamp any overhanging edge ONLY if the current frustum did not expand past that Hi-Z edge.
	if (u0 < 0.01f) { if (allowEdgeClamp && g_canClampLeft)   u0 = 0.0f; else { ++g_skipNearEdge; return false; } }
	if (u1 > 0.99f) { if (allowEdgeClamp && g_canClampRight)  u1 = 1.0f; else { ++g_skipNearEdge; return false; } }
	if (v0 < 0.01f) { if (allowEdgeClamp && g_canClampTop)    v0 = 0.0f; else { ++g_skipNearEdge; return false; } }
	if (v1 > 0.99f) { if (allowEdgeClamp && g_canClampBottom) v1 = 1.0f; else { ++g_skipNearEdge; return false; } }

	const float testZ = mn[2] - 0.0020f;
	if (testZ <= 0.0f) return false;

	// Map UV footprint to base 128x72 grid and select coarsest mip covering <= 2x2 texels
	int px0 = (int)(u0 * (float)kHiZBaseW);
	int px1 = (int)(u1 * (float)kHiZBaseW);
	int py0 = (int)(v0 * (float)kHiZBaseH);
	int py1 = (int)(v1 * (float)kHiZBaseH);
	if (px0 < 0) px0 = 0; else if (px0 >= (int)kHiZBaseW) px0 = (int)kHiZBaseW - 1;
	if (px1 < 0) px1 = 0; else if (px1 >= (int)kHiZBaseW) px1 = (int)kHiZBaseW - 1;
	if (py0 < 0) py0 = 0; else if (py0 >= (int)kHiZBaseH) py0 = (int)kHiZBaseH - 1;
	if (py1 < 0) py1 = 0; else if (py1 >= (int)kHiZBaseH) py1 = (int)kHiZBaseH - 1;

	int lvl = 0;
	while (lvl + 1 < kHiZLevels && (((px1 >> lvl) - (px0 >> lvl) > 1) || ((py1 >> lvl) - (py0 >> lvl) > 1)))
		++lvl;

	const UINT mw = kMipW[lvl];
	const UINT mh = kMipH[lvl];
	UINT tx0 = (UINT)(px0 >> lvl);
	UINT tx1 = (UINT)(px1 >> lvl);
	UINT ty0 = (UINT)(py0 >> lvl);
	UINT ty1 = (UINT)(py1 >> lvl);
	if (tx0 >= mw) tx0 = mw - 1u;
	if (tx1 >= mw) tx1 = mw - 1u;
	if (ty0 >= mh) ty0 = mh - 1u;
	if (ty1 >= mh) ty1 = mh - 1u;

	const float *mip = pyr->texels + kMipOff[lvl];
	float occZ = 0.0f;
	for (UINT y = ty0; y <= ty1; ++y) {
		const float *row = mip + y * mw;
		for (UINT x = tx0; x <= tx1; ++x) {
			if (row[x] > occZ) occZ = row[x];
		}
	}
	// Guard against poisoned near-plane Hi-Z depth (e.g. fullscreen flash / explosion drawn before Snapshot3D)
	if (occZ < 0.01f) return false;
	return testZ > occZ;
}

static inline bool TestClipBoxAgainstHiZ(const __m128 corners[8])
{
	return TestClipBoxAgainstHiZPyr(g_activePyr, corners, true);
}

// Conservative SSE2 test of an entity's world-space oriented bounding box against the Hi-Z pyramid.
static bool ShouldCullEntity(const void *entity)
{
	if (!g_frameActive || !g_activePyr || !entity) return false;

	const BYTE *e = reinterpret_cast<const BYTE *>(entity);
	const uint8_t type = e[0x36] & 7u;
	// 1 = Building, 2 = Vehicle, 3 = Ped, 4 = Object
	if (type < 1u || type > 4u) return false;

	// Never touch local player or player's current vehicle
	if (type == 3u && entity == g_localPed) return false;
	if (type == 2u && entity == g_localVeh) return false;

	// Must have a renderable RwObject (instancing readiness is checked lazily ONLY if occluded)
	const BYTE *rwObj = *reinterpret_cast<const BYTE *const *>(e + 0x18);
	if (!rwObj) return false;

	// Entity position first so close entities exit BEFORE computing FastSinCos / loading rotation basis
	const BYTE *matPtr = *reinterpret_cast<const BYTE *const *>(e + 0x14);
	float px, py, pz;
	if (matPtr) {
		const float *m = reinterpret_cast<const float *>(matPtr);
		px = m[12]; py = m[13]; pz = m[14];
	} else {
		px = *reinterpret_cast<const float *>(e + 0x04);
		py = *reinterpret_cast<const float *>(e + 0x08);
		pz = *reinterpret_cast<const float *>(e + 0x0C);
	}

	// Minimum distance guard (never cull very close entities where parallax/melee is tight;
	// world-space padding + near-plane guard further protect every tested entity).
	const float dcx = px - g_curCamPos[0];
	const float dcy = py - g_curCamPos[1];
	const float dcz = pz - g_curCamPos[2];
	const float distSq = dcx * dcx + dcy * dcy + dcz * dcz;
	const bool isDynamic = (type == 2u || type == 3u);
	const float minDist = isDynamic ? 16.0f : 14.0f;
	if (distSq < minDist * minDist) {
		++g_skipMinDist;
		return false;
	}

	++g_frameTested;
	++g_testedByType[type];

	// Fetch CColModel: direct FLA-safe ms_modelInfoPtrs lookup for buildings/peds/objects (0 call overhead,
	// avoids third-party GetColModel hooks), falling back to CEntity::GetColModel (0x535300) for vehicles.
	const int16_t modelId = *reinterpret_cast<const int16_t *>(e + 0x22);
	if (modelId < 0) return false;
	const BYTE *col = nullptr;
	if (type != 2u && g_modelInfoPtrs) {
		const BYTE *mi = g_modelInfoPtrs[modelId];
		if (mi) col = *reinterpret_cast<const BYTE *const *>(mi + 0x14);
	} else {
		col = ((const BYTE *(__thiscall *)(const void *))0x00535300)(entity);
	}
	if (!col) return false;

	const float *cb = reinterpret_cast<const float *>(col);
	float minX = cb[0], minY = cb[1], minZ = cb[2];
	float maxX = cb[3], maxY = cb[4], maxZ = cb[5];
	if (!(maxX >= minX && maxY >= minY && maxZ >= minZ) ||
	    !IsFiniteFloat(minX) || !IsFiniteFloat(maxX) ||
	    !IsFiniteFloat(minY) || !IsFiniteFloat(maxY) ||
	    !IsFiniteFloat(minZ) || !IsFiniteFloat(maxZ))
		return false;

	// Never cull multi-atomic RpClump objects (e.g. custom SA-MP mapped shells/interiors) whose visual
	// extent may exceed CColModel, and apply CObject::m_fScale (+0x15C) for scaled SA-MP objects.
	if (rwObj[0] != 1u /* rpATOMIC */) return false;
	if (type == 4u /* ENTITY_TYPE_OBJECT */) {
		const float objScale = *reinterpret_cast<const float *>(e + 0x15C);
		if (IsFiniteFloat(objScale) && objScale > 1.001f && objScale < 100.0f) {
			minX *= objScale; minY *= objScale; minZ *= objScale;
			maxX *= objScale; maxY *= objScale; maxZ *= objScale;
		}
	}

	// Union with visual RpAtomic::boundingSphere (+0x1C: center.xyz, +0x28: radius) when valid,
	// so tree crowns, overhanging signs, and meshes extending past their collision box are never clipped.
	// If the visual bounding sphere is marked dirty (bit 1), do not trust CColModel alone — keep visible!
	if ((rwObj[0x4C] & 2u) != 0u) return false;
	{
		const float sx = *reinterpret_cast<const float *>(rwObj + 0x1C);
		const float sy = *reinterpret_cast<const float *>(rwObj + 0x20);
		const float sz = *reinterpret_cast<const float *>(rwObj + 0x24);
		const float sr = *reinterpret_cast<const float *>(rwObj + 0x28);
		if (sr > 0.0f && sr < 220.0f && IsFiniteFloat(sx) && IsFiniteFloat(sy) && IsFiniteFloat(sz)) {
			if (sx - sr < minX) minX = sx - sr;
			if (sy - sr < minY) minY = sy - sr;
			if (sz - sr < minZ) minZ = sz - sr;
			if (sx + sr > maxX) maxX = sx + sr;
			if (sy + sr > maxY) maxY = sy + sr;
			if (sz + sr > maxZ) maxZ = sz + sr;
		}
	}

	// Skip empty/degenerate bounding boxes, thin planar wall decals/graffiti/paintings, and giant landmarks
	const float extX = maxX - minX;
	const float extY = maxY - minY;
	const float extZ = maxZ - minZ;
	const float minExt = (extX < extY) ? ((extX < extZ) ? extX : extZ) : ((extY < extZ) ? extY : extZ);
	if (minExt < 0.08f || extX > 220.0f || extY > 220.0f || extZ > 220.0f)
		return false;

	// Never cull large meshes whose origin is > 14m away while their geometry extends near/under the camera
	// (e.g. Grove Street ground slabs and wide buildings during top-down / overhead cameras).
	const float maxAbsX = (fabsf(minX) > fabsf(maxX)) ? fabsf(minX) : fabsf(maxX);
	const float maxAbsY = (fabsf(minY) > fabsf(maxY)) ? fabsf(minY) : fabsf(maxY);
	const float maxAbsZ = (fabsf(minZ) > fabsf(maxZ)) ? fabsf(minZ) : fabsf(maxZ);
	const float boundR = sqrtf(maxAbsX * maxAbsX + maxAbsY * maxAbsY + maxAbsZ * maxAbsZ);
	const float safeDist = minDist + boundR;
	if (distSq < safeDist * safeDist) {
		++g_skipMinDist;
		return false;
	}

	// Conservative world-space padding (covers SA-MP ped accessories, vehicle motion, and 2-frame latency)
	const float pad = (isDynamic ? 1.10f : 0.35f) + g_frameExtraPad;
	minX -= pad; minY -= pad; minZ -= pad;
	maxX += pad; maxY += pad; maxZ += pad;

	// Compose M = EntityWorld * HiZViewProj (row-vector convention: clip = [lx, ly, lz, 1] * M)
	const float *vp = g_activePyr->meta.viewProj;
	const __m128 vp0 = _mm_loadu_ps(vp + 0);
	const __m128 vp1 = _mm_loadu_ps(vp + 4);
	const __m128 vp2 = _mm_loadu_ps(vp + 8);
	const __m128 vp3 = _mm_loadu_ps(vp + 12);

	__m128 row0, row1, row2;
	if (matPtr) {
		const float *m = reinterpret_cast<const float *>(matPtr);
		row0 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(m[0]), vp0),
		                             _mm_mul_ps(_mm_set1_ps(m[1]), vp1)),
		                  _mm_mul_ps(_mm_set1_ps(m[2]), vp2));
		row1 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(m[4]), vp0),
		                             _mm_mul_ps(_mm_set1_ps(m[5]), vp1)),
		                  _mm_mul_ps(_mm_set1_ps(m[6]), vp2));
		row2 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(m[8]), vp0),
		                             _mm_mul_ps(_mm_set1_ps(m[9]), vp1)),
		                  _mm_mul_ps(_mm_set1_ps(m[10]), vp2));
	} else {
		// CSimpleTransform (most static buildings): Z-axis rotation only -> zero-skip row2 & rz/uz, FastSinCos
		const float h = *reinterpret_cast<const float *>(e + 0x10);
		if (h == 0.0f) {
			row0 = vp0;
			row1 = vp1;
		} else {
			float s, c;
			FastSinCos(h, s, c);
			const __m128 vc = _mm_set1_ps(c);
			const __m128 vs = _mm_set1_ps(s);
			row0 = _mm_add_ps(_mm_mul_ps(vc, vp0), _mm_mul_ps(vs, vp1));
			row1 = _mm_sub_ps(_mm_mul_ps(vc, vp1), _mm_mul_ps(vs, vp0));
		}
		row2 = vp2;
	}
	const __m128 row3 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(px), vp0),
	                                          _mm_mul_ps(_mm_set1_ps(py), vp1)),
	                               _mm_add_ps(_mm_mul_ps(_mm_set1_ps(pz), vp2), vp3));

	// Base corner c0 = [minX, minY, minZ, 1] * M; 3 edge deltas dx, dy, dz
	const __m128 c000 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(minX), row0),
	                                          _mm_mul_ps(_mm_set1_ps(minY), row1)),
	                               _mm_add_ps(_mm_mul_ps(_mm_set1_ps(minZ), row2), row3));
	const __m128 dx = _mm_mul_ps(_mm_set1_ps(maxX - minX), row0);
	const __m128 dy = _mm_mul_ps(_mm_set1_ps(maxY - minY), row1);
	const __m128 dz = _mm_mul_ps(_mm_set1_ps(maxZ - minZ), row2);

	const __m128 c100 = _mm_add_ps(c000, dx);
	const __m128 c010 = _mm_add_ps(c000, dy);
	const __m128 c110 = _mm_add_ps(c100, dy);
	const __m128 c001 = _mm_add_ps(c000, dz);
	const __m128 c101 = _mm_add_ps(c100, dz);
	const __m128 c011 = _mm_add_ps(c010, dz);
	const __m128 c111 = _mm_add_ps(c110, dz);

	const __m128 corners[8] = { c000, c100, c010, c110, c001, c101, c011, c111 };
	if (TestClipBoxAgainstHiZ(corners)) {
		// Verify RenderWare GPU buffers are cleanly instanced right before culling (skips pointer chase on all visible entities).
		if (!IsRwObjectInstanced(rwObj, type)) {
			++g_skipUninst;
			return false;
		}
		++g_frameCulled;
		++g_culledByType[type];
		return true;
	}
	return false;
}

// Conservative SSE2 occlusion test for direct RpAtomic draws outside CRenderer::RenderOneNonRoad
// (catches SA-MP SetObjectMaterial / SetObjectMaterialText CObjectPool::Draw + DrawLast objects,
// alpha/fading objects, and custom props while protecting skinned/local/un-instanced/UI atomics).
static bool ShouldCullAtomic(const void *atomicPtr)
{
	if (!g_frameActive || g_paused || !g_zTestEnabled || !g_mainCamActive ||
	    g_inRenderOneDepth > 0 || !g_activePyr || !atomicPtr)
		return false;

	const BYTE *atomic = reinterpret_cast<const BYTE *>(atomicPtr);
	if (atomic[0] != 1u /* rpATOMIC */) return false;

	// Never cull local player or local vehicle sub-atomics
	const BYTE *clump = *reinterpret_cast<const BYTE *const *>(atomic + 0x3C);
	if (clump && (clump == g_localPedRwObj || clump == g_localVehRwObj)) return false;

	// Require valid up-to-date local bounding sphere (+0x1C..+0x28)
	if ((atomic[0x4C] & 2u) != 0u) return false;
	const float sx = *reinterpret_cast<const float *>(atomic + 0x1C);
	const float sy = *reinterpret_cast<const float *>(atomic + 0x20);
	const float sz = *reinterpret_cast<const float *>(atomic + 0x24);
	const float sr = *reinterpret_cast<const float *>(atomic + 0x28);
	if (!(sr > 0.05f && sr < 120.0f) || !IsFiniteFloat(sx) || !IsFiniteFloat(sy) || !IsFiniteFloat(sz))
		return false;

	// Resolve world-space LTM from RwFrame (+0x04 -> root at +0xA0, LTM matrix at +0x50)
	const BYTE *frame = *reinterpret_cast<const BYTE *const *>(atomic + 0x04);
	if (!frame) return false;
	const BYTE *root = *reinterpret_cast<const BYTE *const *>(frame + 0xA0);
	if (!root) return false;
	const float *ltm = nullptr;
	if ((root[3] & 1u) != 0u) {
		ltm = reinterpret_cast<const float *>(((const BYTE *(__cdecl *)(const void *))0x007F0990)(frame));
	} else {
		ltm = reinterpret_cast<const float *>(frame + 0x50);
	}
	if (!ltm) return false;

	const float wx = sx * ltm[0] + sy * ltm[4] + sz * ltm[8]  + ltm[12];
	const float wy = sx * ltm[1] + sy * ltm[5] + sz * ltm[9]  + ltm[13];
	const float wz = sx * ltm[2] + sy * ltm[6] + sz * ltm[10] + ltm[14];
	const uint32_t ltmFlags = *reinterpret_cast<const uint32_t *>(reinterpret_cast<const BYTE *>(ltm) + 0x0C);
	float wr = sr;
	if ((ltmFlags & 3u) != 3u) {
		const float s0 = ltm[0] * ltm[0] + ltm[1] * ltm[1] + ltm[2] * ltm[2];
		const float s1 = ltm[4] * ltm[4] + ltm[5] * ltm[5] + ltm[6] * ltm[6];
		const float s2 = ltm[8] * ltm[8] + ltm[9] * ltm[9] + ltm[10] * ltm[10];
		const float maxS = (s0 > s1) ? ((s0 > s2) ? s0 : s2) : ((s1 > s2) ? s1 : s2);
		if (!(maxS > 0.0f) || !IsFiniteFloat(maxS) || maxS > 10000.0f) return false;
		wr = sr * sqrtf(maxS);
	}
	if (!IsFiniteFloat(wx) || !IsFiniteFloat(wy) || !IsFiniteFloat(wz) || !(wr > 0.05f && wr < 140.0f))
		return false;

	// Closest surface point must be >= 14.0m from camera (protects local weapons, accessories, close props)
	const float dcx = wx - g_curCamPos[0];
	const float dcy = wy - g_curCamPos[1];
	const float dcz = wz - g_curCamPos[2];
	const float distSq = dcx * dcx + dcy * dcy + dcz * dcz;
	const float guardR = wr + 14.0f;
	if (distSq < guardR * guardR) {
		++g_skipMinDist;
		return false;
	}

	++g_testedAtomic;

	// Conservative world-space AABB enclosing the padded bounding sphere (fast axis-aligned projection)
	const float r = wr + 0.35f + g_frameExtraPad;
	const float x0 = wx - r, y0 = wy - r, z0 = wz - r;
	const float ext = 2.0f * r;

	const float *vp = g_activePyr->meta.viewProj;
	const __m128 vp0 = _mm_loadu_ps(vp + 0);
	const __m128 vp1 = _mm_loadu_ps(vp + 4);
	const __m128 vp2 = _mm_loadu_ps(vp + 8);
	const __m128 vp3 = _mm_loadu_ps(vp + 12);

	const __m128 c000 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(x0), vp0),
	                                          _mm_mul_ps(_mm_set1_ps(y0), vp1)),
	                               _mm_add_ps(_mm_mul_ps(_mm_set1_ps(z0), vp2), vp3));
	const __m128 vExt = _mm_set1_ps(ext);
	const __m128 dx = _mm_mul_ps(vExt, vp0);
	const __m128 dy = _mm_mul_ps(vExt, vp1);
	const __m128 dz = _mm_mul_ps(vExt, vp2);

	const __m128 c100 = _mm_add_ps(c000, dx);
	const __m128 c010 = _mm_add_ps(c000, dy);
	const __m128 c110 = _mm_add_ps(c100, dy);
	const __m128 c001 = _mm_add_ps(c000, dz);
	const __m128 c101 = _mm_add_ps(c100, dz);
	const __m128 c011 = _mm_add_ps(c010, dz);
	const __m128 c111 = _mm_add_ps(c110, dz);

	const __m128 corners[8] = { c000, c100, c010, c110, c001, c101, c011, c111 };
	if (TestClipBoxAgainstHiZ(corners)) {
		// Never cull skinned or un-instanced/dirty atomics (checked lazily ONLY when occluded!)
		const BYTE *geom = *reinterpret_cast<const BYTE *const *>(atomic + 0x18);
		if (!geom) return false;
		const int32_t skinOff = *reinterpret_cast<const int32_t *>(0x00C978A8);
		if (skinOff > 0 && skinOff < 0x1000 && *reinterpret_cast<const void *const *>(geom + skinOff) != nullptr)
			return false;
		bool hasMesh = false;
		if (!IsAtomicInstanced(atomic, hasMesh) || !hasMesh) {
			++g_skipUninst;
			return false;
		}
		++g_culledAtomic;
		return true;
	}
	return false;
}

static bool ShouldCullEntitySafe(const void *entity)
{
	__try {
		return ShouldCullEntity(entity);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
}

static bool ShouldCullAtomicSafe(const void *atomic)
{
	__try {
		return ShouldCullAtomic(atomic);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
}

static bool ShouldCullFxSphere(const FxSphere *s)
{
	if (!s || !g_cfg.hizCull || g_paused) return false;
	if (*reinterpret_cast<const int *>(0x00B72914) != 0) return false; // interior

	const float cx = s->x, cy = s->y, cz = s->z, r = s->radius;
	if (!IsFiniteFloat(cx) || !IsFiniteFloat(cy) || !IsFiniteFloat(cz) || !IsFiniteFloat(r)) return false;
	if (r <= 0.05f || r > 22.0f) return false; // never cull giant weather/smoke or zero-radius emitters

	// Read live RenderWare camera LTM for accurate motion guard during CGame::Process -> FxManager_c::Update
	const BYTE *rwCam = *reinterpret_cast<const BYTE *const *>(0x00C1703C);
	if (!rwCam) return false;
	const BYTE *frame = *reinterpret_cast<const BYTE *const *>(rwCam + 0x04);
	if (!frame) return false;
	const float *ltm = reinterpret_cast<const float *>(frame + 0x50);
	const float camRightX = ltm[0], camRightY = ltm[1], camRightZ = ltm[2];
	const float camFwdX = ltm[8],  camFwdY = ltm[9],  camFwdZ = ltm[10];
	const float camPosX = ltm[12], camPosY = ltm[13], camPosZ = ltm[14];
	if (!IsFiniteFloat(camPosX) || !IsFiniteFloat(camPosY) || !IsFiniteFloat(camPosZ)) return false;
	if (fabsf(camFwdZ) > 0.85f) return false;

	const float dcx = cx - camPosX, dcy = cy - camPosY, dcz = cz - camPosZ;
	const float minDist = r + 9.0f;
	if (dcx * dcx + dcy * dcy + dcz * dcz < minDist * minDist)
		return false;

	AcquireSRWLockShared(&g_pyrLock);
	const int idx = g_publishedIdx;
	bool culled = false;
	if (idx >= 0 && idx < 3) {
		const HiZPyramid &pyr = g_pyr[idx];
		if (pyr.meta.valid && !pyr.meta.inInterior) {
			const float dmx = camPosX - pyr.meta.camPos[0];
			const float dmy = camPosY - pyr.meta.camPos[1];
			const float dmz = camPosZ - pyr.meta.camPos[2];
			const float moveDistSq = dmx * dmx + dmy * dmy + dmz * dmz;
			const float cosAng = camFwdX * pyr.meta.camFwd[0] + camFwdY * pyr.meta.camFwd[1] + camFwdZ * pyr.meta.camFwd[2];
			const float cosRight = fabsf(camRightX * pyr.meta.camRight[0] + camRightY * pyr.meta.camRight[1] + camRightZ * pyr.meta.camRight[2]);
			if (moveDistSq <= 4.0f && cosAng >= 0.985f && cosRight >= 0.985f) {
				++g_testedFx;
				const float padR = r + 2.5f + sqrtf(moveDistSq) * 0.75f;
				const float x0 = cx - padR, y0 = cy - padR, z0 = cz - padR;
				const float ext = padR * 2.0f;

				const float *vp = pyr.meta.viewProj;
				const __m128 vp0 = _mm_loadu_ps(vp + 0);
				const __m128 vp1 = _mm_loadu_ps(vp + 4);
				const __m128 vp2 = _mm_loadu_ps(vp + 8);
				const __m128 vp3 = _mm_loadu_ps(vp + 12);

				const __m128 c000 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(x0), vp0),
				                                          _mm_mul_ps(_mm_set1_ps(y0), vp1)),
				                               _mm_add_ps(_mm_mul_ps(_mm_set1_ps(z0), vp2), vp3));
				const __m128 vExt = _mm_set1_ps(ext);
				const __m128 dx = _mm_mul_ps(vExt, vp0);
				const __m128 dy = _mm_mul_ps(vExt, vp1);
				const __m128 dz = _mm_mul_ps(vExt, vp2);

				const __m128 c100 = _mm_add_ps(c000, dx);
				const __m128 c010 = _mm_add_ps(c000, dy);
				const __m128 c110 = _mm_add_ps(c100, dy);
				const __m128 c001 = _mm_add_ps(c000, dz);
				const __m128 c101 = _mm_add_ps(c100, dz);
				const __m128 c011 = _mm_add_ps(c010, dz);
				const __m128 c111 = _mm_add_ps(c110, dz);

				const __m128 corners[8] = { c000, c100, c010, c110, c001, c101, c011, c111 };
				if (TestClipBoxAgainstHiZPyr(&pyr, corners, false)) {
					++g_culledFx;
					culled = true;
				}
			}
		}
	}
	ReleaseSRWLockShared(&g_pyrLock);
	return culled;
}

static bool ShouldCullFxSphereSafe(const FxSphere *s)
{
	__try {
		return ShouldCullFxSphere(s);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
}

static int __fastcall hkFxFrustumIsCollision(void *frustumInfo, void * /*edx*/, const FxSphere *sphere)
{
	const int vis = g_origFxIsCollision ? g_origFxIsCollision(frustumInfo, sphere) : 1;
	if (!vis) return 0;
	if (ShouldCullFxSphereSafe(sphere))
		return 0;
	return vis;
}

static void __fastcall hkVehicleRender(void *veh, void * /*edx*/)
{
	const uint8_t prevTag = d11::GetD11EntityMaterialTag();
	d11::SetD11EntityMaterialTag(1u);
	if (g_origVehicleRender) g_origVehicleRender(veh);
	d11::SetD11EntityMaterialTag(prevTag);
}

static void __cdecl hkRenderWater()
{
	const uint8_t prevTag = d11::GetD11EntityMaterialTag();
	d11::SetD11EntityMaterialTag(3u);
	if (g_origRenderWater) g_origRenderWater();
	d11::SetD11EntityMaterialTag(prevTag);
}

static inline bool IsMetallicWeaponModel(int16_t id)
{
	// Authentic metallic firearms & blades in GTA:SA (excludes parachute 371, flowers 325,
	// dildos/vibes 321-324, cane 326, wooden bat 336, poolcue 338, camera/goggles 367-369,
	// and SA-MP custom non-weapon attachments/backpacks).
	return id == 331 || id == 333 || id == 335 || id == 337 || id == 339 || id == 341 ||
	       (id >= 346 && id <= 362) || id == 372;
}

static void *__cdecl hkRenderWeaponCB(void *atomic)
{
	const uint8_t prevTag = d11::GetD11EntityMaterialTag();
	bool isMetalWeapon = false;
	if (atomic) {
		__try {
			const int32_t plugOff = *reinterpret_cast<const int32_t *>(0x008D608C); // CVisibilityPlugins::ms_atomicPluginOffset
			if (plugOff > 0 && plugOff < 0x400) {
				const int16_t modelId = *reinterpret_cast<const int16_t *>(reinterpret_cast<const BYTE *>(atomic) + plugOff);
				isMetalWeapon = IsMetallicWeaponModel(modelId);
			}
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			isMetalWeapon = false;
		}
	}
	d11::SetD11EntityMaterialTag(isMetalWeapon ? 0x10u : 2u); // bit 4: metallic firearms/blades; non-metal (parachute/bat/flowers) -> matte ped/cloth
	void *res = g_origRenderWeaponCB ? g_origRenderWeaponCB(atomic) : atomic;
	d11::SetD11EntityMaterialTag(prevTag);
	return res;
}

static void __fastcall hkTriggerGunshot(void *fx, void * /*edx*/, void *entity, const float *pos, const float *dir, bool doFlash)
{
	if (pos && g_cfg.trilogyEnabled && g_cfg.vehicleLights) {
		__try {
			const float px = pos[0], py = pos[1], pz = pos[2];
			const float dx = dir ? dir[0] : 0.0f;
			const float dy = dir ? dir[1] : 0.0f;
			const float dz = dir ? dir[2] : 0.0f;
			if (IsFiniteFloat(px) && IsFiniteFloat(py) && IsFiniteFloat(pz))
				d11::NotifyGtaGunshot(px, py, pz, dx, dy, dz);
		} __except (EXCEPTION_EXECUTE_HANDLER) {
		}
	}
	if (g_origTriggerGunshot) g_origTriggerGunshot(fx, entity, pos, dir, doFlash);
}

static inline void TagRwTextureSafe(void *rwTex, const char *nameOverride)
{
	if (!rwTex) return;
	__try {
		const BYTE *t = reinterpret_cast<const BYTE *>(rwTex);
		const BYTE *raster = *reinterpret_cast<const BYTE *const *>(t + 0x00);
		if (!raster) return;
		const int32_t extOff = *reinterpret_cast<const int32_t *>(0x00B4E9E0);
		if (extOff < 0x20 || extOff > 0x200) return;
		void *d3dTex = *reinterpret_cast<void *const *>(raster + extOff);
		if (!d3dTex) return;
		const char *nm = nameOverride ? nameOverride : reinterpret_cast<const char *>(t + 0x10);
		if (nm && nm[0]) d11::TagD11TextureByName(d3dTex, nm);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
	}
}

static void *__cdecl hkRwTextureSetName(void *rwTex, const char *name)
{
	void *res = g_origRwTextureSetName ? g_origRwTextureSetName(rwTex, name) : rwTex;
	if (rwTex && name && name[0]) TagRwTextureSafe(rwTex, name);
	return res;
}

static int __cdecl hkRwD3D9SetTexture(void *rwTex, uint32_t stage)
{
	if (g_cfg.trilogyEnabled && rwTex && stage == 0u) TagRwTextureSafe(rwTex, nullptr);
	return g_origRwD3D9SetTexture ? g_origRwD3D9SetTexture(rwTex, stage) : 1;
}

// Suppress vanilla GTA:SA dynamic/RT/stencil shadows outdoors while Trilogy CSM is active
// (eliminates double shadows under Hydra/vehicles/peds and lying-ped shadow quad artifacts,
// while preserving CShadows::RenderStaticShadows for headlights and ground light pools!).
using VoidCdecl_t     = void(__cdecl *)();
using RtShadowUpd_t   = void(__thiscall *)(void *);
static VoidCdecl_t   g_origRenderStoredShadows = nullptr;
static BYTE         *g_storedShTrampoline      = nullptr;
static bool          g_storedShHooked          = false;
static RtShadowUpd_t g_origRtShadowUpdate      = nullptr;
static BYTE         *g_rtShTrampoline          = nullptr;
static bool          g_rtShHooked              = false;
static VoidCdecl_t   g_origStencilShadows      = nullptr;
static BYTE         *g_stencilShTrampoline     = nullptr;
static bool          g_stencilShHooked         = false;

static inline bool ShouldSuppressVanillaShadows()
{
	if (!g_cfg.trilogyEnabled || g_cfg.shadowsQuality <= 0) return false;
	__try {
		return (*reinterpret_cast<const int *>(0x00B72914) == 0);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
}

static void __cdecl hkRenderStoredShadows()
{
	if (ShouldSuppressVanillaShadows()) {
		// Suppress ONLY vanilla dark blob shadows (m_nType == 1 SHADOW_DEFAULT, m_nType == 3 SHADOW_INVCOLOUR)
		// while preserving m_nType == 2 (SHADOW_ADDITIVE: car headlights, brake lights, sirens, explosions)
		// and m_nType >= 4 (blood/oil decals) in CShadows::asShadowsStored (0x00C40430, stride 0x34, count at 0x00C403DC).
		uint16_t kept = 0;
		__try {
			uint16_t *pCount = reinterpret_cast<uint16_t *>(0x00C403DC);
			uint16_t count = *pCount;
			if (count > 48u) count = 48u;
			BYTE *arr = reinterpret_cast<BYTE *>(0x00C40430);
			constexpr size_t kStride = 0x34;
			for (uint16_t i = 0; i < count; ++i) {
				const BYTE *src = arr + (size_t)i * kStride;
				const uint8_t shType = src[0x2E];
				if (shType == 1u || shType == 3u) continue;
				if (kept != i) memcpy(arr + (size_t)kept * kStride, src, kStride);
				++kept;
			}
			*pCount = kept;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			kept = 0;
		}
		if (kept == 0u) return;
	}
	if (g_origRenderStoredShadows) g_origRenderStoredShadows();
}

static void __fastcall hkRealTimeShadowUpdate(void *self, void * /*edx*/)
{
	if (ShouldSuppressVanillaShadows()) return;
	if (g_origRtShadowUpdate) g_origRtShadowUpdate(self);
}

static void __cdecl hkStencilShadowsRender()
{
	if (ShouldSuppressVanillaShadows()) return;
	if (g_origStencilShadows) g_origStencilShadows();
}

static uint8_t ReadEntityMatTagSafe(const void *entity)
{
	if (!entity) return 0u;
	__try {
		const BYTE *p = reinterpret_cast<const BYTE *>(entity);
		const uint8_t etype = p[0x36] & 7u;
		if (etype == 2u) return 1u; // CVehicle (glossy paint/chrome/glass filtered by FFP material in executor)
		if (etype == 3u) return 2u; // CPed
		// Exact GTA:SA CBaseModelInfo::m_flags (+0x12) special atomic sub-type bits (11..14):
		//   1 = MI_ATOMIC_TREE, 2 = MI_ATOMIC_PALMTREE -> bit 2 (0x04) live GPU wind sway
		//   4 = MI_ATOMIC_CODEGLASS, 5 = MI_ATOMIC_ARTISTGLASS -> tag 1 + bit 3 (0x08) glossy reflection
		if (g_modelInfoPtrs) {
			const uint16_t modelId = *reinterpret_cast<const uint16_t *>(p + 0x22);
			if (modelId < 20000u) {
				const BYTE *mi = g_modelInfoPtrs[modelId];
				if (mi) {
					const uint16_t miFlags = *reinterpret_cast<const uint16_t *>(mi + 0x12);
					const uint16_t spec = (miFlags & 0x7800u) >> 11u;
					if (spec == 1u || spec == 2u) return 4u;        // World + WindSway
					if (spec == 4u || spec == 5u) return 1u | 8u;   // Building Glass (force glossy PBR/SSR)
				}
			}
		}
		return 0u;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return 0u;
	}
}

static void __cdecl hkRenderOneNonRoad(void *entity)
{
	if (!g_frameActive && !g_cfg.trilogyEnabled) {
		g_origRenderOneNonRoad(entity);
		return;
	}
	if (g_frameActive && !g_paused && ShouldCullEntitySafe(entity))
		return;
	if (!g_cfg.trilogyEnabled) {
		++g_inRenderOneDepth;
		g_origRenderOneNonRoad(entity);
		--g_inRenderOneDepth;
		return;
	}
	const uint8_t newTag = ReadEntityMatTagSafe(entity);
	const uint8_t prevTag = d11::GetD11EntityMaterialTag();
	d11::SetD11EntityMaterialTag(newTag);
	++g_inRenderOneDepth;
	g_origRenderOneNonRoad(entity);
	--g_inRenderOneDepth;
	d11::SetD11EntityMaterialTag(prevTag);
}

static void *__cdecl hkAtomicDefaultRenderCallBack(void *atomic)
{
	if (g_frameActive && !g_paused && g_zTestEnabled && g_mainCamActive &&
	    g_inRenderOneDepth == 0 && ShouldCullAtomicSafe(atomic))
		return atomic;
	return g_origAtomicRender(atomic);
}

static bool InstallHookNBytes(DWORD addr, const BYTE *expect, size_t nBytes, void *detour, void **origOut,
                              BYTE **trampOut, const char *name)
{
	BYTE *fn = reinterpret_cast<BYTE *>(uintptr_t(addr));
	if (fn[0] == 0xE9) {
		int32_t oldRel = 0;
		memcpy(&oldRel, fn + 1, 4);
		void *prevTarget = fn + 5 + oldRel;
		DWORD oldProt = 0;
		if (VirtualProtect(fn, 5, PAGE_EXECUTE_READWRITE, &oldProt)) {
			int32_t newRel = (int32_t)((BYTE *)detour - (fn + 5));
			*origOut = prevTarget;
			memcpy(fn + 1, &newRel, 4);
			VirtualProtect(fn, 5, oldProt, &oldProt);
			FlushInstructionCache(GetCurrentProcess(), fn, 5);
			Log("HiZ: hooked %s at 0x%08lX (chained over %p)", name, addr, prevTarget);
			return true;
		}
		return false;
	}
	if (memcmp(fn, expect, nBytes) != 0) {
		Log("HiZ: %s prologue mismatch (%02X %02X %02X %02X %02X) - skipped",
		    name, fn[0], fn[1], fn[2], fn[3], fn[4]);
		return false;
	}
	BYTE *tramp = reinterpret_cast<BYTE *>(VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
	if (!tramp) return false;
	memcpy(tramp, expect, nBytes);
	tramp[nBytes] = 0xE9;
	int32_t backRel = (int32_t)((fn + nBytes) - (tramp + nBytes + 5));
	memcpy(tramp + nBytes + 1, &backRel, 4);
	FlushInstructionCache(GetCurrentProcess(), tramp, 32);

	BYTE patch[16];
	patch[0] = 0xE9;
	int32_t jmpRel = (int32_t)((BYTE *)detour - (fn + 5));
	memcpy(patch + 1, &jmpRel, 4);
	for (size_t i = 5; i < nBytes; ++i) patch[i] = 0x90;

	if (!PatchBytes(fn, patch, nBytes)) {
		VirtualFree(tramp, 0, MEM_RELEASE);
		return false;
	}
	*trampOut = tramp;
	*origOut = tramp;
	Log("HiZ: hooked %s at 0x%08lX (autonomous)", name, addr);
	return true;
}

static bool InstallHook5Byte(DWORD addr, const BYTE expect[5], void *detour, void **origOut,
                             BYTE **trampOut, const char *name)
{
	return InstallHookNBytes(addr, expect, 5, detour, origOut, trampOut, name);
}

} // namespace

void HiZInstallHook()
{
	if (g_hookInstalled || !IsGtaSaUs10()) return;

	// Read live ms_modelInfoPtrs directly from CEntity::GetColModel (0x535326: mov edx, [ecx*4 + imm32]).
	// FLA and OLA patch 0x535329 in-place when relocating ms_modelInfoPtrs, making this 100% limit-adjuster safe.
	__try {
		const BYTE *getColMov = reinterpret_cast<const BYTE *>(0x00535326);
		if (getColMov[0] == 0x8B && getColMov[1] == 0x14 && getColMov[2] == 0x8D) {
			DWORD ptrVal = 0;
			memcpy(&ptrVal, getColMov + 3, 4);
			if (ptrVal >= 0x10000u)
				g_modelInfoPtrs = reinterpret_cast<const BYTE *const *>(uintptr_t(ptrVal));
		}
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		g_modelInfoPtrs = nullptr;
	}

	// Both CRenderer::RenderOneNonRoad (0x553260) and AtomicDefaultRenderCallBack (0x7491C0)
	// share the exact 5-byte prologue `push esi; mov esi, [esp+8]` (56 8B 74 24 08).
	static const BYTE kExpectPushMovEsi[5] = { 0x56, 0x8B, 0x74, 0x24, 0x08 };
	g_hookInstalled = InstallHook5Byte(0x00553260, kExpectPushMovEsi, (void *)hkRenderOneNonRoad,
	                                   reinterpret_cast<void **>(&g_origRenderOneNonRoad), &g_trampoline,
	                                   "CRenderer::RenderOneNonRoad");
	if (g_hookInstalled) {
		g_atomicHooked = InstallHook5Byte(0x007491C0, kExpectPushMovEsi, (void *)hkAtomicDefaultRenderCallBack,
		                                  reinterpret_cast<void **>(&g_origAtomicRender), &g_atomicTrampoline,
		                                  "AtomicDefaultRenderCallBack");
		// Hook the 5-byte CALL at 0x004AAF5A inside FxSystem_c::IsVisible (0x4AAF30 -> calls FxFrustumInfo_c::IsCollision at 0x4AA030).
		__try {
			BYTE *callSite = reinterpret_cast<BYTE *>(uintptr_t(0x004AAF5A));
			if (callSite[0] == 0xE8) {
				int32_t oldRel = 0;
				memcpy(&oldRel, callSite + 1, 4);
				g_origFxIsCollision = reinterpret_cast<FxFrustumIsCollision_t>(callSite + 5 + oldRel);
				int32_t newRel = (int32_t)((BYTE *)&hkFxFrustumIsCollision - (callSite + 5));
				BYTE patch[5] = { 0xE8 };
				memcpy(patch + 1, &newRel, 4);
				if (PatchBytes(callSite, patch, sizeof(patch))) {
					g_fxHooked = true;
					Log("HiZ: hooked FxSystem_c::IsVisible at 0x004AAF5A (orig=%p)", (void *)g_origFxIsCollision);
				}
			}
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			g_fxHooked = false;
		}
		Log("HiZ: miPtrs=%p, atomicCull=%d, fxCull=%d", (const void *)g_modelInfoPtrs,
		    g_atomicHooked ? 1 : 0, g_fxHooked ? 1 : 0);
	}
	// Install CVehicle::Render & CWaterLevel::RenderWater tagging hooks unconditionally (independent of RenderOneNonRoad)
	static const BYTE kExpectVehRender[9] = { 0x56, 0x8B, 0xF1, 0xD9, 0x86, 0xB0, 0x04, 0x00, 0x00 };
	g_vehHooked = InstallHookNBytes(0x006D0E60, kExpectVehRender, sizeof(kExpectVehRender), (void *)hkVehicleRender,
	                                reinterpret_cast<void **>(&g_origVehicleRender), &g_vehTrampoline,
	                                "CVehicle::Render");
	static const BYTE kExpectWaterRender[5] = { 0x83, 0xEC, 0x5C, 0x53, 0x55 };
	g_waterHooked = InstallHook5Byte(0x006EF650, kExpectWaterRender, (void *)hkRenderWater,
	                                 reinterpret_cast<void **>(&g_origRenderWater), &g_waterTrampoline,
	                                 "CWaterLevel::RenderWater");
	static const BYTE kExpectWeaponCB[6] = { 0x8B, 0x0D, 0x90, 0x60, 0x8D, 0x00 };
	g_weaponHooked = InstallHookNBytes(0x00733670, kExpectWeaponCB, sizeof(kExpectWeaponCB), (void *)hkRenderWeaponCB,
	                                   reinterpret_cast<void **>(&g_origRenderWeaponCB), &g_weaponTrampoline,
	                                   "CVisibilityPlugins::RenderWeaponCB");
	static const BYTE kExpectGunshot[5] = { 0xA1, 0x3C, 0xF0, 0xB6, 0x00 };
	g_gunshotHooked = InstallHook5Byte(0x004A0DE0, kExpectGunshot, (void *)hkTriggerGunshot,
	                                   reinterpret_cast<void **>(&g_origTriggerGunshot), &g_gunshotTrampoline,
	                                   "Fx_c::TriggerGunshot");
	static const BYTE kExpectRwTexName[9] = { 0x83, 0xEC, 0x08, 0x8B, 0x0D, 0x24, 0x7B, 0xC9, 0x00 };
	g_rwTexNameHooked = InstallHookNBytes(0x007F38A0, kExpectRwTexName, sizeof(kExpectRwTexName), (void *)hkRwTextureSetName,
	                                      reinterpret_cast<void **>(&g_origRwTextureSetName), &g_rwTexNameTrampoline,
	                                      "RwTextureSetName");
	static const BYTE kExpectRwSetTex[5] = { 0x53, 0x8B, 0x5C, 0x24, 0x08 };
	g_rwSetTexHooked = InstallHook5Byte(0x007FDE70, kExpectRwSetTex, (void *)hkRwD3D9SetTexture,
	                                    reinterpret_cast<void **>(&g_origRwD3D9SetTexture), &g_rwSetTexTrampoline,
	                                    "RwD3D9SetTexture");
	static const BYTE kExpectStoredSh[6] = { 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8 };
	g_storedShHooked = InstallHookNBytes(0x0070A960, kExpectStoredSh, sizeof(kExpectStoredSh), (void *)hkRenderStoredShadows,
	                                     reinterpret_cast<void **>(&g_origRenderStoredShadows), &g_storedShTrampoline,
	                                     "CShadows::RenderStoredShadows");
	static const BYTE kExpectRtSh[5] = { 0x51, 0x53, 0x57, 0x8B, 0xF9 };
	g_rtShHooked = InstallHook5Byte(0x00706AB0, kExpectRtSh, (void *)hkRealTimeShadowUpdate,
	                                reinterpret_cast<void **>(&g_origRtShadowUpdate), &g_rtShTrampoline,
	                                "CRealTimeShadowManager::Update");
	static const BYTE kExpectStencilSh[8] = { 0x83, 0xEC, 0x18, 0xB9, 0x00, 0xAE, 0xA9, 0x00 };
	g_stencilShHooked = InstallHookNBytes(0x007113B0, kExpectStencilSh, sizeof(kExpectStencilSh), (void *)hkStencilShadowsRender,
	                                      reinterpret_cast<void **>(&g_origStencilShadows), &g_stencilShTrampoline,
	                                      "CStencilShadows::Render");
	Log("HiZ: vehTag=%d, waterTag=%d, weaponTag=%d, gunshot=%d, rwTexName=%d, rwSetTex=%d, shSuppress=%d/%d/%d",
	    g_vehHooked ? 1 : 0, g_waterHooked ? 1 : 0, g_weaponHooked ? 1 : 0,
	    g_gunshotHooked ? 1 : 0, g_rwTexNameHooked ? 1 : 0, g_rwSetTexHooked ? 1 : 0,
	    g_storedShHooked ? 1 : 0, g_rtShHooked ? 1 : 0, g_stencilShHooked ? 1 : 0);
}

void HiZPublishBase(const float *srcRows, UINT rowPitchBytes, const HiZFrameMeta &meta)
{
	if (!srcRows || !meta.valid || meta.inInterior) {
		HiZInvalidate();
		return;
	}
	// Pick a slot not currently published or being read by the main thread
	AcquireSRWLockExclusive(&g_pyrLock);
	const int pub = g_publishedIdx;
	const int rd  = g_mainReadIdx;
	int w = g_renderWriteIdx;
	for (int k = 0; k < 3; ++k) {
		const int cand = (w + k) % 3;
		if (cand != pub && cand != rd) { w = cand; break; }
	}
	g_renderWriteIdx = (w + 1) % 3;
	ReleaseSRWLockExclusive(&g_pyrLock);

	HiZPyramid &dst = g_pyr[w];
	dst.meta = meta;
	const BYTE *srcB = reinterpret_cast<const BYTE *>(srcRows);
	for (UINT y = 0; y < kHiZBaseH; ++y) {
		memcpy(dst.texels + y * kHiZBaseW, srcB + (size_t)y * rowPitchBytes, kHiZBaseW * sizeof(float));
	}
	BuildCpuMips(dst.texels);

	AcquireSRWLockExclusive(&g_pyrLock);
	g_publishedIdx = w;
	ReleaseSRWLockExclusive(&g_pyrLock);
}

void HiZInvalidate()
{
	AcquireSRWLockExclusive(&g_pyrLock);
	g_publishedIdx = -1;
	ReleaseSRWLockExclusive(&g_pyrLock);
}

void HiZBeginFrame(uint64_t curFrameId, const float curViewMat[16], const float curProjMat[16],
                   bool inInterior, bool frontEnd)
{
	g_frameTested = 0;
	g_frameCulled = 0;
	g_frameActive = false;
	g_activePyr = nullptr;
	g_canClampLeft = g_canClampRight = g_canClampTop = g_canClampBottom = false;

	if (!g_hookInstalled || !g_cfg.hizCull || inInterior || frontEnd || !curViewMat) {
		AcquireSRWLockExclusive(&g_pyrLock);
		g_mainReadIdx = -1;
		ReleaseSRWLockExclusive(&g_pyrLock);
		return;
	}

	AcquireSRWLockExclusive(&g_pyrLock);
	const int idx = g_publishedIdx;
	g_mainReadIdx = (idx >= 0 && idx < 3) ? idx : -1;
	ReleaseSRWLockExclusive(&g_pyrLock);
	if (idx < 0 || idx >= 3)
		return;

	const HiZPyramid &pyr = g_pyr[idx];
	if (!pyr.meta.valid || pyr.meta.inInterior) return;

	// Reject stale Hi-Z (e.g. right after loading screen / pause / Reset)
	if (curFrameId < pyr.meta.frameId || (curFrameId - pyr.meta.frameId) > 8u)
		return;

	// Extract current camera position & forward vector from D3D row-vector view matrix
	g_curCamPos[0] = -(curViewMat[0] * curViewMat[12] + curViewMat[1] * curViewMat[13] + curViewMat[2] * curViewMat[14]);
	g_curCamPos[1] = -(curViewMat[4] * curViewMat[12] + curViewMat[5] * curViewMat[13] + curViewMat[6] * curViewMat[14]);
	g_curCamPos[2] = -(curViewMat[8] * curViewMat[12] + curViewMat[9] * curViewMat[13] + curViewMat[10] * curViewMat[14]);
	const float rightX = curViewMat[0], rightY = curViewMat[4], rightZ = curViewMat[8];
	const float fwdX   = curViewMat[2], fwdY   = curViewMat[6], fwdZ   = curViewMat[10];

	// Motion, roll, steep-pitch & FOV guard: bypass Hi-Z on camera cuts, teleports, rapid flick turns (> ~10 deg),
	// view-axis roll/spin (e.g. GTA:SA MODE_PED_DEAD_BABY spinning top-down death camera where fwd stays (0,0,-1)
	// while Right/Up spin continuously), steep vertical overhead cameras, or dynamic FOV shifts (Nitro / sniper zoom).
	const float dmx = g_curCamPos[0] - pyr.meta.camPos[0];
	const float dmy = g_curCamPos[1] - pyr.meta.camPos[1];
	const float dmz = g_curCamPos[2] - pyr.meta.camPos[2];
	const float moveDistSq = dmx * dmx + dmy * dmy + dmz * dmz;
	const float cosAng   = fwdX   * pyr.meta.camFwd[0]   + fwdY   * pyr.meta.camFwd[1]   + fwdZ   * pyr.meta.camFwd[2];
	const float cosRight = rightX * pyr.meta.camRight[0] + rightY * pyr.meta.camRight[1] + rightZ * pyr.meta.camRight[2];
	const bool steepPitch = (fabsf(fwdZ) > 0.85f);
	const bool fovChanged = curProjMat && pyr.meta.projScaleX > 0.01f && pyr.meta.projScaleY > 0.01f &&
	    (fabsf(curProjMat[0] - pyr.meta.projScaleX) > 0.015f || fabsf(curProjMat[5] - pyr.meta.projScaleY) > 0.015f);
	if (moveDistSq > 4.0f /* > 2.0 m */ || cosAng < 0.985f /* > ~10 deg */ || cosRight < 0.985f || steepPitch || fovChanged) {
		++g_skipMotion;
		return;
	}

	// Add both translation AND rotational/roll parallax padding
	const float minCos = (cosAng < cosRight) ? cosAng : cosRight;
	const float rotPad = (minCos < 0.9999f) ? sqrtf(1.0f - minCos * minCos) * 4.0f : 0.0f;
	g_frameExtraPad = sqrtf(moveDistSq) * 0.65f + rotPad;

	// Compute exact per-edge reprojection coverage of the current frustum (z >= 4.5m) inside the Hi-Z viewport.
	// Any edge along which the current frustum did not expand past Hi-Z [0,1] can be safely clamped with 0% pop-in.
	if (curProjMat) {
		float curVP[16], invCurVP[16], reproj[16];
		Mul4x4(curViewMat, curProjMat, curVP);
		if (Invert4x4(curVP, invCurVP)) {
			Mul4x4(invCurVP, pyr.meta.viewProj, reproj);
			float nzNear = curProjMat[10] + curProjMat[14] / 4.5f;
			if (nzNear < 0.0f) nzNear = 0.0f;
			else if (nzNear > 0.999f) nzNear = 0.999f;
			const float zs[2] = { nzNear, 0.9999f };
			float covU0 =  1e9f, covU1 = -1e9f;
			float covV0 =  1e9f, covV1 = -1e9f;
			bool allValid = true;
			for (int zi = 0; zi < 2 && allValid; ++zi) {
				const float nz = zs[zi];
				for (int yi = 0; yi < 2 && allValid; ++yi) {
					const float ny = yi ? 1.0f : -1.0f;
					for (int xi = 0; xi < 2; ++xi) {
						const float nx = xi ? 1.0f : -1.0f;
						const float hx = nx * reproj[0] + ny * reproj[4] + nz * reproj[8]  + reproj[12];
						const float hy = nx * reproj[1] + ny * reproj[5] + nz * reproj[9]  + reproj[13];
						const float hw = nx * reproj[3] + ny * reproj[7] + nz * reproj[11] + reproj[15];
						if (hw <= 0.001f) { allValid = false; break; }
						const float u = (hx / hw) * 0.5f + 0.5f;
						const float v = 0.5f - (hy / hw) * 0.5f;
						if (u < covU0) covU0 = u;
						if (u > covU1) covU1 = u;
						if (v < covV0) covV0 = v;
						if (v > covV1) covV1 = v;
					}
				}
			}
			if (allValid) {
				g_canClampLeft   = (covU0 >= -0.004f);
				g_canClampRight  = (covU1 <=  1.004f);
				g_canClampTop    = (covV0 >= -0.004f);
				g_canClampBottom = (covV1 <=  1.004f);
			}
		}
	}

	// Cache local player & player's vehicle (and their RwObjects) once per frame
	g_localPed = nullptr;
	g_localVeh = nullptr;
	g_localPedRwObj = nullptr;
	g_localVehRwObj = nullptr;
	__try {
		const BYTE *ped = *reinterpret_cast<const BYTE *const *>(0x00B6F5F0);
		g_localPed = ped;
		if (ped) {
			g_localPedRwObj = *reinterpret_cast<const BYTE *const *>(ped + 0x18);
			const DWORD pedFlags = *reinterpret_cast<const DWORD *>(ped + 0x46C);
			if (pedFlags & (1u << 8)) { // bInVehicle
				const BYTE *veh = *reinterpret_cast<const BYTE *const *>(ped + 0x58C);
				g_localVeh = veh;
				if (veh) g_localVehRwObj = *reinterpret_cast<const BYTE *const *>(veh + 0x18);
			}
		}
	} __except (EXCEPTION_EXECUTE_HANDLER) {}

	g_activePyr = &pyr;
	g_frameActive = true;
	g_paused = false;
	g_mainCamActive = true;
	++g_activeFrames;
	if (!g_loggedActive) {
		g_loggedActive = true;
		Log("HiZ: GPU->CPU occlusion culling active (128x72 7-mip conservative max-Z, async staging ring, atomic=%d)",
		    g_atomicHooked ? 1 : 0);
	}
}

void HiZSetPaused(bool paused)
{
	g_paused = paused;
}

void HiZSetZTestEnabled(bool enabled)
{
	g_zTestEnabled = enabled;
}

void HiZSetMainCameraActive(bool active)
{
	g_mainCamActive = active;
}

void HiZEndFrame()
{
	g_frameActive = false;
	g_paused = false;
	g_activePyr = nullptr;
	AcquireSRWLockExclusive(&g_pyrLock);
	g_mainReadIdx = -1;
	ReleaseSRWLockExclusive(&g_pyrLock);
	g_lastTested = g_frameTested;
	g_lastCulled = g_frameCulled;
	g_totalTested += g_frameTested;
	g_totalCulled += g_frameCulled;
}

HiZStats HiZGetStats(bool resetTotals)
{
	HiZStats s;
	s.testedTotal   = g_totalTested;
	s.culledTotal   = g_totalCulled;
	for (int i = 0; i < 5; ++i) {
		s.testedByType[i] = g_testedByType[i];
		s.culledByType[i] = g_culledByType[i];
	}
	s.testedAtomic  = g_testedAtomic;
	s.culledAtomic  = g_culledAtomic;
	s.testedFx      = g_testedFx;
	s.culledFx      = g_culledFx;
	s.skipMinDist   = g_skipMinDist;
	s.skipUninst    = g_skipUninst;
	s.skipNearPlane = g_skipNearPlane;
	s.skipNearEdge  = g_skipNearEdge;
	s.testedLast    = g_lastTested;
	s.culledLast    = g_lastCulled;
	s.activeFrames  = g_activeFrames;
	s.skipMotion    = g_skipMotion;
	s.hookInstalled = g_hookInstalled;
	s.atomicHooked  = g_atomicHooked;
	s.fxHooked      = g_fxHooked;
	AcquireSRWLockShared(&g_pyrLock);
	const bool hasPub = (g_publishedIdx >= 0);
	ReleaseSRWLockShared(&g_pyrLock);
	s.activeNow     = g_cfg.hizCull && g_hookInstalled && hasPub;
	if (resetTotals) {
		g_totalTested   = 0;
		g_totalCulled   = 0;
		memset(g_testedByType, 0, sizeof(g_testedByType));
		memset(g_culledByType, 0, sizeof(g_culledByType));
		g_testedAtomic  = 0;
		g_culledAtomic  = 0;
		g_testedFx      = 0;
		g_culledFx      = 0;
		g_skipMinDist   = 0;
		g_skipUninst    = 0;
		g_skipNearPlane = 0;
		g_skipNearEdge  = 0;
		g_activeFrames  = 0;
		g_skipMotion    = 0;
	}
	return s;
}
