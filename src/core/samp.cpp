// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
#include "samp.h"
#include "config.h"
#include "frame_pacer.h"
#include "log.h"
#include "profiler.h"
#include "../gfx/async_screenshot.h"
#include "../gfx/d3d9_proxy.h"
#include "../gfx/hiz_culler.h"
#include "../gfx/lut_loader.h"

#include <windows.h>
#include <algorithm>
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
	DWORD chatAddMessage;
	int   netStateOff;
	int   netConnectedVal;
};

const SampOffsets kVersions[] = {
	{ "0.3.7-R1",   0x31DF13, 0x21A0F8, 0x21A0E4, 0x21A0E8, 0x645A0, 0x3BD, 14 },
	{ "0.3.7-R2",   0x3195DD, 0x21A100, 0x21A0EC, 0x21A0F0, 0x64670, 0x3B9, 14 },
	{ "0.3.7-R3-1", 0x0CC4D0, 0x26E8DC, 0x26E8C8, 0x26E8CC, 0x679F0, 0x3CD,  5 },
	{ "0.3.7-R4",   0x0CBCB0, 0x26EA0C, 0x26E9F8, 0x26E9FC, 0x68130, 0x3CD,  5 },
	{ "0.3.7-R5-1", 0x0CBC90, 0x26EB94, 0x26EB80, 0x26EB84, 0x68170, 0x3CD,  5 },
	{ "0.3.DL-R1",  0x0FDB60, 0x2ACA24, 0x2ACA10, 0x2ACA14, 0x67BE0, 0x3CD,  5 },
};

typedef void(__cdecl *SampCmdProc_t)(const char *params);
typedef void(__thiscall *SampAddCmd_t)(void *pInput, const char *name, SampCmdProc_t fn);

BYTE              *g_base = nullptr;
const SampOffsets *g_ver = nullptr;
SampAddCmd_t       g_fnAddCmd = nullptr;
bool               g_mdHasSavedGfx = false;
bool               g_mdPresetApplied = false;
DisplayConfig      g_mdSavedGfx = {};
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

	// SA-MP 0.3.7 CChat expects 8-bit Windows-1251 (CP1251), while our source literals are UTF-8.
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

		// CInput::AddCommand signature across SA-MP 0.3.7 R1-R5 & 0.3.DL:
		// push edi; mov edi, [ecx+0x14DC]; cmp edi, 0x90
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
		static const char *kAoNames[4] = { "OFF", "LOW", "MED", "HIGH" };
		static const char *kAaNames[4] = { "OFF", "SMAA", "SMAA+", "TAA" };
		static const char *kSsrNames[3] = { "OFF", "MED", "HIGH" };
		static const char *kTmNames[3] = { "OFF", "ACES", "AgX" };
		int aoIdx = (g_cfg.aoQuality >= 0 && g_cfg.aoQuality <= 3) ? g_cfg.aoQuality : 0;
		int aaIdx = (g_cfg.aaQuality >= 0 && g_cfg.aaQuality <= 3) ? g_cfg.aaQuality : 0;
		int ssrIdx = (g_cfg.ssrQuality >= 0 && g_cfg.ssrQuality <= 2) ? g_cfg.ssrQuality : 0;
		int tmIdx = (g_cfg.tonemapMode >= 0 && g_cfg.tonemapMode <= 2) ? g_cfg.tonemapMode : 0;
		char msaaStr[8];
		if (g_cfg.msaaSamples >= 2) snprintf(msaaStr, sizeof(msaaStr), "%dx", g_cfg.msaaSamples);
		else                        snprintf(msaaStr, sizeof(msaaStr), "OFF");
		ChatPrintf("{CCCCCC}AO: {FFFFFF}%s(%.2f) {CCCCCC}| MSAA: {FFFFFF}%s {CCCCCC}| AA: {FFFFFF}%s {CCCCCC}| SSR: {FFFFFF}%s {CCCCCC}| GI: {FFFFFF}%.0f%% {CCCCCC}| Bloom: {FFFFFF}%.0f%% {CCCCCC}| TM: {FFFFFF}%s",
			kAoNames[aoIdx], g_cfg.aoStrength, msaaStr, kAaNames[aaIdx], kSsrNames[ssrIdx],
			g_cfg.giStrength * 100.0f,
			g_cfg.bloomStrength * 100.0f, kTmNames[tmIdx]);
		static const char *kCsmNames[3] = { "OFF", "MED", "HIGH" };
		int csmIdx = (g_cfg.csmQuality >= 0 && g_cfg.csmQuality <= 2) ? g_cfg.csmQuality : 0;
		ChatPrintf("{CCCCCC}CSM: {FFFFFF}%s {CCCCCC}| SSS: {FFFFFF}%.0f%% {CCCCCC}| PBR: {FFFFFF}%.0f%% {CCCCCC}| CarPBR: {FFFFFF}%.0f%% {CCCCCC}| Sky: {FFFFFF}%.0f%% {CCCCCC}| Lights: {FFFFFF}%.0f%%",
			kCsmNames[csmIdx], g_cfg.sunShadows * 100.0f, g_cfg.pbrRelief * 100.0f, g_cfg.carPbr * 100.0f,
			g_cfg.skyClouds * 100.0f, g_cfg.dynLights * 100.0f);
		ChatPrintf("{CCCCCC}Render {FFFFFF}%ux%u {CCCCCC}-> output {FFFFFF}%ux%u @ %uHz {CCCCCC}| VSync {FFFFFF}%s {CCCCCC}| Focus {FFFFFF}%s",
		           t.gameW, t.gameH, t.swapW, t.swapH, t.refreshHz, g_cfg.vsync ? "ON" : "OFF",
		           IsPresentationForeground(GetActiveGameWindow()) ? "ON" : "OFF");
		ChatMsg("{CCCCCC}/md {FFFFFF}on | off | light | native | vsync | fps | bgfps | reflex | async | prof | ao | msaa | aa | ssr | gi | bloom | hud");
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

	if (_stricmp(cmd, "fps") == 0 || _stricmp(cmd, "limit") == 0 || _stricmp(cmd, "cap") == 0) {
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
	} else if (_stricmp(cmd, "sharp") == 0 || _stricmp(cmd, "cas") == 0) {
		if (!arg[0]) {
			g_cfg.sharpness = (g_cfg.sharpness > 0.01f) ? 0.0f : 0.35f;
		} else {
			for (char *c = arg; *c; ++c) if (*c == ',') *c = '.';
			float v = (float)atof(arg);
			if (v > 1.0f) v *= 0.01f;
			g_cfg.sharpness = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
		}
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}CAS Sharpness: {A8FFB0}%.0f%%", g_cfg.sharpness * 100.0f);
	} else if (_stricmp(cmd, "vibrance") == 0 || _stricmp(cmd, "vib") == 0) {
		if (!arg[0]) {
			g_cfg.vibrance = (g_cfg.vibrance > 0.01f) ? 0.0f : 0.35f;
		} else {
			for (char *c = arg; *c; ++c) if (*c == ',') *c = '.';
			float v = (float)atof(arg);
			if (v > 1.0f || v < -1.0f) v *= 0.01f;
			g_cfg.vibrance = v < -1.0f ? -1.0f : (v > 1.0f ? 1.0f : v);
		}
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Digital Vibrance: {A8FFB0}%+.0f%%", g_cfg.vibrance * 100.0f);
	} else if (_stricmp(cmd, "scale") == 0 || _stricmp(cmd, "scaling") == 0) {
		if (_stricmp(arg, "aspect") == 0)       g_cfg.scaling = ScalingMode::Aspect;
		else if (_stricmp(arg, "integer") == 0) g_cfg.scaling = ScalingMode::Integer;
		else if (_stricmp(arg, "stretch") == 0) g_cfg.scaling = ScalingMode::Stretch;
		else g_cfg.scaling = (ScalingMode)(((int)g_cfg.scaling + 1) % 3);
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Scaling: {A8FFB0}%s", ScalingModeName(g_cfg.scaling));
	} else if (_stricmp(cmd, "reflex") == 0 || _stricmp(cmd, "lowlat") == 0 || _stricmp(cmd, "ll") == 0) {
		if (_stricmp(arg, "off") == 0)        g_cfg.reflex = ReflexMode::Off;
		else if (_stricmp(arg, "on") == 0)    g_cfg.reflex = ReflexMode::On;
		else if (_stricmp(arg, "boost") == 0) g_cfg.reflex = ReflexMode::Boost;
		else g_cfg.reflex = (ReflexMode)(((int)g_cfg.reflex + 1) % 3);
		ConfigNotifyChanged();
		ConfigSave();
		DisplayTelemetry t = GetDisplayTelemetry();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}%s: {A8FFB0}%s",
			t.lowLatBackend ? t.lowLatBackend : "Low-Latency", ReflexModeName(g_cfg.reflex));
	} else if (_stricmp(cmd, "async") == 0) {
		g_cfg.asyncPresent = ParseBoolArg(arg, g_cfg.asyncPresent);
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Async Present: {A8FFB0}%s", g_cfg.asyncPresent ? "ON" : "OFF");
	} else if (_stricmp(cmd, "cache") == 0) {
		g_cfg.stateCache = ParseBoolArg(arg, g_cfg.stateCache);
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}SSE2 State Cache: {A8FFB0}%s", g_cfg.stateCache ? "ON" : "OFF");
	} else if (_stricmp(cmd, "shot") == 0 || _stricmp(cmd, "f8") == 0) {
		g_cfg.asyncScreenshot = ParseBoolArg(arg, g_cfg.asyncScreenshot);
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Async F8 Screenshot: {A8FFB0}%s", g_cfg.asyncScreenshot ? "ON" : "OFF");
	} else if (_stricmp(cmd, "gamma") == 0) {
		g_cfg.gammaLut = ParseBoolArg(arg, g_cfg.gammaLut);
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Gamma LUT: {A8FFB0}%s", g_cfg.gammaLut ? "ON" : "OFF");
	} else if (_stricmp(cmd, "ao") == 0 || _stricmp(cmd, "gtao") == 0) {
		if (arg[0] && (strchr(arg, '.') != nullptr || strchr(arg, ',') != nullptr)) {
			for (char *c = arg; *c; ++c) if (*c == ',') *c = '.';
			float s = (float)atof(arg);
			g_cfg.aoStrength = (s < 0.1f) ? 0.1f : (s > 2.0f ? 2.0f : s);
			if (g_cfg.aoQuality == 0) g_cfg.aoQuality = 2;
			ConfigNotifyChanged();
			ConfigSave();
			ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}XeGTAO Strength: {A8FFB0}%.2f", g_cfg.aoStrength);
		} else {
			if (!arg[0]) g_cfg.aoQuality = (g_cfg.aoQuality + 1) % 4;
			else if (_stricmp(arg, "off") == 0) g_cfg.aoQuality = 0;
			else if (_stricmp(arg, "low") == 0) g_cfg.aoQuality = 1;
			else if (_stricmp(arg, "med") == 0 || _stricmp(arg, "medium") == 0) g_cfg.aoQuality = 2;
			else if (_stricmp(arg, "high") == 0) g_cfg.aoQuality = 3;
			else { int n = atoi(arg); g_cfg.aoQuality = (n < 0) ? 0 : (n > 3 ? 3 : n); }
			ConfigNotifyChanged();
			ConfigSave();
			static const char *kAoNames[4] = { "OFF", "LOW", "MEDIUM", "HIGH" };
			ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}D3D11 XeGTAO: {A8FFB0}%s (strength %.2f)", kAoNames[g_cfg.aoQuality], g_cfg.aoStrength);
		}
	} else if (_stricmp(cmd, "aostr") == 0 || _stricmp(cmd, "aostrength") == 0 || _stricmp(cmd, "strength") == 0) {
		if (!arg[0]) {
			g_cfg.aoStrength = (g_cfg.aoStrength >= 1.45f) ? 0.70f : (g_cfg.aoStrength + 0.25f);
		} else {
			for (char *c = arg; *c; ++c) if (*c == ',') *c = '.';
			float s = (float)atof(arg);
			if (s > 5.0f) s *= 0.01f;
			g_cfg.aoStrength = (s < 0.1f) ? 0.1f : (s > 2.0f ? 2.0f : s);
		}
		if (g_cfg.aoQuality == 0) g_cfg.aoQuality = 2;
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}XeGTAO Strength: {A8FFB0}%.2f", g_cfg.aoStrength);
	} else if (_stricmp(cmd, "msaa") == 0) {
		if (!arg[0]) {
			if (g_cfg.msaaSamples == 0)      g_cfg.msaaSamples = 2;
			else if (g_cfg.msaaSamples == 2) g_cfg.msaaSamples = 4;
			else if (g_cfg.msaaSamples == 4) g_cfg.msaaSamples = 8;
			else                             g_cfg.msaaSamples = 0;
		} else if (_stricmp(arg, "off") == 0 || strcmp(arg, "0") == 0) {
			g_cfg.msaaSamples = 0;
		} else if (_stricmp(arg, "on") == 0) {
			g_cfg.msaaSamples = 4;
		} else {
			int n = atoi(arg);
			if (n <= 1)      g_cfg.msaaSamples = 0;
			else if (n <= 2) g_cfg.msaaSamples = 2;
			else if (n <= 4) g_cfg.msaaSamples = 4;
			else             g_cfg.msaaSamples = 8;
		}
		ConfigNotifyChanged();
		ConfigSave();
		if (g_cfg.msaaSamples == 0)
			ChatMsg("{FF6EC7}<" MD_NAME "> {FFFFFF}Hardware 3D MSAA + A2C: {A8FFB0}OFF");
		else
			ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Hardware 3D MSAA + A2C: {A8FFB0}%dx", g_cfg.msaaSamples);
	} else if (_stricmp(cmd, "aa") == 0 || _stricmp(cmd, "smaa") == 0) {
		if (!arg[0]) g_cfg.aaQuality = (g_cfg.aaQuality + 1) % 4;
		else if (_stricmp(arg, "off") == 0) g_cfg.aaQuality = 0;
		else if (_stricmp(arg, "med") == 0 || _stricmp(arg, "medium") == 0 || _stricmp(arg, "on") == 0) g_cfg.aaQuality = 1;
		else if (_stricmp(arg, "high") == 0) g_cfg.aaQuality = 2;
		else if (_stricmp(arg, "taa") == 0 || _stricmp(arg, "t2x") == 0 || _stricmp(arg, "ultra") == 0) g_cfg.aaQuality = 3;
		else { int n = atoi(arg); g_cfg.aaQuality = (n < 0) ? 0 : (n > 3 ? 3 : n); }
		ConfigNotifyChanged();
		ConfigSave();
		static const char *kAaNames[4] = { "OFF", "SMAA 1x MEDIUM", "SMAA 1x HIGH + DEPTH/AO", "TEMPORAL AA (SMAA + TAA)" };
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}3D Anti-Aliasing: {A8FFB0}%s", kAaNames[g_cfg.aaQuality]);
	} else if (_stricmp(cmd, "taa") == 0 || _stricmp(cmd, "t2x") == 0) {
		bool enable = ParseBoolArg(arg, g_cfg.aaQuality == 3);
		g_cfg.aaQuality = enable ? 3 : 2;
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Temporal AA (SMAA + TAA): {A8FFB0}%s", enable ? "ON" : "OFF (SMAA 1x High)");
	} else if (_stricmp(cmd, "ssr") == 0) {
		if (!arg[0]) g_cfg.ssrQuality = (g_cfg.ssrQuality + 1) % 3;
		else if (_stricmp(arg, "off") == 0) g_cfg.ssrQuality = 0;
		else if (_stricmp(arg, "med") == 0 || _stricmp(arg, "medium") == 0 || _stricmp(arg, "on") == 0) g_cfg.ssrQuality = 1;
		else if (_stricmp(arg, "high") == 0 || _stricmp(arg, "ultra") == 0) g_cfg.ssrQuality = 2;
		else { int n = atoi(arg); g_cfg.ssrQuality = (n < 0) ? 0 : (n > 2 ? 2 : n); }
		ConfigNotifyChanged();
		ConfigSave();
		static const char *kSsrNames[3] = { "OFF", "MEDIUM (Water + Rain Roads)", "HIGH (32-step SSR)" };
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Screen-Space Reflections: {A8FFB0}%s", kSsrNames[g_cfg.ssrQuality]);
	} else if (_stricmp(cmd, "gi") == 0 || _stricmp(cmd, "ssgi") == 0) {
		if (!arg[0]) {
			g_cfg.giStrength = (g_cfg.giStrength > 0.01f) ? 0.0f : 0.35f;
		} else if (_stricmp(arg, "off") == 0) {
			g_cfg.giStrength = 0.0f;
		} else {
			for (char *c = arg; *c; ++c) if (*c == ',') *c = '.';
			float v = (float)atof(arg);
			if (v > 1.0f) v *= 0.01f;
			g_cfg.giStrength = (v < 0.0f) ? 0.0f : (v > 1.0f ? 1.0f : v);
		}
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Temporal SSGI (Color Bounce): {A8FFB0}%.0f%%", g_cfg.giStrength * 100.0f);
	} else if (_stricmp(cmd, "rainfx") == 0 || _stricmp(cmd, "drops") == 0 || _stricmp(cmd, "rain") == 0) {
		g_cfg.rainFx = ParseBoolArg(arg, g_cfg.rainFx);
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Rain Effects: {A8FFB0}%s", g_cfg.rainFx ? "ON" : "OFF");
	} else if (_stricmp(cmd, "rainlight") == 0) {
		g_cfg.rainLighting = ParseBoolArg(arg, g_cfg.rainLighting);
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Rain Lighting: {A8FFB0}%s", g_cfg.rainLighting ? "ON" : "OFF");
	} else if (_stricmp(cmd, "raindrops") == 0) {
		g_cfg.rainLensDrops = ParseBoolArg(arg, g_cfg.rainLensDrops);
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Rain Lens Drops: {A8FFB0}%s", g_cfg.rainLensDrops ? "ON" : "OFF");
	} else if (_stricmp(cmd, "spray") == 0) {
		g_cfg.wheelSpray = arg[0] ? (std::clamp)(atoi(arg), 0, 2) : ((g_cfg.wheelSpray + 1) % 3);
		ConfigNotifyChanged();
		ConfigSave();
		static const char *kSprayModes[] = { "OFF", "ORIGINAL", "REDUCED" };
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Wheel Spray: {A8FFB0}%s", kSprayModes[g_cfg.wheelSpray]);
	} else if (_stricmp(cmd, "bloom") == 0) {
		if (!arg[0]) {
			g_cfg.bloomStrength = (g_cfg.bloomStrength > 0.01f) ? 0.0f : 0.30f;
		} else if (_stricmp(arg, "off") == 0) {
			g_cfg.bloomStrength = 0.0f;
		} else {
			for (char *c = arg; *c; ++c) if (*c == ',') *c = '.';
			float v = (float)atof(arg);
			if (v > 1.0f) v *= 0.01f;
			g_cfg.bloomStrength = (v < 0.0f) ? 0.0f : (v > 1.0f ? 1.0f : v);
		}
		if (g_mdPresetApplied && g_mdHasSavedGfx) g_mdSavedGfx.bloomStrength = g_cfg.bloomStrength;
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}3D HDR Bloom: {A8FFB0}%.0f%% {CCCCCC}(Flare: %s)", g_cfg.bloomStrength * 100.0f, g_cfg.bloomFlare ? "ON" : "OFF");
	} else if (_stricmp(cmd, "flare") == 0 || _stricmp(cmd, "flares") == 0) {
		g_cfg.bloomFlare = ParseBoolArg(arg, g_cfg.bloomFlare);
		if (g_mdPresetApplied && g_mdHasSavedGfx) g_mdSavedGfx.bloomFlare = g_cfg.bloomFlare;
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Anamorphic Flares: {A8FFB0}%s", g_cfg.bloomFlare ? "ON" : "OFF");
	} else if (_stricmp(cmd, "fog") == 0 || _stricmp(cmd, "aerial") == 0) {
		if (!arg[0]) {
			g_cfg.fogStrength = (g_cfg.fogStrength > 0.01f) ? 0.0f : 0.25f;
		} else if (_stricmp(arg, "off") == 0) {
			g_cfg.fogStrength = 0.0f;
		} else {
			for (char *c = arg; *c; ++c) if (*c == ',') *c = '.';
			float v = (float)atof(arg);
			if (v > 1.0f) v *= 0.01f;
			g_cfg.fogStrength = (v < 0.0f) ? 0.0f : (v > 1.0f ? 1.0f : v);
		}
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Volumetric Aerial Fog: {A8FFB0}%.0f%%", g_cfg.fogStrength * 100.0f);
	} else if (_stricmp(cmd, "csm") == 0) {
		if (!arg[0]) g_cfg.csmQuality = (g_cfg.csmQuality + 1) % 3;
		else if (_stricmp(arg, "off") == 0) g_cfg.csmQuality = 0;
		else if (_stricmp(arg, "med") == 0 || _stricmp(arg, "medium") == 0 || _stricmp(arg, "on") == 0) g_cfg.csmQuality = 1;
		else if (_stricmp(arg, "high") == 0 || _stricmp(arg, "ultra") == 0) g_cfg.csmQuality = 2;
		else { int n = atoi(arg); g_cfg.csmQuality = (n < 0) ? 0 : (n > 2 ? 2 : n); }
		ConfigNotifyChanged();
		ConfigSave();
		static const char *kCsmNames[3] = { "OFF", "MEDIUM (1024px 2-Cascade)", "HIGH (2048px 2-Cascade)" };
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Cascaded Sun Shadows (CSM): {A8FFB0}%s", kCsmNames[g_cfg.csmQuality]);
	} else if (_stricmp(cmd, "sss") == 0 || _stricmp(cmd, "sunshadows") == 0 || _stricmp(cmd, "shadows") == 0) {
		if (!arg[0]) {
			g_cfg.sunShadows = (g_cfg.sunShadows > 0.01f) ? 0.0f : 0.75f;
		} else if (_stricmp(arg, "off") == 0) {
			g_cfg.sunShadows = 0.0f;
		} else if (_stricmp(arg, "on") == 0) {
			g_cfg.sunShadows = 0.75f;
		} else {
			for (char *c = arg; *c; ++c) if (*c == ',') *c = '.';
			float v = (float)atof(arg);
			if (v > 1.0f) v *= 0.01f;
			g_cfg.sunShadows = (v < 0.0f) ? 0.0f : (v > 1.0f ? 1.0f : v);
		}
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Screen-Space Sun Shadows: {A8FFB0}%.0f%%", g_cfg.sunShadows * 100.0f);
	} else if (_stricmp(cmd, "pbr") == 0 || _stricmp(cmd, "relief") == 0) {
		if (!arg[0]) {
			g_cfg.pbrRelief = (g_cfg.pbrRelief > 0.01f) ? 0.0f : 0.65f;
		} else if (_stricmp(arg, "off") == 0) {
			g_cfg.pbrRelief = 0.0f;
		} else if (_stricmp(arg, "on") == 0) {
			g_cfg.pbrRelief = 0.65f;
		} else {
			for (char *c = arg; *c; ++c) if (*c == ',') *c = '.';
			float v = (float)atof(arg);
			if (v > 1.0f) v *= 0.01f;
			g_cfg.pbrRelief = (v < 0.0f) ? 0.0f : (v > 1.0f ? 1.0f : v);
		}
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Procedural PBR & Specular: {A8FFB0}%.0f%%", g_cfg.pbrRelief * 100.0f);
	} else if (_stricmp(cmd, "carpbr") == 0 || _stricmp(cmd, "carpaint") == 0 || _stricmp(cmd, "cars") == 0) {
		if (!arg[0]) {
			g_cfg.carPbr = (g_cfg.carPbr > 0.01f) ? 0.0f : 0.85f;
		} else if (_stricmp(arg, "off") == 0) {
			g_cfg.carPbr = 0.0f;
		} else if (_stricmp(arg, "on") == 0) {
			g_cfg.carPbr = 0.85f;
		} else {
			for (char *c = arg; *c; ++c) if (*c == ',') *c = '.';
			float v = (float)atof(arg);
			if (v > 1.0f) v *= 0.01f;
			g_cfg.carPbr = (v < 0.0f) ? 0.0f : (v > 1.0f ? 1.0f : v);
		}
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Car Paint PBR & SSR: {A8FFB0}%.0f%%", g_cfg.carPbr * 100.0f);
	} else if (_stricmp(cmd, "shafts") == 0 || _stricmp(cmd, "godrays") == 0 || _stricmp(cmd, "sunshafts") == 0) {
		if (!arg[0]) {
			g_cfg.sunShafts = (g_cfg.sunShafts > 0.01f) ? 0.0f : 0.70f;
		} else if (_stricmp(arg, "off") == 0) {
			g_cfg.sunShafts = 0.0f;
		} else if (_stricmp(arg, "on") == 0) {
			g_cfg.sunShafts = 0.70f;
		} else {
			for (char *c = arg; *c; ++c) if (*c == ',') *c = '.';
			float v = (float)atof(arg);
			if (v > 1.0f) v *= 0.01f;
			g_cfg.sunShafts = (v < 0.0f) ? 0.0f : (v > 1.0f ? 1.0f : v);
		}
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Volumetric Sun Shafts: {A8FFB0}%.0f%%", g_cfg.sunShafts * 100.0f);
	} else if (_stricmp(cmd, "windows") == 0 || _stricmp(cmd, "winrefl") == 0) {
		if (!arg[0]) {
			g_cfg.winRefl = (g_cfg.winRefl > 0.01f) ? 0.0f : 0.70f;
		} else if (_stricmp(arg, "off") == 0) {
			g_cfg.winRefl = 0.0f;
		} else if (_stricmp(arg, "on") == 0) {
			g_cfg.winRefl = 0.70f;
		} else {
			for (char *c = arg; *c; ++c) if (*c == ',') *c = '.';
			float v = (float)atof(arg);
			if (v > 1.0f) v *= 0.01f;
			g_cfg.winRefl = (v < 0.0f) ? 0.0f : (v > 1.0f ? 1.0f : v);
		}
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Building Window Reflections: {A8FFB0}%.0f%%", g_cfg.winRefl * 100.0f);
	} else if (_stricmp(cmd, "neon") == 0 || _stricmp(cmd, "neonglow") == 0) {
		if (!arg[0]) {
			g_cfg.neonGlow = (g_cfg.neonGlow > 0.01f) ? 0.0f : 0.75f;
		} else if (_stricmp(arg, "off") == 0) {
			g_cfg.neonGlow = 0.0f;
		} else if (_stricmp(arg, "on") == 0) {
			g_cfg.neonGlow = 0.75f;
		} else {
			for (char *c = arg; *c; ++c) if (*c == ',') *c = '.';
			float v = (float)atof(arg);
			if (v > 1.0f) v *= 0.01f;
			g_cfg.neonGlow = (v < 0.0f) ? 0.0f : (v > 1.0f ? 1.0f : v);
		}
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Night Neon Glow & Bounce: {A8FFB0}%.0f%%", g_cfg.neonGlow * 100.0f);
	} else if (_stricmp(cmd, "brightness") == 0 || _stricmp(cmd, "br") == 0) {
		int percent;
		if (!arg[0] || !ParseBrightness(arg, percent)) {
			ChatPrintf(MdTr("{FFFFFF}Яркость: %d%%. /md br 25..150 (100 = исходная)",
			                "{FFFFFF}Brightness: %d%%. /md br 25..150 (100 = default)"), g_cfg.brightness);
			return;
		}
		g_cfg.brightness = percent;
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf(MdTr("{FFFFFF}Яркость: %d%%", "{FFFFFF}Brightness: %d%%"), percent);
	} else if (_stricmp(cmd, "sky") == 0 || _stricmp(cmd, "clouds") == 0) {
		if (!arg[0]) {
			g_cfg.skyClouds = (g_cfg.skyClouds > 0.01f) ? 0.0f : 0.85f;
		} else if (_stricmp(arg, "off") == 0) {
			g_cfg.skyClouds = 0.0f;
		} else if (_stricmp(arg, "on") == 0) {
			g_cfg.skyClouds = 0.85f;
		} else {
			for (char *c = arg; *c; ++c) if (*c == ',') *c = '.';
			float v = (float)atof(arg);
			if (v > 1.0f) v *= 0.01f;
			g_cfg.skyClouds = (v < 0.0f) ? 0.0f : (v > 1.0f ? 1.0f : v);
		}
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Sky & Clouds: {A8FFB0}%.0f%%", g_cfg.skyClouds * 100.0f);
	} else if (_stricmp(cmd, "lights") == 0 || _stricmp(cmd, "dynlights") == 0) {
		if (!arg[0]) {
			g_cfg.dynLights = (g_cfg.dynLights > 0.01f) ? 0.0f : 0.80f;
		} else if (_stricmp(arg, "off") == 0) {
			g_cfg.dynLights = 0.0f;
		} else if (_stricmp(arg, "on") == 0) {
			g_cfg.dynLights = 0.80f;
		} else {
			for (char *c = arg; *c; ++c) if (*c == ',') *c = '.';
			float v = (float)atof(arg);
			if (v > 1.0f) v *= 0.01f;
			g_cfg.dynLights = (v < 0.0f) ? 0.0f : (v > 1.0f ? 1.0f : v);
		}
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Deferred Dynamic Point Lights: {A8FFB0}%.0f%%", g_cfg.dynLights * 100.0f);
	} else if (_stricmp(cmd, "tonemap") == 0 || _stricmp(cmd, "tm") == 0) {
		if (!arg[0]) g_cfg.tonemapMode = (g_cfg.tonemapMode + 1) % 3;
		else if (_stricmp(arg, "off") == 0) g_cfg.tonemapMode = 0;
		else if (_stricmp(arg, "aces") == 0 || _stricmp(arg, "on") == 0) g_cfg.tonemapMode = 1;
		else if (_stricmp(arg, "agx") == 0) g_cfg.tonemapMode = 2;
		else { int n = atoi(arg); g_cfg.tonemapMode = (n < 0) ? 0 : (n > 2 ? 2 : n); }
		if (g_mdPresetApplied && g_mdHasSavedGfx) g_mdSavedGfx.tonemapMode = g_cfg.tonemapMode;
		ConfigNotifyChanged();
		ConfigSave();
		static const char *kTmNames[3] = { "OFF", "ACES Filmic", "AgX Punchy" };
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Tonemapping: {A8FFB0}%s", kTmNames[g_cfg.tonemapMode]);
	} else if (_stricmp(cmd, "clarity") == 0) {
		if (!arg[0]) {
			g_cfg.clarity = (g_cfg.clarity > 0.01f) ? 0.0f : 0.25f;
		} else if (_stricmp(arg, "off") == 0) {
			g_cfg.clarity = 0.0f;
		} else {
			for (char *c = arg; *c; ++c) if (*c == ',') *c = '.';
			float v = (float)atof(arg);
			if (v > 1.0f) v *= 0.01f;
			g_cfg.clarity = (v < 0.0f) ? 0.0f : (v > 1.0f ? 1.0f : v);
		}
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}3D Clarity (Local Contrast): {A8FFB0}%.0f%%", g_cfg.clarity * 100.0f);
	} else if (_stricmp(cmd, "af") == 0 || _stricmp(cmd, "anisotropy") == 0) {
		if (!arg[0]) {
			g_cfg.anisotropy = (g_cfg.anisotropy == 0) ? 16 : 0;
		} else {
			int af = atoi(arg);
			if (af <= 0) g_cfg.anisotropy = 0;
			else if (af <= 2) g_cfg.anisotropy = 2;
			else if (af <= 4) g_cfg.anisotropy = 4;
			else if (af <= 8) g_cfg.anisotropy = 8;
			else g_cfg.anisotropy = 16;
		}
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Anisotropic Filtering: {A8FFB0}%dx", g_cfg.anisotropy);
	} else if (_stricmp(cmd, "deband") == 0) {
		g_cfg.deband = ParseBoolArg(arg, g_cfg.deband);
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Sky/Fog Debanding: {A8FFB0}%s", g_cfg.deband ? "ON" : "OFF");
	} else if (_stricmp(cmd, "lut") == 0) {
		if (!arg[0] || _stricmp(arg, "off") == 0 || strcmp(arg, "0") == 0) {
			g_cfg.lutName[0] = 0;
			ConfigNotifyChanged();
			ConfigSave();
			ChatMsg("{FF6EC7}<" MD_NAME "> {FFFFFF}3D LUT: {A8FFB0}OFF");
		} else if (_stricmp(arg, "list") == 0) {
			auto list = ListAvailableCubeLuts();
			if (list.empty()) {
				ChatMsg(MdTr("{FF6EC7}<" MD_NAME "> {CCCCCC}Нет .cube файлов в папке ModernDisplay\\luts\\",
				             "{FF6EC7}<" MD_NAME "> {CCCCCC}No .cube files found in ModernDisplay\\luts\\"));
			} else {
				std::string joined;
				for (size_t i = 0; i < list.size() && joined.size() < 200; ++i) {
					if (i > 0) joined += ", ";
					joined += list[i];
				}
				ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}LUTs: {A8FFB0}%s", joined.c_str());
			}
		} else {
			strncpy_s(g_cfg.lutName, arg, _TRUNCATE);
			ConfigNotifyChanged();
			ConfigSave();
			ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}3D LUT: {A8FFB0}%s", g_cfg.lutName);
		}
	} else if (_stricmp(cmd, "ssaa") == 0 || _stricmp(cmd, "res") == 0) {
		if (!arg[0]) {
			g_cfg.renderScale = (g_cfg.renderScale > 1.05f) ? 1.0f : 1.5f;
		} else {
			for (char *c = arg; *c; ++c) if (*c == ',') *c = '.';
			float sc = (float)atof(arg);
			if (sc > 10.0f) sc *= 0.01f;
			g_cfg.renderScale = (sc < 1.0f) ? 1.0f : (sc > 2.0f ? 2.0f : sc);
		}
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}SSAA Render Scale: {A8FFB0}%.2fx", g_cfg.renderScale);
	} else if (_stricmp(cmd, "managed") == 0 || _stricmp(cmd, "smart") == 0) {
		g_cfg.smartManaged = ParseBoolArg(arg, g_cfg.smartManaged);
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Smart Managed Textures: {A8FFB0}%s", g_cfg.smartManaged ? "ON" : "OFF");
	} else if (_stricmp(cmd, "hiz") == 0 || _stricmp(cmd, "cull") == 0 || _stricmp(cmd, "occlusion") == 0) {
		if (_stricmp(arg, "stats") == 0 || _stricmp(arg, "stat") == 0 || _stricmp(arg, "info") == 0) {
			HiZStats hs = HiZGetStats(false);
			double pct = hs.testedLast ? (100.0 * (double)hs.culledLast / (double)hs.testedLast) : 0.0;
			double pctTot = hs.testedTotal ? (100.0 * (double)hs.culledTotal / (double)hs.testedTotal) : 0.0;
			ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Hi-Z Culling: {A8FFB0}%s {CCCCCC}| frame: %u/%u (%.1f%%) | total: %.1f%% | Fx: %llu/%llu (skipMot=%u)",
			           hs.activeNow ? "ACTIVE" : (g_cfg.hizCull ? "IDLE" : "OFF"),
			           hs.culledLast, hs.testedLast, pct, pctTot,
			           (unsigned long long)hs.culledFx, (unsigned long long)hs.testedFx, hs.skipMotion);
		} else {
			g_cfg.hizCull = ParseBoolArg(arg, g_cfg.hizCull);
			ConfigNotifyChanged();
			ConfigSave();
			ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Hi-Z Occlusion Culling: {A8FFB0}%s", g_cfg.hizCull ? "ON" : "OFF");
		}
	} else if (_stricmp(cmd, "depthcas") == 0 || _stricmp(cmd, "2dfix") == 0) {
		g_cfg.depthCas = ParseBoolArg(arg, g_cfg.depthCas);
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}2D UI Protection (CAS/AO/LUT): {A8FFB0}%s", g_cfg.depthCas ? "ON" : "OFF");
	} else if (_stricmp(cmd, "10bit") == 0 || _stricmp(cmd, "10b") == 0) {
		g_cfg.output10Bit = ParseBoolArg(arg, g_cfg.output10Bit);
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}10-bit Color Output: {A8FFB0}%s", g_cfg.output10Bit ? "ON (10-bit)" : "OFF (8-bit)");
	} else if (_stricmp(cmd, "uifix") == 0 || _stricmp(cmd, "mousefix") == 0) {
		g_cfg.windowUiFix = ParseBoolArg(arg, g_cfg.windowUiFix);
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Window/4:3 UI & Mouse Fix: {A8FFB0}%s", g_cfg.windowUiFix ? "ON" : "OFF");
	} else if (_stricmp(cmd, "windowed") == 0 || _stricmp(cmd, "win") == 0) {
		g_cfg.forceWindowed = ParseBoolArg(arg, g_cfg.forceWindowed);
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf(MdTr("{FF6EC7}<" MD_NAME "> {FFFFFF}Startup Windowed: {A8FFB0}%s {CCCCCC}(переключить прямо сейчас: Alt+Enter)",
		                "{FF6EC7}<" MD_NAME "> {FFFFFF}Startup Windowed: {A8FFB0}%s {CCCCCC}(toggle live: Alt+Enter)"), g_cfg.forceWindowed ? "ON" : "OFF");
	} else if (_stricmp(cmd, "compare") == 0 || _stricmp(cmd, "split") == 0 || _stricmp(cmd, "wipe") == 0) {
		if (!arg[0]) {
			g_cfg.compareMode = (g_cfg.compareMode + 1) % 4;
		} else if (_stricmp(arg, "off") == 0 || strcmp(arg, "0") == 0) {
			g_cfg.compareMode = 0;
		} else if (_stricmp(arg, "auto") == 0 || _stricmp(arg, "sweep") == 0) {
			g_cfg.compareMode = 2;
		} else if (_stricmp(arg, "mouse") == 0 || _stricmp(arg, "cursor") == 0) {
			g_cfg.compareMode = 3;
		} else if (_stricmp(arg, "on") == 0 || _stricmp(arg, "fixed") == 0) {
			g_cfg.compareMode = 1;
		} else {
			for (char *c = arg; *c; ++c) if (*c == ',') *c = '.';
			float v = (float)atof(arg);
			if (v > 1.0f) v *= 0.01f;
			g_cfg.comparePos = (v < 0.05f) ? 0.05f : (v > 0.95f ? 0.95f : v);
			g_cfg.compareMode = 1;
		}
		ConfigNotifyChanged();
		if (g_cfg.compareMode == 0) {
			ChatMsg("{FF6EC7}<" MD_NAME "> {FFFFFF}Before/After Split: {A8FFB0}OFF");
		} else if (g_cfg.compareMode == 1) {
			ChatPrintf(MdTr("{FF6EC7}<" MD_NAME "> {FFFFFF}Before/After Split: {A8FFB0}FIXED %.0f%% {CCCCCC}(Alt+Left/Right сдвиг, Alt+F11 режим)",
			                "{FF6EC7}<" MD_NAME "> {FFFFFF}Before/After Split: {A8FFB0}FIXED %.0f%% {CCCCCC}(Alt+Left/Right move, Alt+F11 mode)"), g_cfg.comparePos * 100.0f);
		} else if (g_cfg.compareMode == 2) {
			ChatMsg(MdTr("{FF6EC7}<" MD_NAME "> {FFFFFF}Before/After Split: {A8FFB0}AUTO-SWEEP {CCCCCC}(Alt+F11 режим)",
			             "{FF6EC7}<" MD_NAME "> {FFFFFF}Before/After Split: {A8FFB0}AUTO-SWEEP {CCCCCC}(Alt+F11 mode)"));
		} else {
			ChatMsg(MdTr("{FF6EC7}<" MD_NAME "> {FFFFFF}Before/After Split: {A8FFB0}MOUSE FOLLOW {CCCCCC}(Alt+F11 режим)",
			             "{FF6EC7}<" MD_NAME "> {FFFFFF}Before/After Split: {A8FFB0}MOUSE FOLLOW {CCCCCC}(Alt+F11 mode)"));
		}
	} else if (_stricmp(cmd, "vsync") == 0) {
		g_cfg.vsync = ParseBoolArg(arg, g_cfg.vsync);
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}VSync: {A8FFB0}%s", g_cfg.vsync ? "ON" : "OFF");
	} else if (_stricmp(cmd, "native") == 0) {
		g_cfg.nativeResolution = ParseBoolArg(arg, g_cfg.nativeResolution);
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Native borderless resolution: {A8FFB0}%s", g_cfg.nativeResolution ? "ON" : "OFF");
	} else if (_stricmp(cmd, "off") == 0 || _stricmp(cmd, "light") == 0) {
		const bool light = _stricmp(cmd, "light") == 0;
		const bool anyGfxOn = g_cfg.brightness != 100 ||
			g_cfg.aoQuality > 0 || g_cfg.msaaSamples > 0 || g_cfg.aaQuality > 0 || g_cfg.ssrQuality > 0 ||
			g_cfg.giStrength > 0.001f || g_cfg.rainFx || g_cfg.rainLighting || g_cfg.bloomStrength > 0.001f ||
			g_cfg.bloomFlare || g_cfg.fogStrength > 0.001f || g_cfg.csmQuality > 0 ||
			g_cfg.sunShadows > 0.001f || g_cfg.pbrRelief > 0.001f || g_cfg.carPbr > 0.001f ||
			g_cfg.sunShafts > 0.001f || g_cfg.winRefl > 0.001f || g_cfg.neonGlow > 0.001f ||
			g_cfg.skyClouds > 0.001f || g_cfg.dynLights > 0.001f ||
			g_cfg.tonemapMode > 0 ||
			g_cfg.clarity > 0.001f || g_cfg.sharpness > 0.001f || (g_cfg.vibrance > 0.001f || g_cfg.vibrance < -0.001f) ||
			g_cfg.anisotropy > 0 || g_cfg.deband || g_cfg.output10Bit ||
			g_cfg.renderScale > 1.01f || g_cfg.lutName[0] != 0;
		if (anyGfxOn && !g_mdPresetApplied) {
			g_mdSavedGfx = g_cfg;
			g_mdHasSavedGfx = true;
		}
		g_mdPresetApplied = true;
		g_cfg.aoQuality     = 0;
		g_cfg.msaaSamples   = 0;
		g_cfg.aaQuality     = 0;
		g_cfg.ssrQuality    = 0;
		g_cfg.giStrength    = 0.0f;
		g_cfg.rainFx        = false;
		g_cfg.rainLighting  = false;
		g_cfg.bloomStrength = 0.0f;
		g_cfg.bloomFlare    = false;
		g_cfg.fogStrength   = 0.0f;
		g_cfg.csmQuality    = 0;
		g_cfg.sunShadows    = 0.0f;
		g_cfg.pbrRelief     = 0.0f;
		g_cfg.carPbr        = 0.0f;
		g_cfg.sunShafts     = 0.0f;
		g_cfg.winRefl       = 0.0f;
		g_cfg.neonGlow      = 0.0f;
		g_cfg.brightness    = 100;
		g_cfg.skyClouds     = 0.0f;
		g_cfg.dynLights     = 0.0f;
		g_cfg.tonemapMode   = 0;
		g_cfg.clarity       = 0.0f;
		g_cfg.sharpness     = 0.0f;
		g_cfg.vibrance      = 0.0f;
		g_cfg.anisotropy    = light ? 4 : 0;
		g_cfg.deband        = false;
		g_cfg.output10Bit   = false;
		g_cfg.renderScale   = 1.0f;
		g_cfg.lutName[0]    = 0;
		g_cfg.compareMode   = 0;
		ConfigNotifyChanged();
		ConfigSave();
		if (light)
			ChatMsg(MdTr("{FF6EC7}<" MD_NAME "> {FFFFFF}Лёгкий пресет: {A8FFB0}AF 4x, 8-bit {CCCCCC}(вернуть: /md on)",
			             "{FF6EC7}<" MD_NAME "> {FFFFFF}Light preset: {A8FFB0}AF 4x, 8-bit {CCCCCC}(restore: /md on)"));
		else ChatMsg(MdTr("{FF6EC7}<" MD_NAME "> {FFFFFF}Вся графика: {FF9090}OFF {CCCCCC}(только оптимизации FPS; вернуть: /md on)",
		             "{FF6EC7}<" MD_NAME "> {FFFFFF}All graphics: {FF9090}OFF {CCCCCC}(FPS optimizations only; restore: /md on)"));
	} else if (_stricmp(cmd, "on") == 0) {
		if (g_mdPresetApplied && g_mdHasSavedGfx) {
			g_cfg.aoQuality     = g_mdSavedGfx.aoQuality;
			g_cfg.aoStrength    = g_mdSavedGfx.aoStrength;
			g_cfg.msaaSamples   = g_mdSavedGfx.msaaSamples;
			g_cfg.aaQuality     = g_mdSavedGfx.aaQuality;
			g_cfg.ssrQuality    = g_mdSavedGfx.ssrQuality;
			g_cfg.giStrength    = g_mdSavedGfx.giStrength;
			g_cfg.rainFx        = g_mdSavedGfx.rainFx;
			g_cfg.rainLighting  = g_mdSavedGfx.rainLighting;
			g_cfg.bloomStrength = g_mdSavedGfx.bloomStrength;
			g_cfg.bloomFlare    = g_mdSavedGfx.bloomFlare;
			g_cfg.fogStrength   = g_mdSavedGfx.fogStrength;
			g_cfg.csmQuality    = g_mdSavedGfx.csmQuality;
			g_cfg.sunShadows    = g_mdSavedGfx.sunShadows;
			g_cfg.pbrRelief     = g_mdSavedGfx.pbrRelief;
			g_cfg.carPbr        = g_mdSavedGfx.carPbr;
			g_cfg.sunShafts     = g_mdSavedGfx.sunShafts;
			g_cfg.winRefl       = g_mdSavedGfx.winRefl;
			g_cfg.neonGlow      = g_mdSavedGfx.neonGlow;
			g_cfg.brightness    = g_mdSavedGfx.brightness;
			g_cfg.skyClouds     = g_mdSavedGfx.skyClouds;
			g_cfg.dynLights     = g_mdSavedGfx.dynLights;
			g_cfg.tonemapMode   = g_mdSavedGfx.tonemapMode;
			g_cfg.clarity       = g_mdSavedGfx.clarity;
			g_cfg.sharpness     = g_mdSavedGfx.sharpness;
			g_cfg.vibrance      = g_mdSavedGfx.vibrance;
			g_cfg.anisotropy    = g_mdSavedGfx.anisotropy;
			g_cfg.deband        = g_mdSavedGfx.deband;
			g_cfg.output10Bit   = g_mdSavedGfx.output10Bit;
			g_cfg.renderScale   = g_mdSavedGfx.renderScale;
			strncpy_s(g_cfg.lutName, g_mdSavedGfx.lutName, _TRUNCATE);
		} else {
			g_cfg.aoQuality     = 2;
			g_cfg.aoStrength    = 0.85f;
			g_cfg.msaaSamples   = 4;
			g_cfg.aaQuality     = 3;
			g_cfg.ssrQuality    = 1;
			g_cfg.giStrength    = 0.35f;
			g_cfg.rainFx        = true;
			g_cfg.rainLighting  = true;
			g_cfg.fogStrength   = 0.18f;
			g_cfg.csmQuality    = 2;
			g_cfg.sunShadows    = 0.65f;
			g_cfg.pbrRelief     = 0.65f;
			g_cfg.carPbr        = 0.85f;
			g_cfg.sunShafts     = 0.70f;
			g_cfg.winRefl       = 0.70f;
			g_cfg.neonGlow      = 0.75f;
			g_cfg.skyClouds     = 0.85f;
			g_cfg.dynLights     = 0.80f;
			g_cfg.clarity       = 0.03f;
			g_cfg.anisotropy    = 16;
			g_cfg.deband        = true;
		}
		g_mdPresetApplied = false;
		g_mdHasSavedGfx = false;
		ConfigNotifyChanged();
		ConfigSave();
		ChatMsg(MdTr("{FF6EC7}<" MD_NAME "> {FFFFFF}Вся графика: {A8FFB0}ON {CCCCCC}(выключить: /md off)",
		             "{FF6EC7}<" MD_NAME "> {FFFFFF}All graphics: {A8FFB0}ON {CCCCCC}(disable: /md off)"));
	} else if (_stricmp(cmd, "lang") == 0 || _stricmp(cmd, "language") == 0 || _stricmp(cmd, "english") == 0) {
		if (_stricmp(arg, "en") == 0 || _stricmp(arg, "eng") == 0 || _stricmp(arg, "english") == 0 || strcmp(arg, "1") == 0)
			g_cfg.english = true;
		else if (_stricmp(arg, "ru") == 0 || _stricmp(arg, "rus") == 0 || _stricmp(arg, "russian") == 0 || strcmp(arg, "0") == 0)
			g_cfg.english = false;
		else
			g_cfg.english = !g_cfg.english;
		ConfigSave();
		ChatMsg(g_cfg.english
			? "{FF6EC7}<" MD_NAME "> {FFFFFF}Language: {A8FFB0}English {CCCCCC}(ModernDisplay.ini rewritten)"
			: "{FF6EC7}<" MD_NAME "> {FFFFFF}Язык: {A8FFB0}Русский {CCCCCC}(ModernDisplay.ini перезаписан)");
	} else if (_stricmp(cmd, "backend") == 0 || _stricmp(cmd, "renderer") == 0) {
		if (_stricmp(arg, "d3d9") == 0 || _stricmp(arg, "dx9") == 0 || strcmp(arg, "0") == 0) {
			g_cfg.backend = RenderBackend::D3D9;
			ConfigSave();
			ChatMsg(MdTr("{FF6EC7}<" MD_NAME "> {FFFFFF}Рендер-бэкенд: {A8FFB0}D3D9Ex -> D3D11 {CCCCCC}(перезапусти игру; нужен для NVIDIA Inspector AO)",
			             "{FF6EC7}<" MD_NAME "> {FFFFFF}Render Backend: {A8FFB0}D3D9Ex -> D3D11 {CCCCCC}(restart game; enables NVIDIA Inspector AO)"));
		} else if (_stricmp(arg, "d3d11") == 0 || _stricmp(arg, "dx11") == 0 || strcmp(arg, "1") == 0) {
			g_cfg.backend = RenderBackend::D3D11;
			ConfigSave();
			ChatMsg(MdTr("{FF6EC7}<" MD_NAME "> {FFFFFF}Рендер-бэкенд: {A8FFB0}Native DirectX 11 {CCCCCC}(перезапусти игру; по умолчанию, макс. FPS)",
			             "{FF6EC7}<" MD_NAME "> {FFFFFF}Render Backend: {A8FFB0}Native DirectX 11 {CCCCCC}(restart game; default, max FPS)"));
		} else {
			char msg[256];
			snprintf(msg, sizeof(msg),
			         MdTr("{FF6EC7}<" MD_NAME "> {FFFFFF}Текущий бэкенд: {A8FFB0}%s {CCCCCC}(/md backend d3d11 | d3d9)",
			              "{FF6EC7}<" MD_NAME "> {FFFFFF}Current backend: {A8FFB0}%s {CCCCCC}(/md backend d3d11 | d3d9)"),
			         RenderBackendName(g_cfg.backend));
			ChatMsg(msg);
		}
	} else if (_stricmp(cmd, "esport") == 0 || _stricmp(cmd, "comp") == 0 || _stricmp(cmd, "fast") == 0 || _stricmp(cmd, "smooth") == 0) {
		const bool maxMinLat = (_stricmp(arg, "max") == 0 || _stricmp(arg, "min") == 0 || _stricmp(arg, "off") == 0);
		g_cfg.reflex       = ReflexMode::Boost;
		g_cfg.asyncPresent = false; // Zero async-thread handoff latency + tighter frametimes
		g_cfg.renderScale  = 1.0f;
		if (maxMinLat) {
			g_cfg.aoQuality     = 0;
			g_cfg.msaaSamples   = 0;
			g_cfg.aaQuality     = 0;
			g_cfg.ssrQuality    = 0;
			g_cfg.giStrength    = 0.0f;
			g_cfg.rainFx        = false;
			g_cfg.rainLighting  = false;
			g_cfg.bloomStrength = 0.0f;
			g_cfg.bloomFlare    = false;
			g_cfg.fogStrength   = 0.0f;
			g_cfg.csmQuality    = 0;
			g_cfg.sunShadows    = 0.0f;
			g_cfg.pbrRelief     = 0.0f;
			g_cfg.carPbr        = 0.0f;
			g_cfg.sunShafts     = 0.0f;
			g_cfg.winRefl       = 0.0f;
			g_cfg.neonGlow      = 0.0f;
			g_cfg.brightness    = 100;
			g_cfg.skyClouds     = 0.0f;
			g_cfg.dynLights     = 0.0f;
			g_cfg.tonemapMode   = 0;
			g_cfg.clarity       = 0.0f;
			g_cfg.sharpness     = 0.0f;
			g_cfg.vibrance      = 0.0f;
			g_cfg.deband        = false;
			g_cfg.lutName[0]    = 0;
			g_cfg.compareMode   = 0;
		} else {
			if (g_cfg.aoQuality > 1)  g_cfg.aoQuality  = 1; // Half-res Temporal XeGTAO (4x faster GPU)
			if (g_cfg.ssrQuality > 1) g_cfg.ssrQuality = 1; // Half-res SSR
			if (g_cfg.aaQuality == 3) g_cfg.aaQuality  = 1; // SMAA 1x (zero temporal ghosting & faster GPU)
		}
		if (_stricmp(arg, "vrr") == 0 || _stricmp(arg, "auto") == 0)
			g_cfg.fpsLimit = -1;
		ConfigNotifyChanged();
		ConfigSave();
		if (maxMinLat) {
			ChatMsg(MdTr("{FF6EC7}<" MD_NAME "> {FFFFFF}Режим {A8FFB0}ESPORT MAX{FFFFFF}: Reflex Boost+Sleep, Sync Present, 0ms Post-FX {CCCCCC}(/md esport — с лёгкой графикой)",
			             "{FF6EC7}<" MD_NAME "> {FFFFFF}Mode {A8FFB0}ESPORT MAX{FFFFFF}: Reflex Boost+Sleep, Sync Present, 0ms Post-FX {CCCCCC}(/md esport — with light GFX)"));
		} else {
			ChatMsg(MdTr("{FF6EC7}<" MD_NAME "> {FFFFFF}Режим {A8FFB0}ESPORT{FFFFFF}: Reflex Boost+Sleep, Sync Present, быстрые шейдеры {CCCCCC}(/md esport max — абсолютный минимум LAT)",
			             "{FF6EC7}<" MD_NAME "> {FFFFFF}Mode {A8FFB0}ESPORT{FFFFFF}: Reflex Boost+Sleep, Sync Present, fast shaders {CCCCCC}(/md esport max — absolute min LAT)"));
		}
	} else if (_stricmp(cmd, "hud") == 0 || _stricmp(cmd, "overlay") == 0) {
		g_cfg.overlay = ParseBoolArg(arg, g_cfg.overlay);
		ConfigNotifyChanged();
		ConfigSave();
		ChatPrintf("{FF6EC7}<" MD_NAME "> {FFFFFF}Telemetry HUD: {A8FFB0}%s", g_cfg.overlay ? "ON" : "OFF");
	} else if (_stricmp(cmd, "debug") == 0 || _stricmp(cmd, "dbg") == 0) {
		if (!arg[0] || _stricmp(arg, "dump") == 0 || _stricmp(arg, "info") == 0) {
			char c1[220] = {}, c2[220] = {}, c3[220] = {};
			ProfDumpDebugState(c1, sizeof(c1), c2, sizeof(c2), c3, sizeof(c3));
			ChatPrintf("{FF6EC7}<" MD_NAME " DBG> {FFFFFF}%s", c1);
			ChatPrintf("{CCCCCC}%s", c2);
			ChatPrintf("{CCCCCC}%s", c3);
			ChatMsg("{CCCCCC}/md debug {FFFFFF}sort <0|1> | inst <0|1> | batch <0|1> | 2d <0|1> | lights <0|1> | reset");
		} else if (_stricmp(arg, "sort") == 0) {
			g_cfg.dbgBucketSort = ParseBoolArg(arg2, g_cfg.dbgBucketSort);
			ConfigNotifyChanged();
			ChatPrintf("{FF6EC7}<" MD_NAME " DBG> {FFFFFF}BucketSort (Z-order): {A8FFB0}%s", g_cfg.dbgBucketSort ? "ON" : "OFF (exact D3D9 order)");
		} else if (_stricmp(arg, "inst") == 0 || _stricmp(arg, "instancing") == 0) {
			g_cfg.dbgInstancing = ParseBoolArg(arg2, g_cfg.dbgInstancing);
			ConfigNotifyChanged();
			ChatPrintf("{FF6EC7}<" MD_NAME " DBG> {FFFFFF}GPU Instancing: {A8FFB0}%s", g_cfg.dbgInstancing ? "ON" : "OFF");
		} else if (_stricmp(arg, "batch") == 0 || _stricmp(arg, "opaque") == 0) {
			g_cfg.dbgOpaqueBatch = ParseBoolArg(arg2, g_cfg.dbgOpaqueBatch);
			ConfigNotifyChanged();
			ChatPrintf("{FF6EC7}<" MD_NAME " DBG> {FFFFFF}OpaqueRun Batching: {A8FFB0}%s", g_cfg.dbgOpaqueBatch ? "ON" : "OFF (1:1 D3D9 replay)");
		} else if (_stricmp(arg, "2d") == 0 || _stricmp(arg, "2dbatch") == 0) {
			g_cfg.dbg2dBatch = ParseBoolArg(arg2, g_cfg.dbg2dBatch);
			ConfigNotifyChanged();
			ChatPrintf("{FF6EC7}<" MD_NAME " DBG> {FFFFFF}2D RHW Batching: {A8FFB0}%s", g_cfg.dbg2dBatch ? "ON" : "OFF");
		} else if (_stricmp(arg, "lights") == 0) {
			if (arg2[0]) {
				g_cfg.dynLights = ParseBoolArg(arg2, g_cfg.dynLights > 0.01f) ? 0.80f : 0.0f;
				ConfigNotifyChanged();
			}
			int nl = 0;
			SafeReadInt(reinterpret_cast<const void *>(0x00C3F0D0), &nl);
			ChatPrintf("{FF6EC7}<" MD_NAME " DBG> {FFFFFF}DynLights: {A8FFB0}%.0f%% {CCCCCC}| GTA CPointLights=%d/32", g_cfg.dynLights * 100.0f, nl);
		} else if (_stricmp(arg, "reset") == 0) {
			g_cfg.dbgOpaqueBatch = true;
			g_cfg.dbgBucketSort  = false;
			g_cfg.dbgInstancing  = true;
			g_cfg.dbg2dBatch     = true;
			ConfigNotifyChanged();
			ChatMsg("{FF6EC7}<" MD_NAME " DBG> {FFFFFF}All debug toggles reset to defaults (BucketSort=OFF)");
		} else {
			ChatMsg("{FF6EC7}<" MD_NAME " DBG> {CCCCCC}/md debug [dump | sort | inst | batch | 2d | lights | reset]");
		}
	} else if (_stricmp(cmd, "prof") == 0 || _stricmp(cmd, "profile") == 0 || _stricmp(cmd, "bench") == 0) {
		if (_stricmp(arg, "debug") == 0 || _stricmp(arg, "dbg") == 0 || _stricmp(arg, "info") == 0) {
			char c1[220] = {}, c2[220] = {}, c3[220] = {};
			ProfDumpDebugState(c1, sizeof(c1), c2, sizeof(c2), c3, sizeof(c3));
			ChatPrintf("{FF6EC7}<" MD_NAME " DBG> {FFFFFF}%s", c1);
			ChatPrintf("{CCCCCC}%s", c2);
			ChatPrintf("{CCCCCC}%s", c3);
		} else if (_stricmp(arg, "off") == 0 || strcmp(arg, "0") == 0 || _stricmp(arg, "stop") == 0 ||
		           (!arg[0] && ProfIsActive())) {
			ProfStopAndFinalize();
			ChatMsg(MdTr("{FF6EC7}<" MD_NAME "> {FFFFFF}Профайлер остановлен — отчёт сохранён в ModernDisplay.log",
			             "{FF6EC7}<" MD_NAME "> {FFFFFF}Profiler stopped — report saved to ModernDisplay.log"));
		} else {
			int sec = arg[0] ? atoi(arg) : 10;
			if (sec < 3) sec = 3;
			if (sec > 60) sec = 60;
			char c1[220] = {}, c2[220] = {}, c3[220] = {};
			ProfDumpDebugState(c1, sizeof(c1), c2, sizeof(c2), c3, sizeof(c3));
			ProfStart(sec);
			ChatPrintf(MdTr("{FF6EC7}<" MD_NAME "> {FFFFFF}Профайлер запущен на {A8FFB0}%d сек{FFFFFF} — отчёт + полный дебаг в ModernDisplay.log",
			                "{FF6EC7}<" MD_NAME "> {FFFFFF}Profiler running for {A8FFB0}%ds{FFFFFF} — report + full debug in ModernDisplay.log"), sec);
			ChatPrintf("{CCCCCC}%s", c1);
			ChatPrintf("{CCCCCC}%s", c2);
		}
	} else {
		ChatMsg(MdTr("{FF6EC7}<" MD_NAME "> {CCCCCC}Команды: /md on | off | light | native | vsync | fps | bgfps | async | reflex | prof | debug | ao | msaa | aa | ssr | gi | bloom | hud",
		             "{FF6EC7}<" MD_NAME "> {CCCCCC}Commands: /md on | off | light | native | vsync | fps | bgfps | async | reflex | prof | debug | ao | msaa | aa | ssr | gi | bloom | hud"));
	}
}

void TryRegisterCommand()
{
	if (g_cmdRegistered || !g_base || !g_ver || !g_fnAddCmd) return;
	void *pInput = nullptr;
	if (!SafeReadPtr(g_base + g_ver->input, &pInput) || !pInput) return;

	// Sanity check m_nCommandCount at +0x14DC before calling CInput::AddCommand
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

void SampTick()
{
	PollGameFrontendMouse();
	if (g_cmdRegistered && InterlockedCompareExchange(&g_profHasReport, 0, 0) != 0) {
		char l1[220] = {}, l2[220] = {};
		if (ProfPopChatReport(l1, sizeof(l1), l2, sizeof(l2))) {
			if (l1[0]) ChatPrintf("{FF6EC7}<" MD_NAME "> {A8FFB0}%s", l1);
			if (l2[0]) ChatPrintf("{FF6EC7}<" MD_NAME "> {CCCCCC}%s", l2);
		}
	}

	// Fast-path throttle once SA-MP detection/command registration/greeting has settled
	// so we never pay per-frame SEH __try/__except overhead at 1000+ FPS.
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
	ChatMsg("{FF6EC7}<" MD_NAME " v" MD_VERSION "> {FFFFFF}by {FF6EC7}" MD_AUTHOR " {FFFFFF}loaded! {CCCCCC}(/md)");
}
