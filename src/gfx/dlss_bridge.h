// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Zero-copy x86 client bridge to x64 hardware NVIDIA DLSS Super Resolution & DLAA sidecar (ModernDisplayDLSS64.exe).
#pragma once

#include <windows.h>
#include <d3d11_1.h>
#include <stdint.h>
#include "dlss_ipc.h"

class DlssBridge {
public:
	DlssBridge() = default;
	~DlssBridge() { Shutdown(); }

	DlssBridge(const DlssBridge &) = delete;
	DlssBridge &operator=(const DlssBridge &) = delete;

	// Lazily spawns ModernDisplayDLSS64.exe and configures zero-copy shared textures + NGX DLSS feature.
	// Returns true when hardware NVIDIA DLSS is ready for the requested mode & resolutions.
	bool EnsureReady(ID3D11Device *dev, const LUID &adapterLuid, uint32_t mode,
	                 UINT renderW, UINT renderH, UINT outputW, UINT outputH);

	// Acquires KeyedMutex key 0 on shared input/output textures and returns RTVs for ps_dlss_prep MRT pass.
	bool BeginInputs(ID3D11RenderTargetView *&outColorRtv,
	                 ID3D11RenderTargetView *&outMotionRtv,
	                 ID3D11RenderTargetView *&outDepthRtv);

	// Releases KeyedMutex key 1, runs Tensor-Core DLSS in x64 sidecar, reacquires key 0, returns output SRV!
	ID3D11ShaderResourceView *Evaluate(ID3D11DeviceContext *ctx, float jitterX, float jitterY,
	                                   float frameDeltaMs, bool resetHistory, uint64_t frameIdx);

	void ReleaseSession();
	void Shutdown();

	bool IsActive() const { return m_configured && m_workerReady && !m_permanentlyUnavailable; }
	bool IsUnavailable() const { return m_permanentlyUnavailable; }
	uint32_t ActiveMode() const { return m_mode; }
	UINT RenderW() const { return m_renderW; }
	UINT RenderH() const { return m_renderH; }
	UINT OutputW() const { return m_outputW; }
	UINT OutputH() const { return m_outputH; }
	float LastEvalMs() const { return m_lastEvalMs; }
	const char *Status() const { return m_status; }

private:
	struct SharedRes {
		ID3D11Texture2D          *tex   = nullptr;
		ID3D11RenderTargetView   *rtv   = nullptr;
		ID3D11ShaderResourceView *srv   = nullptr;
		IDXGIKeyedMutex          *mutex = nullptr;
		HANDLE                    ntHandle = nullptr;

		void Release();
	};

	bool LaunchWorker(const LUID &adapterLuid);
	bool CreateSharedResources(ID3D11Device *dev, UINT renderW, UINT renderH, UINT outputW, UINT outputH);
	void ReleaseSharedResources();
	bool SendCommand(uint32_t cmd, DWORD timeoutMs);

	HANDLE         m_hMap      = nullptr;
	HANDLE         m_evWork    = nullptr;
	HANDLE         m_evDone    = nullptr;
	HANDLE         m_hProc     = nullptr;
	DlssSharedMem *m_shm       = nullptr;

	SharedRes      m_colorIn;
	SharedRes      m_depthIn;
	SharedRes      m_motionIn;
	SharedRes      m_colorOut;

	bool           m_workerReady = false;
	bool           m_configured  = false;
	bool           m_holdingKey0 = false;
	bool           m_permanentlyUnavailable = false;
	bool           m_loggedUnavailable = false;
	uint32_t       m_mode    = 0;
	UINT           m_renderW = 0, m_renderH = 0;
	UINT           m_outputW = 0, m_outputH = 0;
	float          m_lastEvalMs = 0.0f;
	char           m_status[256] = {};
};
