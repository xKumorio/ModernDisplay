// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
#include "dlss_bridge.h"
#include "../core/log.h"

#include <dxgi1_2.h>
#include <stdio.h>
#include <string.h>
#include <string>

namespace {

template <typename T>
inline void SafeRel(T *&p)
{
	if (p) { p->Release(); p = nullptr; }
}

bool FindSidecarExe(wchar_t *outPath, size_t cap)
{
	HMODULE hSelf = nullptr;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
	                   reinterpret_cast<LPCWSTR>(&FindSidecarExe), &hSelf);
	wchar_t modPath[MAX_PATH] = {};
	if (!GetModuleFileNameW(hSelf, modPath, MAX_PATH)) return false;

	std::wstring dir(modPath);
	size_t slash = dir.find_last_of(L"\\/");
	if (slash != std::wstring::npos) dir.resize(slash);

	// Check same directory as ModernDisplay.asi, then ModernDisplay\ subfolder, then parent (GTA root)
	std::wstring candidates[3] = {
		dir + L"\\ModernDisplayDLSS64.exe",
		dir + L"\\ModernDisplay\\ModernDisplayDLSS64.exe",
		dir + L"\\..\\ModernDisplayDLSS64.exe",
	};
	for (const auto &c : candidates) {
		DWORD attr = GetFileAttributesW(c.c_str());
		if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
			wcsncpy_s(outPath, cap, c.c_str(), _TRUNCATE);
			return true;
		}
	}
	return false;
}

bool CreateSharedTex(ID3D11Device *dev, UINT w, UINT h, DXGI_FORMAT fmt, UINT bindFlags,
                     bool needRtv, bool needSrv,
                     ID3D11Texture2D *&outTex, ID3D11RenderTargetView *&outRtv,
                     ID3D11ShaderResourceView *&outSrv, IDXGIKeyedMutex *&outMutex, HANDLE &outNt)
{
	D3D11_TEXTURE2D_DESC td = {};
	td.Width = w;
	td.Height = h;
	td.MipLevels = 1;
	td.ArraySize = 1;
	td.Format = fmt;
	td.SampleDesc.Count = 1;
	td.Usage = D3D11_USAGE_DEFAULT;
	td.BindFlags = bindFlags;
	td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

	if (FAILED(dev->CreateTexture2D(&td, nullptr, &outTex)) || !outTex) return false;
	if (needRtv && (FAILED(dev->CreateRenderTargetView(outTex, nullptr, &outRtv)) || !outRtv)) return false;
	if (needSrv && (FAILED(dev->CreateShaderResourceView(outTex, nullptr, &outSrv)) || !outSrv)) return false;
	if (FAILED(outTex->QueryInterface(__uuidof(IDXGIKeyedMutex), (void **)&outMutex)) || !outMutex) return false;

	IDXGIResource1 *res1 = nullptr;
	if (FAILED(outTex->QueryInterface(__uuidof(IDXGIResource1), (void **)&res1)) || !res1) return false;
	HRESULT hr = res1->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &outNt);
	res1->Release();
	return SUCCEEDED(hr) && outNt != nullptr;
}

} // namespace

void DlssBridge::SharedRes::Release()
{
	if (ntHandle) { CloseHandle(ntHandle); ntHandle = nullptr; }
	SafeRel(mutex);
	SafeRel(srv);
	SafeRel(rtv);
	SafeRel(tex);
}

void DlssBridge::ReleaseSharedResources()
{
	if (m_holdingKey0) {
		if (m_colorIn.mutex)  m_colorIn.mutex->ReleaseSync(0);
		if (m_depthIn.mutex)  m_depthIn.mutex->ReleaseSync(0);
		if (m_motionIn.mutex) m_motionIn.mutex->ReleaseSync(0);
		if (m_colorOut.mutex) m_colorOut.mutex->ReleaseSync(0);
		m_holdingKey0 = false;
	}
	m_colorIn.Release();
	m_depthIn.Release();
	m_motionIn.Release();
	m_colorOut.Release();
	m_configured = false;
	m_mode = 0;
	m_renderW = m_renderH = m_outputW = m_outputH = 0;
}

bool DlssBridge::SendCommand(uint32_t cmd, DWORD timeoutMs)
{
	if (!m_shm || !m_evWork || !m_evDone || !m_hProc) return false;
	m_shm->cmd = cmd;
	m_shm->result = -999;
	ResetEvent(m_evDone);
	SetEvent(m_evWork);
	HANDLE waits[2] = { m_evDone, m_hProc };
	DWORD w = WaitForMultipleObjects(2, waits, FALSE, timeoutMs);
	if (w != WAIT_OBJECT_0) {
		Log("DLSS: sidecar command %u failed (wait=%lu)", cmd, w);
		return false;
	}
	return m_shm->result == 0;
}

bool DlssBridge::LaunchWorker(const LUID &adapterLuid)
{
	if (m_workerReady && m_hProc) {
		if (WaitForSingleObject(m_hProc, 0) == WAIT_TIMEOUT)
			return true;
		Shutdown();
	}

	wchar_t exePath[MAX_PATH] = {};
	if (!FindSidecarExe(exePath, ARRAYSIZE(exePath))) {
		m_permanentlyUnavailable = true;
		if (!m_loggedUnavailable) {
			m_loggedUnavailable = true;
			Log("DLAA: ModernDisplayDLSS64.exe not found - disabling hardware DLAA");
		}
		return false;
	}

	static volatile LONG s_seq = 0;
	const LONG seq = InterlockedIncrement(&s_seq);
	wchar_t baseName[96] = {};
	swprintf_s(baseName, L"Local\\MD_DLSS_%lu_%ld", GetCurrentProcessId(), seq);

	std::wstring shmName  = std::wstring(baseName) + L"_shm";
	std::wstring workName = std::wstring(baseName) + L"_work";
	std::wstring doneName = std::wstring(baseName) + L"_done";

	m_hMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(DlssSharedMem), shmName.c_str());
	m_evWork = CreateEventW(nullptr, FALSE, FALSE, workName.c_str());
	m_evDone = CreateEventW(nullptr, FALSE, FALSE, doneName.c_str());
	if (!m_hMap || !m_evWork || !m_evDone) {
		Shutdown();
		return false;
	}

	m_shm = reinterpret_cast<DlssSharedMem *>(MapViewOfFile(m_hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(DlssSharedMem)));
	if (!m_shm) {
		Shutdown();
		return false;
	}
	memset(m_shm, 0, sizeof(DlssSharedMem));
	m_shm->magic           = kDlssIpcMagic;
	m_shm->version         = kDlssIpcVersion;
	m_shm->parentPid       = GetCurrentProcessId();
	m_shm->adapterLuidLow  = (uint32_t)adapterLuid.LowPart;
	m_shm->adapterLuidHigh = (int32_t)adapterLuid.HighPart;

	std::wstring cmdLine = L"\"" + std::wstring(exePath) + L"\" " + baseName;
	std::wstring workDir(exePath);
	size_t slash = workDir.find_last_of(L"\\/");
	if (slash != std::wstring::npos) workDir.resize(slash);

	STARTUPINFOW si = {};
	si.cb = sizeof(si);
	si.dwFlags = STARTF_USESHOWWINDOW;
	si.wShowWindow = SW_HIDE;
	PROCESS_INFORMATION pi = {};
	if (!CreateProcessW(exePath, cmdLine.data(), nullptr, nullptr, FALSE,
	                    CREATE_NO_WINDOW, nullptr, workDir.c_str(), &si, &pi)) {
		DWORD err = GetLastError();
		Log("DLAA: CreateProcess(ModernDisplayDLSS64.exe) failed (err=%lu) - disabling hardware DLAA", err);
		m_permanentlyUnavailable = true;
		Shutdown();
		return false;
	}
	CloseHandle(pi.hThread);
	m_hProc = pi.hProcess;

	HANDLE waits[2] = { m_evDone, m_hProc };
	DWORD w = WaitForMultipleObjects(2, waits, FALSE, 8000);
	if (w != WAIT_OBJECT_0 || m_shm->ready == 0 || m_shm->result != 0) {
		strncpy_s(m_status, m_shm->statusMsg, _TRUNCATE);
		Log("DLAA: Hardware NGX unavailable (%s, res=%d, ngx=0x%08X) - disabling hardware DLAA",
		    m_status[0] ? m_status : "timeout", m_shm->result, m_shm->ngxResult);
		m_permanentlyUnavailable = true;
		Shutdown();
		return false;
	}

	m_workerReady = true;
	strncpy_s(m_status, m_shm->statusMsg, _TRUNCATE);
	Log("DLSS: x64 sidecar ready (%s)", m_status);
	return true;
}

bool DlssBridge::CreateSharedResources(ID3D11Device *dev, UINT renderW, UINT renderH, UINT outputW, UINT outputH)
{
	ReleaseSharedResources();
	if (!dev || renderW < 64 || renderH < 32 || outputW < 64 || outputH < 32) return false;

	if (!CreateSharedTex(dev, renderW, renderH, DXGI_FORMAT_R8G8B8A8_UNORM,
	                     D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
	                     true, false, m_colorIn.tex, m_colorIn.rtv, m_colorIn.srv, m_colorIn.mutex, m_colorIn.ntHandle) ||
	    !CreateSharedTex(dev, renderW, renderH, DXGI_FORMAT_R32_FLOAT,
	                     D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
	                     true, false, m_depthIn.tex, m_depthIn.rtv, m_depthIn.srv, m_depthIn.mutex, m_depthIn.ntHandle) ||
	    !CreateSharedTex(dev, renderW, renderH, DXGI_FORMAT_R16G16_FLOAT,
	                     D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
	                     true, false, m_motionIn.tex, m_motionIn.rtv, m_motionIn.srv, m_motionIn.mutex, m_motionIn.ntHandle) ||
	    !CreateSharedTex(dev, outputW, outputH, DXGI_FORMAT_R8G8B8A8_UNORM,
	                     D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE,
	                     false, true, m_colorOut.tex, m_colorOut.rtv, m_colorOut.srv, m_colorOut.mutex, m_colorOut.ntHandle)) {
		ReleaseSharedResources();
		return false;
	}
	return true;
}

bool DlssBridge::EnsureReady(ID3D11Device *dev, const LUID &adapterLuid, uint32_t mode,
                             UINT renderW, UINT renderH, UINT outputW, UINT outputH)
{
	if (m_permanentlyUnavailable || !dev || mode == DLSS_MODE_OFF) return false;
	if (m_configured && m_workerReady && m_mode == mode &&
	    m_renderW == renderW && m_renderH == renderH &&
	    m_outputW == outputW && m_outputH == outputH) {
		return true;
	}

	if (!LaunchWorker(adapterLuid)) return false;

	// Ask worker to release any prior feature/handles before recreating
	if (m_configured) {
		SendCommand(DLSS_CMD_RELEASE, 3000);
	}
	ReleaseSharedResources();

	if (!CreateSharedResources(dev, renderW, renderH, outputW, outputH)) {
		Log("DLSS: CreateSharedResources(%ux%u -> %ux%u) failed", renderW, renderH, outputW, outputH);
		m_permanentlyUnavailable = true;
		return false;
	}

	auto dupToWorker = [&](HANDLE hLocal) -> uint64_t {
		HANDLE hRemote = nullptr;
		if (!DuplicateHandle(GetCurrentProcess(), hLocal, m_hProc, &hRemote, 0, FALSE, DUPLICATE_SAME_ACCESS))
			return 0;
		return (uint64_t)(uintptr_t)hRemote;
	};

	m_shm->mode      = mode;
	m_shm->renderW   = renderW;
	m_shm->renderH   = renderH;
	m_shm->outputW   = outputW;
	m_shm->outputH   = outputH;
	m_shm->flags     = 0;
	m_shm->hColorIn  = dupToWorker(m_colorIn.ntHandle);
	m_shm->hDepthIn  = dupToWorker(m_depthIn.ntHandle);
	m_shm->hMotionIn = dupToWorker(m_motionIn.ntHandle);
	m_shm->hColorOut = dupToWorker(m_colorOut.ntHandle);

	if (!m_shm->hColorIn || !m_shm->hDepthIn || !m_shm->hMotionIn || !m_shm->hColorOut ||
	    !SendCommand(DLSS_CMD_CONFIGURE, 6000)) {
		strncpy_s(m_status, m_shm->statusMsg, _TRUNCATE);
		Log("DLAA: Configure failed (%s, res=%d, ngx=0x%08X) - disabling hardware DLAA",
		    m_status, m_shm->result, m_shm->ngxResult);
		ReleaseSharedResources();
		m_permanentlyUnavailable = true;
		return false;
	}

	m_configured = true;
	m_mode       = mode;
	m_renderW    = renderW;
	m_renderH    = renderH;
	m_outputW    = outputW;
	m_outputH    = outputH;
	strncpy_s(m_status, m_shm->statusMsg, _TRUNCATE);
	Log("DLSS: %s", m_status);
	return true;
}

bool DlssBridge::BeginInputs(ID3D11RenderTargetView *&outColorRtv,
                             ID3D11RenderTargetView *&outMotionRtv,
                             ID3D11RenderTargetView *&outDepthRtv)
{
	if (!m_configured || !m_colorIn.mutex || !m_depthIn.mutex || !m_motionIn.mutex || !m_colorOut.mutex)
		return false;

	if (!m_holdingKey0) {
		const DWORD kTimeout = 2000;
		if (FAILED(m_colorIn.mutex->AcquireSync(0, kTimeout))) return false;
		if (FAILED(m_depthIn.mutex->AcquireSync(0, kTimeout))) { m_colorIn.mutex->ReleaseSync(0); return false; }
		if (FAILED(m_motionIn.mutex->AcquireSync(0, kTimeout))) { m_depthIn.mutex->ReleaseSync(0); m_colorIn.mutex->ReleaseSync(0); return false; }
		if (FAILED(m_colorOut.mutex->AcquireSync(0, kTimeout))) { m_motionIn.mutex->ReleaseSync(0); m_depthIn.mutex->ReleaseSync(0); m_colorIn.mutex->ReleaseSync(0); return false; }
		m_holdingKey0 = true;
	}

	outColorRtv  = m_colorIn.rtv;
	outMotionRtv = m_motionIn.rtv;
	outDepthRtv  = m_depthIn.rtv;
	return true;
}

ID3D11ShaderResourceView *DlssBridge::Evaluate(ID3D11DeviceContext *ctx, float jitterX, float jitterY,
                                               float frameDeltaMs, bool resetHistory, uint64_t frameIdx)
{
	if (!m_configured || !m_holdingKey0 || !ctx || !m_shm) return nullptr;

	// Ensure no RTVs/SRVs hold our shared textures before handing ownership (key 1) to x64 sidecar
	ID3D11RenderTargetView *nullRtvs[4] = {};
	ID3D11ShaderResourceView *nullSrvs[4] = {};
	ctx->OMSetRenderTargets(4, nullRtvs, nullptr);
	ctx->PSSetShaderResources(0, 4, nullSrvs);

	m_colorIn.mutex->ReleaseSync(1);
	m_depthIn.mutex->ReleaseSync(1);
	m_motionIn.mutex->ReleaseSync(1);
	m_colorOut.mutex->ReleaseSync(1);
	m_holdingKey0 = false;
	ctx->Flush();

	m_shm->jitterX      = jitterX;
	m_shm->jitterY      = jitterY;
	m_shm->frameDeltaMs = frameDeltaMs;
	m_shm->resetHistory = resetHistory ? 1u : 0u;
	m_shm->frameIndex   = frameIdx;

	if (!SendCommand(DLSS_CMD_EVAL, 2500)) {
		strncpy_s(m_status, m_shm->statusMsg, _TRUNCATE);
		Log("DLSS: Evaluate failed (%s, res=%d, ngx=0x%08X) - disabling DLSS",
		    m_status, m_shm->result, m_shm->ngxResult);
		m_permanentlyUnavailable = true;
		ReleaseSession();
		return nullptr;
	}
	m_lastEvalMs = m_shm->evalMs;

	const DWORD kTimeout = 2000;
	if (FAILED(m_colorIn.mutex->AcquireSync(0, kTimeout)) ||
	    FAILED(m_depthIn.mutex->AcquireSync(0, kTimeout)) ||
	    FAILED(m_motionIn.mutex->AcquireSync(0, kTimeout)) ||
	    FAILED(m_colorOut.mutex->AcquireSync(0, kTimeout))) {
		Log("DLSS: AcquireSync(0) after Eval failed");
		m_permanentlyUnavailable = true;
		ReleaseSession();
		return nullptr;
	}
	m_holdingKey0 = true;
	return m_colorOut.srv;
}

void DlssBridge::ReleaseSession()
{
	if (m_configured && m_workerReady) {
		SendCommand(DLSS_CMD_RELEASE, 2000);
	}
	ReleaseSharedResources();
}

void DlssBridge::Shutdown()
{
	if (m_workerReady && m_hProc && m_shm) {
		SendCommand(DLSS_CMD_QUIT, 2000);
		WaitForSingleObject(m_hProc, 1500);
	}
	ReleaseSharedResources();
	if (m_hProc) { CloseHandle(m_hProc); m_hProc = nullptr; }
	if (m_shm) { UnmapViewOfFile(m_shm); m_shm = nullptr; }
	if (m_evDone) { CloseHandle(m_evDone); m_evDone = nullptr; }
	if (m_evWork) { CloseHandle(m_evWork); m_evWork = nullptr; }
	if (m_hMap) { CloseHandle(m_hMap); m_hMap = nullptr; }
	m_workerReady = false;
}
