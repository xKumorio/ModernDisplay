// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
// CS2 / Panorama-inspired native D3D11 in-game video settings menu (F11).
#include "settings_menu.h"

#include "../core/config.h"
#include "../core/log.h"
#include "../core/patch.h"
#include "../core/samp.h"
#include "../gfx/trilogy/trilogy_pipeline.h"

#include "imgui.h"
#include "imgui_internal.h"
#include "backends/imgui_impl_win32.h"
#include "backends/imgui_impl_dx11.h"

#include <algorithm>
#include <math.h>
#include <shellapi.h>
#include <stdio.h>
#include <string.h>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace {

// ------------------------------------------------------------------ state & sync

struct QueuedMsg {
	HWND   hwnd;
	UINT   msg;
	WPARAM wp;
	LPARAM lp;
};

CRITICAL_SECTION        g_msgCs = {};
bool                    g_msgCsInit = false;
std::vector<QueuedMsg>  g_msgQueue;

volatile LONG           g_menuOpen = 0;
volatile LONG           g_d3dReady = 0;
volatile LONG           g_dirtyConfig = 0;
volatile LONG           g_requestSave = 0;
volatile LONG           g_clearInputs = 0;

HWND                    g_hwnd = nullptr;
HHOOK                   g_msgHook = nullptr;
DWORD                   g_lastToggleTick = 0;
DWORD                   g_swallowEscUntil = 0;
bool                    g_f11PollWasDown = false;

// Cursor lock state (main thread only)
int                     g_cursorMode = 0;
DWORD                   g_cursorTick = 0;
volatile LONG           g_sampCursorActive = 0;
bool                    g_spLocked = false;
bool                    g_spSaved = false;
BYTE                    g_spOrig541DF5[5] = {};
BYTE                    g_spOrig53F417[5] = {};
BYTE                    g_spOrig53F41F[4] = {};
BYTE                    g_spOrig6194A0[1] = {};

// ImGui state (render thread only, or while presenter async thread is drained)
ImGuiContext           *g_imguiCtx = nullptr;
ImFont                 *g_fontBody = nullptr;
ImFont                 *g_fontTitle = nullptr;
ImFont                 *g_fontSmall = nullptr;
float                   g_fontBuiltScale = 0.0f;
float                   g_uiScale = 1.0f;
int                     g_activeTab = 0; // 0 = Graphics, 1 = Display & FPS, 2 = World, 3 = Compare
DWORD                   g_savedNoticeUntil = 0;
bool                    g_compareHoldingVanilla = false;
bool                    g_compareSavedTrilogy = false;

// Hover description state (per-frame)
const char             *g_hoverTitle = nullptr;
const char             *g_hoverDesc = nullptr;

// ------------------------------------------------------------------ palette (GTA V / CS2 native monochrome graphite)

constexpr ImU32 kColPanelBg       = IM_COL32(11, 12, 13, 236);   // deep neutral graphite
constexpr ImU32 kColPanelEdge     = IM_COL32(255, 255, 255, 16); // crisp 1px left edge
constexpr ImU32 kColDivider       = IM_COL32(255, 255, 255, 20); // subtle 1px hairline
constexpr ImU32 kColRowAlt        = IM_COL32(255, 255, 255, 5);  // subtle resting band
constexpr ImU32 kColActiveFill    = IM_COL32(238, 238, 234, 246);// crisp off-white inverted hover / active
constexpr ImU32 kColActiveText    = IM_COL32(12, 13, 15, 255);   // dark ink on active light bar
constexpr ImU32 kColActiveMuted   = IM_COL32(62, 65, 70, 255);   // muted dark ink on active bar
constexpr ImU32 kColControlBg     = IM_COL32(255, 255, 255, 14); // flat resting control surface
constexpr ImU32 kColControlHover  = IM_COL32(255, 255, 255, 28);
constexpr ImU32 kColBarTrack      = IM_COL32(255, 255, 255, 28);
constexpr ImU32 kColBarTrackInv   = IM_COL32(12, 13, 15, 48);
constexpr ImU32 kColTextPrimary   = IM_COL32(238, 238, 234, 255);// #EEEEEA
constexpr ImU32 kColTextSecondary = IM_COL32(150, 153, 158, 255);// #96999E
constexpr ImU32 kColTextDim       = IM_COL32(102, 105, 110, 255);// #66696E
constexpr ImU32 kColAccentWarm    = IM_COL32(226, 174, 68, 255); // restrained GTA SA amber (status / active fill only)

static inline const char *Tr(const char *ru, const char *en)
{
	return g_cfg.english ? en : ru;
}

static inline void EnsureMsgCs()
{
	if (!g_msgCsInit) {
		InitializeCriticalSection(&g_msgCs);
		g_msgCsInit = true;
	}
}

static void EnqueueMsg(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	EnsureMsgCs();
	EnterCriticalSection(&g_msgCs);
	if (g_msgQueue.size() < 256)
		g_msgQueue.push_back({ hwnd, msg, wp, lp });
	LeaveCriticalSection(&g_msgCs);
}

static bool IsInputMsg(UINT m)
{
	return (m >= WM_KEYFIRST && m <= WM_KEYLAST) || (m >= WM_MOUSEFIRST && m <= WM_MOUSELAST);
}

static void SetMenuOpenState(bool open)
{
	LONG prev = InterlockedExchange(&g_menuOpen, open ? 1 : 0);
	if ((prev != 0) != open) {
		g_lastToggleTick = GetTickCount();
		InterlockedExchange(&g_clearInputs, 1);
		if (!open && InterlockedExchange(&g_dirtyConfig, 0) != 0) {
			InterlockedExchange(&g_requestSave, 1);
		}
		Log("Menu: %s", open ? "opened (F11)" : "closed");
	}
}

// ------------------------------------------------------------------ singleplayer cursor lock (GTA SA 1.0 US)

static bool SafeReadBytes(const void *src, void *dst, size_t n)
{
	__try {
		memcpy(dst, src, n);
		return true;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
}

static bool IsGta10US()
{
	DWORD sig = 0;
	if (!SafeReadBytes((const void *)0x82457C, &sig, sizeof(sig))) return false;
	return sig == 0x94BF || *(const DWORD *)0x53F417 != 0;
}

static void SetDiMouseAcquired(bool acquire)
{
	__try {
		BYTE *psGlobal = *(BYTE **)0xC17054;
		if (!psGlobal) return;
		void *mouse = *(void **)(psGlobal + 0x1C);
		if (!mouse) return;
		void **vt = *(void ***)mouse;
		const int slot = acquire ? (0x1C / 4) : (0x20 / 4); // Acquire / Unacquire
		if (!vt || !vt[slot]) return;
		((HRESULT(__stdcall *)(void *))vt[slot])(mouse);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
	}
}

static void SetSingleplayerCursor(bool lock)
{
	if (lock == g_spLocked) return;
	if (!IsGta10US()) {
		g_spLocked = lock;
		return;
	}
	if (lock) {
		if (!g_spSaved) {
			if (!SafeReadBytes((const void *)0x541DF5, g_spOrig541DF5, 5) ||
			    !SafeReadBytes((const void *)0x53F417, g_spOrig53F417, 5) ||
			    !SafeReadBytes((const void *)0x53F41F, g_spOrig53F41F, 4) ||
			    !SafeReadBytes((const void *)0x6194A0, g_spOrig6194A0, 1))
				return;
			g_spSaved = true;
		}
		static const BYTE kNop5[5]  = { 0x90, 0x90, 0x90, 0x90, 0x90 };
		static const BYTE kSkip4[4] = { 0x33, 0xC0, 0x0F, 0x84 };
		static const BYTE kRet1[1]  = { 0xC3 };
		PatchBytes((void *)0x541DF5, kNop5, 5);
		PatchBytes((void *)0x53F417, kNop5, 5);
		PatchBytes((void *)0x53F41F, kSkip4, 4);
		PatchBytes((void *)0x6194A0, kRet1, 1);
		__try {
			*(DWORD *)0xB73424 = 0;
			*(DWORD *)0xB73428 = 0;
			((void(__cdecl *)())0x541BD0)(); // CPad::ClearMouseHistory
			((void(__cdecl *)())0x541DD0)(); // CPad::UpdatePads helper
		} __except (EXCEPTION_EXECUTE_HANDLER) {
		}
		SetDiMouseAcquired(false);
		ClipCursor(nullptr);
		g_spLocked = true;
	} else {
		if (g_spSaved) {
			PatchBytes((void *)0x541DF5, g_spOrig541DF5, 5);
			PatchBytes((void *)0x53F417, g_spOrig53F417, 5);
			PatchBytes((void *)0x53F41F, g_spOrig53F41F, 4);
			PatchBytes((void *)0x6194A0, g_spOrig6194A0, 1);
		}
		__try {
			*(DWORD *)0xB73424 = 0;
			*(DWORD *)0xB73428 = 0;
			((void(__cdecl *)())0x541BD0)();
		} __except (EXCEPTION_EXECUTE_HANDLER) {
		}
		SetDiMouseAcquired(true);
		g_spLocked = false;
	}
}

static bool IsSystemCursorVisible()
{
	CURSORINFO ci = {};
	ci.cbSize = sizeof(ci);
	return GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) != 0;
}

static void EnsureSystemCursorVisible()
{
	if (!IsSystemCursorVisible()) {
		for (int i = 0; i < 8; ++i) {
			if (::ShowCursor(TRUE) >= 0) break;
		}
	}
	static HCURSOR s_arrow = LoadCursorA(nullptr, IDC_ARROW);
	::SetCursor(s_arrow);
}

static void UpdateCursorLock()
{
	const bool open = (InterlockedCompareExchange(&g_menuOpen, 0, 0) != 0);
	const int want = open ? 2 : 0; // CURSOR_LOCKCAMANDCONTROL : CURSOR_NONE
	if (want == 0 && g_cursorMode == 0) return;

	DWORD now = GetTickCount();
	if (want == 0) {
		// Closing F11 menu: if a SA-MP dialog popped up while menu was open, keep SA-MP cursor alive for the dialog!
		if (g_spLocked) SetSingleplayerCursor(false);
		if (!SampIsDialogOpen()) {
			SampSetCursorMode(0);
		} else {
			EnsureSystemCursorVisible();
		}
		InterlockedExchange(&g_sampCursorActive, 0);
		g_cursorMode = 0;
		g_cursorTick = now;
		return;
	}

	if (want != g_cursorMode) {
		if (SampSetCursorMode(want)) {
			if (g_spLocked) SetSingleplayerCursor(false);
			InterlockedExchange(&g_sampCursorActive, 1);
			ClipCursor(nullptr);
		} else {
			InterlockedExchange(&g_sampCursorActive, 0);
			SetSingleplayerCursor(true);
			SetDiMouseAcquired(false);
			ClipCursor(nullptr);
		}
		g_cursorMode = want;
		g_cursorTick = now;
	}
}

// ------------------------------------------------------------------ WH_GETMESSAGE hook

static bool FilterInputMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	if (InterlockedCompareExchange(&g_d3dReady, 0, 0) == 0)
		return false;

	const bool open = (InterlockedCompareExchange(&g_menuOpen, 0, 0) != 0);
	const bool swallowEsc = (g_swallowEscUntil != 0 && (int)(g_swallowEscUntil - GetTickCount()) > 0);

	// Swallow trailing ESC keyup/repeat/char right after closing our menu so GTA pause menu never opens
	if (swallowEsc && wp == VK_ESCAPE &&
	    (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYUP || msg == WM_CHAR)) {
		return true;
	}

	if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) {
		// F11 toggles menu (ignore Alt+F11)
		if (wp == VK_F11 && !(lp & (1 << 29))) {
			if (!(lp & (1 << 30))) {
				DWORD now = GetTickCount();
				if (now - g_lastToggleTick >= 150) {
					SetMenuOpenState(!open);
					g_f11PollWasDown = true;
				}
			}
			return true;
		}
		// ESC closes open menu without opening GTA pause menu
		if (open && wp == VK_ESCAPE) {
			g_swallowEscUntil = GetTickCount() + 250;
			if (!(lp & (1 << 30))) {
				SetMenuOpenState(false);
			}
			return true;
		}
	}

	if ((msg == WM_KEYUP || msg == WM_SYSKEYUP) && wp == VK_F11 && !(lp & (1 << 29)))
		return true;

	// Always allow other key-ups through to the game so movement keys don't stick
	if (msg == WM_KEYUP || msg == WM_SYSKEYUP) {
		if (open) EnqueueMsg(hwnd, msg, wp, lp);
		return false;
	}

	if (!open || !IsInputMsg(msg))
		return false;

	EnqueueMsg(hwnd, msg, wp, lp);
	return true;
}

static LRESULT CALLBACK MenuGetMsgHook(int code, WPARAM wp, LPARAM lp)
{
	MSG *msg = (MSG *)lp;
	if (code == HC_ACTION && wp == PM_REMOVE && g_hwnd &&
	    (msg->hwnd == g_hwnd || IsChild(g_hwnd, msg->hwnd)) &&
	    FilterInputMessage(msg->hwnd, msg->message, msg->wParam, msg->lParam)) {
		msg->message = WM_NULL;
	}
	return CallNextHookEx(g_msgHook, code, wp, lp);
}

// ------------------------------------------------------------------ ImGui style & fonts

static void ApplyPanoramaStyle()
{
	ImGuiStyle &s = ImGui::GetStyle();
	s = ImGuiStyle();
	s.WindowPadding     = ImVec2(0.0f, 0.0f);
	s.FramePadding      = ImVec2(12.0f, 7.0f);
	s.ItemSpacing       = ImVec2(8.0f, 2.0f);
	s.ItemInnerSpacing  = ImVec2(8.0f, 6.0f);
	s.GrabMinSize       = 14.0f;
	s.ScrollbarSize     = 5.0f;
	s.ScrollbarRounding = 0.0f;
	s.WindowRounding    = 0.0f;
	s.FrameRounding     = 0.0f;
	s.WindowBorderSize  = 0.0f;
	s.ChildBorderSize   = 0.0f;
	s.PopupBorderSize   = 0.0f;
	s.AntiAliasedLines  = true;
	s.AntiAliasedFill   = true;

	ImVec4 *c = s.Colors;
	c[ImGuiCol_WindowBg]            = ImGui::ColorConvertU32ToFloat4(kColPanelBg);
	c[ImGuiCol_ChildBg]             = ImVec4(0, 0, 0, 0);
	c[ImGuiCol_Border]              = ImVec4(0, 0, 0, 0);
	c[ImGuiCol_Text]                = ImGui::ColorConvertU32ToFloat4(kColTextPrimary);
	c[ImGuiCol_TextDisabled]        = ImGui::ColorConvertU32ToFloat4(kColTextSecondary);
	c[ImGuiCol_ScrollbarBg]         = ImVec4(1.0f, 1.0f, 1.0f, 0.03f);
	c[ImGuiCol_ScrollbarGrab]       = ImVec4(1.0f, 1.0f, 1.0f, 0.24f);
	c[ImGuiCol_ScrollbarGrabHovered]= ImVec4(1.0f, 1.0f, 1.0f, 0.45f);
	c[ImGuiCol_ScrollbarGrabActive] = ImGui::ColorConvertU32ToFloat4(kColActiveFill);
	c[ImGuiCol_Separator]           = ImGui::ColorConvertU32ToFloat4(kColDivider);
	c[ImGuiCol_Button]              = ImGui::ColorConvertU32ToFloat4(kColControlBg);
	c[ImGuiCol_ButtonHovered]       = ImGui::ColorConvertU32ToFloat4(kColActiveFill);
	c[ImGuiCol_ButtonActive]        = ImGui::ColorConvertU32ToFloat4(kColActiveFill);
}

static float ComputeUiScale(UINT swapH)
{
	if (swapH == 0) return 1.0f;
	float s = (float)swapH / 1080.0f;
	if (s < 0.82f) s = 0.82f;
	if (s > 1.45f) s = 1.45f;
	return s;
}

static void LoadFonts(float scale)
{
	ImGuiIO &io = ImGui::GetIO();
	io.Fonts->Clear();

	const char *fontPaths[] = {
		"C:\\Windows\\Fonts\\bahnschrift.ttf",
		"C:\\Windows\\Fonts\\segoeui.ttf",
		"C:\\Windows\\Fonts\\arial.ttf",
	};
	const char *chosen = nullptr;
	for (const char *p : fontPaths) {
		if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) {
			chosen = p;
			break;
		}
	}

	const ImWchar *ranges = io.Fonts->GetGlyphRangesCyrillic();
	ImFontConfig cfg = {};
	cfg.OversampleH = 2;
	cfg.OversampleV = 2;
	cfg.PixelSnapH = true;

	const float szBody  = floorf(18.0f * scale + 0.5f);
	const float szTitle = floorf(23.0f * scale + 0.5f);
	const float szSmall = floorf(15.0f * scale + 0.5f);

	if (chosen) {
		g_fontBody  = io.Fonts->AddFontFromFileTTF(chosen, szBody, &cfg, ranges);
		g_fontTitle = io.Fonts->AddFontFromFileTTF(chosen, szTitle, &cfg, ranges);
		g_fontSmall = io.Fonts->AddFontFromFileTTF(chosen, szSmall, &cfg, ranges);
	}
	if (!g_fontBody) {
		g_fontBody  = io.Fonts->AddFontDefault();
		g_fontTitle = g_fontBody;
		g_fontSmall = g_fontBody;
	}
	g_fontBuiltScale = scale;
}

// ------------------------------------------------------------------ native game setting rows

static inline float Sc(float px) { return floorf(px * g_uiScale + 0.5f); }

static void SetHoverInfo(const char *title, const char *desc)
{
	g_hoverTitle = title;
	g_hoverDesc  = desc;
}

static void MarkGraphicsEdited()
{
	g_cfg.trilogyEnabled = HasAnyTrilogyEffectEnabled(g_cfg);
	g_cfg.preset = GraphicsPreset::Custom;
	SaveCustomGraphicsSnapshot();
	InterlockedExchange(&g_dirtyConfig, 1);
	ConfigNotifyChanged();
}

static void MarkSettingEdited()
{
	InterlockedExchange(&g_dirtyConfig, 1);
	ConfigNotifyChanged();
}

static void DrawSectionHeader(const char *label, bool first = false)
{
	if (!first) ImGui::Dummy(ImVec2(0.0f, Sc(16.0f)));
	ImDrawList *dl = ImGui::GetWindowDrawList();
	ImVec2 p = ImGui::GetCursorScreenPos();
	float w = ImGui::GetContentRegionAvail().x;
	const float h = Sc(24.0f);

	if (g_fontSmall) ImGui::PushFont(g_fontSmall);
	ImVec2 tSz = ImGui::CalcTextSize(label);
	dl->AddText(ImVec2(p.x + Sc(12.0f), p.y + floorf((h - tSz.y) * 0.5f)), kColTextDim, label);
	if (g_fontSmall) ImGui::PopFont();

	dl->AddLine(ImVec2(p.x + Sc(12.0f), p.y + h), ImVec2(p.x + w - Sc(12.0f), p.y + h), kColDivider, 1.0f);
	ImGui::Dummy(ImVec2(0.0f, h + Sc(4.0f)));
}

static bool RowToggle(const char *id, const char *label, bool &value,
                      const char *desc, bool isGraphics = false)
{
	const float rowH = Sc(38.0f);
	const float availW = ImGui::GetContentRegionAvail().x;
	ImVec2 pos = ImGui::GetCursorScreenPos();

	ImGui::PushID(id);
	bool clicked = ImGui::InvisibleButton("##row", ImVec2(availW, rowH));
	bool hovered = ImGui::IsItemHovered();
	bool rightClicked = hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right);
	ImGui::PopID();

	if (hovered) SetHoverInfo(label, desc);

	ImDrawList *dl = ImGui::GetWindowDrawList();
	if (hovered) {
		dl->AddRectFilled(pos, ImVec2(pos.x + availW, pos.y + rowH), kColActiveFill);
	}

	const bool dimmed = isGraphics && !g_cfg.trilogyEnabled;
	const bool visualOn = value && (!isGraphics || g_cfg.trilogyEnabled);

	ImU32 labelCol = hovered ? kColActiveText : (dimmed ? kColTextSecondary : kColTextPrimary);
	ImVec2 textSz = ImGui::CalcTextSize(label);
	dl->AddText(ImVec2(pos.x + Sc(12.0f), pos.y + floorf((rowH - textSz.y) * 0.5f)), labelCol, label);

	// Flat native game inline selector: <   Вкл / Выкл   >
	const float selW = Sc(148.0f);
	const float selX = pos.x + availW - selW - Sc(12.0f);
	const char *valText = visualOn ? Tr("Вкл", "On") : Tr("Выкл", "Off");
	ImVec2 vSz = ImGui::CalcTextSize(valText);
	ImU32 valCol = hovered ? kColActiveText : (visualOn ? kColTextPrimary : kColTextDim);
	ImU32 arrowCol = hovered ? kColActiveMuted : kColTextDim;

	const float textY = pos.y + floorf((rowH - vSz.y) * 0.5f);
	dl->AddText(ImVec2(selX, textY), arrowCol, "<");
	dl->AddText(ImVec2(selX + floorf((selW - vSz.x) * 0.5f), textY), valCol, valText);
	ImVec2 gtSz = ImGui::CalcTextSize(">");
	dl->AddText(ImVec2(selX + selW - gtSz.x, textY), arrowCol, ">");

	if (clicked || rightClicked) {
		if (isGraphics && !g_cfg.trilogyEnabled) {
			value = true;
			MarkGraphicsEdited();
		} else {
			value = !value;
			if (isGraphics) MarkGraphicsEdited();
			else            MarkSettingEdited();
		}
		return true;
	}
	return false;
}

static bool RowSliderFloat(const char *id, const char *label, float &value,
                           float minV, float maxV, const char *fmt,
                           const char *desc, bool isGraphics = true, float customStep = 0.0f)
{
	const float rowH = Sc(38.0f);
	const float availW = ImGui::GetContentRegionAvail().x;
	ImVec2 pos = ImGui::GetCursorScreenPos();

	const float valW = Sc(64.0f);
	const float trackW = Sc(168.0f);
	const float trackX = pos.x + availW - valW - trackW - Sc(22.0f);
	const float trackH = Sc(8.0f);
	const float trackY = pos.y + floorf((rowH - trackH) * 0.5f);

	ImGui::PushID(id);
	ImGui::InvisibleButton("##row", ImVec2(availW, rowH));
	const bool hovered = ImGui::IsItemHovered();
	const bool active  = ImGui::IsItemActive();
	ImGui::PopID();

	if (hovered || active) SetHoverInfo(label, desc);

	bool changed = false;
	if (active) {
		float mx = ImGui::GetIO().MousePos.x;
		float t = (mx - trackX) / trackW;
		if (t < 0.0f) t = 0.0f;
		if (t > 1.0f) t = 1.0f;
		float nv = minV + t * (maxV - minV);
		float step = (customStep > 0.0f) ? customStep : ((maxV - minV <= 0.5f) ? 0.01f : 0.05f);
		nv = roundf(nv / step) * step;
		if (nv < minV) nv = minV;
		if (nv > maxV) nv = maxV;
		if (fabsf(nv - value) > 0.0005f) {
			value = nv;
			changed = true;
		}
	}

	const bool lit = hovered || active;
	ImDrawList *dl = ImGui::GetWindowDrawList();
	if (lit) {
		dl->AddRectFilled(pos, ImVec2(pos.x + availW, pos.y + rowH), kColActiveFill);
	}

	const bool dimmed = isGraphics && !g_cfg.trilogyEnabled;
	ImU32 labelCol = lit ? kColActiveText : (dimmed ? kColTextSecondary : kColTextPrimary);
	ImVec2 textSz = ImGui::CalcTextSize(label);
	dl->AddText(ImVec2(pos.x + Sc(12.0f), pos.y + floorf((rowH - textSz.y) * 0.5f)), labelCol, label);

	float frac = (maxV > minV) ? ((value - minV) / (maxV - minV)) : 0.0f;
	if (frac < 0.0f) frac = 0.0f;
	if (frac > 1.0f) frac = 1.0f;

	// Sharp rectangular progress bar (GTA V / CS2 style, zero rounded balls)
	dl->AddRectFilled(ImVec2(trackX, trackY), ImVec2(trackX + trackW, trackY + trackH),
	                  lit ? kColBarTrackInv : kColBarTrack);
	ImU32 fillCol = lit ? kColActiveText : (dimmed ? kColTextDim : kColTextPrimary);
	if (frac > 0.001f) {
		dl->AddRectFilled(ImVec2(trackX, trackY), ImVec2(trackX + floorf(trackW * frac + 0.5f), trackY + trackH), fillCol);
	}
	// Crisp 2px vertical tick at current position
	float tickX = trackX + floorf(trackW * frac);
	dl->AddRectFilled(ImVec2(tickX - 1.0f, trackY - Sc(3.0f)), ImVec2(tickX + 1.0f, trackY + trackH + Sc(3.0f)), fillCol);

	char buf[32];
	snprintf(buf, sizeof(buf), fmt, value);
	ImVec2 vSz = ImGui::CalcTextSize(buf);
	dl->AddText(ImVec2(pos.x + availW - vSz.x - Sc(12.0f), pos.y + floorf((rowH - vSz.y) * 0.5f)),
	            lit ? kColActiveText : (dimmed ? kColTextDim : kColTextSecondary), buf);

	if (changed) {
		if (isGraphics) MarkGraphicsEdited();
		else            MarkSettingEdited();
	}
	return changed;
}

static bool RowSliderInt(const char *id, const char *label, int &value,
                         int minV, int maxV, const char *valText,
                         const char *desc)
{
	const float rowH = Sc(38.0f);
	const float availW = ImGui::GetContentRegionAvail().x;
	ImVec2 pos = ImGui::GetCursorScreenPos();

	ImVec2 vSz = ImGui::CalcTextSize(valText);
	const float valW = (std::max)(Sc(64.0f), vSz.x + Sc(8.0f));
	const float trackW = Sc(156.0f);
	const float trackX = pos.x + availW - valW - trackW - Sc(22.0f);
	const float trackH = Sc(8.0f);
	const float trackY = pos.y + floorf((rowH - trackH) * 0.5f);

	ImGui::PushID(id);
	ImGui::InvisibleButton("##row", ImVec2(availW, rowH));
	const bool hovered = ImGui::IsItemHovered();
	const bool active  = ImGui::IsItemActive();
	ImGui::PopID();

	if (hovered || active) SetHoverInfo(label, desc);

	bool changed = false;
	if (active) {
		float mx = ImGui::GetIO().MousePos.x;
		float t = (mx - trackX) / trackW;
		if (t < 0.0f) t = 0.0f;
		if (t > 1.0f) t = 1.0f;
		int nv = minV + (int)roundf(t * (float)(maxV - minV));
		if (nv < minV) nv = minV;
		if (nv > maxV) nv = maxV;
		if (nv != value) {
			value = nv;
			changed = true;
		}
	}

	const bool lit = hovered || active;
	ImDrawList *dl = ImGui::GetWindowDrawList();
	if (lit) {
		dl->AddRectFilled(pos, ImVec2(pos.x + availW, pos.y + rowH), kColActiveFill);
	}

	ImU32 labelCol = lit ? kColActiveText : kColTextPrimary;
	ImVec2 textSz = ImGui::CalcTextSize(label);
	dl->AddText(ImVec2(pos.x + Sc(12.0f), pos.y + floorf((rowH - textSz.y) * 0.5f)), labelCol, label);

	float frac = (maxV > minV) ? ((float)(value - minV) / (float)(maxV - minV)) : 0.0f;
	if (frac < 0.0f) frac = 0.0f;
	if (frac > 1.0f) frac = 1.0f;

	dl->AddRectFilled(ImVec2(trackX, trackY), ImVec2(trackX + trackW, trackY + trackH),
	                  lit ? kColBarTrackInv : kColBarTrack);
	ImU32 fillCol = lit ? kColActiveText : kColTextPrimary;
	if (frac > 0.001f) {
		dl->AddRectFilled(ImVec2(trackX, trackY), ImVec2(trackX + floorf(trackW * frac + 0.5f), trackY + trackH), fillCol);
	}
	float tickX = trackX + floorf(trackW * frac);
	dl->AddRectFilled(ImVec2(tickX - 1.0f, trackY - Sc(3.0f)), ImVec2(tickX + 1.0f, trackY + trackH + Sc(3.0f)), fillCol);

	dl->AddText(ImVec2(pos.x + availW - vSz.x - Sc(12.0f), pos.y + floorf((rowH - vSz.y) * 0.5f)),
	            lit ? kColActiveText : kColTextSecondary, valText);

	if (changed) MarkSettingEdited();
	return changed;
}

static bool RowCycleInt(const char *id, const char *label, int &value,
                        const int *values, const char *const *labels, int count,
                        const char *desc, bool isGraphics = false)
{
	int curIdx = 0;
	for (int i = 0; i < count; ++i) {
		if (values[i] == value) { curIdx = i; break; }
	}

	const float rowH = Sc(38.0f);
	const float availW = ImGui::GetContentRegionAvail().x;
	ImVec2 pos = ImGui::GetCursorScreenPos();

	ImGui::PushID(id);
	bool clicked = ImGui::InvisibleButton("##row", ImVec2(availW, rowH));
	bool hovered = ImGui::IsItemHovered();
	bool rightClicked = hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right);
	ImGui::PopID();

	if (hovered) SetHoverInfo(label, desc);

	ImDrawList *dl = ImGui::GetWindowDrawList();
	if (hovered) {
		dl->AddRectFilled(pos, ImVec2(pos.x + availW, pos.y + rowH), kColActiveFill);
	}

	const bool dimmed = isGraphics && !g_cfg.trilogyEnabled;
	ImU32 labelCol = hovered ? kColActiveText : (dimmed ? kColTextSecondary : kColTextPrimary);
	ImVec2 textSz = ImGui::CalcTextSize(label);
	dl->AddText(ImVec2(pos.x + Sc(12.0f), pos.y + floorf((rowH - textSz.y) * 0.5f)), labelCol, label);

	const float selW = Sc(148.0f);
	const float selX = pos.x + availW - selW - Sc(12.0f);
	const char *valText = labels[curIdx];
	ImVec2 vSz = ImGui::CalcTextSize(valText);
	const bool isOff = (values[curIdx] == 0);
	ImU32 valCol = hovered ? kColActiveText : ((dimmed || isOff) ? kColTextDim : kColTextPrimary);
	ImU32 arrowCol = hovered ? kColActiveMuted : kColTextDim;

	const float textY = pos.y + floorf((rowH - vSz.y) * 0.5f);
	dl->AddText(ImVec2(selX, textY), arrowCol, "<");
	dl->AddText(ImVec2(selX + floorf((selW - vSz.x) * 0.5f), textY), valCol, valText);
	ImVec2 gtSz = ImGui::CalcTextSize(">");
	dl->AddText(ImVec2(selX + selW - gtSz.x, textY), arrowCol, ">");

	if (clicked || rightClicked) {
		int dir = 1;
		if (rightClicked) {
			dir = -1;
		} else {
			float mx = ImGui::GetIO().MousePos.x;
			if (mx >= selX && mx < selX + selW * 0.38f) dir = -1;
		}
		int nextIdx = (curIdx + dir + count) % count;
		value = values[nextIdx];
		if (isGraphics) MarkGraphicsEdited();
		else            MarkSettingEdited();
		return true;
	}
	return false;
}

// ------------------------------------------------------------------ tab builders

static void DrawGraphicsTab()
{
	DrawSectionHeader(Tr("ОСВЕЩЕНИЕ И ТЕНИ", "LIGHTING & SHADOWS"), true);

	RowToggle("classic_light",
		Tr("Классическое освещение", "Classic Lighting"),
		g_cfg.classicLighting,
		Tr("Оригинальная цветовая палитра GTA:SA для всех 23 погод и 24 часов суток. Убирает «пластиковый» оттенок.",
		   "Authentic GTA:SA color palette across all 23 weathers and 24 hours."),
		true);

	{
		static const int vals[] = { 0, 1, 2, 3, 4 };
		const char *lbls[] = { Tr("Выкл", "Off"), "1024", "2048", "4096", "8192" };
		if (RowCycleInt("shadows",
			Tr("Тени от солнца и луны", "Sun & Moon Shadows"),
			g_cfg.shadowsQuality, vals, lbls, 5,
			Tr("3-каскадные мягкие тени от зданий, деревьев и транспорта. 4096/8192 максимально чёткие для мощных GPU, 2048 баланс, 1024 быстрее.",
			   "3-cascade soft sun/moon shadows. 4096/8192 ultra-sharp for high-end GPUs, 2048 balanced, 1024 fastest."),
			true) && g_cfg.shadowsQuality > 0 && g_cfg.shadowStrength <= 0.01f) {
			g_cfg.shadowStrength = 0.825f;
			SaveCustomGraphicsSnapshot();
		}
	}

	if (g_cfg.shadowsQuality > 0) {
		RowSliderFloat("shadow_str",
			Tr("Плотность теней", "Shadow Density"),
			g_cfg.shadowStrength, 0.0f, 1.0f, "%.2f",
			Tr("Насколько тёмными выглядят тени. Не влияет на FPS.",
			   "Controls how dark shadows appear. Zero FPS impact."),
			true);

		RowToggle("contact_sh",
			Tr("Контактные тени", "Contact Shadows"),
			g_cfg.contactShadows,
			Tr("Мелкие тени в местах стыка колёс, ног и объектов с землёй. Почти не влияет на FPS.",
			   "Fine screen-space shadows where tires, feet and props meet the ground."),
			true);
	}

	{
		static const int vals[] = { 0, 1, 2, 3 };
		const char *lbls[] = { Tr("Выкл", "Off"), Tr("Низкое", "Low"), Tr("Среднее", "Medium"), Tr("Высокое", "High") };
		if (RowCycleInt("ao_qual",
			Tr("Затенение углов (GTAO)", "Ambient Occlusion (GTAO)"),
			g_cfg.aoQuality, vals, lbls, 4,
			Tr("Объёмное затенение в углах зданий, под машинами и у бордюров. Выше качество, ниже FPS.",
			   "Adds realistic depth shading in corners, under vehicles and curbs."),
			true) && g_cfg.aoQuality > 0 && g_cfg.aoStrength <= 0.01f) {
			g_cfg.aoStrength = 1.00f;
			SaveCustomGraphicsSnapshot();
		}
	}

	if (g_cfg.aoQuality > 0) {
		RowSliderFloat("ao_str",
			Tr("Сила затенения AO", "AO Strength"),
			g_cfg.aoStrength, 0.0f, 2.0f, "%.2f",
			Tr("Интенсивность теней в углах и стыках поверхностей. Не влияет на FPS.",
			   "Intensity of ambient occlusion shading. Zero FPS impact."),
			true);
	}

	if (RowToggle("ssgi",
		Tr("Отражённый свет (SSGI)", "Indirect Light (SSGI)"),
		g_cfg.ssgiEnabled,
		Tr("Мягкий отскок цвета от асфальта, стен и неона на соседние поверхности. Умеренно нагружает GPU.",
		   "Soft indirect color bounce from roads, walls and neon onto nearby surfaces."),
		true) && g_cfg.ssgiEnabled && g_cfg.ssgiStrength <= 0.01f) {
		g_cfg.ssgiStrength = 0.85f;
		SaveCustomGraphicsSnapshot();
	}

	if (g_cfg.ssgiEnabled) {
		RowSliderFloat("ssgi_str",
			Tr("Сила отражённого света", "SSGI Strength"),
			g_cfg.ssgiStrength, 0.0f, 1.5f, "%.2f",
			Tr("Яркость цветных отскоков света от окружающих поверхностей.",
			   "Brightness of indirect color bounce lighting."),
			true);
	}

	RowSliderFloat("dyn_lights",
		Tr("Динамическое освещение", "Dynamic Lights"),
		g_cfg.dynLights, 0.0f, 1.5f, "%.2f",
		Tr("Яркость уличных фонарей, неоновых вывесок и точечных источников света ночью.",
		   "Brightness of streetlights, point lights and analytical coronas at night."),
		true);

	RowToggle("veh_lights",
		Tr("Фары, стопы и мигалки", "Vehicle Headlights & Sirens"),
		g_cfg.vehicleLights,
		Tr("Реалистичные лучи фар, красные стоп-сигналы, сирены спецтехники и вспышки выстрелов.",
		   "Live dual IES headlights, brake lights, emergency sirens and muzzle flashes."),
		true);

	DrawSectionHeader(Tr("ОТРАЖЕНИЯ И ВОДА", "REFLECTIONS & WATER"));

	RowToggle("water",
		Tr("Вода Trilogy", "Trilogy Water"),
		g_cfg.waterEnabled,
		Tr("Объёмные волны, пена у берега, плавный горизонт без мерцания и подводная дымка.",
		   "Detailed waves, shoreline froth, anti-sparkle horizon and underwater tint."),
		true);

	RowToggle("ssr",
		Tr("Отражения в реальном времени (SSR)", "Screen-Space Reflections"),
		g_cfg.ssrEnabled,
		Tr("Отражения мира в воде, лужах и на кузовах авто. Заметно влияет на FPS при высоком разрешении.",
		   "Real-time reflections in water, puddles and vehicle paint."),
		true);

	RowToggle("env_cube",
		Tr("Кубмапа окружения 360°", "360° Environment Cubemap"),
		g_cfg.envCubemap,
		Tr("Динамические отражения неба и улиц на стёклах, хроме и краске машин.",
		   "Dynamic 360° reflections of sky and streets on glass, chrome and car paint."),
		true);

	RowToggle("car_pbr",
		Tr("Лак и блики на авто", "Vehicle ClearCoat PBR"),
		g_cfg.carPbr,
		Tr("Двухслойное лакокрасочное покрытие автомобилей с аккуратными бликами солнца и фонарей.",
		   "Two-layer vehicle clearcoat finish with realistic specular highlights."),
		true);

	RowToggle("wet_roads",
		Tr("Мокрый асфальт и лужи", "Wet Roads & Puddles"),
		g_cfg.wetRoads,
		Tr("Затемнение мокрого асфальта и зеркальные лужи во время дождя.",
		   "Darkened wet asphalt and reflective puddles during rain."),
		true);

	RowToggle("rain_ripples",
		Tr("Круги от капель дождя", "Raindrop Ripples"),
		g_cfg.rainRipples,
		Tr("Анимированные круги от капель на лужах и мокрой дороге под дождём.",
		   "Animated raindrop ripples across puddles and wet pavement."),
		true);

	RowToggle("auto_norm",
		Tr("Авто-рельеф текстур", "Auto Normal Maps"),
		g_cfg.autoNormals,
		Tr("Автоматически добавляет микрорельеф и шероховатость кирпичу, асфальту и дорогам.",
		   "Automatically generates surface relief and roughness for roads and walls."),
		true);

	DrawSectionHeader(Tr("НЕБО, ТУМАН И ЭФФЕКТЫ", "SKY, FOG & EFFECTS"));

	RowToggle("sky_clouds",
		Tr("Небо и облака", "Sky & Volumetric Clouds"),
		g_cfg.skyClouds,
		Tr("Двухслойные облака, звёздное небо ночью, солнце, луна и радуга после дождя.",
		   "Two-layer clouds, night stars, sun/moon discs and rainbows after rain."),
		true);

	RowSliderFloat("light_shafts",
		Tr("Лучи солнца", "Sun Light Shafts"),
		g_cfg.lightShafts, 0.0f, 1.5f, "%.2f",
		Tr("Объёмные солнечные лучи сквозь здания и кроны деревьев на рассвете и закате.",
		   "Volumetric sun rays streaming past buildings and trees."),
		true);

	RowSliderFloat("fog",
		Tr("Высотный туман", "Height Fog"),
		g_cfg.fogIntensity, 0.0f, 1.5f, "%.2f",
		Tr("Мягкая воздушная перспектива и дымка вдали, скрывающая резкий край прорисовки.",
		   "Atmospheric distance haze that softens the draw-distance horizon."),
		true);

	RowSliderFloat("atmo",
		Tr("Атмосфера и ночное зарево", "Atmosphere & City Glow"),
		g_cfg.atmosphere, 0.0f, 1.5f, "%.2f",
		Tr("Мягкая подсветка от неба, отражение от земли и тёплое зарево ночного города.",
		   "Sky hemisphere fill, ground uplighting and night city horizon glow."),
		true);

	RowToggle("foliage_sss",
		Tr("Просвет листвы и кожи", "Foliage & Skin SSS"),
		g_cfg.foliageSss,
		Tr("Тёплое просвечивание солнца сквозь листья деревьев и мягкое освещение персонажей.",
		   "Backlit sunlight transmission through leaves and softer character lighting."),
		true);

	RowToggle("weather_fx",
		Tr("Погодные эффекты", "Weather FX"),
		g_cfg.weatherFx,
		Tr("Марево жары в пустыне Лас-Вентураса и песчаная дымка в карьерах.",
		   "Desert heat haze in Las Venturas and dust atmosphere in quarries."),
		true);

	DrawSectionHeader(Tr("СГЛАЖИВАНИЕ И ЦВЕТ", "ANTI-ALIASING & COLOR"));

	{
		static const int vals[] = { 0, 2, 4 };
		const char *lbls[] = { Tr("Выкл", "Off"), "2x MSAA", "4x MSAA" };
		RowCycleInt("msaa",
			Tr("Аппаратное сглаживание", "Hardware MSAA"),
			g_cfg.msaaSamples, vals, lbls, 3,
			Tr("Убирает «лесенки» на краях объектов без мыла. 4x MSAA даёт максимальную чёткость, 2x легче для GPU.",
			   "Eliminates jagged edges with zero blur. 4x is sharpest, 2x is lighter."),
			true);
	}

	{
		static const int vals[] = { 1, 4, 8, 16 };
		const char *lbls[] = { "1x", "4x", "8x", "16x" };
		RowCycleInt("aniso",
			Tr("Анизотропная фильтрация", "Anisotropic Filtering"),
			g_cfg.anisoLevel, vals, lbls, 4,
			Tr("Делает дороги и разметку вдали чёткими вместо размытых. 16x почти не влияет на FPS.",
			   "Keeps distant roads and markings crisp. 16x has negligible FPS cost."),
			true);
	}

	{
		static const int vals[] = { 0, 1 };
		const char *lbls[] = { Tr("Выкл", "Off"), Tr("Вкл", "On") };
		RowCycleInt("taa",
			Tr("Временное сглаж. (TAA)", "Temporal AA (TAA)"),
			g_cfg.taaQuality, vals, lbls, 2,
			Tr("Сглаживает мерцание тонких проводов и листвы в движении. При 4x MSAA обычно не требуется.",
			   "Reduces shimmer on wires and foliage in motion. Optional with 4x MSAA."),
			true);
	}

	RowSliderFloat("sharpen",
		Tr("Контрастная резкость", "Crispness Sharpen"),
		g_cfg.taaSharpen, 0.0f, 1.0f, "%.2f",
		Tr("Добавляет аккуратную чёткость деталям и текстурам без артефактов. Не влияет на FPS.",
		   "Subtle contrast sharpening for crisp textures. Zero FPS impact."),
		true);

	RowToggle("tonemap",
		Tr("Кино-тонмаппинг ACES", "ACES Filmic Tonemapper"),
		g_cfg.tonemapEnabled,
		Tr("Убирает выжженные белые пересветы от солнца и фар, сохраняя естественные цвета.",
		   "Prevents blown-out highlights from sun and headlights with filmic contrast."),
		true);

	RowSliderFloat("exposure",
		Tr("Экспозиция", "Exposure"),
		g_cfg.exposure, 0.50f, 1.50f, "%.2f",
		Tr("Общая яркость 3D-картинки (не затрагивает интерфейс и чат SA-MP).",
		   "Overall 3D scene brightness (does not affect HUD or SA-MP chat)."),
		true);

	RowSliderFloat("saturation",
		Tr("Насыщенность цвета", "Color Saturation"),
		g_cfg.saturation, 0.50f, 1.50f, "%.2f",
		Tr("Делает цвета мира более сочными или, наоборот, более спокойными.",
		   "Controls how vivid or muted the world colors appear."),
		true);

	RowSliderFloat("bloom",
		Tr("Свечение (HDR Bloom)", "HDR Bloom"),
		g_cfg.bloomIntensity, 0.0f, 1.5f, "%.2f",
		Tr("Мягкий ореол вокруг ярких источников: солнца, фар, фонарей и неоновых вывесок.",
		   "Soft glow around bright lights: sun, headlights, streetlamps and neon."),
		true);
}

static void DrawDisplayTab()
{
	DrawSectionHeader(Tr("ЗАДЕРЖКА И КАДРЫ", "LATENCY & FRAME RATE"), true);

	{
		static const int vals[] = { 0, 1, 2 };
		const char *lbls[] = { Tr("Выкл", "Off"), Tr("Вкл", "On"), "Boost" };
		int reflexInt = (int)g_cfg.reflex;
		if (RowCycleInt("reflex",
			Tr("NVIDIA Reflex / Low Latency", "NVIDIA Reflex / Low Latency"),
			reflexInt, vals, lbls, 3,
			Tr("Снижает задержку ввода (input lag) между мышью и кадром на экране. Boost дополнительно держит частоты GPU.",
			   "Reduces input lag between mouse movement and display. Boost keeps GPU clocks up."),
			false)) {
			g_cfg.reflex = (ReflexMode)reflexInt;
		}
	}

	RowToggle("vsync",
		Tr("Вертикальная синхронизация", "VSync"),
		g_cfg.vsync,
		Tr("Убирает разрывы кадра, но увеличивает задержку мыши. Для минимального инпут-лага держите выключенной.",
		   "Eliminates screen tearing at the cost of extra input lag. Keep Off for lowest latency."),
		false);

	{
		static const int vals[] = { 0, -1, 60, 90, 100, 120, 144, 165, 240, 360 };
		const char *lbls[] = { Tr("Выкл", "Off"), Tr("Авто (VRR)", "Auto (VRR)"), "60", "90", "100", "120", "144", "165", "240", "360" };
		RowCycleInt("fps_limit",
			Tr("Ограничение FPS", "FPS Limit"),
			g_cfg.fpsLimit, vals, lbls, 10,
			Tr("Точный ограничитель кадров с ровным фреймтаймом. «Авто (VRR)» ставит Hz−3 для G-Sync / FreeSync.",
			   "Precision frame pacer. Auto (VRR) caps to RefreshHz-3 for G-Sync/FreeSync."),
			false);
	}

	{
		static const int vals[] = { 0, 15, 30, 60 };
		const char *lbls[] = { Tr("Выкл", "Off"), "15", "30", "60" };
		RowCycleInt("bg_fps",
			Tr("Лимит FPS в фоне", "Background FPS Cap"),
			g_cfg.bgFpsLimit, vals, lbls, 4,
			Tr("Снижает нагрузку на видеокарту и шум вентиляторов, когда игра свёрнута по Alt+Tab.",
			   "Saves GPU power and heat while the game is minimized or unfocused."),
			false);
	}

	RowToggle("async_pres",
		Tr("Асинхронный вывод D3D11", "Async D3D11 Present"),
		g_cfg.asyncPresent,
		Tr("Выносит отправку кадра на монитор в отдельный поток. Повышает FPS и плавность в городе.",
		   "Moves frame presentation to a dedicated thread for higher FPS and smoother pacing."),
		false);

	DrawSectionHeader(Tr("ОПТИМИЗАЦИЯ РЕНДЕРА", "RENDER OPTIMIZATIONS"));

	RowToggle("hiz_cull",
		Tr("Hi-Z отсечение объектов", "Hi-Z Occlusion Culling"),
		g_cfg.hizCull,
		Tr("Отсекает невидимые объекты за зданиями и стенами на GPU для стабильного прироста FPS.",
		   "Skips drawing hidden objects behind buildings for a steady FPS boost."),
		false);

	RowToggle("state_cache",
		Tr("Кэш состояний (SSE2)", "D3D9 State Cache"),
		g_cfg.stateCache,
		Tr("Убирает лишние повторяющиеся вызовы движка GTA:SA. Ускоряет CPU в нагруженных сценах.",
		   "Filters redundant GTA:SA render-state calls to reduce CPU overhead."),
		false);

	RowToggle("smart_man",
		Tr("Умное обновление текстур", "Smart Texture Updates"),
		g_cfg.smartManaged,
		Tr("Обновляет только изменённые участки текстур, уменьшая микрофризы при подгрузке карты.",
		   "Uploads only dirty texture regions to reduce streaming stutters."),
		false);

	RowToggle("async_shot",
		Tr("Мгновенные F8-скриншоты", "Instant Async F8 Screenshots"),
		g_cfg.asyncScreenshot,
		Tr("Сохраняет скриншоты F8 в фоне без зависания игры на 1–2 секунды.",
		   "Saves F8 screenshots asynchronously with zero game freeze."),
		false);

	DrawSectionHeader(Tr("ЭКРАН И ИНТЕРФЕЙС", "DISPLAY & INTERFACE"));

	{
		static const int vals[] = { 0, 1, 2 };
		const char *lbls[] = { Tr("Растянуть", "Stretch"), Tr("Пропорции", "Aspect"), Tr("Целое", "Integer") };
		int scInt = (int)g_cfg.scaling;
		if (RowCycleInt("scaling",
			Tr("Масштабирование экрана", "Display Scaling"),
			scInt, vals, lbls, 3,
			Tr("Как растягивается картинка, если разрешение игры ниже монитора (например, 4:3 на 16:9).",
			   "How lower game resolutions scale to your monitor (Stretch, Aspect, Integer)."),
			false)) {
			g_cfg.scaling = (ScalingMode)scInt;
		}
	}

	RowToggle("native_res",
		Tr("Родное разрешение монитора", "Native Output Resolution"),
		g_cfg.nativeResolution,
		Tr("Рендерит игру в полном разрешении монитора в режиме без рамок (Borderless).",
		   "Renders at full native monitor resolution in borderless fullscreen."),
		false);

	RowToggle("windowed",
		Tr("Оконный режим при старте", "Launch Windowed"),
		g_cfg.forceWindowed,
		Tr("Запускает игру в обычном окне вместо полноэкранного режима без рамок. Также доступно по Alt+Enter.",
		   "Starts in a regular window instead of borderless fullscreen (also Alt+Enter)."),
		false);

	RowToggle("uifix",
		Tr("Фикс UI и курсора в окне", "Windowed UI & Mouse Fix"),
		g_cfg.windowUiFix,
		Tr("Корректно пересчитывает координаты мыши и меню в оконном режиме и при 4:3.",
		   "Fixes mouse cursor and UI coordinate projection in windowed and 4:3 modes."),
		false);

	RowToggle("hud_overlay",
		Tr("HUD телеметрии (Alt+F10)", "Telemetry HUD (Alt+F10)"),
		g_cfg.overlay,
		Tr("Компактная строка внизу экрана с FPS, 1% Low, фреймтаймом и задержкой Reflex.",
		   "Minimal bottom-center bar showing FPS, 1% Low, frame time and Reflex latency."),
		false);

	{
		static const int vals[] = { 0, 1 };
		const char *lbls[] = { "Русский", "English" };
		int langInt = g_cfg.english ? 1 : 0;
		if (RowCycleInt("lang",
			Tr("Язык меню и конфига", "Language"),
			langInt, vals, lbls, 2,
			Tr("Переключает язык этого меню и комментариев в файле ModernDisplay.ini.",
			   "Switches language of this menu and ModernDisplay.ini comments."),
			false)) {
			g_cfg.english = (langInt != 0);
		}
	}
}

static bool FlatActionButton(const char *id, const char *label, float w, float h, bool emphasized = false)
{
	ImVec2 pos = ImGui::GetCursorScreenPos();
	ImGui::PushID(id);
	bool clicked = ImGui::InvisibleButton("##btn", ImVec2(w, h));
	bool hovered = ImGui::IsItemHovered();
	bool held    = ImGui::IsItemActive();
	ImGui::PopID();

	ImDrawList *dl = ImGui::GetWindowDrawList();
	bool lit = emphasized || hovered || held;
	ImU32 bg = lit ? kColActiveFill : kColControlBg;
	ImU32 fg = lit ? kColActiveText : kColTextPrimary;
	dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), bg);
	if (!lit) {
		dl->AddRect(pos, ImVec2(pos.x + w, pos.y + h), kColDivider, 0.0f, 0, 1.0f);
	}

	ImVec2 tSz = ImGui::CalcTextSize(label);
	dl->AddText(ImVec2(pos.x + floorf((w - tSz.x) * 0.5f), pos.y + floorf((h - tSz.y) * 0.5f)), fg, label);
	return clicked;
}

static const char *WeatherShortName(int id)
{
	switch (id) {
	case 0:  return Tr("Ясно LS", "ExtraSunny LA");
	case 1:  return Tr("Солнечно LS", "Sunny LA");
	case 2:  return Tr("Смог LS", "Smog LA");
	case 3:  return Tr("Солн. смог", "Sunny Smog");
	case 4:  return Tr("Облачно LS", "Cloudy LA");
	case 5:  return Tr("Солнечно SF", "Sunny SF");
	case 6:  return Tr("Ясно SF", "ExtraSunny SF");
	case 7:  return Tr("Облачно SF", "Cloudy SF");
	case 8:  return Tr("Дождь SF", "Rainy SF");
	case 9:  return Tr("Туман SF", "Foggy SF");
	case 10: return Tr("Солнечно LV", "Sunny Vegas");
	case 11: return Tr("Ясно LV", "ExtraSunny LV");
	case 12: return Tr("Облачно LV", "Cloudy LV");
	case 13: return Tr("Ясно село", "ExtraSunny Ctry");
	case 14: return Tr("Солн. село", "Sunny Ctry");
	case 15: return Tr("Обл. село", "Cloudy Ctry");
	case 16: return Tr("Гроза", "Storm");
	case 17: return Tr("Жара пуст.", "Hot Desert");
	case 18: return Tr("Солн. пуст.", "Sunny Desert");
	case 19: return Tr("Песч. буря", "Sandstorm");
	case 20: return Tr("Под водой", "Underwater");
	case 21: return Tr("Фиолет.", "ExtraCol 1");
	case 22: return Tr("Оранж.", "ExtraCol 2");
	default: return Tr("Кастом", "Custom");
	}
}

static void DrawWorldTab()
{
	DrawSectionHeader(Tr("ПРОРИСОВКА И ТУМАН", "DRAW DISTANCE & FOG"), true);

	RowToggle("w_dd_on",
		Tr("Своя дальность прорисовки", "Custom Draw Distance"),
		g_cfg.drawDistOverride,
		Tr("Переопределяет дальность прорисовки GTA:SA (farClip) с высшим приоритетом. Выкл по умолчанию — не конфликтует с другими скриптами.",
		   "Overrides GTA:SA farClip draw distance with top priority. Off by default — zero conflict with other mods."),
		false);
	if (g_cfg.drawDistOverride) {
		RowSliderFloat("w_dd_val",
			Tr("Дистанция прорисовки", "Draw Distance"),
			g_cfg.drawDist, 100.0f, 3600.0f, "%.0f m",
			Tr("Дальность видимости мира в метрах (100..3600 м). Меньше — выше FPS, больше — видна вся карта.",
			   "World far clip plane in meters (100..3600 m). Lower boosts FPS; higher reveals the entire map."),
			false, 25.0f);
	}

	RowToggle("w_fog_on",
		Tr("Своя дальность тумана", "Custom Fog Distance"),
		g_cfg.fogDistOverride,
		Tr("Управляет дистанцией начала тумана (fogStart) в ванильной игре и Trilogy. Выкл по умолчанию.",
		   "Overrides fog start distance (fogStart) in both vanilla and Trilogy modes. Off by default."),
		false);
	if (g_cfg.fogDistOverride) {
		RowSliderFloat("w_fog_val",
			Tr("Начало тумана", "Fog Start"),
			g_cfg.fogDist, 0.0f, 3600.0f, "%.0f m",
			Tr("Дистанция начала тумана: 0–150 м — густой туман, 300–800 м — дымка, 3600 м — полностью убрать туман.",
			   "Fog start distance: 0–150 m = dense fog, 300–800 m = light haze, 3600 m = disable fog completely."),
			false, 10.0f);
	}

	RowToggle("w_lod_on",
		Tr("Свой множитель LOD", "Custom LOD Distance"),
		g_cfg.lodDistOverride,
		Tr("Масштабирует дистанцию переключения моделей на низкополигональные LOD. Выкл по умолчанию.",
		   "Scales building and object LOD switch distance. Off by default."),
		false);
	if (g_cfg.lodDistOverride) {
		RowSliderFloat("w_lod_val",
			Tr("Множитель LOD", "LOD Multiplier"),
			g_cfg.lodDistMult, 0.50f, 5.00f, "%.2fx",
			Tr("0.50x — быстрее переходит на LOD (+FPS), 2.00x–5.00x — здания остаются детальными вдалеке.",
			   "0.50x switches to LODs earlier (+FPS); 2.00x–5.00x keeps high-detail models farther out."),
			false, 0.10f);
	}

	DrawSectionHeader(Tr("ВРЕМЯ И ПОГОДА", "TIME & WEATHER"));

	RowToggle("w_time_on",
		Tr("Зафиксировать время", "Lock Time of Day"),
		g_cfg.timeOverride,
		Tr("Фиксирует внутриигровое время поверх сервера SA-MP и других скриптов. При выключении время снова управляется сервером.",
		   "Locks in-game clock with priority over SA-MP server and other scripts. When off, server time resumes."),
		false);
	if (g_cfg.timeOverride) {
		char hBuf[24], mBuf[24];
		snprintf(hBuf, sizeof(hBuf), "%02d:%02d", g_cfg.timeHour, g_cfg.timeMinute);
		RowSliderInt("w_time_h",
			Tr("Часы", "Hour"),
			g_cfg.timeHour, 0, 23, hBuf,
			Tr("Выбор часа суток (00..23).", "Select hour of day (00..23)."));
		snprintf(mBuf, sizeof(mBuf), "%02d %s", g_cfg.timeMinute, Tr("мин", "min"));
		RowSliderInt("w_time_m",
			Tr("Минуты", "Minute"),
			g_cfg.timeMinute, 0, 59, mBuf,
			Tr("Точная настройка минут (00..59).", "Fine-tune minutes (00..59)."));
	}

	RowToggle("w_weather_on",
		Tr("Зафиксировать погоду", "Lock Weather"),
		g_cfg.weatherOverride,
		Tr("Фиксирует ID погоды поверх сервера SA-MP и других скриптов. При выключении погода освобождается без перезахода.",
		   "Locks weather ID with priority over SA-MP server and other scripts. Releases cleanly when turned off."),
		false);
	if (g_cfg.weatherOverride) {
		char wBuf[48];
		snprintf(wBuf, sizeof(wBuf), "#%d %s", g_cfg.weatherId, WeatherShortName(g_cfg.weatherId));
		RowSliderInt("w_weather_id",
			Tr("Погода (ID)", "Weather ID"),
			g_cfg.weatherId, 0, 45, wBuf,
			Tr("0..22 — стандартные погоды GTA:SA, 23..45 — кастомные SA-MP погоды.",
			   "0..22 are standard GTA:SA weathers, 23..45 are custom SA-MP weather IDs."));
	}

	DrawSectionHeader(Tr("КАМЕРА И РАСТЯГ ЭКРАНА", "CAMERA & SCREEN STRETCH"));

	RowToggle("w_asp_on",
		Tr("Растяг экрана (Aspect Ratio)", "Screen Stretch (Aspect Ratio)"),
		g_cfg.aspectOverride,
		Tr("Меняет соотношение сторон 3D-камеры (как 4:3 / 5:4 растяг) без конфликтов с WidescreenFix и AspectRatioFixes. Выкл по умолчанию.",
		   "Overrides 3D camera aspect ratio (4:3 / 5:4 stretch) without conflicting with WidescreenFix or AspectRatioFixes. Off by default."),
		false);
	if (g_cfg.aspectOverride) {
		static const int aspVals[] = { 133, 125, 160, 178, 239, 0 };
		const char *aspLbls[] = { "4:3", "5:4", "16:10", "16:9", "21:9", Tr("Свой", "Custom") };
		int curPreset = 0;
		const int arCent = (int)roundf(g_cfg.aspectRatio * 100.0f);
		if (arCent == 133)      curPreset = 133;
		else if (arCent == 125) curPreset = 125;
		else if (arCent == 160) curPreset = 160;
		else if (arCent == 178) curPreset = 178;
		else if (arCent == 239) curPreset = 239;
		if (RowCycleInt("w_asp_pre",
			Tr("Пресет растяга", "Stretch Preset"),
			curPreset, aspVals, aspLbls, 6,
			Tr("Быстрый выбор популярных пропорций: 4:3, 5:4, 16:10, 16:9 или 21:9.",
			   "Quick presets for common aspect ratios: 4:3, 5:4, 16:10, 16:9 or 21:9."),
			false) && curPreset > 0) {
			g_cfg.aspectRatio = (float)curPreset * 0.01f;
		}
		RowSliderFloat("w_asp_val",
			Tr("Пропорции (точнее)", "Aspect Ratio"),
			g_cfg.aspectRatio, 0.75f, 2.50f, "%.2f",
			Tr("Точное значение растяга (меньше значение — шире модельки, 1.33 = 4:3, 1.25 = 5:4, 1.78 = 16:9).",
			   "Exact aspect value (lower = wider stretched models; 1.33 = 4:3, 1.25 = 5:4, 1.78 = 16:9)."),
			false, 0.01f);
	}

	RowToggle("w_fov_on",
		Tr("Свой угол обзора (FOV)", "Custom Field of View (FOV)"),
		g_cfg.fovOverride,
		Tr("Изменяет базовый угол обзора камеры (сохраняет динамику скорости в авто и не ломает прицел снайперки). Выкл по умолчанию.",
		   "Overrides base camera FOV while preserving driving speed zoom and sniper rifle scoping. Off by default."),
		false);
	if (g_cfg.fovOverride) {
		RowSliderFloat("w_fov_val",
			Tr("Угол обзора", "Field of View"),
			g_cfg.fovValue, 50.0f, 115.0f, "%.0f deg",
			Tr("Базовый угол обзора в градусах (70 — стандарт GTA:SA, 80–95 — шире обзор).",
			   "Base camera FOV in degrees (70 = vanilla GTA:SA, 80–95 = wider view)."),
			false, 1.0f);
	}

	ImGui::Dummy(ImVec2(0.0f, Sc(12.0f)));
	const float availW = ImGui::GetContentRegionAvail().x;
	const float btnXPad = Sc(12.0f);
	const float btnW = availW - btnXPad * 2.0f;
	ImGui::SetCursorPosX(ImGui::GetCursorPosX() + btnXPad);
	if (FlatActionButton("rst_world", Tr("Отключить все переопределения мира", "Disable All World Overrides"), btnW, Sc(36.0f))) {
		g_cfg.drawDistOverride = false;
		g_cfg.fogDistOverride  = false;
		g_cfg.lodDistOverride  = false;
		g_cfg.timeOverride     = false;
		g_cfg.weatherOverride  = false;
		g_cfg.aspectOverride   = false;
		g_cfg.fovOverride      = false;
		MarkSettingEdited();
	}
	if (ImGui::IsItemHovered()) {
		SetHoverInfo(
			Tr("Сброс мира и камеры", "Reset World & Camera"),
			Tr("Выключает прорисовку, туман, время, погоду, растяг и FOV — игра полностью возвращается к стандартному состоянию.",
			   "Turns off draw distance, fog, time, weather, stretch and FOV overrides cleanly."));
	}
}

static void DrawCompareTab()
{
	DrawSectionHeader(Tr("СРАВНЕНИЕ ДО / ПОСЛЕ", "BEFORE / AFTER COMPARISON"), true);

	ImGui::Dummy(ImVec2(0.0f, Sc(4.0f)));
	const float availW = ImGui::GetContentRegionAvail().x;
	const float btnXPad = Sc(12.0f);
	const float btnW = availW - btnXPad * 2.0f;

	ImGui::SetCursorPosX(ImGui::GetCursorPosX() + btnXPad);
	FlatActionButton("hold_cmp",
		Tr("Удерживайте ЛКМ: показать оригинал (До)", "Hold LMB: Preview Original (Before)"),
		btnW, Sc(40.0f), g_compareHoldingVanilla);
	bool btnHovered = ImGui::IsItemHovered();
	bool btnHeld    = ImGui::IsItemActive();

	if (btnHovered || btnHeld) {
		SetHoverInfo(
			Tr("Сравнение До / После", "Before / After Preview"),
			Tr("Зажмите кнопку, чтобы временно отключить графику Trilogy и сравнить картинку слева с оригинальной GTA:SA без сброса настроек.",
			   "Hold to temporarily disable Trilogy graphics and compare live with vanilla GTA:SA without losing your settings."));
	}

	if (btnHeld && !g_compareHoldingVanilla) {
		g_compareSavedTrilogy = g_cfg.trilogyEnabled;
		g_compareHoldingVanilla = true;
		if (g_cfg.trilogyEnabled) {
			g_cfg.trilogyEnabled = false;
			ConfigNotifyChanged();
		}
	} else if (!btnHeld && g_compareHoldingVanilla) {
		g_compareHoldingVanilla = false;
		g_cfg.trilogyEnabled = g_compareSavedTrilogy;
		ConfigNotifyChanged();
	}

	ImGui::Dummy(ImVec2(0.0f, Sc(8.0f)));

	RowToggle("ao_dbg",
		Tr("Просмотр карты затенения AO", "Inspect Ambient Occlusion"),
		g_cfg.aoDebug,
		Tr("Отображает чистый буфер GTAO в чёрно-белом виде для настройки силы и качества теней в углах.",
		   "Displays the raw GTAO occlusion buffer in grayscale for tuning."),
		true);

	DrawSectionHeader(Tr("СБРОС НАСТРОЕК", "RESET SETTINGS"));
	ImGui::Dummy(ImVec2(0.0f, Sc(4.0f)));

	ImGui::SetCursorPosX(ImGui::GetCursorPosX() + btnXPad);
	if (FlatActionButton("rst_remaster", Tr("Восстановить пресет Remaster", "Restore Remaster Defaults"), btnW, Sc(38.0f))) {
		ApplyGraphicsPreset(GraphicsPreset::Remaster);
		InterlockedExchange(&g_dirtyConfig, 1);
	}
	if (ImGui::IsItemHovered()) {
		SetHoverInfo(
			Tr("Восстановить Remaster", "Restore Remaster Defaults"),
			Tr("Возвращает все параметры графики Trilogy к сбалансированным заводским значениям.",
			   "Resets all Trilogy graphics parameters to balanced defaults."));
	}

	ImGui::Dummy(ImVec2(0.0f, Sc(6.0f)));
	ImGui::SetCursorPosX(ImGui::GetCursorPosX() + btnXPad);
	if (FlatActionButton("rst_std", Tr("Сбросить все настройки к Стандарту", "Reset All to Standard"), btnW, Sc(38.0f))) {
		ResetDisplayDefaults();
		InterlockedExchange(&g_dirtyConfig, 1);
	}
	if (ImGui::IsItemHovered()) {
		SetHoverInfo(
			Tr("Сбросить всё к Стандарту", "Reset All to Standard"),
			Tr("Отключает графику Trilogy и сбрасывает экран и производительность к оптимальным значениям по умолчанию.",
			   "Disables Trilogy graphics and resets display/performance settings to optimal defaults."));
	}
}

// ------------------------------------------------------------------ main panel draw

static void DrawSettingsPanel(UINT swapW, UINT swapH, float fps, float frameTimeMs)
{
	g_hoverTitle = nullptr;
	g_hoverDesc  = nullptr;

	// If user released mouse outside Compare tab, restore trilogy state safely
	if (g_compareHoldingVanilla && (g_activeTab != 3 || !ImGui::IsMouseDown(ImGuiMouseButton_Left))) {
		g_compareHoldingVanilla = false;
		g_cfg.trilogyEnabled = g_compareSavedTrilogy;
		ConfigNotifyChanged();
	}

	// Full-height right-docked native game panel (0px rounding, open live 3D viewport on the left)
	float panelW = Sc(640.0f);
	if (panelW > (float)swapW * 0.48f) panelW = floorf((float)swapW * 0.48f);
	if (panelW < 420.0f) panelW = (std::min)(420.0f, (float)swapW);
	const float panelH = (float)swapH;
	const float panelX = floorf((float)swapW - panelW);
	const float panelY = 0.0f;

	ImGui::SetNextWindowPos(ImVec2(panelX, panelY), ImGuiCond_Always);
	ImGui::SetNextWindowSize(ImVec2(panelW, panelH), ImGuiCond_Always);

	const ImGuiWindowFlags flags =
		ImGuiWindowFlags_NoTitleBar |
		ImGuiWindowFlags_NoResize |
		ImGuiWindowFlags_NoMove |
		ImGuiWindowFlags_NoCollapse |
		ImGuiWindowFlags_NoSavedSettings |
		ImGuiWindowFlags_NoScrollbar |
		ImGuiWindowFlags_NoScrollWithMouse;

	if (!ImGui::Begin("##ModernDisplaySettings", nullptr, flags)) {
		ImGui::End();
		return;
	}

	const float padX = Sc(22.0f);
	const float innerW = panelW - padX * 2.0f;
	ImDrawList *dl = ImGui::GetWindowDrawList();
	ImVec2 winPos = ImGui::GetWindowPos();

	// Crisp 1px left architectural edge separating panel from 3D world
	dl->AddLine(ImVec2(winPos.x, winPos.y), ImVec2(winPos.x, winPos.y + panelH), kColPanelEdge, 1.0f);

	// ---------------- Header: title left, live FPS & frametime right
	const float headerH = Sc(56.0f);
	{
		const char *titleStr = "MODERN DISPLAY";
		const char *verStr   = MD_VERSION;
		if (g_fontTitle) ImGui::PushFont(g_fontTitle);
		ImVec2 tSz = ImGui::CalcTextSize(titleStr);
		const float ty = winPos.y + floorf((headerH - tSz.y) * 0.5f);
		dl->AddText(ImVec2(winPos.x + padX, ty), kColTextPrimary, titleStr);
		if (g_fontTitle) ImGui::PopFont();

		if (g_fontSmall) ImGui::PushFont(g_fontSmall);
		ImVec2 vSz = ImGui::CalcTextSize(verStr);
		dl->AddText(ImVec2(winPos.x + padX + tSz.x + Sc(8.0f), ty + tSz.y - vSz.y - Sc(2.0f)), kColTextDim, verStr);

		char fpsBuf[48];
		if (fps > 0.5f)
			snprintf(fpsBuf, sizeof(fpsBuf), "%.0f FPS  %.1f ms", fps, frameTimeMs);
		else
			snprintf(fpsBuf, sizeof(fpsBuf), "-- FPS");
		ImVec2 fpsSz = ImGui::CalcTextSize(fpsBuf);
		dl->AddText(ImVec2(winPos.x + panelW - padX - fpsSz.x, winPos.y + floorf((headerH - fpsSz.y) * 0.5f)),
		            kColTextSecondary, fpsBuf);
		if (g_fontSmall) ImGui::PopFont();
	}

	dl->AddLine(ImVec2(winPos.x, winPos.y + headerH), ImVec2(winPos.x + panelW, winPos.y + headerH), kColDivider, 1.0f);

	// ---------------- Flat 3-Preset Bar (Стандарт | Remaster | Свой)
	const float segY = headerH + Sc(14.0f);
	const float segH = Sc(38.0f);
	{
		const float segW = floorf(innerW / 3.0f);
		const ImVec2 segPos(winPos.x + padX, winPos.y + segY);

		dl->AddRectFilled(segPos, ImVec2(segPos.x + innerW, segPos.y + segH), kColControlBg);
		dl->AddRect(segPos, ImVec2(segPos.x + innerW, segPos.y + segH), kColDivider, 0.0f, 0, 1.0f);

		struct PresetItem {
			GraphicsPreset preset;
			const char *label;
			const char *title;
			const char *desc;
		};
		const PresetItem items[3] = {
			{
				GraphicsPreset::Standard,
				Tr("СТАНДАРТ", "STANDARD"),
				Tr("Пресет «Стандарт»", "Standard Preset"),
				Tr("Оригинальная графика GTA:SA (все эффекты Trilogy выключены), при этом все оптимизации D3D11 включены: NVIDIA Reflex, Hi-Z отсечение, быстрый Alt-Tab и VSync Выкл.",
				   "Pure vanilla GTA:SA visuals (all Trilogy effects OFF) with all D3D11 optimizations ON: NVIDIA Reflex, Hi-Z culling, instant Alt-Tab and VSync Off.")
			},
			{
				GraphicsPreset::Remaster,
				"REMASTER",
				Tr("Пресет «Remaster»", "Remaster Preset"),
				Tr("Полная графика Trilogy: мягкие тени CSM, объёмное затенение GTAO, отражения SSR, вода, небо, облака и сбалансированный свет.",
				   "Full Trilogy Remaster graphics: 3-cascade CSM shadows, GTAO, SSR reflections, water, volumetric sky and balanced lighting.")
			},
			{
				GraphicsPreset::Custom,
				Tr("СВОЙ", "CUSTOM"),
				Tr("Пресет «Свой»", "Custom Preset"),
				Tr("Ваша сохранённая конфигурация. Автоматически дополняется при изменении любого параметра и восстанавливается при возврате с других пресетов.",
				   "Your saved custom configuration. Updates automatically when you tweak any setting and restores when switching back.")
			}
		};

		for (int i = 0; i < 3; ++i) {
			float bx = segPos.x + segW * (float)i;
			float bw = (i == 2) ? (innerW - segW * 2.0f) : segW;
			ImGui::SetCursorScreenPos(ImVec2(bx, segPos.y));
			ImGui::PushID(100 + i);
			bool clicked = ImGui::InvisibleButton("##preset", ImVec2(bw, segH));
			bool hovered = ImGui::IsItemHovered();
			ImGui::PopID();

			if (hovered) SetHoverInfo(items[i].title, items[i].desc);

			const bool active = (g_cfg.preset == items[i].preset);
			if (active) {
				dl->AddRectFilled(ImVec2(bx, segPos.y), ImVec2(bx + bw, segPos.y + segH), kColActiveFill);
			} else if (hovered) {
				dl->AddRectFilled(ImVec2(bx, segPos.y), ImVec2(bx + bw, segPos.y + segH), kColControlHover);
			}
			if (i > 0 && !active) {
				dl->AddLine(ImVec2(bx, segPos.y), ImVec2(bx, segPos.y + segH), kColDivider, 1.0f);
			}

			if (g_fontSmall) ImGui::PushFont(g_fontSmall);
			ImVec2 tSz = ImGui::CalcTextSize(items[i].label);
			ImU32 tCol = active ? kColActiveText : (hovered ? kColTextPrimary : kColTextSecondary);
			dl->AddText(ImVec2(bx + floorf((bw - tSz.x) * 0.5f), segPos.y + floorf((segH - tSz.y) * 0.5f)),
			            tCol, items[i].label);
			if (g_fontSmall) ImGui::PopFont();

			if (clicked && g_cfg.preset != items[i].preset) {
				ApplyGraphicsPreset(items[i].preset);
				InterlockedExchange(&g_dirtyConfig, 1);
			}
		}
	}

	// ---------------- Navigation Tabs (clean CS2 / GTA V flat top bar with 2px white active bar)
	const float tabY = segY + segH + Sc(10.0f);
	const float tabH = Sc(38.0f);
	{
		const char *tabNames[4] = {
			Tr("ГРАФИКА", "GRAPHICS"),
			Tr("ЭКРАН И FPS", "DISPLAY & FPS"),
			Tr("МИР", "WORLD"),
			Tr("СРАВНЕНИЕ", "COMPARE")
		};
		float curX = winPos.x + padX;
		if (g_fontSmall) ImGui::PushFont(g_fontSmall);
		for (int i = 0; i < 4; ++i) {
			ImVec2 tSz = ImGui::CalcTextSize(tabNames[i]);
			float tw = tSz.x + Sc(20.0f);
			ImGui::SetCursorScreenPos(ImVec2(curX, winPos.y + tabY));
			ImGui::PushID(200 + i);
			bool clicked = ImGui::InvisibleButton("##tab", ImVec2(tw, tabH));
			bool hovered = ImGui::IsItemHovered();
			ImGui::PopID();

			bool active = (g_activeTab == i);
			ImU32 tCol = active ? kColTextPrimary : (hovered ? kColTextPrimary : kColTextSecondary);
			dl->AddText(ImVec2(curX + Sc(10.0f), winPos.y + tabY + floorf((tabH - tSz.y) * 0.5f)), tCol, tabNames[i]);
			if (active) {
				dl->AddRectFilled(ImVec2(curX, winPos.y + tabY + tabH - 2.0f),
				                  ImVec2(curX + tw, winPos.y + tabY + tabH),
				                  kColTextPrimary);
			}
			if (clicked) g_activeTab = i;
			curX += tw + Sc(4.0f);
		}
		if (g_fontSmall) ImGui::PopFont();
		dl->AddLine(ImVec2(winPos.x, winPos.y + tabY + tabH),
		            ImVec2(winPos.x + panelW, winPos.y + tabY + tabH), kColDivider, 1.0f);
	}

	// ---------------- Scrollable Settings List
	const float contentTop = tabY + tabH + Sc(6.0f);
	const float footerH    = Sc(56.0f);
	const float descH      = Sc(92.0f);
	const float contentH   = (std::max)(100.0f, panelH - contentTop - descH - footerH - Sc(4.0f));

	ImGui::SetCursorPos(ImVec2(Sc(10.0f), contentTop));
	ImGui::BeginChild("##SettingsScroll", ImVec2(panelW - Sc(20.0f), contentH), false, ImGuiWindowFlags_None);
	if (g_activeTab == 0)      DrawGraphicsTab();
	else if (g_activeTab == 1) DrawDisplayTab();
	else if (g_activeTab == 2) DrawWorldTab();
	else                       DrawCompareTab();
	ImGui::Dummy(ImVec2(0.0f, Sc(12.0f)));
	ImGui::EndChild();

	// ---------------- Bottom Description Zone (fixed height, zero layout jump)
	const float descTopY = winPos.y + panelH - footerH - descH;
	dl->AddLine(ImVec2(winPos.x, descTopY), ImVec2(winPos.x + panelW, descTopY), kColDivider, 1.0f);

	ImGui::SetCursorScreenPos(ImVec2(winPos.x + padX, descTopY + Sc(12.0f)));
	ImGui::BeginChild("##DescBox", ImVec2(innerW, descH - Sc(18.0f)), false,
	                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoInputs);
	if (g_hoverTitle && g_hoverDesc) {
		if (g_fontSmall) ImGui::PushFont(g_fontSmall);
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kColTextPrimary));
		ImGui::TextUnformatted(g_hoverTitle);
		ImGui::PopStyleColor();
		ImGui::Dummy(ImVec2(0.0f, Sc(3.0f)));
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kColTextSecondary));
		ImGui::PushTextWrapPos(innerW);
		ImGui::TextUnformatted(g_hoverDesc);
		ImGui::PopTextWrapPos();
		ImGui::PopStyleColor();
		if (g_fontSmall) ImGui::PopFont();
	} else {
		if (g_fontSmall) ImGui::PushFont(g_fontSmall);
		ImGui::SetCursorPosY(Sc(22.0f));
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kColTextDim));
		ImGui::TextUnformatted(Tr("Наведите курсор на любой параметр, чтобы увидеть описание.",
		                          "Hover over any setting to see what it does."));
		ImGui::PopStyleColor();
		if (g_fontSmall) ImGui::PopFont();
	}
	ImGui::EndChild();

	// ---------------- Footer: Save + Telegram (primary) + Discord (bugs) left, F11 / ESC hint right
	const float footTopY = winPos.y + panelH - footerH;
	dl->AddLine(ImVec2(winPos.x, footTopY), ImVec2(winPos.x + panelW, footTopY), kColDivider, 1.0f);

	const float btnH = Sc(34.0f);
	const float btnY = footTopY + floorf((footerH - btnH) * 0.5f);
	const bool showSaved = (g_savedNoticeUntil != 0 && (int)(g_savedNoticeUntil - GetTickCount()) > 0);

	if (g_fontSmall) ImGui::PushFont(g_fontSmall);

	const float saveW = Sc(124.0f);
	ImGui::SetCursorScreenPos(ImVec2(winPos.x + padX, btnY));
	if (FlatActionButton("save_cfg",
	                     showSaved ? Tr("СОХРАНЕНО", "SAVED") : Tr("СОХРАНИТЬ", "SAVE"),
	                     saveW, btnH, showSaved)) {
		InterlockedExchange(&g_dirtyConfig, 0);
		InterlockedExchange(&g_requestSave, 1);
		g_savedNoticeUntil = GetTickCount() + 2000;
	}

	// Primary link: Telegram channel
	const float tgW = Sc(104.0f);
	const float tgX = winPos.x + padX + saveW + Sc(10.0f);
	{
		ImVec2 p(tgX, btnY);
		ImGui::SetCursorScreenPos(p);
		ImGui::PushID("link_tg");
		bool clicked = ImGui::InvisibleButton("##tg", ImVec2(tgW, btnH));
		bool hovered = ImGui::IsItemHovered();
		bool held    = ImGui::IsItemActive();
		ImGui::PopID();

		if (hovered) {
			SetHoverInfo(
				Tr("Telegram канал автора", "Author's Telegram Channel"),
				Tr("Новости, обновления и новые версии ModernDisplay и ModernFpsBoost: t.me/softik_inquisitor",
				   "Updates, news and new releases for ModernDisplay & ModernFpsBoost: t.me/softik_inquisitor"));
		}

		bool lit = hovered || held;
		dl->AddRectFilled(p, ImVec2(p.x + tgW, p.y + btnH), lit ? kColActiveFill : IM_COL32(226, 174, 68, 22));
		if (!lit) {
			dl->AddRect(p, ImVec2(p.x + tgW, p.y + btnH), IM_COL32(226, 174, 68, 128), 0.0f, 0, 1.0f);
		}
		const char *lbl = "TELEGRAM";
		ImVec2 tSz = ImGui::CalcTextSize(lbl);
		dl->AddText(ImVec2(p.x + floorf((tgW - tSz.x) * 0.5f), p.y + floorf((btnH - tSz.y) * 0.5f)),
		            lit ? kColActiveText : kColAccentWarm, lbl);
		if (clicked) {
			ShellExecuteA(nullptr, "open", MD_TG_URL, nullptr, nullptr, SW_SHOWNORMAL);
		}
	}

	// Secondary link: Discord for bug reports & discussion
	const float dcW = Sc(96.0f);
	const float dcX = tgX + tgW + Sc(8.0f);
	{
		ImVec2 p(dcX, btnY);
		ImGui::SetCursorScreenPos(p);
		ImGui::PushID("link_dc");
		bool clicked = ImGui::InvisibleButton("##dc", ImVec2(dcW, btnH));
		bool hovered = ImGui::IsItemHovered();
		bool held    = ImGui::IsItemActive();
		ImGui::PopID();

		if (hovered) {
			SetHoverInfo(
				Tr("Discord: баги и обсуждение", "Discord: Bugs & Discussion"),
				Tr("Нашли баг, ошибку или хотите обсудить плагин? Заходите в Discord: discord.gg/zXYwGDajBh",
				   "Found a bug or want to discuss the mod? Join our Discord: discord.gg/zXYwGDajBh"));
		}

		bool lit = hovered || held;
		dl->AddRectFilled(p, ImVec2(p.x + dcW, p.y + btnH), lit ? kColActiveFill : kColControlBg);
		if (!lit) {
			dl->AddRect(p, ImVec2(p.x + dcW, p.y + btnH), kColDivider, 0.0f, 0, 1.0f);
		}
		const char *lbl = "DISCORD";
		ImVec2 tSz = ImGui::CalcTextSize(lbl);
		dl->AddText(ImVec2(p.x + floorf((dcW - tSz.x) * 0.5f), p.y + floorf((btnH - tSz.y) * 0.5f)),
		            lit ? kColActiveText : kColTextSecondary, lbl);
		if (clicked) {
			ShellExecuteA(nullptr, "open", MD_DISCORD_URL, nullptr, nullptr, SW_SHOWNORMAL);
		}
	}

	const char *hint = Tr("F11 / ESC  Закрыть", "F11 / ESC  Close");
	ImVec2 hSz = ImGui::CalcTextSize(hint);
	dl->AddText(ImVec2(winPos.x + panelW - padX - hSz.x, footTopY + floorf((footerH - hSz.y) * 0.5f)), kColTextDim, hint);
	if (g_fontSmall) ImGui::PopFont();

	ImGui::End();
}

} // namespace

// ------------------------------------------------------------------ public API

void MenuInitD3D11(HWND hwnd, ID3D11Device *dev, ID3D11DeviceContext *ctx)
{
	if (!hwnd || !dev || !ctx) return;
	EnsureMsgCs();
	if (g_imguiCtx) MenuShutdownD3D11();

	g_hwnd = hwnd;
	IMGUI_CHECKVERSION();
	g_imguiCtx = ImGui::CreateContext();
	ImGui::SetCurrentContext(g_imguiCtx);

	ImGuiIO &io = ImGui::GetIO();
	io.IniFilename = nullptr;
	io.LogFilename = nullptr;
	io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;

	ApplyPanoramaStyle();
	RECT rc = {};
	UINT initH = 1080;
	if (GetClientRect(hwnd, &rc) && (rc.bottom - rc.top) >= 240)
		initH = (UINT)(rc.bottom - rc.top);
	g_uiScale = ComputeUiScale(initH);
	LoadFonts(g_uiScale);

	ImGui_ImplWin32_Init(hwnd);
	ImGui_ImplDX11_Init(dev, ctx);
	ImGui_ImplDX11_CreateDeviceObjects();

	InterlockedExchange(&g_d3dReady, 1);
	Log("Menu: D3D11 ImGui settings menu ready (F11)");
}

void MenuShutdownD3D11()
{
	InterlockedExchange(&g_d3dReady, 0);
	InterlockedExchange(&g_menuOpen, 0);

	if (g_msgHook) {
		UnhookWindowsHookEx(g_msgHook);
		g_msgHook = nullptr;
	}
	if (g_spLocked) SetSingleplayerCursor(false);
	if (g_cursorMode != 0) {
		SampSetCursorMode(0);
		g_cursorMode = 0;
	}

	if (g_imguiCtx) {
		ImGui::SetCurrentContext(g_imguiCtx);
		ImGui_ImplDX11_Shutdown();
		ImGui_ImplWin32_Shutdown();
		ImGui::DestroyContext(g_imguiCtx);
		g_imguiCtx = nullptr;
		g_fontBody = g_fontTitle = g_fontSmall = nullptr;
	}

	if (g_msgCsInit) {
		EnterCriticalSection(&g_msgCs);
		g_msgQueue.clear();
		LeaveCriticalSection(&g_msgCs);
	}
}

void MenuOnResize(UINT /*swapW*/, UINT /*swapH*/)
{
	// D3D11 ImGui backend holds no swapchain-backbuffer references; nothing to tear down.
}

void MenuRenderD3D11(ID3D11DeviceContext *ctx, ID3D11RenderTargetView *rtv,
                     UINT swapW, UINT swapH, float fps, float frameTimeMs)
{
	if (!g_imguiCtx || !ctx || !rtv || swapW == 0 || swapH == 0)
		return;
	if (InterlockedCompareExchange(&g_d3dReady, 0, 0) == 0)
		return;

	ImGui::SetCurrentContext(g_imguiCtx);

	// Drain queued Win32 messages from main thread on the D3D11 render thread
	if (InterlockedExchange(&g_clearInputs, 0) != 0) {
		ImGui::GetIO().ClearInputKeys();
		if (g_msgCsInit) {
			EnterCriticalSection(&g_msgCs);
			g_msgQueue.clear();
			LeaveCriticalSection(&g_msgCs);
		}
	} else if (g_msgCsInit) {
		std::vector<QueuedMsg> local;
		EnterCriticalSection(&g_msgCs);
		local.swap(g_msgQueue);
		LeaveCriticalSection(&g_msgCs);
		for (const auto &qm : local)
			ImGui_ImplWin32_WndProcHandler(qm.hwnd, qm.msg, qm.wp, qm.lp);
	}

	if (InterlockedCompareExchange(&g_menuOpen, 0, 0) == 0)
		return;

	g_uiScale = ComputeUiScale(swapH);
	if (fabsf(g_uiScale - g_fontBuiltScale) > 0.06f) {
		ImGui_ImplDX11_InvalidateDeviceObjects();
		LoadFonts(g_uiScale);
		ImGui_ImplDX11_CreateDeviceObjects();
	}

	ImGuiIO &io = ImGui::GetIO();
	// Always render ImGui's D3D11 software cursor while F11 menu is open and hide the OS cursor in
	// WM_SETCURSOR — prevents GTA/SA-MP/CEF/SAMPFUNCS from fighting over ShowCursor and flickering!
	io.MouseDrawCursor = true;

	ImGui_ImplDX11_NewFrame();
	ImGui_ImplWin32_NewFrame();
	io.DisplaySize = ImVec2((float)swapW, (float)swapH);

	ImGui::NewFrame();
	DrawSettingsPanel(swapW, swapH, fps, frameTimeMs);
	ImGui::Render();

	ctx->OMSetRenderTargets(1, &rtv, nullptr);
	ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
}

bool MenuIsOpen()
{
	return InterlockedCompareExchange(&g_menuOpen, 0, 0) != 0;
}

bool MenuUsesSoftwareCursor()
{
	return MenuIsOpen();
}

void MenuPollMainThread(HWND hwnd)
{
	if (hwnd && IsWindow(hwnd))
		g_hwnd = hwnd;

	if (!g_msgHook && g_hwnd) {
		g_msgHook = SetWindowsHookExA(WH_GETMESSAGE, MenuGetMsgHook, nullptr, GetCurrentThreadId());
	}

	// Execute deferred ConfigSave safely on the main thread
	if (InterlockedExchange(&g_requestSave, 0) != 0) {
		ConfigSave();
	}

	// Keep GTA:SA CTimeCycle override synced immediately when user toggles Classic Lighting / Presets
	TrilogyPipeline::SyncTimeCycleOverride(g_cfg.trilogyEnabled && g_cfg.classicLighting);

	// Rising-edge GetAsyncKeyState(VK_F11) fallback (in case a 3rd-party hook swallows WM_KEYDOWN)
	// Note: ESC is handled strictly inside FilterInputMessage so WM_KEYDOWN(VK_ESCAPE) is always eaten before GTA pause menu!
	if (InterlockedCompareExchange(&g_d3dReady, 0, 0) != 0 && g_hwnd && GetForegroundWindow() == g_hwnd) {
		const bool altDown = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
		const bool f11Down = !altDown && ((GetAsyncKeyState(VK_F11) & 0x8000) != 0);
		if (f11Down && !g_f11PollWasDown) {
			DWORD now = GetTickCount();
			if (now - g_lastToggleTick >= 180) {
				SetMenuOpenState(!MenuIsOpen());
			}
		}
		g_f11PollWasDown = f11Down;
	} else {
		g_f11PollWasDown = false;
	}

	UpdateCursorLock();
}

bool MenuHandleWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	if (msg == WM_ACTIVATEAPP && wp == FALSE) {
		InterlockedExchange(&g_clearInputs, 1);
		return false;
	}
	if (msg == WM_SETCURSOR && LOWORD(lp) == HTCLIENT && MenuIsOpen()) {
		if (MenuUsesSoftwareCursor()) {
			::SetCursor(nullptr);
		} else {
			static HCURSOR s_arrow = LoadCursorA(nullptr, IDC_ARROW);
			::SetCursor(s_arrow);
		}
		return true;
	}
	if (IsInputMsg(msg)) {
		return FilterInputMessage(hwnd, msg, wp, lp);
	}
	return false;
}
