// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// Zero-copy x86 <-> x64 IPC contract for hardware NVIDIA DLSS Super Resolution & DLAA sidecar.
#pragma once

#include <stdint.h>

static constexpr uint32_t kDlssIpcMagic   = 0x4D444C53u; // 'MDLS'
static constexpr uint32_t kDlssIpcVersion = 1u;

enum DlssIpcCmd : uint32_t {
	DLSS_CMD_NONE      = 0,
	DLSS_CMD_CONFIGURE = 1, // Open shared NT texture handles & create NGX DLSS feature
	DLSS_CMD_EVAL      = 2, // Evaluate 1 frame via RTX Tensor Cores (KeyedMutex 1 -> 0)
	DLSS_CMD_RELEASE   = 3, // Release current DLSS feature & shared textures (e.g. before resize)
	DLSS_CMD_QUIT      = 4, // Shut down NGX and exit worker cleanly
};

enum DlssQualityMode : uint32_t {
	DLSS_MODE_OFF         = 0,
	DLSS_MODE_DLAA        = 1,
	DLSS_MODE_QUALITY     = 2,
	DLSS_MODE_BALANCED    = 3,
	DLSS_MODE_PERFORMANCE = 4,
};

#pragma pack(push, 8)
struct DlssSharedMem {
	uint32_t magic;
	uint32_t version;
	uint32_t parentPid;
	uint32_t cmd;

	// Adapter LUID so x64 worker opens the exact same GPU as ModernDisplay.asi
	uint32_t adapterLuidLow;
	int32_t  adapterLuidHigh;

	// Configure parameters
	uint32_t mode;          // DlssQualityMode (1..4)
	uint32_t renderW;
	uint32_t renderH;
	uint32_t outputW;
	uint32_t outputH;
	uint32_t flags;         // reserved (0 = LDR sRGB, non-inverted depth, low-res unjittered MVs)

	// Duplicated DXGI NT handles (valid in ModernDisplayDLSS64.exe process handle table)
	uint64_t hColorIn;
	uint64_t hDepthIn;
	uint64_t hMotionIn;
	uint64_t hColorOut;

	// Per-frame Eval parameters
	float    jitterX;
	float    jitterY;
	float    frameDeltaMs;
	uint32_t resetHistory;
	uint64_t frameIndex;

	// Worker response
	int32_t  result;        // 0 = OK, negative = error code
	uint32_t ngxResult;     // raw NVSDK_NGX_Result
	uint32_t activePreset;  // NVSDK_NGX_DLSS_Hint_Render_Preset enum value
	uint32_t vramMB;        // DLSS internal VRAM in MB
	float    evalMs;        // last CPU+GPU submit time in ms
	uint32_t ready;         // 1 once NGX initialized
	char     statusMsg[256];
};
#pragma pack(pop)

static_assert(sizeof(DlssSharedMem) == 384, "DlssSharedMem size must match identically between x86 and x64");
