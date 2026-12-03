// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
#include "samp.h"
#include "config.h"
#include "frame_pacer.h"
#include "log.h"
#include "profiler.h"
#include "../gfx/async_screenshot.h"
#include "../gfx/d3d9_proxy.h"
#include "../gfx/hiz_culler.h"
#include "../ui/settings_menu.h"

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {

struct SampOffsets {
	const char *name;
	DWORD entryPoint;
	DWORD netGame;
	DWORD chat;
	DWORD input;
	DWORD dialog;
	DWORD chatAddMessage;
	DWORD game;
	DWORD setCursorMode;
	int   netStateOff;
	int   netConnectedVal;
};

const SampOffsets kVersions[] = {
	{ "0.3.7-R1",   0x31DF13, 0x21A0F8, 0x21A0E4, 0x21A0E8, 0x21A0B8, 0x645A0, 0x21A10C, 0x9BD30, 0x3BD, 14 },
	{ "0.3.7-R2",   0x3195DD, 0x21A100, 0x21A0EC, 0x21A0F0, 0x21A0C0, 0x64670, 0x21A114, 0x9BDD0, 0x3B9, 14 },
	{ "0.3.7-R3-1", 0x0CC4D0, 0x26E8DC, 0x26E8C8, 0x26E8CC, 0x26E898, 0x679F0, 0x26E8F4, 0x9FFE0, 0x3CD,  5 },
	{ "0.3.7-R4",   0x0CBCB0, 0x26EA0C, 0x26E9F8, 0x26E9FC, 0x26E9C8, 0x68130, 0x26EA24, 0xA0720, 0x3CD,  5 },
	{ "0.3.7-R5-1", 0x0CBC90, 0x26EB94, 0x26EB80, 0x26EB84, 0x26EB50, 0x68170, 0x26EBAC, 0xA06F0, 0x3CD,  5 },
	{ "0.3.DL-R1",  0x0FDB60, 0x2ACA24, 0x2ACA10, 0x2ACA14, 0x2AC9E0, 0x67BE0, 0x2ACA3C, 0xA0530, 0x3CD,  5 },
};

typedef void(__cdecl *SampCmdProc_t)(const char *params);
typedef void(__thiscall *SampAddCmd_t)(void *pInput, const char *name, SampCmdProc_t fn);

BYTE              *g_base = nullptr;
const SampOffsets *g_ver = nullptr;
SampAddCmd_t       g_fnAddCmd = nullptr;
bool               g_checked = false;
bool               g_cmdRegistered = false;
DWORD              g_startTick = 0;
DWORD              g_lastCheckTick = 0;
bool               g_greeted = false;
DWORD              g_connectedAt = 0;

bool SafeReadPtr(const void *addr, void **out)
{
	__try {
		*out = *(void *const *)addr;
		return true;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		*out = nullptr;
		return false;
	}
}

bool SafeReadInt(const void *addr, int *out)
{
	__try {
		*out = *(const int *)addr;
		return true;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		*out = 0;
		return false;
	}
}

void ChatMsg(const char *msg)
{
	if (!g_base || !g_ver || !msg) return;
	void *chat = nullptr;
	if (!SafeReadPtr(g_base + g_ver->chat, &chat) || !chat) return;

	char cp1251[512];
	const char *outMsg = msg;
	bool hasNonAscii = false;
	for (const unsigned char *s = (const unsigned char *)msg; *s; ++s) {
		if (*s >= 0x80) { hasNonAscii = true; break; }
	}
	if (hasNonAscii) {
		wchar_t wide[512];
		int wn = MultiByteToWideChar(CP_UTF8, 0, msg, -1, wide, (int)(sizeof(wide) / sizeof(wide[0])));
		if (wn > 0) {
			int cn = WideCharToMultiByte(1251, 0, wide, wn, cp1251, (int)sizeof(cp1251), nullptr, nullptr);
			if (cn > 0) outMsg = cp1251;
		}
	}

	__try {
		auto addMsg = (void(__thiscall *)(void *, DWORD, const char *))(g_base + g_ver->chatAddMessage);
		addMsg(chat, 0xFFFFFFFF, outMsg);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
	}
}

void ChatPrintf(const char *fmt, ...)
{
	char buf[320];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	ChatMsg(buf);
}

SampAddCmd_t FindAddCommandFn(BYTE *base)
{
	__try {
		auto *dos = (IMAGE_DOS_HEADER *)base;
		if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
		auto *nt = (IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
		if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;

		static const BYTE kSig[] = { 0x57, 0x8B, 0xB9, 0xDC, 0x14, 0x00, 0x00, 0x81, 0xFF, 0x90, 0x00, 0x00, 0x00 };
		auto *sec = IMAGE_FIRST_SECTION(nt);
		for (WORD s = 0; s < nt->FileHeader.NumberOfSections; ++s, ++sec) {
			if (!(sec->Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
			DWORD len = sec->Misc.VirtualSize ? sec->Misc.VirtualSize : sec->SizeOfRawData;
			if (len < sizeof(kSig)) continue;
			const BYTE *p = base + sec->VirtualAddress;
			for (DWORD i = 0; i + sizeof(kSig) <= len; ++i) {
				if (memcmp(p + i, kSig, sizeof(kSig)) == 0)
					return (SampAddCmd_t)(p + i);
			}
		}
	} __except (EXCEPTION_EXECUTE_HANDLER) {
	}
	return nullptr;
}

void __cdecl CmdModernDisplay(const char *params)
{
	const char *p = params ? params : "";
	while (*p == ' ' || *p == '\t') ++p;

	if (!*p) {
		DisplayTelemetry t = GetDisplayTelemetry();
		char fpsStr[16];
		FormatFpsLimit(g_cfg.fpsLimit, fpsStr, sizeof(fpsStr));
		ChatPrintf("{FF6EC7}<" MD_NAME " v" MD_VERSION "> {FFFFFF}FPS: {A8FFB0}%.0f {FFFFFF}| Lat: {A8FFB0}%.1fms {CCCCCC}(GPU %.1f | Q %.1f) {FFFFFF}| iFlip: {A8FFB0}%s {FFFFFF}| %s: {FF6EC7}%s%s {FFFFFF}| Cap: {A8FFB0}%s",
			t.fps, t.pcLatMs, t.gpuMs, t.osQueueMs, t.iFlip ? "ON" : "OFF",
			t.lowLatBackend ? t.lowLatBackend : "LowLat",
			ReflexModeName(g_cfg.reflex), t.gameSleep ? "+Sleep" : "", fpsStr);
		ChatPrintf("{CCCCCC}Render {FFFFFF}%ux%u {CCCCCC}-> output {FFFFFF}%ux%u @ %uHz {CCCCCC}| Backend {FFFFFF}%s {CCCCCC}| Gfx {A8FFB0}%s {CCCCCC}| VSync {FFFFFF}%s",
		           t.gameW, t.gameH, t.swapW, t.swapH, t.refreshHz, RenderBackendName(g_cfg.backend),
		           g_cfg.trilogyEnabled ? "ON" : "OFF", g_cfg.vsync ? "ON" : "OFF");
		ChatMsg("{CCCCCC}/md {FFFFFF}on | off | fps | bgfps | reflex | async | vsync | native | cache | managed | hiz | shot | scale | hud | windowed | uifix | backend | lang | prof");
		return;
	}

	char cmd[32] = {}, arg[32] = {}, arg2[32] = {};
	sscanf_s(p, "%31s %31s %31s", cmd, (unsigned)sizeof(cmd), arg, (unsigned)sizeof(arg), arg2, (unsigned)sizeof(arg2));

	auto ParseBoolArg = [](const char *s, bool cur) -> bool {
		if (!s || !s[0]) return !cur;
		if (_stricmp(s, "on") == 0 || _stricmp(s, "true") == 0 || _stricmp(s, "yes") == 0) return true;
		if (_stricmp(s, "off") == 0 || _stricmp(s, "false") == 0 || _stricmp(s, "no") == 0) return false;
		return atoi(s) != 0;
	};

	if (_stricmp(cmd, "on") == 0 || strcmp(cmd, "1") == 0) {
		g_cfg.trilogyEnabled = true;
		ConfigNotifyChanged();
		ConfigSave();
		ChatMsg(MdTr("{FF6EC7}<" MD_NAME "> {FFFFFF}Кастомная графика: {A8FFB0}ВКЛ {CCCCCC}(Trilogy Remaster)",
		             "{FF6EC7}<" MD_NAME "> {FFFFFF}Custom graphics: {A8FFB0}ON {CCCCCC}(Trilogy Remaster)"));
	} else if (_stricmp(cmd, "off") == 0 || strcmp(cmd, "0") == 0) {
		g_cfg.trilogyEnabled = false;
		ConfigNotifyChanged();
		ConfigSave();
		ChatMsg(MdTr("{FF6EC7}<" MD_NAME "> {FFFFFF}Кастомная графика: {FF9E9E}ВЫКЛ {CCCCCC}(оптимизации остались включены)",
		             "{FF6EC7}<" MD_NAME "> {FFFFFF}Custom graphics: {FF9E9E}OFF {CCCCCC}(optimizations kept active)"));
	} else if (_stricmp(cmd, "fps") == 0 || _stricmp(cmd, "limit") == 0 || _stricmp(cmd, "cap") == 0) {
		if (!arg[0]) {
			g_cfg.fpsLimit = (g_cfg.fpsLimit == 0) ? -1 : 0;
		} else if (_stricmp(arg, "auto") == 0 || _stricmp(arg, "vrr") == 0) {
			g_cfg.fpsLimit = -1;
		} else if (_stricmp(arg, "off") == 0) {
			g_cfg.fpsLimit = 0;
		} else {
			int n = atoi(arg);
			if (n <= 0) g_cfg.fpsLimit = 0;
			else g_cfg.fpsLimit = (n < 20) ? 20 : ((n > 1000) ? 1000 : n);
		}
		ConfigNotifyChanged();
		ConfigSave();
		if (g_cfg.fpsLimit < 0) {
			DisplayTelemetry t = GetDisplayTelemetry();
			UINT hz = t.refreshHz ? t.refreshHz : 60;
			UINT eff = g_cfg.vsync ? hz : static_cast<UINT>(PresentationFpsLimit(hz, false));
			ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}FPS Limit: {A8FFB0}AUTO (%u FPS @ %uHz%s)",
			           eff, hz, g_cfg.vsync ? " VSync" : "");
		} else if (g_cfg.fpsLimit == 0) {
			ChatMsg(MdTr("{FF6EC7}<" MD_NAME "> {FFFFFF}FPS Limit: {A8FFB0}OFF (без лимита)",
			             "{FF6EC7}<" MD_NAME "> {FFFFFF}FPS Limit: {A8FFB0}OFF (uncapped)"));
		} else {
			ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}FPS Limit: {A8FFB0}%d FPS", g_cfg.fpsLimit);
		}
	} else if (_stricmp(cmd, "bgfps") == 0 || _stricmp(cmd, "bg") == 0) {
		if (!arg[0]) {
			g_cfg.bgFpsLimit = (g_cfg.bgFpsLimit > 0) ? 0 : 30;
		} else {
			int n = atoi(arg);
			g_cfg.bgFpsLimit = (n <= 0) ? 0 : ((n < 10) ? 10 : ((n > 240) ? 240 : n));
		}
		ConfigNotifyChanged();
		ConfigSave();
		if (g_cfg.bgFpsLimit == 0)
			ChatMsg("{FF6EC7}<" MD_NAME "> {FFFFFF}Background FPS Limit: {A8FFB0}OFF");
		else
			ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Background FPS Limit: {A8FFB0}%d FPS", g_cfg.bgFpsLimit);
	} else if (_stricmp(cmd, "reflex") == 0) {
		if (!arg[0]) {
			g_cfg.reflex = (g_cfg.reflex == ReflexMode::Off) ? ReflexMode::On :
			               (g_cfg.reflex == ReflexMode::On ? ReflexMode::Boost : ReflexMode::Off);
		} else if (_stricmp(arg, "off") == 0 || strcmp(arg, "0") == 0) g_cfg.reflex = ReflexMode::Off;
		else if (_stricmp(arg, "on") == 0 || strcmp(arg, "1") == 0)    g_cfg.reflex = ReflexMode::On;
		else g_cfg.reflex = ReflexMode::Boost;
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Low-Latency: {A8FFB0}%s", ReflexModeName(g_cfg.reflex));
	} else if (_stricmp(cmd, "async") == 0) {
		g_cfg.asyncPresent = ParseBoolArg(arg, g_cfg.asyncPresent);
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Async Present: {A8FFB0}%s", g_cfg.asyncPresent ? "ON" : "OFF");
	} else if (_stricmp(cmd, "vsync") == 0) {
		g_cfg.vsync = ParseBoolArg(arg, g_cfg.vsync);
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}VSync: {A8FFB0}%s", g_cfg.vsync ? "ON" : "OFF");
	} else if (_stricmp(cmd, "native") == 0) {
		g_cfg.nativeResolution = ParseBoolArg(arg, g_cfg.nativeResolution);
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Native Resolution: {A8FFB0}%s", g_cfg.nativeResolution ? "ON" : "OFF");
	} else if (_stricmp(cmd, "cache") == 0) {
		g_cfg.stateCache = ParseBoolArg(arg, g_cfg.stateCache);
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}SSE2 State Cache: {A8FFB0}%s", g_cfg.stateCache ? "ON" : "OFF");
	} else if (_stricmp(cmd, "managed") == 0) {
		g_cfg.smartManaged = ParseBoolArg(arg, g_cfg.smartManaged);
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Smart Managed: {A8FFB0}%s", g_cfg.smartManaged ? "ON" : "OFF");
	} else if (_stricmp(cmd, "hiz") == 0) {
		if (_stricmp(arg, "stats") == 0) {
			HiZStats hs = HiZGetStats();
			ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Hi-Z: %s | tested=%llu culled=%llu (%.1f%%)",
			           g_cfg.hizCull ? "ON" : "OFF",
			           (unsigned long long)hs.testedTotal, (unsigned long long)hs.culledTotal,
			           hs.testedTotal ? (100.0 * (double)hs.culledTotal / (double)hs.testedTotal) : 0.0);
			return;
		}
		g_cfg.hizCull = ParseBoolArg(arg, g_cfg.hizCull);
		if (!g_cfg.hizCull) HiZInvalidate();
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Hi-Z Culling: {A8FFB0}%s", g_cfg.hizCull ? "ON" : "OFF");
	} else if (_stricmp(cmd, "shot") == 0 || _stricmp(cmd, "f8") == 0) {
		g_cfg.asyncScreenshot = ParseBoolArg(arg, g_cfg.asyncScreenshot);
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Async F8 Screenshot: {A8FFB0}%s", g_cfg.asyncScreenshot ? "ON" : "OFF");
	} else if (_stricmp(cmd, "scale") == 0 || _stricmp(cmd, "scaling") == 0) {
		if (!arg[0]) {
			g_cfg.scaling = (g_cfg.scaling == ScalingMode::Stretch) ? ScalingMode::Aspect :
			                (g_cfg.scaling == ScalingMode::Aspect ? ScalingMode::Integer : ScalingMode::Stretch);
		} else if (_stricmp(arg, "aspect") == 0) g_cfg.scaling = ScalingMode::Aspect;
		else if (_stricmp(arg, "integer") == 0 || _stricmp(arg, "int") == 0) g_cfg.scaling = ScalingMode::Integer;
		else g_cfg.scaling = ScalingMode::Stretch;
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Scaling: {A8FFB0}%s", ScalingModeName(g_cfg.scaling));
	} else if (_stricmp(cmd, "hud") == 0 || _stricmp(cmd, "overlay") == 0) {
		g_cfg.overlay = ParseBoolArg(arg, g_cfg.overlay);
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Telemetry HUD: {A8FFB0}%s", g_cfg.overlay ? "ON" : "OFF");
	} else if (_stricmp(cmd, "windowed") == 0 || _stricmp(cmd, "win") == 0) {
		g_cfg.forceWindowed = ParseBoolArg(arg, g_cfg.forceWindowed);
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Windowed on launch: {A8FFB0}%s", g_cfg.forceWindowed ? "ON" : "OFF");
	} else if (_stricmp(cmd, "uifix") == 0) {
		g_cfg.windowUiFix = ParseBoolArg(arg, g_cfg.windowUiFix);
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Window UI Fix: {A8FFB0}%s", g_cfg.windowUiFix ? "ON" : "OFF");
	} else if (_stricmp(cmd, "lang") == 0 || _stricmp(cmd, "language") == 0) {
		if (_stricmp(arg, "en") == 0 || _stricmp(arg, "english") == 0 || strcmp(arg, "1") == 0) g_cfg.english = true;
		else if (_stricmp(arg, "ru") == 0 || _stricmp(arg, "russian") == 0 || strcmp(arg, "0") == 0) g_cfg.english = false;
		else g_cfg.english = !g_cfg.english;
		ConfigSave();
		ChatMsg(g_cfg.english
			? "{FF6EC7}<" MD_NAME "> {FFFFFF}Language: {A8FFB0}English"
			: "{FF6EC7}<" MD_NAME "> {FFFFFF}Язык: {A8FFB0}Русский");
	} else if (_stricmp(cmd, "backend") == 0 || _stricmp(cmd, "renderer") == 0) {
		if (_stricmp(arg, "d3d9") == 0 || _stricmp(arg, "dx9") == 0 || strcmp(arg, "0") == 0) {
			g_cfg.backend = RenderBackend::D3D9;
			ConfigSave();
			ChatMsg("{FF6EC7}<" MD_NAME "> {FFFFFF}Backend: {A8FFB0}d3d9 {CCCCCC}(restart game)");
		} else if (_stricmp(arg, "d3d11") == 0 || _stricmp(arg, "dx11") == 0 || strcmp(arg, "1") == 0) {
			g_cfg.backend = RenderBackend::D3D11;
			ConfigSave();
			ChatMsg("{FF6EC7}<" MD_NAME "> {FFFFFF}Backend: {A8FFB0}d3d11 {CCCCCC}(restart game)");
		} else {
			ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Backend: {A8FFB0}%s {CCCCCC}(/md backend d3d11 | d3d9)",
			           RenderBackendName(g_cfg.backend));
		}
	} else if (_stricmp(cmd, "debug") == 0 || _stricmp(cmd, "dbg") == 0) {
		if (!arg[0] || _stricmp(arg, "dump") == 0 || _stricmp(arg, "info") == 0) {
			char c1[220] = {}, c2[220] = {}, c3[220] = {};
			ProfDumpDebugState(c1, sizeof(c1), c2, sizeof(c2), c3, sizeof(c3));
			ChatPrintf("{FF6EC7}<" MD_NAME " DBG> {FFFFFF}%s", c1);
			ChatPrintf("{CCCCCC}%s", c2);
			ChatPrintf("{CCCCCC}%s", c3);
			ChatMsg("{CCCCCC}/md debug {FFFFFF}sort <0|1> | inst <0|1> | batch <0|1> | 2d <0|1> | reset");
		} else if (_stricmp(arg, "sort") == 0) {
			g_cfg.dbgBucketSort = ParseBoolArg(arg2, g_cfg.dbgBucketSort);
			ConfigNotifyChanged();
			ChatPrintf("{FF6EC7}<" MD_NAME " DBG> {FFFFFF}BucketSort: {A8FFB0}%s", g_cfg.dbgBucketSort ? "ON" : "OFF");
		} else if (_stricmp(arg, "inst") == 0) {
			g_cfg.dbgInstancing = ParseBoolArg(arg2, g_cfg.dbgInstancing);
			ConfigNotifyChanged();
			ChatPrintf("{FF6EC7}<" MD_NAME " DBG> {FFFFFF}Instancing: {A8FFB0}%s", g_cfg.dbgInstancing ? "ON" : "OFF");
		} else if (_stricmp(arg, "batch") == 0) {
			g_cfg.dbgOpaqueBatch = ParseBoolArg(arg2, g_cfg.dbgOpaqueBatch);
			ConfigNotifyChanged();
			ChatPrintf("{FF6EC7}<" MD_NAME " DBG> {FFFFFF}OpaqueBatch: {A8FFB0}%s", g_cfg.dbgOpaqueBatch ? "ON" : "OFF");
		} else if (_stricmp(arg, "2d") == 0) {
			g_cfg.dbg2dBatch = ParseBoolArg(arg2, g_cfg.dbg2dBatch);
			ConfigNotifyChanged();
			ChatPrintf("{FF6EC7}<" MD_NAME " DBG> {FFFFFF}2D Batch: {A8FFB0}%s", g_cfg.dbg2dBatch ? "ON" : "OFF");
		} else if (_stricmp(arg, "reset") == 0) {
			g_cfg.dbgOpaqueBatch = true;
			g_cfg.dbgBucketSort  = false;
			g_cfg.dbgInstancing  = true;
			g_cfg.dbg2dBatch     = true;
			ConfigNotifyChanged();
			ChatMsg("{FF6EC7}<" MD_NAME " DBG> {FFFFFF}Debug toggles reset");
		}
	} else if (_stricmp(cmd, "prof") == 0 || _stricmp(cmd, "profile") == 0) {
		if (_stricmp(arg, "stop") == 0 || _stricmp(arg, "off") == 0) {
			ProfStopAndFinalize();
			ChatMsg("{FF6EC7}<" MD_NAME "> {FFFFFF}Profiler stopped.");
		} else {
			int sec = arg[0] ? atoi(arg) : 5;
			if (sec < 2) sec = 2;
			if (sec > 30) sec = 30;
			char c1[220] = {}, c2[220] = {}, c3[220] = {};
			ProfDumpDebugState(c1, sizeof(c1), c2, sizeof(c2), c3, sizeof(c3));
			ProfStart(sec);
			ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Profiler running for {A8FFB0}%ds {CCCCCC}(report in ModernDisplay.log)", sec);
			ChatPrintf("{CCCCCC}%s", c1);
			ChatPrintf("{CCCCCC}%s", c2);
		}
	} else {
		ChatMsg("{FF6EC7}<" MD_NAME "> {CCCCCC}/md on | off | fps | bgfps | reflex | async | vsync | native | cache | managed | hiz | shot | scale | hud | windowed | uifix | backend | lang | prof");
	}
}

void TryRegisterCommand()
{
	if (g_cmdRegistered || !g_base || !g_ver || !g_fnAddCmd) return;
	void *pInput = nullptr;
	if (!SafeReadPtr(g_base + g_ver->input, &pInput) || !pInput) return;

	int cmdCount = 0;
	if (!SafeReadInt((BYTE *)pInput + 0x14DC, &cmdCount) || cmdCount < 1 || cmdCount >= 140)
		return;

	__try {
		g_fnAddCmd(pInput, "md", CmdModernDisplay);
		g_cmdRegistered = true;
		Log("SA-MP: /md command registered");
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		g_fnAddCmd = nullptr;
	}
}

void IdentifySamp()
{
	if (g_checked) return;
	DWORD now = GetTickCount();
	if (!g_startTick) g_startTick = now;
	if (g_lastCheckTick && now - g_lastCheckTick < 500) return;
	g_lastCheckTick = now;

	HMODULE mod = GetModuleHandleA("samp.dll");
	if (!mod) {
		if (now - g_startTick > 30000) g_checked = true;
		return;
	}
	g_checked = true;

	BYTE *base = (BYTE *)mod;
	auto *dos = (IMAGE_DOS_HEADER *)base;
	auto *nt  = (IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
	DWORD ep  = nt->OptionalHeader.AddressOfEntryPoint;

	for (const auto &v : kVersions) {
		if (v.entryPoint == ep) {
			g_base = base;
			g_ver = &v;
			g_fnAddCmd = FindAddCommandFn(base);
			Log("SA-MP %s detected (cmdHook=%d)", v.name, g_fnAddCmd ? 1 : 0);
			return;
		}
	}
}

} // namespace

bool SampIsDialogOpen()
{
	if (!g_base || !g_ver || !g_ver->dialog)
		return false;
	void *dlg = nullptr;
	if (!SafeReadPtr(g_base + g_ver->dialog, &dlg) || !dlg)
		return false;
	int active = 0;
	if (!SafeReadInt((const BYTE *)dlg + 0x28, &active))
		return false;
	return active != 0;
}

bool SampSetCursorMode(int mode)
{
	if (!g_base || !g_ver || !g_ver->game || !g_ver->setCursorMode)
		return false;
	void *game = nullptr;
	if (!SafeReadPtr(g_base + g_ver->game, &game) || !game)
		return false;
	__try {
		auto fn = (void(__thiscall *)(void *, int, BOOL))(g_base + g_ver->setCursorMode);
		fn(game, mode, mode == 0 ? TRUE : FALSE);
		return true;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
}

void SampTick()
{
	PollGameFrontendMouse();
	MenuPollMainThread(GetActiveGameWindow());
	if (g_cmdRegistered && InterlockedCompareExchange(&g_profHasReport, 0, 0) != 0) {
		char l1[220] = {}, l2[220] = {};
		if (ProfPopChatReport(l1, sizeof(l1), l2, sizeof(l2))) {
			if (l1[0]) ChatPrintf("{FF6EC7}<" MD_NAME "> {A8FFB0}%s", l1);
			if (l2[0]) ChatPrintf("{FF6EC7}<" MD_NAME "> {CCCCCC}%s", l2);
		}
	}

	static DWORD s_lastStatePoll = 0;
	DWORD now = GetTickCount();
	if (g_checked && (!g_ver || (g_cmdRegistered && g_greeted && (now - s_lastStatePoll) < 500)))
		return;
	s_lastStatePoll = now;

	IdentifySamp();
	TryInstallAsyncScreenshotHook();
	if (!g_base || !g_ver) return;

	if (!g_cmdRegistered)
		TryRegisterCommand();

	void *netRaw = nullptr;
	int netState = 0;
	bool connected = SafeReadPtr(g_base + g_ver->netGame, &netRaw) && netRaw &&
	                 SafeReadInt((BYTE *)netRaw + g_ver->netStateOff, &netState) &&
	                 netState == g_ver->netConnectedVal;
	if (!connected) {
		g_greeted = false;
		g_connectedAt = 0;
		return;
	}
	if (g_greeted) return;

	if (!g_connectedAt) g_connectedAt = now;
	if (now - g_connectedAt < 3000) return;

	void *chat = nullptr;
	if (!SafeReadPtr(g_base + g_ver->chat, &chat) || !chat) return;

	g_greeted = true;
	ChatMsg("{FF6EC7}<" MD_NAME " v" MD_VERSION "> {FFFFFF}by {FF6EC7}" MD_AUTHOR " {FFFFFF}loaded! F11 / /md {CCCCCC}(tg: softik_inquisitor)");
}
