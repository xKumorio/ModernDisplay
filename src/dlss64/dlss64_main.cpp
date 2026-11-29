// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Hardware NVIDIA DLSS Super Resolution & DLAA x64 D3D11 Zero-Copy Sidecar Worker.
// Runs real NVIDIA NGX DLSS 4/4.5 Transformer models on RTX Tensor Cores via DXGI NT shared textures
// with KeyedMutex synchronization so 32-bit GTA:SA / SA-MP gets zero-copy hardware DLSS + DLAA.

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <shlobj.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <string>

#include "nvsdk_ngx.h"
#include "nvsdk_ngx_defs.h"
#include "nvsdk_ngx_helpers.h"
#include "../gfx/dlss_ipc.h"

static constexpr const char *kProjectId = "b4e9c7a1-3f2d-4c8a-9e5b-2026a1d15501";

template <typename T>
static inline void SafeRel(T *&p)
{
	if (p) { p->Release(); p = nullptr; }
}

struct SharedTex {
	ID3D11Texture2D *tex   = nullptr;
	IDXGIKeyedMutex *mutex = nullptr;

	void Release()
	{
		SafeRel(mutex);
		SafeRel(tex);
	}

	bool Open(ID3D11Device1 *dev1, uint64_t handleVal)
	{
		Release();
		if (!dev1 || !handleVal) return false;
		HANDLE h = (HANDLE)(uintptr_t)handleVal;
		HRESULT hr = dev1->OpenSharedResource1(h, __uuidof(ID3D11Texture2D), (void **)&tex);
		CloseHandle(h);
		if (FAILED(hr) || !tex) {
			Release();
			return false;
		}
		hr = tex->QueryInterface(__uuidof(IDXGIKeyedMutex), (void **)&mutex);
		if (FAILED(hr) || !mutex) {
			Release();
			return false;
		}
		return true;
	}
};

struct WorkerState {
	ID3D11Device        *dev = nullptr;
	ID3D11Device1       *dev1 = nullptr;
	ID3D11DeviceContext *ctx = nullptr;

	bool                 ngxInited = false;
	NVSDK_NGX_Parameter *ngxParams = nullptr;
	bool                 destroyParams = false;
	NVSDK_NGX_Handle    *dlssHandle = nullptr;

	SharedTex colorIn;
	SharedTex depthIn;
	SharedTex motionIn;
	SharedTex colorOut;

	uint32_t renderW = 0, renderH = 0;
	uint32_t outputW = 0, outputH = 0;
	uint32_t mode = 0;

	void ReleaseFeatureAndTextures()
	{
		if (ctx) {
			ctx->ClearState();
			ctx->Flush();
		}
		if (dlssHandle) {
			NVSDK_NGX_D3D11_ReleaseFeature(dlssHandle);
			dlssHandle = nullptr;
		}
		colorIn.Release();
		depthIn.Release();
		motionIn.Release();
		colorOut.Release();
		renderW = renderH = outputW = outputH = mode = 0;
	}

	void Shutdown()
	{
		ReleaseFeatureAndTextures();
		if (ngxParams && destroyParams) {
			NVSDK_NGX_D3D11_DestroyParameters(ngxParams);
		}
		ngxParams = nullptr;
		destroyParams = false;
		if (ngxInited) {
			NVSDK_NGX_D3D11_Shutdown1(dev);
			ngxInited = false;
		}
		SafeRel(ctx);
		SafeRel(dev1);
		SafeRel(dev);
	}
};

static bool InitD3D11AndNgx(WorkerState &st, const DlssSharedMem *shm, char *msg, size_t msgCap, uint32_t &outNgxRes)
{
	outNgxRes = 0;
	IDXGIFactory1 *fac = nullptr;
	if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&fac)) || !fac) {
		snprintf(msg, msgCap, "CreateDXGIFactory1 failed");
		return false;
	}

	IDXGIAdapter1 *chosen = nullptr;
	for (UINT i = 0; ; ++i) {
		IDXGIAdapter1 *ad = nullptr;
		if (fac->EnumAdapters1(i, &ad) == DXGI_ERROR_NOT_FOUND) break;
		DXGI_ADAPTER_DESC1 desc = {};
		if (SUCCEEDED(ad->GetDesc1(&desc))) {
			if ((uint32_t)desc.AdapterLuid.LowPart == shm->adapterLuidLow &&
			    (int32_t)desc.AdapterLuid.HighPart == shm->adapterLuidHigh) {
				chosen = ad;
				break;
			}
		}
		ad->Release();
	}
	fac->Release();

	static const D3D_FEATURE_LEVEL kLevels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
	D3D_FEATURE_LEVEL gotLevel = D3D_FEATURE_LEVEL_11_0;
	HRESULT hr = D3D11CreateDevice(
		chosen,
		chosen ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
		nullptr,
		D3D11_CREATE_DEVICE_BGRA_SUPPORT,
		kLevels, ARRAYSIZE(kLevels),
		D3D11_SDK_VERSION,
		&st.dev, &gotLevel, &st.ctx);
	if (chosen) chosen->Release();

	if (FAILED(hr) || !st.dev || !st.ctx) {
		snprintf(msg, msgCap, "D3D11CreateDevice failed (0x%08lX)", (unsigned long)hr);
		return false;
	}
	if (FAILED(st.dev->QueryInterface(__uuidof(ID3D11Device1), (void **)&st.dev1)) || !st.dev1) {
		snprintf(msg, msgCap, "ID3D11Device1 unavailable");
		return false;
	}

	// Build writable NGX AppData path (%LOCALAPPDATA%\ModernDisplay\ngx) and search path (exe dir)
	wchar_t exePath[MAX_PATH] = {};
	GetModuleFileNameW(nullptr, exePath, MAX_PATH);
	std::wstring exeDir(exePath);
	size_t slash = exeDir.find_last_of(L"\\/");
	if (slash != std::wstring::npos) exeDir.resize(slash);

	wchar_t appData[MAX_PATH] = {};
	if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, appData))) {
		std::wstring dir = std::wstring(appData) + L"\\ModernDisplay";
		CreateDirectoryW(dir.c_str(), nullptr);
		dir += L"\\ngx";
		CreateDirectoryW(dir.c_str(), nullptr);
		wcsncpy_s(appData, dir.c_str(), _TRUNCATE);
	} else {
		wcsncpy_s(appData, exeDir.c_str(), _TRUNCATE);
	}

	const wchar_t *searchPaths[1] = { exeDir.c_str() };
	NVSDK_NGX_FeatureCommonInfo commonInfo = {};
	commonInfo.PathListInfo.Path = searchPaths;
	commonInfo.PathListInfo.Length = 1;

	NVSDK_NGX_Result res = NVSDK_NGX_D3D11_Init_with_ProjectID(
		kProjectId,
		NVSDK_NGX_ENGINE_TYPE_CUSTOM,
		"2.4.0",
		appData,
		st.dev,
		&commonInfo,
		NVSDK_NGX_Version_API);
	outNgxRes = (uint32_t)res;
	if (NVSDK_NGX_FAILED(res)) {
		snprintf(msg, msgCap, "NGX_D3D11_Init failed (0x%08X)", (unsigned)res);
		return false;
	}
	st.ngxInited = true;

	res = NVSDK_NGX_D3D11_GetCapabilityParameters(&st.ngxParams);
	outNgxRes = (uint32_t)res;
	if (NVSDK_NGX_FAILED(res) || !st.ngxParams) {
		snprintf(msg, msgCap, "NGX_GetCapabilityParameters failed (0x%08X)", (unsigned)res);
		return false;
	}
	st.destroyParams = true;

	int dlssAvail = 0;
	res = st.ngxParams->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &dlssAvail);
	if (NVSDK_NGX_FAILED(res) || !dlssAvail) {
		int needsDriver = 0;
		st.ngxParams->Get(NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needsDriver);
		outNgxRes = (uint32_t)res;
		snprintf(msg, msgCap, "DLSS SuperSampling unavailable (avail=%d, updateDriver=%d, res=0x%08X)",
		         dlssAvail, needsDriver, (unsigned)res);
		return false;
	}

	snprintf(msg, msgCap, "NGX D3D11 DLSS ready");
	return true;
}

static bool ConfigureDlss(WorkerState &st, DlssSharedMem *shm)
{
	st.ReleaseFeatureAndTextures();

	if (!st.colorIn.Open(st.dev1, shm->hColorIn) ||
	    !st.depthIn.Open(st.dev1, shm->hDepthIn) ||
	    !st.motionIn.Open(st.dev1, shm->hMotionIn) ||
	    !st.colorOut.Open(st.dev1, shm->hColorOut)) {
		st.ReleaseFeatureAndTextures();
		shm->result = -20;
		snprintf(shm->statusMsg, sizeof(shm->statusMsg), "OpenSharedResource1 failed");
		return false;
	}

	NVSDK_NGX_PerfQuality_Value pq = NVSDK_NGX_PerfQuality_Value_MaxQuality;
	uint32_t wantPreset = (uint32_t)NVSDK_NGX_DLSS_Hint_Render_Preset_K;
	const char *modeName = "Quality";
	switch (shm->mode) {
	case DLSS_MODE_DLAA:
		pq = NVSDK_NGX_PerfQuality_Value_DLAA;
		wantPreset = (uint32_t)NVSDK_NGX_DLSS_Hint_Render_Preset_K;
		modeName = "DLAA";
		break;
	case DLSS_MODE_QUALITY:
		pq = NVSDK_NGX_PerfQuality_Value_MaxQuality;
		wantPreset = (uint32_t)NVSDK_NGX_DLSS_Hint_Render_Preset_K;
		modeName = "Quality";
		break;
	case DLSS_MODE_BALANCED:
		pq = NVSDK_NGX_PerfQuality_Value_Balanced;
		wantPreset = (uint32_t)NVSDK_NGX_DLSS_Hint_Render_Preset_K;
		modeName = "Balanced";
		break;
	case DLSS_MODE_PERFORMANCE:
		pq = NVSDK_NGX_PerfQuality_Value_MaxPerf;
		wantPreset = (uint32_t)NVSDK_NGX_DLSS_Hint_Render_Preset_M;
		modeName = "Performance";
		break;
	default:
		break;
	}

	// Set DLSS 4/4.5 Transformer Preset hints & clean VRAM release behavior
	NVSDK_NGX_Parameter_SetI(st.ngxParams, NVSDK_NGX_Parameter_FreeMemOnReleaseFeature, 1);
	NVSDK_NGX_Parameter_SetUI(st.ngxParams, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, NVSDK_NGX_DLSS_Hint_Render_Preset_K);
	NVSDK_NGX_Parameter_SetUI(st.ngxParams, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, NVSDK_NGX_DLSS_Hint_Render_Preset_K);
	NVSDK_NGX_Parameter_SetUI(st.ngxParams, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, NVSDK_NGX_DLSS_Hint_Render_Preset_K);
	NVSDK_NGX_Parameter_SetUI(st.ngxParams, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, NVSDK_NGX_DLSS_Hint_Render_Preset_M);

	NVSDK_NGX_DLSS_Create_Params cp = {};
	cp.Feature.InWidth            = shm->renderW;
	cp.Feature.InHeight           = shm->renderH;
	cp.Feature.InTargetWidth      = shm->outputW;
	cp.Feature.InTargetHeight     = shm->outputH;
	cp.Feature.InPerfQualityValue = pq;
	// LDR sRGB input [0..1], non-inverted depth (near=0, far=1), low-res unjittered pixel-space motion vectors
	cp.InFeatureCreateFlags       = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
	cp.InEnableOutputSubrects     = false;

	NVSDK_NGX_Result res = NGX_D3D11_CREATE_DLSS_EXT(st.ctx, &st.dlssHandle, st.ngxParams, &cp);
	shm->ngxResult = (uint32_t)res;
	if (NVSDK_NGX_FAILED(res) || !st.dlssHandle) {
		// Retry with Default preset if driver/DLL does not support Preset K/M
		NVSDK_NGX_Parameter_SetUI(st.ngxParams, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, NVSDK_NGX_DLSS_Hint_Render_Preset_Default);
		NVSDK_NGX_Parameter_SetUI(st.ngxParams, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, NVSDK_NGX_DLSS_Hint_Render_Preset_Default);
		NVSDK_NGX_Parameter_SetUI(st.ngxParams, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, NVSDK_NGX_DLSS_Hint_Render_Preset_Default);
		NVSDK_NGX_Parameter_SetUI(st.ngxParams, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, NVSDK_NGX_DLSS_Hint_Render_Preset_Default);
		wantPreset = (uint32_t)NVSDK_NGX_DLSS_Hint_Render_Preset_Default;
		res = NGX_D3D11_CREATE_DLSS_EXT(st.ctx, &st.dlssHandle, st.ngxParams, &cp);
		shm->ngxResult = (uint32_t)res;
	}
	if (NVSDK_NGX_FAILED(res) || !st.dlssHandle) {
		st.ReleaseFeatureAndTextures();
		shm->result = -21;
		snprintf(shm->statusMsg, sizeof(shm->statusMsg), "CREATE_DLSS_EXT(%s %ux%u->%ux%u) failed (0x%08X)",
		         modeName, shm->renderW, shm->renderH, shm->outputW, shm->outputH, (unsigned)res);
		return false;
	}

	unsigned long long vramBytes = 0;
	if (NVSDK_NGX_SUCCEED(NGX_DLSS_GET_STATS(st.ngxParams, &vramBytes))) {
		shm->vramMB = (uint32_t)((vramBytes + (512ull * 1024ull)) / (1024ull * 1024ull));
	} else {
		shm->vramMB = 0;
	}

	st.renderW = shm->renderW;
	st.renderH = shm->renderH;
	st.outputW = shm->outputW;
	st.outputH = shm->outputH;
	st.mode    = shm->mode;
	shm->activePreset = wantPreset;
	shm->result = 0;
	const char *presetTag = (wantPreset == NVSDK_NGX_DLSS_Hint_Render_Preset_K) ? "K-Transformer" :
	                        (wantPreset == NVSDK_NGX_DLSS_Hint_Render_Preset_M) ? "M-Transformer" : "Default";
	snprintf(shm->statusMsg, sizeof(shm->statusMsg),
	         "DLSS %s active (%ux%u -> %ux%u, Preset %s, VRAM=%uMB)",
	         modeName, st.renderW, st.renderH, st.outputW, st.outputH, presetTag, shm->vramMB);
	return true;
}

static bool EvaluateDlss(WorkerState &st, DlssSharedMem *shm, double invQpcMs)
{
	if (!st.dlssHandle || !st.colorIn.mutex || !st.depthIn.mutex || !st.motionIn.mutex || !st.colorOut.mutex) {
		shm->result = -30;
		return false;
	}

	LARGE_INTEGER t0 = {}, t1 = {};
	QueryPerformanceCounter(&t0);

	const DWORD kTimeout = 2000;
	if (FAILED(st.colorIn.mutex->AcquireSync(1, kTimeout)))  { shm->result = -31; return false; }
	if (FAILED(st.depthIn.mutex->AcquireSync(1, kTimeout)))  { st.colorIn.mutex->ReleaseSync(0); shm->result = -32; return false; }
	if (FAILED(st.motionIn.mutex->AcquireSync(1, kTimeout))) { st.depthIn.mutex->ReleaseSync(0); st.colorIn.mutex->ReleaseSync(0); shm->result = -33; return false; }
	if (FAILED(st.colorOut.mutex->AcquireSync(1, kTimeout))) { st.motionIn.mutex->ReleaseSync(0); st.depthIn.mutex->ReleaseSync(0); st.colorIn.mutex->ReleaseSync(0); shm->result = -34; return false; }

	NVSDK_NGX_D3D11_DLSS_Eval_Params ep = {};
	ep.Feature.pInColor                 = st.colorIn.tex;
	ep.Feature.pInOutput                = st.colorOut.tex;
	ep.Feature.InSharpness              = 0.0f;
	ep.pInDepth                         = st.depthIn.tex;
	ep.pInMotionVectors                 = st.motionIn.tex;
	ep.InJitterOffsetX                  = shm->jitterX;
	ep.InJitterOffsetY                  = shm->jitterY;
	ep.InRenderSubrectDimensions.Width  = st.renderW;
	ep.InRenderSubrectDimensions.Height = st.renderH;
	ep.InReset                          = shm->resetHistory ? 1 : 0;
	ep.InMVScaleX                       = 1.0f;
	ep.InMVScaleY                       = 1.0f;
	ep.InPreExposure                    = 1.0f;
	ep.InExposureScale                  = 1.0f;
	ep.InFrameTimeDeltaInMsec           = (shm->frameDeltaMs > 0.1f && shm->frameDeltaMs < 250.0f) ? shm->frameDeltaMs : 16.67f;

	NVSDK_NGX_Result res = NGX_D3D11_EVALUATE_DLSS_EXT(st.ctx, st.dlssHandle, st.ngxParams, &ep);
	st.ctx->Flush();

	st.colorOut.mutex->ReleaseSync(0);
	st.motionIn.mutex->ReleaseSync(0);
	st.depthIn.mutex->ReleaseSync(0);
	st.colorIn.mutex->ReleaseSync(0);

	QueryPerformanceCounter(&t1);
	shm->evalMs    = (float)((double)(t1.QuadPart - t0.QuadPart) * invQpcMs);
	shm->ngxResult = (uint32_t)res;
	shm->result    = NVSDK_NGX_SUCCEED(res) ? 0 : -35;
	if (shm->result != 0) {
		snprintf(shm->statusMsg, sizeof(shm->statusMsg), "EVALUATE_DLSS_EXT failed (0x%08X)", (unsigned)res);
	}
	return shm->result == 0;
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
	// Parse command line: ModernDisplayDLSS64.exe <baseName>
	int argc = 0;
	LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
	if (!argv || argc < 2) {
		if (argv) LocalFree(argv);
		return 1;
	}
	std::wstring baseName = argv[1];
	LocalFree(argv);

	std::wstring shmName  = baseName + L"_shm";
	std::wstring workName = baseName + L"_work";
	std::wstring doneName = baseName + L"_done";

	HANDLE hMap = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, shmName.c_str());
	HANDLE evWork = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, workName.c_str());
	HANDLE evDone = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, doneName.c_str());
	if (!hMap || !evWork || !evDone) {
		if (hMap) CloseHandle(hMap);
		if (evWork) CloseHandle(evWork);
		if (evDone) CloseHandle(evDone);
		return 2;
	}

	auto *shm = reinterpret_cast<DlssSharedMem *>(MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(DlssSharedMem)));
	if (!shm || shm->magic != kDlssIpcMagic || shm->version != kDlssIpcVersion) {
		if (shm) UnmapViewOfFile(shm);
		CloseHandle(hMap); CloseHandle(evWork); CloseHandle(evDone);
		return 3;
	}

	// Open parent process handle so we exit immediately if gta_sa.exe terminates unexpectedly
	HANDLE hParent = shm->parentPid ? OpenProcess(SYNCHRONIZE, FALSE, shm->parentPid) : nullptr;
	SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);

	LARGE_INTEGER freq = {};
	QueryPerformanceFrequency(&freq);
	const double invQpcMs = freq.QuadPart ? (1000.0 / (double)freq.QuadPart) : 0.0;

	WorkerState st = {};
	uint32_t initNgxRes = 0;
	const bool ok = InitD3D11AndNgx(st, shm, shm->statusMsg, sizeof(shm->statusMsg), initNgxRes);
	shm->ngxResult = initNgxRes;
	shm->result    = ok ? 0 : -10;
	shm->ready     = ok ? 1u : 0u;
	SetEvent(evDone);

	if (ok) {
		HANDLE waitHandles[2] = { evWork, hParent };
		const DWORD waitCount = hParent ? 2u : 1u;
		bool running = true;
		while (running) {
			DWORD w = WaitForMultipleObjects(waitCount, waitHandles, FALSE, INFINITE);
			if (w != WAIT_OBJECT_0) {
				// Parent exited or wait failed -> clean shutdown!
				break;
			}
			const uint32_t cmd = shm->cmd;
			switch (cmd) {
			case DLSS_CMD_CONFIGURE:
				ConfigureDlss(st, shm);
				break;
			case DLSS_CMD_EVAL:
				EvaluateDlss(st, shm, invQpcMs);
				break;
			case DLSS_CMD_RELEASE:
				st.ReleaseFeatureAndTextures();
				shm->result = 0;
				break;
			case DLSS_CMD_QUIT:
				shm->result = 0;
				running = false;
				break;
			default:
				shm->result = -1;
				break;
			}
			SetEvent(evDone);
		}
	}

	st.Shutdown();
	if (hParent) CloseHandle(hParent);
	UnmapViewOfFile(shm);
	CloseHandle(hMap);
	CloseHandle(evWork);
	CloseHandle(evDone);
	return ok ? 0 : 10;
}
