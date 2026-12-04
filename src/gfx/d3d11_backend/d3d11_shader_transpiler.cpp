// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Full D3D9 SM 1.x / 2.x / 3.x Bytecode -> HLSL SM 4.0 Transpiler + d3dcompiler_47 Cache
#include "d3d11_shader_transpiler.h"
#include "../../core/log.h"

#include <d3dcompiler.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <unordered_map>

namespace {

typedef HRESULT(WINAPI *D3DCompile_t)(
	LPCVOID pSrcData, SIZE_T SrcDataSize, LPCSTR pSourceName,
	const D3D_SHADER_MACRO *pDefines, ID3DInclude *pInclude,
	LPCSTR pEntrypoint, LPCSTR pTarget, UINT Flags1, UINT Flags2,
	ID3DBlob **ppCode, ID3DBlob **ppErrorMsgs);

HMODULE      g_compilerDll = nullptr;
D3DCompile_t g_fnD3DCompile = nullptr;
SRWLOCK      g_cacheLock = SRWLOCK_INIT;

struct CachedEntry {
	ID3D11Device    *dev = nullptr;
	TranspiledShader shader;
};
std::unordered_map<uint64_t, CachedEntry> g_shaderCache;

constexpr uint32_t kDiskCacheMagic   = 0x4353444Du; // 'MDSC'
constexpr uint32_t kDiskCacheVersion = 3u;

struct DiskCacheHeader {
	uint32_t magic;
	uint32_t version;
	uint64_t hash;
	uint32_t dxbcSize;
	uint32_t reserved;
};

static bool GetShaderCacheDir(wchar_t (&outDir)[MAX_PATH])
{
	static bool s_init = false;
	static bool s_ok = false;
	static wchar_t s_dir[MAX_PATH] = {};
	if (!s_init) {
		s_init = true;
		// Prefer %LOCALAPPDATA%\ModernDisplay\shader_cache so launcher auto-cleanups
		// (e.g. Arizona RP wiping unknown folders in bin\arizona\) never erase compiled DXBC shaders.
		wchar_t localApp[MAX_PATH] = {};
		DWORD envLen = GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, MAX_PATH);
		if (envLen > 0 && envLen < MAX_PATH - 48) {
			wchar_t mdDir[MAX_PATH] = {};
			swprintf_s(mdDir, L"%s\\ModernDisplay", localApp);
			CreateDirectoryW(mdDir, nullptr);
			swprintf_s(s_dir, L"%s\\shader_cache", mdDir);
			if (CreateDirectoryW(s_dir, nullptr) || GetLastError() == ERROR_ALREADY_EXISTS)
				s_ok = true;
		}
		if (!s_ok) {
			HMODULE mod = nullptr;
			if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			                       reinterpret_cast<LPCWSTR>(&GetShaderCacheDir), &mod) && mod) {
				wchar_t path[MAX_PATH] = {};
				DWORD len = GetModuleFileNameW(mod, path, MAX_PATH);
				if (len > 0 && len < MAX_PATH - 48) {
					wchar_t *slash = wcsrchr(path, L'\\');
					if (slash) {
						*(slash + 1) = L'\0';
						wchar_t mdDir[MAX_PATH] = {};
						swprintf_s(mdDir, L"%sModernDisplay", path);
						CreateDirectoryW(mdDir, nullptr);
						swprintf_s(s_dir, L"%s\\shader_cache", mdDir);
						if (CreateDirectoryW(s_dir, nullptr) || GetLastError() == ERROR_ALREADY_EXISTS)
							s_ok = true;
					}
				}
			}
		}
	}
	if (!s_ok) return false;
	wcscpy_s(outDir, s_dir);
	return true;
}

static bool LoadShaderFromDiskCache(uint64_t hash, std::vector<uint8_t> &dxbcOut)
{
	wchar_t dir[MAX_PATH];
	if (!GetShaderCacheDir(dir)) return false;
	wchar_t filePath[MAX_PATH];
	swprintf_s(filePath, L"%s\\%016llX.dxbc", dir, (unsigned long long)hash);
	HANDLE hf = CreateFileW(filePath, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (hf == INVALID_HANDLE_VALUE) return false;
	DiskCacheHeader hdr = {};
	DWORD br = 0;
	bool ok = false;
	if (ReadFile(hf, &hdr, sizeof(hdr), &br, nullptr) && br == sizeof(hdr) &&
	    hdr.magic == kDiskCacheMagic && hdr.version == kDiskCacheVersion &&
	    hdr.hash == hash && hdr.dxbcSize >= 32u && hdr.dxbcSize <= 4u * 1024u * 1024u) {
		dxbcOut.resize(hdr.dxbcSize);
		if (ReadFile(hf, dxbcOut.data(), hdr.dxbcSize, &br, nullptr) && br == hdr.dxbcSize)
			ok = true;
		else
			dxbcOut.clear();
	}
	CloseHandle(hf);
	return ok;
}

static void SaveShaderToDiskCache(uint64_t hash, const std::vector<uint8_t> &dxbc)
{
	if (dxbc.size() < 32u || dxbc.size() > 4u * 1024u * 1024u) return;
	wchar_t dir[MAX_PATH];
	if (!GetShaderCacheDir(dir)) return;
	wchar_t finalPath[MAX_PATH], tmpPath[MAX_PATH];
	swprintf_s(finalPath, L"%s\\%016llX.dxbc", dir, (unsigned long long)hash);
	swprintf_s(tmpPath, L"%s\\%016llX.%lu.tmp", dir, (unsigned long long)hash, (unsigned long)GetCurrentProcessId());
	HANDLE hf = CreateFileW(tmpPath, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (hf == INVALID_HANDLE_VALUE) return;
	DiskCacheHeader hdr = { kDiskCacheMagic, kDiskCacheVersion, hash, (uint32_t)dxbc.size(), 0u };
	DWORD bw = 0;
	bool ok = WriteFile(hf, &hdr, sizeof(hdr), &bw, nullptr) && bw == sizeof(hdr) &&
	          WriteFile(hf, dxbc.data(), (DWORD)dxbc.size(), &bw, nullptr) && bw == (DWORD)dxbc.size();
	CloseHandle(hf);
	if (ok) MoveFileExW(tmpPath, finalPath, MOVEFILE_REPLACE_EXISTING);
	else DeleteFileW(tmpPath);
}

bool EnsureD3DCompiler()
{
	if (g_fnD3DCompile) return true;
	AcquireSRWLockExclusive(&g_cacheLock);
	if (g_fnD3DCompile) { ReleaseSRWLockExclusive(&g_cacheLock); return true; }
	static bool tried = false;
	if (!tried) {
		tried = true;
		g_compilerDll = LoadLibraryA("d3dcompiler_47.dll");
		if (!g_compilerDll) g_compilerDll = LoadLibraryA("d3dcompiler_43.dll");
		if (g_compilerDll)
			g_fnD3DCompile = (D3DCompile_t)GetProcAddress(g_compilerDll, "D3DCompile");
		if (!g_fnD3DCompile)
			Log("D3D11Shader: d3dcompiler_47.dll unavailable");
	}
	bool ok = (g_fnD3DCompile != nullptr);
	ReleaseSRWLockExclusive(&g_cacheLock);
	return ok;
}

uint64_t HashBytecode(const DWORD *code, size_t count)
{
	uint64_t h = 14695981039346656037ULL;
	const uint8_t *p = reinterpret_cast<const uint8_t *>(code);
	const size_t bytes = count * sizeof(DWORD);
	for (size_t i = 0; i < bytes; ++i) {
		h ^= p[i];
		h *= 1099511628211ULL;
	}
	return h;
}

inline uint32_t GetRegType(DWORD tok)
{
	return ((tok & D3DSP_REGTYPE_MASK) >> D3DSP_REGTYPE_SHIFT) |
	       ((tok & D3DSP_REGTYPE_MASK2) >> D3DSP_REGTYPE_SHIFT2);
}

inline uint32_t GetRegNum(DWORD tok)
{
	return tok & D3DSP_REGNUM_MASK;
}

const char *UsageToSemantic(uint8_t usage)
{
	switch (usage) {
	case D3DDECLUSAGE_POSITION:     return "POSITION";
	case D3DDECLUSAGE_BLENDWEIGHT:  return "BLENDWEIGHT";
	case D3DDECLUSAGE_BLENDINDICES: return "BLENDINDICES";
	case D3DDECLUSAGE_NORMAL:       return "NORMAL";
	case D3DDECLUSAGE_PSIZE:        return "PSIZE";
	case D3DDECLUSAGE_TEXCOORD:     return "TEXCOORD";
	case D3DDECLUSAGE_TANGENT:      return "TANGENT";
	case D3DDECLUSAGE_BINORMAL:     return "BINORMAL";
	case D3DDECLUSAGE_TESSFACTOR:   return "TESSFACTOR";
	case D3DDECLUSAGE_POSITIONT:    return "POSITION";
	case D3DDECLUSAGE_COLOR:        return "COLOR";
	case D3DDECLUSAGE_FOG:          return "FOG";
	case D3DDECLUSAGE_DEPTH:        return "DEPTH";
	case D3DDECLUSAGE_SAMPLE:       return "SAMPLE";
	default:                        return "TEXCOORD";
	}
}

std::string WriteMaskStr(DWORD dstTok, int &compCount)
{
	uint32_t m = (dstTok & D3DSP_WRITEMASK_ALL) >> 16;
	if (m == 0) m = 0xF;
	std::string s;
	if (m & 1) s += 'x';
	if (m & 2) s += 'y';
	if (m & 4) s += 'z';
	if (m & 8) s += 'w';
	compCount = (int)s.size();
	return s;
}

std::string SwizzleStr(DWORD srcTok)
{
	static const char kCh[4] = { 'x', 'y', 'z', 'w' };
	uint32_t sw = (srcTok & D3DSP_SWIZZLE_MASK) >> D3DSP_SWIZZLE_SHIFT;
	std::string s(4, 'x');
	s[0] = kCh[(sw >> 0) & 3];
	s[1] = kCh[(sw >> 2) & 3];
	s[2] = kCh[(sw >> 4) & 3];
	s[3] = kCh[(sw >> 6) & 3];
	return s;
}

std::string MaskToSwizzle(const std::string &mask)
{
	return mask;
}

struct ParsedParam {
	DWORD tok = 0;
	bool  hasRel = false;
	DWORD relTok = 0;
};

struct ParsedInst {
	DWORD op = 0;
	DWORD opTok = 0;
	bool  coissue = false;
	bool  predicated = false;
	DWORD predTok = 0;
	std::vector<ParsedParam> params;
	float defFloats[4] = {};
	int   defInts[4] = {};
	bool  defBool = false;
	uint8_t dclUsage = 0;
	uint8_t dclUsageIdx = 0;
	uint8_t dclTexType = 0;
};

int ExpectedSm1ParamCount(DWORD op)
{
	switch (op) {
	case D3DSIO_NOP:
	case D3DSIO_ELSE:
	case D3DSIO_ENDIF:
	case D3DSIO_ENDLOOP:
	case D3DSIO_ENDREP:
	case D3DSIO_RET:
		return 0;
	case D3DSIO_LABEL:
	case D3DSIO_CALL:
	case D3DSIO_TEXKILL:
	case D3DSIO_TEX:
		return 1;
	case D3DSIO_MOV:
	case D3DSIO_RCP:
	case D3DSIO_RSQ:
	case D3DSIO_EXP:
	case D3DSIO_EXPP:
	case D3DSIO_LOG:
	case D3DSIO_LOGP:
	case D3DSIO_LIT:
	case D3DSIO_FRC:
	case D3DSIO_MOVA:
	case D3DSIO_ABS:
	case D3DSIO_NRM:
	case D3DSIO_DSX:
	case D3DSIO_DSY:
	case D3DSIO_IF:
	case D3DSIO_REP:
	case D3DSIO_LOOP:
	case D3DSIO_CALLNZ:
	case D3DSIO_TEXCOORD:
	case D3DSIO_TEXBEM:
	case D3DSIO_TEXBEML:
	case D3DSIO_TEXREG2AR:
	case D3DSIO_TEXREG2GB:
	case D3DSIO_TEXM3x2PAD:
	case D3DSIO_TEXM3x2TEX:
	case D3DSIO_TEXM3x3PAD:
	case D3DSIO_TEXM3x3TEX:
	case D3DSIO_TEXM3x3SPEC:
	case D3DSIO_TEXM3x3VSPEC:
	case D3DSIO_TEXREG2RGB:
	case D3DSIO_TEXDP3TEX:
	case D3DSIO_TEXM3x2DEPTH:
	case D3DSIO_TEXDP3:
		return 2;
	case D3DSIO_ADD:
	case D3DSIO_SUB:
	case D3DSIO_MUL:
	case D3DSIO_DP3:
	case D3DSIO_DP4:
	case D3DSIO_MIN:
	case D3DSIO_MAX:
	case D3DSIO_SLT:
	case D3DSIO_SGE:
	case D3DSIO_DST:
	case D3DSIO_M4x4:
	case D3DSIO_M4x3:
	case D3DSIO_M3x4:
	case D3DSIO_M3x3:
	case D3DSIO_M3x2:
	case D3DSIO_POW:
	case D3DSIO_CRS:
	case D3DSIO_BEM:
	case D3DSIO_TEXLDD:
	case D3DSIO_TEXLDL:
	case D3DSIO_DP2ADD:
		return 3;
	case D3DSIO_MAD:
	case D3DSIO_LRP:
	case D3DSIO_CND:
	case D3DSIO_CMP:
	case D3DSIO_SINCOS:
	case D3DSIO_SETP:
		return 4;
	default:
		return -1;
	}
}

bool ParseD3D9Instructions(const DWORD *code, size_t count, bool &isPS, uint8_t &majorVer, uint8_t &minorVer,
                           std::vector<ParsedInst> &insts)
{
	if (!code || count < 2) return false;
	DWORD ver = code[0];
	uint32_t kind = (ver >> 16) & 0xFFFF;
	if (kind != 0xFFFE && kind != 0xFFFF) return false;
	isPS = (kind == 0xFFFF);
	majorVer = (uint8_t)((ver >> 8) & 0xFF);
	minorVer = (uint8_t)(ver & 0xFF);

	size_t i = 1;
	while (i < count) {
		DWORD tok = code[i++];
		DWORD op = tok & D3DSI_OPCODE_MASK;
		if (op == D3DSIO_END) break;
		if (op == D3DSIO_COMMENT) {
			uint32_t cLen = (tok & D3DSI_COMMENTSIZE_MASK) >> D3DSI_COMMENTSIZE_SHIFT;
			i += cLen;
			continue;
		}

		ParsedInst pi = {};
		pi.op = op;
		pi.opTok = tok;
		pi.coissue = (tok & D3DSI_COISSUE) != 0;
		pi.predicated = (tok & D3DSHADER_INSTRUCTION_PREDICATED) != 0;

		if (op == D3DSIO_DEF) {
			if (i + 5 > count) return false;
			ParsedParam dst = { code[i++], false, 0 };
			pi.params.push_back(dst);
			for (int k = 0; k < 4; ++k) memcpy(&pi.defFloats[k], &code[i++], 4);
			insts.push_back(std::move(pi));
			continue;
		}
		if (op == D3DSIO_DEFI) {
			if (i + 5 > count) return false;
			ParsedParam dst = { code[i++], false, 0 };
			pi.params.push_back(dst);
			for (int k = 0; k < 4; ++k) pi.defInts[k] = (int)code[i++];
			insts.push_back(std::move(pi));
			continue;
		}
		if (op == D3DSIO_DEFB) {
			if (i + 2 > count) return false;
			ParsedParam dst = { code[i++], false, 0 };
			pi.params.push_back(dst);
			pi.defBool = (code[i++] != 0);
			insts.push_back(std::move(pi));
			continue;
		}
		if (op == D3DSIO_DCL) {
			if (i + 2 > count) return false;
			DWORD dclTok = code[i++];
			DWORD regTok = code[i++];
			pi.dclUsage    = (uint8_t)((dclTok & D3DSP_DCL_USAGE_MASK) >> D3DSP_DCL_USAGE_SHIFT);
			pi.dclUsageIdx = (uint8_t)((dclTok & D3DSP_DCL_USAGEINDEX_MASK) >> D3DSP_DCL_USAGEINDEX_SHIFT);
			pi.dclTexType  = (uint8_t)((dclTok & D3DSP_TEXTURETYPE_MASK) >> 27);
			pi.params.push_back({ regTok, false, 0 });
			insts.push_back(std::move(pi));
			continue;
		}

		if (majorVer >= 2) {
			uint32_t len = (tok & D3DSI_INSTLENGTH_MASK) >> D3DSI_INSTLENGTH_SHIFT;
			if (i + len > count) return false;
			size_t endIdx = i + len;
			if (pi.predicated && i < endIdx) {
				// Destination token precedes predicate token in D3D9 bytecode
				ParsedParam dst = { code[i++], false, 0 };
				if ((dst.tok & D3DSHADER_ADDRESSMODE_MASK) == D3DSHADER_ADDRMODE_RELATIVE && i < endIdx) {
					dst.hasRel = true;
					dst.relTok = code[i++];
				}
				pi.params.push_back(dst);
				if (i < endIdx) pi.predTok = code[i++];
			}
			while (i < endIdx) {
				ParsedParam p = { code[i++], false, 0 };
				if ((p.tok & D3DSHADER_ADDRESSMODE_MASK) == D3DSHADER_ADDRMODE_RELATIVE && i < endIdx) {
					p.hasRel = true;
					p.relTok = code[i++];
				}
				pi.params.push_back(p);
			}
		} else {
			// SM 1.x: parameter tokens always have bit 31 set, opcode tokens always have bit 31 clear.
			while (i < count && (code[i] & 0x80000000u) != 0) {
				ParsedParam p = { code[i++], false, 0 };
				if ((p.tok & D3DSHADER_ADDRESSMODE_MASK) == D3DSHADER_ADDRMODE_RELATIVE) {
					p.hasRel = true;
					p.relTok = 0; // implicit a0.x in SM 1.x
				}
				pi.params.push_back(p);
			}
		}

		insts.push_back(std::move(pi));
	}
	return true;
}

struct TranspileState {
	bool isPS = false;
	uint8_t majorVer = 2;
	uint8_t minorVer = 0;
	bool usesRelConst = false;
	uint32_t samplerMask = 0;
	bool samplerCube[16] = {};
	bool samplerVol[16] = {};
	bool defConstUsed[256] = {};
	float defConstVal[256][4] = {};
	bool defIntUsed[16] = {};
	int defIntVal[16][4] = {};
	bool defBoolUsed[16] = {};
	bool defBoolVal[16] = {};
	bool vInputSeen[16] = {};
	uint8_t vInputUsage[16] = {};
	uint8_t vInputUsageIdx[16] = {};
	bool vOutSeen[16] = {};
	uint8_t vOutUsage[16] = {};
	uint8_t vOutUsageIdx[16] = {};
	bool psColorOutSeen[4] = {};
	bool psDepthOutSeen = false;
	bool wroteFog = false;
	bool usesVPos = false;
	bool usesVFace = false;
};

std::string FormatFloatLit(float v)
{
	if (!isfinite(v)) return "0.0f";
	char buf[64];
	snprintf(buf, sizeof(buf), "%.9g", (double)v);
	if (!strchr(buf, '.') && !strchr(buf, 'e') && !strchr(buf, 'E'))
		strcat_s(buf, ".0");
	strcat_s(buf, "f");
	return std::string(buf);
}

std::string FormatRelIndex(const TranspileState &st, const ParsedParam &p, uint32_t baseNum)
{
	std::string idxExpr;
	if (!p.hasRel) {
		char b[32];
		snprintf(b, sizeof(b), "%u", baseNum);
		return b;
	}
	if (st.majorVer < 2 || p.relTok == 0) {
		idxExpr = "a0.x";
	} else {
		uint32_t rt = GetRegType(p.relTok);
		uint32_t sw = (p.relTok & D3DSP_SWIZZLE_MASK) >> D3DSP_SWIZZLE_SHIFT;
		static const char kCh[4] = { 'x', 'y', 'z', 'w' };
		char comp = kCh[sw & 3];
		if (rt == D3DSPR_LOOP) idxExpr = "aL";
		else { idxExpr = "a0."; idxExpr += comp; }
	}
	char buf[96];
	snprintf(buf, sizeof(buf), "clamp(%s + %u, 0, 255)", idxExpr.c_str(), baseNum);
	return buf;
}

std::string RegNameRead(const TranspileState &st, const ParsedParam &p)
{
	uint32_t rt = GetRegType(p.tok);
	uint32_t rn = GetRegNum(p.tok);
	char buf[96];

	switch (rt) {
	case D3DSPR_TEMP:
		snprintf(buf, sizeof(buf), "r%u", rn);
		return buf;
	case D3DSPR_INPUT:
		if (st.isPS) {
			if (st.majorVer < 3) {
				snprintf(buf, sizeof(buf), (rn == 0) ? "inp.col0" : "inp.col1");
				return buf;
			}
			// PS 3.0 declared input
			uint8_t u = (rn < 16) ? st.vInputUsage[rn] : D3DDECLUSAGE_TEXCOORD;
			uint8_t ui = (rn < 16) ? st.vInputUsageIdx[rn] : (uint8_t)rn;
			if (u == D3DDECLUSAGE_COLOR)
				snprintf(buf, sizeof(buf), (ui == 0) ? "inp.col0" : "inp.col1");
			else if (u == D3DDECLUSAGE_TEXCOORD && ui < 8)
				snprintf(buf, sizeof(buf), "inp.tex%u", ui);
			else if (u == D3DDECLUSAGE_FOG)
				snprintf(buf, sizeof(buf), "float4(inp.fog, inp.fog, inp.fog, 1.0f)");
			else
				snprintf(buf, sizeof(buf), "float4(0,0,0,1)");
			return buf;
		} else {
			snprintf(buf, sizeof(buf), "v%u", rn);
			return buf;
		}
	case D3DSPR_CONST:
		if (!p.hasRel && rn < 256 && st.defConstUsed[rn]) {
			snprintf(buf, sizeof(buf), "def_c%u", rn);
			return buf;
		}
		return "c[" + FormatRelIndex(st, p, rn) + "]";
	case D3DSPR_CONST2:
		return "c[min(" + FormatRelIndex(st, p, rn) + ", 255)]";
	case D3DSPR_ADDR: // or D3DSPR_TEXTURE in PS!
		if (st.isPS) {
			if (rn < 8) {
				snprintf(buf, sizeof(buf), (st.majorVer == 1 && rn < 4) ? "t%u" : "inp.tex%u", rn);
				return buf;
			}
			return "float4(0,0,0,1)";
		}
		return "float4(a0)";
	case D3DSPR_CONSTINT:
		if ((rn & 15u) < 16 && st.defIntUsed[rn & 15u]) {
			snprintf(buf, sizeof(buf), "float4(def_i%u)", rn & 15u);
			return buf;
		}
		snprintf(buf, sizeof(buf), "float4(ci[%u])", rn & 15u);
		return buf;
	case D3DSPR_CONSTBOOL:
		if ((rn & 15u) < 16 && st.defBoolUsed[rn & 15u]) {
			snprintf(buf, sizeof(buf), "(def_b%u ? 1.0f : 0.0f).xxxx", rn & 15u);
			return buf;
		}
		snprintf(buf, sizeof(buf), "((cb[%u].%c != 0u) ? 1.0f : 0.0f).xxxx", (rn >> 2) & 3u, "xyzw"[rn & 3u]);
		return buf;
	case D3DSPR_LOOP:
		return "float4((float)aL, (float)aL, (float)aL, (float)aL)";
	case D3DSPR_MISCTYPE:
		if (rn == 0) return "float4(floor(inp.pos.xy), inp.pos.z, inp.pos.w)";
		return "(isFrontFace ? 1.0f : -1.0f).xxxx";
	case D3DSPR_SAMPLER:
		snprintf(buf, sizeof(buf), "s%u", rn & 15u);
		return buf;
	default:
		return "float4(0,0,0,0)";
	}
}

std::string EvalSrc(const TranspileState &st, const ParsedParam &p, const std::string &swizOverride = "")
{
	std::string base = RegNameRead(st, p);
	std::string sw = swizOverride.empty() ? SwizzleStr(p.tok) : swizOverride;
	std::string expr = "(" + base + "." + sw + ")";

	DWORD mod = p.tok & D3DSP_SRCMOD_MASK;
	switch (mod) {
	case D3DSPSM_NONE:    break;
	case D3DSPSM_NEG:     expr = "(-" + expr + ")"; break;
	case D3DSPSM_BIAS:    expr = "(" + expr + " - 0.5f)"; break;
	case D3DSPSM_BIASNEG: expr = "(-(" + expr + " - 0.5f))"; break;
	case D3DSPSM_SIGN:    expr = "(" + expr + " * 2.0f - 1.0f)"; break;
	case D3DSPSM_SIGNNEG: expr = "(-(" + expr + " * 2.0f - 1.0f))"; break;
	case D3DSPSM_COMP:    expr = "(1.0f - " + expr + ")"; break;
	case D3DSPSM_X2:      expr = "(" + expr + " * 2.0f)"; break;
	case D3DSPSM_X2NEG:   expr = "(-(" + expr + " * 2.0f))"; break;
	case D3DSPSM_DZ:      expr = "(" + base + "." + sw + " / " + base + ".z)"; break;
	case D3DSPSM_DW:      expr = "(" + base + "." + sw + " / " + base + ".w)"; break;
	case D3DSPSM_ABS:     expr = "abs(" + expr + ")"; break;
	case D3DSPSM_ABSNEG:  expr = "(-abs(" + expr + "))"; break;
	case D3DSPSM_NOT:     expr = "(1.0f - " + expr + ")"; break;
	default: break;
	}
	return expr;
}

std::string DstRegTarget(const TranspileState &st, const ParsedParam &p, bool &isScalarOut, bool &isIntAddr)
{
	isScalarOut = false;
	isIntAddr = false;
	uint32_t rt = GetRegType(p.tok);
	uint32_t rn = GetRegNum(p.tok);
	char buf[64];

	switch (rt) {
	case D3DSPR_TEMP:
		snprintf(buf, sizeof(buf), "r%u", rn);
		return buf;
	case D3DSPR_ADDR: // D3DSPR_TEXTURE in PS!
		if (st.isPS) {
			if (rn < 4) { snprintf(buf, sizeof(buf), "t%u", rn); return buf; }
			return "discardOut";
		}
		isIntAddr = true;
		return "a0";
	case D3DSPR_RASTOUT:
		if (rn == 0) return "o.pos";
		if (rn == 1) { isScalarOut = true; return "o.fog"; }
		isScalarOut = true;
		return "oPts";
	case D3DSPR_ATTROUT:
		return (rn == 0) ? "o.col0" : "o.col1";
	case D3DSPR_TEXCRDOUT: // Also D3DSPR_OUTPUT in SM 3.0
		if (!st.isPS && st.majorVer >= 3) {
			uint8_t u = (rn < 16) ? st.vOutUsage[rn] : D3DDECLUSAGE_TEXCOORD;
			uint8_t ui = (rn < 16) ? st.vOutUsageIdx[rn] : (uint8_t)rn;
			if (u == D3DDECLUSAGE_POSITION) return "o.pos";
			if (u == D3DDECLUSAGE_COLOR) return (ui == 0) ? "o.col0" : "o.col1";
			if (u == D3DDECLUSAGE_FOG) { isScalarOut = true; return "o.fog"; }
			if (u == D3DDECLUSAGE_TEXCOORD && ui < 8) { snprintf(buf, sizeof(buf), "o.tex%u", ui); return buf; }
			return "discardOut";
		}
		if (rn < 8) { snprintf(buf, sizeof(buf), "o.tex%u", rn); return buf; }
		return "discardOut";
	case D3DSPR_COLOROUT:
		snprintf(buf, sizeof(buf), "oC%u", rn & 3u);
		return buf;
	case D3DSPR_DEPTHOUT:
		isScalarOut = true;
		return "oDepth";
	default:
		return "discardOut";
	}
}

std::string ApplyDstMods(DWORD dstTok, const std::string &rhs)
{
	std::string e = rhs;
	uint32_t shift = (dstTok & D3DSP_DSTSHIFT_MASK) >> D3DSP_DSTSHIFT_SHIFT;
	if (shift == 1) e = "(" + e + " * 2.0f)";
	else if (shift == 2) e = "(" + e + " * 4.0f)";
	else if (shift == 3) e = "(" + e + " * 8.0f)";
	else if (shift == 15) e = "(" + e + " * 0.5f)";
	else if (shift == 14) e = "(" + e + " * 0.25f)";
	else if (shift == 13) e = "(" + e + " * 0.125f)";
	if (dstTok & D3DSPDM_SATURATE)
		e = "saturate(" + e + ")";
	return e;
}

void EmitAssign(std::string &hlsl, TranspileState &st, const ParsedParam &dst, const std::string &val4Expr,
                bool predicated = false, DWORD predTok = 0)
{
	bool isScalar = false, isIntAddr = false;
	std::string target = DstRegTarget(st, dst, isScalar, isIntAddr);
	if (target == "discardOut") return;
	if (target == "o.fog") st.wroteFog = true;
	int compCnt = 4;
	std::string mask = WriteMaskStr(dst.tok, compCnt);
	std::string rhs = ApplyDstMods(dst.tok, val4Expr);

	if (predicated) {
		std::string sw = SwizzleStr(predTok);
		std::string pExpr = "(p0." + sw + ")";
		if ((predTok & D3DSP_SRCMOD_MASK) == D3DSPSM_NOT) pExpr = "(!" + pExpr + ")";
		if (isScalar) {
			hlsl += "    if ((" + pExpr + ").x) " + target + " = (" + rhs + ").x;\n";
		} else if (isIntAddr) {
			hlsl += "    " + target + "." + mask + " = ((" + pExpr + ")." + mask + ") ? ((int" + (compCnt == 1 ? "" : std::to_string(compCnt)) + ")round((" + rhs + ")." + mask + ")) : " + target + "." + mask + ";\n";
		} else {
			hlsl += "    " + target + "." + mask + " = ((" + pExpr + ")." + mask + ") ? ((" + rhs + ")." + mask + ") : " + target + "." + mask + ";\n";
		}
		return;
	}

	if (isScalar) {
		hlsl += "    " + target + " = (" + rhs + ").x;\n";
	} else if (isIntAddr) {
		hlsl += "    " + target + "." + mask + " = (int" + (compCnt == 1 ? "" : std::to_string(compCnt)) + ")round((" + rhs + ")." + mask + ");\n";
	} else {
		hlsl += "    " + target + "." + mask + " = (" + rhs + ")." + mask + ";\n";
	}
}

bool GenerateHlslFromD3D9(const std::vector<ParsedInst> &insts, TranspileState &st,
                          std::string &hlslOut, TranspiledShader &metaOut)
{
	// Pass 1: collect DCLs, DEFs, samplers, outputs, relative addressing
	uint32_t maxConstF = 0;
	for (const auto &pi : insts) {
		if (pi.op == D3DSIO_DEF && !pi.params.empty()) {
			uint32_t rn = GetRegNum(pi.params[0].tok);
			if (rn < 256) {
				st.defConstUsed[rn] = true;
				memcpy(st.defConstVal[rn], pi.defFloats, 16);
				D3D9InlineConst ic = { rn, { pi.defFloats[0], pi.defFloats[1], pi.defFloats[2], pi.defFloats[3] } };
				metaOut.inlineConsts.push_back(ic);
			}
		} else if (pi.op == D3DSIO_DEFI && !pi.params.empty()) {
			uint32_t rn = GetRegNum(pi.params[0].tok);
			if (rn < 16) {
				st.defIntUsed[rn] = true;
				memcpy(st.defIntVal[rn], pi.defInts, 16);
			}
		} else if (pi.op == D3DSIO_DEFB && !pi.params.empty()) {
			uint32_t rn = GetRegNum(pi.params[0].tok);
			if (rn < 16) {
				st.defBoolUsed[rn] = true;
				st.defBoolVal[rn] = pi.defBool;
			}
		} else if (pi.op == D3DSIO_DCL && !pi.params.empty()) {
			uint32_t rt = GetRegType(pi.params[0].tok);
			uint32_t rn = GetRegNum(pi.params[0].tok);
			if (rt == D3DSPR_SAMPLER && rn < 16) {
				st.samplerMask |= (1u << rn);
				if (pi.dclTexType == (D3DSTT_CUBE >> 27)) st.samplerCube[rn] = true;
				if (pi.dclTexType == (D3DSTT_VOLUME >> 27)) st.samplerVol[rn] = true;
			} else if (rt == D3DSPR_INPUT && rn < 16) {
				st.vInputSeen[rn] = true;
				st.vInputUsage[rn] = pi.dclUsage;
				st.vInputUsageIdx[rn] = pi.dclUsageIdx;
			} else if (rt == D3DSPR_OUTPUT && rn < 16) {
				st.vOutSeen[rn] = true;
				st.vOutUsage[rn] = pi.dclUsage;
				st.vOutUsageIdx[rn] = pi.dclUsageIdx;
			}
		} else if (pi.op == D3DSIO_TEX || pi.op == D3DSIO_TEXLDL || pi.op == D3DSIO_TEXLDD) {
			if (st.isPS && st.majorVer == 1 && !pi.params.empty()) {
				uint32_t rn = GetRegNum(pi.params[0].tok);
				if (rn < 16) st.samplerMask |= (1u << rn);
			} else if (pi.params.size() >= 3) {
				uint32_t rn = GetRegNum(pi.params[2].tok);
				if (rn < 16) st.samplerMask |= (1u << rn);
			}
		}

		uint32_t constSpan = 1u;
		if (pi.op == D3DSIO_M4x4) constSpan = 4u;
		else if (pi.op == D3DSIO_M4x3 || pi.op == D3DSIO_M3x3) constSpan = 3u;
		else if (pi.op == D3DSIO_M3x4) constSpan = 4u;
		else if (pi.op == D3DSIO_M3x2) constSpan = 2u;

		for (const auto &p : pi.params) {
			if (p.hasRel) st.usesRelConst = true;
			uint32_t rt = GetRegType(p.tok);
			uint32_t rn = GetRegNum(p.tok);
			if (pi.op != D3DSIO_DEF && (rt == D3DSPR_CONST || rt == D3DSPR_CONST2 || rt == D3DSPR_CONST3 || rt == D3DSPR_CONST4)) {
				uint32_t regIdx = rn;
				if (rt == D3DSPR_CONST2) regIdx += 2048u;
				else if (rt == D3DSPR_CONST3) regIdx += 4096u;
				else if (rt == D3DSPR_CONST4) regIdx += 6144u;
				uint32_t endReg = regIdx + constSpan;
				if (endReg > maxConstF) maxConstF = endReg;
			}
			if (!st.isPS && rt == D3DSPR_INPUT && rn < 16 && !st.vInputSeen[rn]) {
				st.vInputSeen[rn] = true;
				// Default SM 1.1 fallback semantics if no dcl emitted
				if (rn == 0) { st.vInputUsage[rn] = D3DDECLUSAGE_POSITION; st.vInputUsageIdx[rn] = 0; }
				else if (rn == 1) { st.vInputUsage[rn] = D3DDECLUSAGE_BLENDWEIGHT; st.vInputUsageIdx[rn] = 0; }
				else if (rn == 2) { st.vInputUsage[rn] = D3DDECLUSAGE_BLENDINDICES; st.vInputUsageIdx[rn] = 0; }
				else if (rn == 3) { st.vInputUsage[rn] = D3DDECLUSAGE_NORMAL; st.vInputUsageIdx[rn] = 0; }
				else if (rn == 4) { st.vInputUsage[rn] = D3DDECLUSAGE_PSIZE; st.vInputUsageIdx[rn] = 0; }
				else if (rn == 5) { st.vInputUsage[rn] = D3DDECLUSAGE_COLOR; st.vInputUsageIdx[rn] = 0; }
				else if (rn == 6) { st.vInputUsage[rn] = D3DDECLUSAGE_COLOR; st.vInputUsageIdx[rn] = 1; }
				else { st.vInputUsage[rn] = D3DDECLUSAGE_TEXCOORD; st.vInputUsageIdx[rn] = (uint8_t)(rn - 7); }
			}
			if (st.isPS && rt == D3DSPR_COLOROUT && rn < 4)
				st.psColorOutSeen[rn] = true;
			if (st.isPS && rt == D3DSPR_DEPTHOUT)
				st.psDepthOutSeen = true;
		}
	}

	metaOut.samplerMask = st.samplerMask;
	metaOut.usesRelativeConst = st.usesRelConst;
	if (st.usesRelConst || maxConstF >= 256u) {
		metaOut.maxConstF = 256u;
	} else {
		uint32_t aligned = (maxConstF == 0u) ? 16u : ((maxConstF + 15u) & ~15u);
		if (aligned > 256u) aligned = 256u;
		metaOut.maxConstF = aligned;
	}

	std::string h;
	h.reserve(8192);

	// Universal VsToPs ABI matching d3d11_ffp.hlsl!
	h += "struct VsToPs {\n"
	     "    float4 pos  : SV_POSITION;\n"
	     "    float4 col0 : COLOR0;\n"
	     "    float4 col1 : COLOR1;\n"
	     "    float4 tex0 : TEXCOORD0;\n"
	     "    float4 tex1 : TEXCOORD1;\n"
	     "    float4 tex2 : TEXCOORD2;\n"
	     "    float4 tex3 : TEXCOORD3;\n"
	     "    float4 tex4 : TEXCOORD4;\n"
	     "    float4 tex5 : TEXCOORD5;\n"
	     "    float4 tex6 : TEXCOORD6;\n"
	     "    float4 tex7 : TEXCOORD7;\n"
	     "    float  fog  : TEXCOORD8;\n"
	     "};\n\n";

	h += "cbuffer D3D9ConstsF : register(b0) { float4 c[256]; };\n";
	h += "cbuffer D3D9ConstsI : register(b1) { int4 ci[16]; };\n";
	h += "cbuffer D3D9ConstsB : register(b2) { uint4 cb[4]; };\n";

	if (!st.isPS) {
		h += "cbuffer D3D9VsMeta : register(b12) { uint4 vsMeta; float4 vsFogParams; float4 vsHalfPixel; row_major float4x4 vsInvViewProj; };\n\n";
		h += "struct VsIn {\n";
		for (uint8_t r = 0; r < 16; ++r) {
			if (!st.vInputSeen[r]) continue;
			D3D9VsInputDecl decl = { r, st.vInputUsage[r], st.vInputUsageIdx[r] };
			metaOut.vsInputs.push_back(decl);
			char line[128];
			snprintf(line, sizeof(line), "    float4 v%u : %s%u;\n", r, UsageToSemantic(decl.usage), decl.usageIndex);
			h += line;
		}
		if (metaOut.vsInputs.empty()) {
			D3D9VsInputDecl decl = { 0, D3DDECLUSAGE_POSITION, 0 };
			metaOut.vsInputs.push_back(decl);
			h += "    float4 v0 : POSITION0;\n";
		}
		h += "};\n\n";
	} else {
		h += "cbuffer D3D9PsMeta : register(b13) {\n"
		     "    float4 psFogColor;\n"
		     "    uint4  psAlphaFog;   // x=alphaFunc(0..8) | (fogEn<<8) | (matMaskMode<<9), y=asuint(alphaRef)\n"
		     "    float4 psMatMaskVal; // (0.5, 0.5, 0.5, packedMatTag) when SV_TARGET4 is 3D MatMask\n"
		     "};\n\n";
		for (uint32_t s = 0; s < 16; ++s) {
			if (!(st.samplerMask & (1u << s))) continue;
			char line[128];
			if (st.samplerCube[s])
				snprintf(line, sizeof(line), "TextureCube g_t%u : register(t%u); SamplerState g_s%u : register(s%u);\n", s, s, s, s);
			else if (st.samplerVol[s])
				snprintf(line, sizeof(line), "Texture3D g_t%u : register(t%u); SamplerState g_s%u : register(s%u);\n", s, s, s, s);
			else
				snprintf(line, sizeof(line), "Texture2D g_t%u : register(t%u); SamplerState g_s%u : register(s%u);\n", s, s, s, s);
			h += line;
		}
		h += "\n";
	}

	// Emit static const definitions for DEF / DEFI / DEFB constants
	for (uint32_t r = 0; r < 256; ++r) {
		if (!st.defConstUsed[r]) continue;
		char line[256];
		snprintf(line, sizeof(line), "static const float4 def_c%u = float4(%s, %s, %s, %s);\n",
		         r, FormatFloatLit(st.defConstVal[r][0]).c_str(),
		         FormatFloatLit(st.defConstVal[r][1]).c_str(),
		         FormatFloatLit(st.defConstVal[r][2]).c_str(),
		         FormatFloatLit(st.defConstVal[r][3]).c_str());
		h += line;
	}
	for (uint32_t r = 0; r < 16; ++r) {
		if (!st.defIntUsed[r]) continue;
		char line[128];
		snprintf(line, sizeof(line), "static const int4 def_i%u = int4(%d, %d, %d, %d);\n",
		         r, st.defIntVal[r][0], st.defIntVal[r][1], st.defIntVal[r][2], st.defIntVal[r][3]);
		h += line;
	}
	for (uint32_t r = 0; r < 16; ++r) {
		if (!st.defBoolUsed[r]) continue;
		char line[64];
		snprintf(line, sizeof(line), "static const bool def_b%u = %s;\n",
		         r, st.defBoolVal[r] ? "true" : "false");
		h += line;
	}
	h += "\n";

	if (!st.isPS) {
		h += "VsToPs main(VsIn inp) {\n"
		     "    VsToPs o;\n"
		     "    o.pos  = float4(0, 0, 0, 1);\n"
		     "    o.col0 = float4(1, 1, 1, 1);\n"
		     "    o.col1 = float4(0, 0, 0, 0);\n"
		     "    o.tex0 = float4(0, 0, 0, 1);\n"
		     "    o.tex1 = float4(0, 0, 0, 1);\n"
		     "    o.tex2 = float4(0, 0, 0, 1);\n"
		     "    o.tex3 = float4(0, 0, 0, 1);\n"
		     "    o.tex4 = float4(0, 0, 0, 1);\n"
		     "    o.tex5 = float4(0, 0, 0, 1);\n"
		     "    o.tex6 = float4(0, 0, 0, 1);\n"
		     "    o.tex7 = float4(0, 0, 0, 1);\n"
		     "    o.fog  = 1.0f;\n"
		     "    float oPts = 1.0f;\n"
		     "    int4 a0 = int4(0, 0, 0, 0);\n"
		     "    int aL = 0;\n"
		     "    bool4 p0 = bool4(true, true, true, true);\n";
		for (const auto &decl : metaOut.vsInputs) {
			char line[384];
			snprintf(line, sizeof(line),
			         "    float4 v%u = ((vsMeta.x & (1u << %uu)) != 0u) ? (inp.v%u * 255.0f) : "
			         "(((vsMeta.y & (1u << %uu)) != 0u) ? float4(inp.v%u.xy * 32767.0f, 0.0f, 1.0f) : "
			         "(((vsMeta.y & (1u << %uu)) != 0u) ? (inp.v%u * 32767.0f) : inp.v%u));\n",
			         decl.vReg, decl.vReg, decl.vReg, decl.vReg, decl.vReg, decl.vReg + 16u, decl.vReg, decl.vReg);
			h += line;
		}
	} else {
		h += "struct PsOut {\n"
		     "    float4 c0 : SV_TARGET0;\n"
		     "    float4 coverage : SV_TARGET4;\n";
		if (st.psColorOutSeen[1]) h += "    float4 c1 : SV_TARGET1;\n";
		if (st.psColorOutSeen[2]) h += "    float4 c2 : SV_TARGET2;\n";
		if (st.psColorOutSeen[3]) h += "    float4 c3 : SV_TARGET3;\n";
		if (st.psDepthOutSeen)    h += "    float  depth : SV_Depth;\n";
		h += "};\n"
		     "PsOut main(VsToPs inp, bool isFrontFace : SV_IsFrontFace) {\n";
		h += "    float4 oC0 = float4(0, 0, 0, 1);\n"
		     "    float4 oC1 = float4(0, 0, 0, 1);\n"
		     "    float4 oC2 = float4(0, 0, 0, 1);\n"
		     "    float4 oC3 = float4(0, 0, 0, 1);\n"
		     "    float oDepth = 0.0f;\n"
		     "    int4 a0 = int4(0, 0, 0, 0);\n"
		     "    int aL = 0;\n"
		     "    bool4 p0 = bool4(true, true, true, true);\n";
		if (st.majorVer == 1) {
			h += "    float4 t0 = inp.tex0;\n"
			     "    float4 t1 = inp.tex1;\n"
			     "    float4 t2 = inp.tex2;\n"
			     "    float4 t3 = inp.tex3;\n";
		}
	}

	// Declare temporary registers r0..r31
	for (int r = 0; r < 32; ++r) {
		char line[64];
		snprintf(line, sizeof(line), "    float4 r%d = float4(0, 0, 0, 0);\n", r);
		h += line;
	}
	h += "\n";

	// Pass 2: emit instructions
	int loopCounter = 0;
	for (const auto &pi : insts) {
		const DWORD op = pi.op;
		if (op == D3DSIO_NOP || op == D3DSIO_DCL || op == D3DSIO_DEF || op == D3DSIO_DEFI || op == D3DSIO_DEFB)
			continue;

		auto s = [&](size_t idx) -> std::string {
			return (idx < pi.params.size()) ? EvalSrc(st, pi.params[idx]) : "float4(0,0,0,0)";
		};
		auto assign = [&](const std::string &expr) {
			if (!pi.params.empty()) EmitAssign(h, st, pi.params[0], expr, pi.predicated, pi.predTok);
		};
		auto cmpOpStr = [&](DWORD opTok) -> const char * {
			uint32_t cmp = (opTok >> 16) & 7u;
			if (cmp == 1) return ">";
			if (cmp == 2) return "==";
			if (cmp == 3) return ">=";
			if (cmp == 4) return "<";
			if (cmp == 5) return "!=";
			if (cmp == 6) return "<=";
			return "==";
		};

		switch (op) {
		case D3DSIO_MOV:
		case D3DSIO_MOVA:
			if (pi.params.size() >= 2) assign(s(1));
			break;
		case D3DSIO_ADD:
			if (pi.params.size() >= 3) assign("(" + s(1) + " + " + s(2) + ")");
			break;
		case D3DSIO_SUB:
			if (pi.params.size() >= 3) assign("(" + s(1) + " - " + s(2) + ")");
			break;
		case D3DSIO_MUL:
			if (pi.params.size() >= 3) assign("(" + s(1) + " * " + s(2) + ")");
			break;
		case D3DSIO_MAD:
			if (pi.params.size() >= 4) assign("(" + s(1) + " * " + s(2) + " + " + s(3) + ")");
			break;
		case D3DSIO_DP3:
			if (pi.params.size() >= 3) assign("dot((" + s(1) + ").xyz, (" + s(2) + ").xyz).xxxx");
			break;
		case D3DSIO_DP4:
			if (pi.params.size() >= 3) assign("dot(" + s(1) + ", " + s(2) + ").xxxx");
			break;
		case D3DSIO_DP2ADD:
			if (pi.params.size() >= 4) assign("(dot((" + s(1) + ").xy, (" + s(2) + ").xy) + (" + s(3) + ").x).xxxx");
			break;
		case D3DSIO_MIN:
			if (pi.params.size() >= 3) assign("min(" + s(1) + ", " + s(2) + ")");
			break;
		case D3DSIO_MAX:
			if (pi.params.size() >= 3) assign("max(" + s(1) + ", " + s(2) + ")");
			break;
		case D3DSIO_SLT:
			if (pi.params.size() >= 3) assign("float4((" + s(1) + ") < (" + s(2) + "))");
			break;
		case D3DSIO_SGE:
			if (pi.params.size() >= 3) assign("float4((" + s(1) + ") >= (" + s(2) + "))");
			break;
		case D3DSIO_SETP:
			if (pi.params.size() >= 3) {
				int cc = 4;
				std::string m = WriteMaskStr(pi.params[0].tok, cc);
				h += "    p0." + m + " = ((" + s(1) + ")." + m + " " + cmpOpStr(pi.opTok) + " (" + s(2) + ")." + m + ");\n";
			}
			break;
		case D3DSIO_RCP:
			if (pi.params.size() >= 2) assign("rcp((" + s(1) + ").x).xxxx");
			break;
		case D3DSIO_RSQ:
			if (pi.params.size() >= 2) assign("rsqrt(max(abs((" + s(1) + ").x), 1e-20f)).xxxx");
			break;
		case D3DSIO_EXP:
		case D3DSIO_EXPP:
			if (pi.params.size() >= 2) {
				if (!st.isPS && (st.majorVer == 1 || (st.majorVer == 2 && op == D3DSIO_EXPP))) {
					std::string sx = "((" + s(1) + ").x)";
					assign("float4(exp2(floor(" + sx + ")), " + sx + " - floor(" + sx + "), exp2(" + sx + "), 1.0f)");
				} else {
					assign("exp2((" + s(1) + ").x).xxxx");
				}
			}
			break;
		case D3DSIO_LOG:
		case D3DSIO_LOGP:
			if (pi.params.size() >= 2) {
				if (!st.isPS && (st.majorVer == 1 || (st.majorVer == 2 && op == D3DSIO_LOGP))) {
					std::string ax = "max(abs((" + s(1) + ").x), 1e-20f)";
					std::string lg = "log2(" + ax + ")";
					assign("float4(floor(" + lg + "), " + ax + " / exp2(floor(" + lg + ")), " + lg + ", 1.0f)");
				} else {
					assign("log2(max(abs((" + s(1) + ").x), 1e-20f)).xxxx");
				}
			}
			break;
		case D3DSIO_FRC:
			if (pi.params.size() >= 2) assign("frac(" + s(1) + ")");
			break;
		case D3DSIO_ABS:
			if (pi.params.size() >= 2) assign("abs(" + s(1) + ")");
			break;
		case D3DSIO_NRM:
			if (pi.params.size() >= 2) {
				std::string v = s(1);
				assign("((" + v + ") * rsqrt(max(dot((" + v + ").xyz, (" + v + ").xyz), 1e-20f)))");
			}
			break;
		case D3DSIO_POW:
			if (pi.params.size() >= 3) assign("pow(max(abs((" + s(1) + ").x), 1e-20f), (" + s(2) + ").x).xxxx");
			break;
		case D3DSIO_LRP:
			if (pi.params.size() >= 4) assign("lerp(" + s(3) + ", " + s(2) + ", " + s(1) + ")");
			break;
		case D3DSIO_CMP:
			if (pi.params.size() >= 4) assign("((" + s(1) + ") >= 0.0f ? (" + s(2) + ") : (" + s(3) + "))");
			break;
		case D3DSIO_CND:
			if (pi.params.size() >= 4) assign("((" + s(1) + ") > 0.5f ? (" + s(2) + ") : (" + s(3) + "))");
			break;
		case D3DSIO_CRS:
			if (pi.params.size() >= 3) assign("float4(cross((" + s(1) + ").xyz, (" + s(2) + ").xyz), 0.0f)");
			break;
		case D3DSIO_SINCOS:
			if (pi.params.size() >= 2) {
				std::string ang = "(" + s(1) + ").x";
				assign("float4(cos(" + ang + "), sin(" + ang + "), 0.0f, 1.0f)");
			}
			break;
		case D3DSIO_LIT:
			if (pi.params.size() >= 2) {
				std::string v = s(1);
				assign("lit((" + v + ").x, (" + v + ").y, clamp((" + v + ").w, -128.0f, 128.0f))");
			}
			break;
		case D3DSIO_DST:
			if (pi.params.size() >= 3) {
				std::string a = s(1), b = s(2);
				assign("float4(1.0f, (" + a + ").y * (" + b + ").y, (" + a + ").z, (" + b + ").w)");
			}
			break;
		case D3DSIO_DSX:
			if (pi.params.size() >= 2) assign("ddx(" + s(1) + ")");
			break;
		case D3DSIO_DSY:
			if (pi.params.size() >= 2) assign("ddy(" + s(1) + ")");
			break;
		case D3DSIO_M4x4:
		case D3DSIO_M4x3:
		case D3DSIO_M3x4:
		case D3DSIO_M3x3:
		case D3DSIO_M3x2: {
			if (pi.params.size() >= 3) {
				int rows = (op == D3DSIO_M4x4 || op == D3DSIO_M3x4) ? 4 : ((op == D3DSIO_M3x2) ? 2 : 3);
				bool isDot4 = (op == D3DSIO_M4x4 || op == D3DSIO_M4x3);
				std::string srcVec = s(1);
				ParsedParam matP = pi.params[2];
				uint32_t baseNum = GetRegNum(matP.tok);
				std::string comps[4] = { "0.0f", "0.0f", "0.0f", "1.0f" };
				for (int row = 0; row < rows; ++row) {
					ParsedParam rowP = matP;
					rowP.tok = (matP.tok & ~D3DSP_REGNUM_MASK) | ((baseNum + (uint32_t)row) & D3DSP_REGNUM_MASK);
					std::string rowExpr = EvalSrc(st, rowP, "xyzw");
					if (isDot4)
						comps[row] = "dot(" + srcVec + ", " + rowExpr + ")";
					else
						comps[row] = "dot((" + srcVec + ").xyz, (" + rowExpr + ").xyz)";
				}
				assign("float4(" + comps[0] + ", " + comps[1] + ", " + comps[2] + ", " + comps[3] + ")");
			}
			break;
		}
		case D3DSIO_TEX: {
			if (st.isPS && st.majorVer == 1 && !pi.params.empty()) {
				uint32_t rn = GetRegNum(pi.params[0].tok) & 15u;
				if (st.minorVer >= 4 && pi.params.size() >= 2) {
					std::string tc = s(1);
					char pfx[64];
					snprintf(pfx, sizeof(pfx), "g_t%u.Sample(g_s%u, ", rn, rn);
					const char *sw = (st.samplerCube[rn] || st.samplerVol[rn]) ? ").xyz)" : ").xy)";
					assign(std::string(pfx) + "(" + tc + sw);
				} else {
					char expr[128];
					snprintf(expr, sizeof(expr), "g_t%u.Sample(g_s%u, inp.tex%u.xy)", rn, rn, rn & 7u);
					assign(expr);
				}
			} else if (pi.params.size() >= 3) {
				uint32_t sn = GetRegNum(pi.params[2].tok) & 15u;
				std::string tc = s(1);
				uint32_t spec = (pi.opTok >> 16) & 3u; // D3DSI_TEXLD_PROJECT=1, BIAS=2
				std::string expr;
				char pfx[64];
				snprintf(pfx, sizeof(pfx), "g_t%u.", sn);
				char smp[32];
				snprintf(smp, sizeof(smp), "g_s%u", sn);
				const bool is3d = st.samplerCube[sn] || st.samplerVol[sn];
				const char *sw = is3d ? "xyz" : "xy";
				if (spec == 1) {
					expr = std::string(pfx) + "Sample(" + smp + ", (" + tc + ")." + sw + " / (" + tc + ").w)";
				} else if (spec == 2) {
					expr = std::string(pfx) + "SampleBias(" + smp + ", (" + tc + ")." + sw + ", (" + tc + ").w)";
				} else {
					expr = std::string(pfx) + "Sample(" + smp + ", (" + tc + ")." + sw + ")";
				}
				assign(expr);
			}
			break;
		}
		case D3DSIO_TEXCOORD: {
			if (st.isPS && st.majorVer == 1 && !pi.params.empty()) {
				if (pi.params.size() == 1) {
					uint32_t rn = GetRegNum(pi.params[0].tok) & 7u;
					char expr[64];
					snprintf(expr, sizeof(expr), "saturate(inp.tex%u)", rn);
					assign(expr);
				} else {
					assign(s(1));
				}
			}
			break;
		}
		case D3DSIO_TEXLDL: {
			if (pi.params.size() >= 3) {
				uint32_t sn = GetRegNum(pi.params[2].tok) & 15u;
				std::string tc = s(1);
				const char *coordSwiz = (st.samplerCube[sn] || st.samplerVol[sn]) ? "xyz" : "xy";
				char buf[256];
				snprintf(buf, sizeof(buf), "g_t%u.SampleLevel(g_s%u, (%s).%s, (%s).w)", sn, sn, tc.c_str(), coordSwiz, tc.c_str());
				assign(buf);
			}
			break;
		}
		case D3DSIO_TEXLDD: {
			if (pi.params.size() >= 5) {
				uint32_t sn = GetRegNum(pi.params[2].tok) & 15u;
				std::string tc = s(1), ddxE = s(3), ddyE = s(4);
				const char *coordSwiz = (st.samplerCube[sn] || st.samplerVol[sn]) ? "xyz" : "xy";
				char buf[384];
				snprintf(buf, sizeof(buf), "g_t%u.SampleGrad(g_s%u, (%s).%s, (%s).%s, (%s).%s)",
				         sn, sn, tc.c_str(), coordSwiz, ddxE.c_str(), coordSwiz, ddyE.c_str(), coordSwiz);
				assign(buf);
			}
			break;
		}
		case D3DSIO_TEXKILL:
			if (!pi.params.empty()) h += "    clip((" + s(0) + ").xyz);\n";
			break;
		case D3DSIO_IF:
			if (!pi.params.empty()) h += "    if ((" + s(0) + ").x != 0.0f) {\n";
			break;
		case D3DSIO_IFC:
			if (pi.params.size() >= 2)
				h += "    if ((" + s(0) + ").x " + cmpOpStr(pi.opTok) + " (" + s(1) + ").x) {\n";
			break;
		case D3DSIO_ELSE:
			h += "    } else {\n";
			break;
		case D3DSIO_ENDIF:
			h += "    }\n";
			break;
		case D3DSIO_REP:
			if (!pi.params.empty()) {
				uint32_t rn = GetRegNum(pi.params[0].tok) & 15u;
				int id = ++loopCounter;
				char buf[160];
				if (st.defIntUsed[rn])
					snprintf(buf, sizeof(buf), "    [loop] for (int _rep%d = 0; _rep%d < def_i%u.x; ++_rep%d) {\n", id, id, rn, id);
				else
					snprintf(buf, sizeof(buf), "    [loop] for (int _rep%d = 0; _rep%d < ci[%u].x; ++_rep%d) {\n", id, id, rn, id);
				h += buf;
			}
			break;
		case D3DSIO_ENDREP:
			h += "    }\n";
			break;
		case D3DSIO_LOOP:
			if (pi.params.size() >= 2) {
				uint32_t rn = GetRegNum(pi.params[1].tok) & 15u;
				int id = ++loopCounter;
				char buf[220];
				if (st.defIntUsed[rn])
					snprintf(buf, sizeof(buf), "    [loop] for (int _lp%d = 0, _aL%d = def_i%u.y; _lp%d < def_i%u.x; ++_lp%d, _aL%d += def_i%u.z) { aL = _aL%d;\n", id, id, rn, id, rn, id, id, rn, id);
				else
					snprintf(buf, sizeof(buf), "    [loop] for (int _lp%d = 0, _aL%d = ci[%u].y; _lp%d < ci[%u].x; ++_lp%d, _aL%d += ci[%u].z) { aL = _aL%d;\n", id, id, rn, id, rn, id, id, rn, id);
				h += buf;
			}
			break;
		case D3DSIO_ENDLOOP:
			h += "    }\n";
			break;
		case D3DSIO_BREAK:
			h += "    break;\n";
			break;
		case D3DSIO_BREAKC:
			if (pi.params.size() >= 2)
				h += "    if ((" + s(0) + ").x " + cmpOpStr(pi.opTok) + " (" + s(1) + ").x) break;\n";
			break;
		default:
			break;
		}
	}

	if (!st.isPS) {
		if (!st.wroteFog) {
			// Compute D3D9 table/pixel fog from clip-space W when VS does not explicitly output oFog
			h += "    if (vsMeta.z != 0u) {\n"
			     "        float fd = o.pos.w;\n"
			     "        if (vsMeta.z == 3u) o.fog = saturate((vsFogParams.y - fd) * vsFogParams.w);\n"
			     "        else if (vsMeta.z == 1u) o.fog = saturate(exp(-vsFogParams.z * max(fd, 0.0f)));\n"
			     "        else if (vsMeta.z == 2u) { float fe = vsFogParams.z * max(fd, 0.0f); o.fog = saturate(exp(-fe * fe)); }\n"
			     "    }\n";
		}
		if (st.majorVer < 3) {
			h += "    o.col0 = saturate(o.col0);\n"
			     "    o.col1 = saturate(o.col1);\n";
		}
		// RenderWare D3D9 SM 1.1 skinning VS (d3d9vertexshader.c) leaves the normalized local-space skinned normal in r5.xyz.
		// Restrict strictly to SM 1.x so custom SM 2/3 shaders (e.g. Arizona PedSnow/VehicleRendering) never clobber o.tex7!
		bool hasSkinNormal = false;
		if (st.majorVer == 1) {
			bool hasPos = false, hasIdx = false, hasNorm = false;
			for (const auto &decl : metaOut.vsInputs) {
				if (decl.usage == D3DDECLUSAGE_POSITION && decl.vReg == 0) hasPos = true;
				if (decl.usage == D3DDECLUSAGE_BLENDINDICES && decl.vReg == 2) hasIdx = true;
				if (decl.usage == D3DDECLUSAGE_NORMAL && decl.vReg == 3) hasNorm = true;
			}
			hasSkinNormal = (hasPos && hasIdx && hasNorm);
		}
		if (hasSkinNormal) {
			h += "    if (vsMeta.w != 0u) {\n"
			     "        float3 _wRow0 = mul(float4(c[0].x, c[1].x, c[2].x, c[3].x), vsInvViewProj).xyz;\n"
			     "        float3 _wRow1 = mul(float4(c[0].y, c[1].y, c[2].y, c[3].y), vsInvViewProj).xyz;\n"
			     "        float3 _wRow2 = mul(float4(c[0].z, c[1].z, c[2].z, c[3].z), vsInvViewProj).xyz;\n"
			     "        float3 _nw = r5.x * _wRow0 + r5.y * _wRow1 + r5.z * _wRow2;\n"
			     "        float _nl2 = dot(_nw, _nw);\n"
			     "        if (_nl2 > 1e-8f) o.tex7 = float4(_nw * rsqrt(_nl2), 1.0f);\n"
			     "    }\n";
		}
		h += "    o.pos.xy += vsHalfPixel.xy * o.pos.w;\n";
		h += "    return o;\n}\n";
	} else {
		if (st.majorVer == 1 && !st.psColorOutSeen[0]) {
			h += "    oC0 = r0;\n";
		}
		if (st.majorVer == 1) {
			h += "    oC0 = saturate(oC0);\n";
		}
		h += "    if ((psAlphaFog.x & 256u) != 0u)\n"
		     "        oC0.rgb = lerp(psFogColor.rgb, oC0.rgb, saturate(inp.fog));\n"
		     "    uint af = psAlphaFog.x & 15u;\n"
		     "    if (af != 0u && af != 8u) {\n"
		     "        float refA = asfloat(psAlphaFog.y);\n"
		     "        float tstA = saturate(oC0.a);\n"
		     "        const float eps = 0.5f / 255.0f;\n"
		     "        bool passA = true;\n"
		     "        if (af == 1u) passA = false;\n"
		     "        else if (af == 2u) passA = (tstA < refA - eps);\n"
		     "        else if (af == 3u) passA = (abs(tstA - refA) <= eps);\n"
		     "        else if (af == 4u) passA = (tstA <= refA + eps);\n"
		     "        else if (af == 5u) passA = (tstA > refA + eps);\n"
		     "        else if (af == 6u) passA = (abs(tstA - refA) > eps);\n"
		     "        else if (af == 7u) passA = (tstA >= refA - eps);\n"
		     "        if (!passA) discard;\n"
		     "    }\n";
		h += "    PsOut _po;\n"
		     "    _po.c0 = oC0;\n"
		     "    _po.coverage = ((psAlphaFog.x & 512u) != 0u) ? psMatMaskVal : oC0;\n";
		if (st.psColorOutSeen[1]) h += "    _po.c1 = oC1;\n";
		if (st.psColorOutSeen[2]) h += "    _po.c2 = oC2;\n";
		if (st.psColorOutSeen[3]) h += "    _po.c3 = oC3;\n";
		if (st.psDepthOutSeen)    h += "    _po.depth = oDepth;\n";
		h += "    return _po;\n}\n";
	}

	hlslOut = std::move(h);
	return true;
}

} // namespace

bool TranspileAndCompileD3D9Shader(ID3D11Device *dev, const DWORD *d3d9Bytecode, size_t dwordCount, TranspiledShader &out)
{
	out = {};
	if (!dev || !d3d9Bytecode || dwordCount < 2) return false;

	const uint64_t hash = HashBytecode(d3d9Bytecode, dwordCount);
	AcquireSRWLockShared(&g_cacheLock);
	auto it = g_shaderCache.find(hash);
	if (it != g_shaderCache.end() && it->second.dev == dev) {
		out = it->second.shader;
		if (out.vs) out.vs->AddRef();
		if (out.ps) out.ps->AddRef();
		ReleaseSRWLockShared(&g_cacheLock);
		return true;
	}
	ReleaseSRWLockShared(&g_cacheLock);

	std::vector<ParsedInst> insts;
	TranspileState st = {};
	if (!ParseD3D9Instructions(d3d9Bytecode, dwordCount, st.isPS, st.majorVer, st.minorVer, insts)) {
		Log("D3D11Shader: parse failed (ver=0x%08lX, dwords=%u, hash=%016llX)",
		    (unsigned long)d3d9Bytecode[0], (unsigned)dwordCount, (unsigned long long)hash);
		return false;
	}

	TranspiledShader res = {};
	res.isPixelShader = st.isPS;
	res.majorVer = st.majorVer;
	res.minorVer = st.minorVer;
	res.hash = hash;

	std::string hlsl;
	if (!GenerateHlslFromD3D9(insts, st, hlsl, res)) {
		Log("D3D11Shader: HLSL gen failed (%s %u.%u, dwords=%u, hash=%016llX)",
		    st.isPS ? "PS" : "VS", st.majorVer, st.minorVer, (unsigned)dwordCount, (unsigned long long)hash);
		return false;
	}

	bool fromDiskCache = LoadShaderFromDiskCache(hash, res.dxbc);
	HRESULT hr = S_OK;
	if (!fromDiskCache) {
		if (!EnsureD3DCompiler()) return false;
		ID3DBlob *codeBlob = nullptr;
		ID3DBlob *errBlob = nullptr;
		const char *target = st.isPS ? "ps_4_0" : "vs_4_0";
		// Use O0 instead of O1/O3: 5-10x faster cold compilation (avoids 120-400ms mid-game hitch on
		// indexed skinning VS 2.1 shaders) while the GPU driver still optimizes DXBC to native ISA.
		hr = g_fnD3DCompile(hlsl.data(), hlsl.size(), st.isPS ? "d3d9_ps" : "d3d9_vs",
		                    nullptr, nullptr, "main", target,
		                    D3DCOMPILE_OPTIMIZATION_LEVEL0 | D3DCOMPILE_ENABLE_BACKWARDS_COMPATIBILITY,
		                    0, &codeBlob, &errBlob);
		if (FAILED(hr) || !codeBlob) {
			const char *err = (errBlob && errBlob->GetBufferPointer()) ? (const char *)errBlob->GetBufferPointer() : "unknown";
			Log("D3D11Shader: compile failed (%s %u.%u, hash=%016llX, hr=0x%08lX): %s",
			    st.isPS ? "PS" : "VS", st.majorVer, st.minorVer, (unsigned long long)hash, hr, err);
			if (errBlob) errBlob->Release();
			if (codeBlob) codeBlob->Release();
			return false;
		}
		if (errBlob) errBlob->Release();

		res.dxbc.assign((const uint8_t *)codeBlob->GetBufferPointer(),
		                (const uint8_t *)codeBlob->GetBufferPointer() + codeBlob->GetBufferSize());
		codeBlob->Release();
		SaveShaderToDiskCache(hash, res.dxbc);
	}

	if (st.isPS) {
		hr = dev->CreatePixelShader(res.dxbc.data(), res.dxbc.size(), nullptr, &res.ps);
	} else {
		hr = dev->CreateVertexShader(res.dxbc.data(), res.dxbc.size(), nullptr, &res.vs);
	}
	if (FAILED(hr)) {
		Log("D3D11Shader: Create%sShader failed (hr=0x%08lX)", st.isPS ? "Pixel" : "Vertex", hr);
		return false;
	}

	static volatile LONG s_loggedShaders = 0;
	if (InterlockedIncrement(&s_loggedShaders) <= 12) {
		Log("D3D11Shader: %s %s %u.%u (dwords=%u, hash=%016llX)",
		    fromDiskCache ? "cached" : "compiled",
		    st.isPS ? "PS" : "VS", st.majorVer, st.minorVer, (unsigned)dwordCount, (unsigned long long)hash);
	}

	AcquireSRWLockExclusive(&g_cacheLock);
	auto itEx = g_shaderCache.find(hash);
	if (itEx != g_shaderCache.end()) {
		if (itEx->second.dev != dev) {
			if (itEx->second.shader.vs) itEx->second.shader.vs->Release();
			if (itEx->second.shader.ps) itEx->second.shader.ps->Release();
			itEx->second.dev = dev;
			itEx->second.shader = res;
			if (res.vs) res.vs->AddRef();
			if (res.ps) res.ps->AddRef();
		}
	} else {
		g_shaderCache.emplace(hash, CachedEntry{ dev, res });
		if (res.vs) res.vs->AddRef();
		if (res.ps) res.ps->AddRef();
	}
	ReleaseSRWLockExclusive(&g_cacheLock);

	out = std::move(res);
	return true;
}

void ShutdownShaderTranspiler()
{
	AcquireSRWLockExclusive(&g_cacheLock);
	for (auto &kv : g_shaderCache) {
		if (kv.second.shader.vs) kv.second.shader.vs->Release();
		if (kv.second.shader.ps) kv.second.shader.ps->Release();
	}
	g_shaderCache.clear();
	ReleaseSRWLockExclusive(&g_cacheLock);
}
