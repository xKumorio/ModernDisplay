// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
#include "config.h"
#include "log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

DisplayConfig g_cfg;
volatile LONG g_cfgSeq = 1;

static void TrimStr(char *s)
{
	char *p = s;
	while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
	if (p != s) memmove(s, p, strlen(p) + 1);
	size_t n = strlen(s);
	while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n'))
		s[--n] = 0;
}

const char *ReflexModeName(ReflexMode m)
{
	switch (m) {
	case ReflexMode::Off:   return "off";
	case ReflexMode::On:    return "on";
	case ReflexMode::Boost: return "boost";
	}
	return "boost";
}

const char *ScalingModeName(ScalingMode m)
{
	switch (m) {
	case ScalingMode::Stretch: return "stretch";
	case ScalingMode::Aspect:  return "aspect";
	case ScalingMode::Integer: return "integer";
	}
	return "stretch";
}

const char *RenderBackendName(RenderBackend b)
{
	return (b == RenderBackend::D3D11) ? "d3d11" : "d3d9";
}

void FormatFpsLimit(int v, char *buf, size_t cap)
{
	if (v < 0)       snprintf(buf, cap, "auto");
	else if (v == 0) snprintf(buf, cap, "0");
	else             snprintf(buf, cap, "%d", v);
}

void ConfigNotifyChanged()
{
	InterlockedIncrement(&g_cfgSeq);
}

static void BuildIniPath(char *out, size_t cap)
{
	snprintf(out, cap, "%s\\%s.ini", g_dir, MD_NAME);
}

static FILETIME g_lastIniWriteTime = {};
static bool     g_hasIniWriteTime = false;

static void RecordIniWriteTime()
{
	char path[MAX_PATH];
	BuildIniPath(path, sizeof(path));
	WIN32_FILE_ATTRIBUTE_DATA fad = {};
	if (GetFileAttributesExA(path, GetFileExInfoStandard, &fad)) {
		g_lastIniWriteTime = fad.ftLastWriteTime;
		g_hasIniWriteTime = true;
	}
}

void ConfigPollHotReload()
{
	static DWORD s_lastPoll = 0;
	DWORD now = GetTickCount();
	if (now - s_lastPoll < 250) return;
	s_lastPoll = now;

	char path[MAX_PATH];
	BuildIniPath(path, sizeof(path));
	WIN32_FILE_ATTRIBUTE_DATA fad = {};
	if (!GetFileAttributesExA(path, GetFileExInfoStandard, &fad)) return;
	if (!g_hasIniWriteTime) {
		g_lastIniWriteTime = fad.ftLastWriteTime;
		g_hasIniWriteTime = true;
		return;
	}
	if (fad.ftLastWriteTime.dwLowDateTime != g_lastIniWriteTime.dwLowDateTime ||
	    fad.ftLastWriteTime.dwHighDateTime != g_lastIniWriteTime.dwHighDateTime) {
		g_lastIniWriteTime = fad.ftLastWriteTime;
		ConfigLoad();
	}
}

void ConfigSave()
{
	char path[MAX_PATH];
	BuildIniPath(path, sizeof(path));
	char temp[MAX_PATH];
	const int tempLength = snprintf(temp, sizeof(temp), "%s.%lu.tmp", path, GetCurrentProcessId());
	if (tempLength < 0 || tempLength >= (int)sizeof(temp)) return;

	FILE *f = nullptr;
	if (fopen_s(&f, temp, "w") != 0 || !f) return;
	const auto finishWrite = [&]() {
		const bool complete = !ferror(f);
		const bool closed = fclose(f) == 0;
		if (!complete || !closed || !MoveFileExA(temp, path, MOVEFILE_REPLACE_EXISTING)) {
			Log("Config: could not save ModernDisplay.ini");
			DeleteFileA(temp);
			return;
		}
		RecordIniWriteTime();
	};

	char fpsStr[16];
	FormatFpsLimit(g_cfg.fpsLimit, fpsStr, sizeof(fpsStr));

	static const unsigned char kBom[3] = { 0xEF, 0xBB, 0xBF };
	fwrite(kBom, 1, 3, f);

	if (g_cfg.english) {
		fprintf(f,
			"; ============================================================================\n"
			"; " MD_NAME " v" MD_VERSION " (Trilogy Clean Core) - (c) 2026 " MD_AUTHOR " (" MD_AUTHOR_URL ")\n"
			"; Native D3D11 / DXGI Flip Model + Low-Latency Suite + Frame Pacer\n"
			";\n"
			"; In-game SA-MP command: /md\n"
			"; Hotkeys: Alt+Enter (window/borderless), Alt+F10 (telemetry HUD)\n"
			"; ============================================================================\n\n"
			"[Language]\n"
			"; 0 = Russian, 1 = English (/md lang <ru|en>)\n"
			"english=1\n\n"
			"[Performance]\n"
			"; Graphics backend (takes effect on next game restart): d3d11 or d3d9\n"
			"backend=%s\n"
			"; Low-Latency mode: off | on | boost (/md reflex)\n"
			"reflex=%s\n"
			"; Async D3D11 present thread: 1 = on, 0 = off (/md async)\n"
			"async_present=%d\n"
			"; VSync: 0 = off, 1 = on (/md vsync)\n"
			"vsync=%d\n"
			"; Render at output resolution in borderless mode (/md native)\n"
			"native_resolution=%d\n"
			"; Direct render targets when async_present=1\n"
			"direct_render_targets=%d\n"
			"; SSE2 D3D9 state cache (/md cache)\n"
			"state_cache=%d\n"
			"; Smart D3DPOOL_MANAGED dirty-rect updates (/md managed)\n"
			"smart_managed=%d\n"
			"; Compressed DXT mip cache (next restart)\n"
			"compressed_mip_cache=%d\n"
			"; Autonomous GPU->CPU Hi-Z occlusion culling (/md hiz)\n"
			"hiz_cull=%d\n"
			"; Instant async F8 screenshots (/md shot)\n"
			"async_screenshot=%d\n"
			"; Precision FPS cap: 0 = off, auto = Hz-3, or 20..1000 (/md fps)\n"
			"fps_limit=%s\n"
			"; Background FPS cap when unfocused: 0 = off or 10..240 (/md bgfps)\n"
			"bg_fps_limit=%d\n\n"
			"[Graphics]\n"
			"; Trilogy UE4 GTAO Ambient Occlusion (3D-only, live INI hot-reload on save)\n"
			"; Quality: 0 = off, 1 = Low (half-res), 2 = Medium (full-res), 3 = High (4-slice)\n"
			"ao=%d\n"
			"; Occlusion strength (0.00..2.00)\n"
			"ao_strength=%.2f\n"
			"; Contact radius in meters (0.15..3.00; Trilogy default 0.50 ext / 0.60 int)\n"
			"ao_radius=%.2f\n"
			"; Horizon bias to prevent self-shadowing on flat surfaces (0.00..0.30)\n"
			"ao_bias=%.3f\n"
			"; Thickness blend to prevent dark halos behind peds/poles (0.00..1.00)\n"
			"ao_thickness=%.2f\n"
			"; Contrast curve power (0.50..3.00)\n"
			"ao_power=%.2f\n"
			"; Distance fadeout in meters (20..250; Trilogy default 100)\n"
			"ao_fade_dist=%.1f\n"
			"; Jimenez colored multi-bounce light (1 = natural colored crevices, 0 = grayscale)\n"
			"ao_multibounce=%d\n"
			"; Temporal reprojection filter (1 = smooth/noise-free, 0 = spatial only)\n"
			"ao_temporal=%d\n"
			"; Debug view (0 = normal game, 1 = raw AO buffer)\n"
			"ao_debug=%d\n\n"
			"[Display]\n"
			"; Scaling mode: stretch | aspect | integer (/md scale)\n"
			"scaling=%s\n"
			"; Minimalist telemetry HUD: 0 = off, 1 = on (/md hud or Alt+F10)\n"
			"overlay=%d\n"
			"; Force windowed mode on launch (/md windowed or Alt+Enter)\n"
			"windowed=%d\n"
			"; Virtual UI/mouse projection for windowed and 4:3 modes (/md uifix)\n"
			"window_ui_fix=%d\n",
			RenderBackendName(g_cfg.backend),
			ReflexModeName(g_cfg.reflex),
			g_cfg.asyncPresent ? 1 : 0,
			g_cfg.vsync ? 1 : 0,
			g_cfg.nativeResolution ? 1 : 0,
			g_cfg.directRenderTargets ? 1 : 0,
			g_cfg.stateCache ? 1 : 0,
			g_cfg.smartManaged ? 1 : 0,
			g_cfg.compressedMipCache ? 1 : 0,
			g_cfg.hizCull ? 1 : 0,
			g_cfg.asyncScreenshot ? 1 : 0,
			fpsStr,
			g_cfg.bgFpsLimit,
			g_cfg.aoQuality,
			g_cfg.aoStrength,
			g_cfg.aoRadius,
			g_cfg.aoBias,
			g_cfg.aoThickness,
			g_cfg.aoPower,
			g_cfg.aoFadeDist,
			g_cfg.aoMultiBounce ? 1 : 0,
			g_cfg.aoTemporal ? 1 : 0,
			g_cfg.aoDebug ? 1 : 0,
			ScalingModeName(g_cfg.scaling),
			g_cfg.overlay ? 1 : 0,
			g_cfg.forceWindowed ? 1 : 0,
			g_cfg.windowUiFix ? 1 : 0);
	} else {
		fprintf(f,
			"; ============================================================================\n"
			"; " MD_NAME " v" MD_VERSION " (Trilogy Clean Core) - (c) 2026 " MD_AUTHOR " (" MD_AUTHOR_URL ")\n"
			"; Нативный D3D11 / DXGI Flip Model + Low-Latency Suite + Frame Pacer\n"
			";\n"
			"; Команда в SA-MP: /md\n"
			"; Хоткеи: Alt+Enter (окно / borderless), Alt+F10 (HUD FPS и задержки)\n"
			"; ============================================================================\n\n"
			"[Language]\n"
			"; 0 = Русский, 1 = English (/md lang <ru|en>)\n"
			"english=0\n\n"
			"[Performance]\n"
			"; Графический бэкенд (при следующем запуске): d3d11 (быстрее) или d3d9\n"
			"backend=%s\n"
			"; Снижение задержки ввода (NVIDIA Reflex / ULL-DX11): off | on | boost (/md reflex)\n"
			"reflex=%s\n"
			"; Асинхронный поток вывода D3D11: 1 = вкл, 0 = выкл (/md async)\n"
			"async_present=%d\n"
			"; Вертикальная синхронизация: 0 = выкл, 1 = вкл (/md vsync)\n"
			"vsync=%d\n"
			"; Рендер в родном разрешении вывода в borderless (/md native)\n"
			"native_resolution=%d\n"
			"; Общие render targets при async_present=1\n"
			"direct_render_targets=%d\n"
			"; SSE2-кэш состояний D3D9 (/md cache)\n"
			"state_cache=%d\n"
			"; Умное обновление D3DPOOL_MANAGED текстур (/md managed)\n"
			"smart_managed=%d\n"
			"; Кэш сжатых DXT mip-уровней (при следующем запуске)\n"
			"compressed_mip_cache=%d\n"
			"; Автономный GPU->CPU Hi-Z Occlusion Culling (/md hiz)\n"
			"hiz_cull=%d\n"
			"; Мгновенные F8-скриншоты без фриза (/md shot)\n"
			"async_screenshot=%d\n"
			"; Точный лимит FPS: 0 = выкл, auto = Hz-3, или 20..1000 (/md fps)\n"
			"fps_limit=%s\n"
			"; Лимит FPS в фоне: 0 = выкл или 10..240 (/md bgfps)\n"
			"bg_fps_limit=%d\n\n"
			"[Graphics]\n"
			"; Ambient Occlusion из GTA Trilogy (UE4 GTAO, строго в 3D, не трогает чат/HUD)\n"
			"; Все параметры применяются СРАЗУ В ИГРЕ при сохранении INI (hot-reload)!\n"
			"; Качество: 0 = выкл, 1 = Low (half-res), 2 = Medium (full-res), 3 = High (4 среза)\n"
			"ao=%d\n"
			"; Сила затемнения (0.00..2.00)\n"
			"ao_strength=%.2f\n"
			"; Контактный радиус в метрах (0.15..3.00; в Трилогии 0.50 улица / 0.60 интерьер)\n"
			"ao_radius=%.2f\n"
			"; Смещение горизонта от самозатенения плоских поверхностей (0.00..0.30)\n"
			"ao_bias=%.3f\n"
			"; Защита от тёмных ореолов за педами и столбами — ThicknessBlend (0.00..1.00)\n"
			"ao_thickness=%.2f\n"
			"; Контраст кривой AO — UE4 Power (0.50..3.00)\n"
			"ao_power=%.2f\n"
			"; Дальность затухания в метрах (20..250; в Трилогии 100 м)\n"
			"ao_fade_dist=%.1f\n"
			"; Многократный цветной отскок света (1 = живые цветные тени, 0 = серые)\n"
			"ao_multibounce=%d\n"
			"; Темпоральная стабилизация (1 = без шума и ряби, 0 = только пространственный фильтр)\n"
			"ao_temporal=%d\n"
			"; Отладка: 0 = игра, 1 = показать чистый AO-буфер\n"
			"ao_debug=%d\n\n"
			"[Display]\n"
			"; Масштабирование: stretch | aspect | integer (/md scale)\n"
			"scaling=%s\n"
			"; Минималистичный HUD телеметрии: 0 = выкл, 1 = вкл (/md hud или Alt+F10)\n"
			"overlay=%d\n"
			"; Принудительный оконный режим при старте (/md windowed или Alt+Enter)\n"
			"windowed=%d\n"
			"; Виртуальная проекция UI и мыши в окне и 4:3 (/md uifix)\n"
			"window_ui_fix=%d\n",
			RenderBackendName(g_cfg.backend),
			ReflexModeName(g_cfg.reflex),
			g_cfg.asyncPresent ? 1 : 0,
			g_cfg.vsync ? 1 : 0,
			g_cfg.nativeResolution ? 1 : 0,
			g_cfg.directRenderTargets ? 1 : 0,
			g_cfg.stateCache ? 1 : 0,
			g_cfg.smartManaged ? 1 : 0,
			g_cfg.compressedMipCache ? 1 : 0,
			g_cfg.hizCull ? 1 : 0,
			g_cfg.asyncScreenshot ? 1 : 0,
			fpsStr,
			g_cfg.bgFpsLimit,
			g_cfg.aoQuality,
			g_cfg.aoStrength,
			g_cfg.aoRadius,
			g_cfg.aoBias,
			g_cfg.aoThickness,
			g_cfg.aoPower,
			g_cfg.aoFadeDist,
			g_cfg.aoMultiBounce ? 1 : 0,
			g_cfg.aoTemporal ? 1 : 0,
			g_cfg.aoDebug ? 1 : 0,
			ScalingModeName(g_cfg.scaling),
			g_cfg.overlay ? 1 : 0,
			g_cfg.forceWindowed ? 1 : 0,
			g_cfg.windowUiFix ? 1 : 0);
	}
	finishWrite();
}

void ConfigLoad()
{
	char path[MAX_PATH];
	BuildIniPath(path, sizeof(path));

	FILE *f = nullptr;
	if (fopen_s(&f, path, "r") != 0 || !f) {
		Log("Config: creating default '%s'", path);
		ConfigSave();
		ConfigNotifyChanged();
		return;
	}

	auto parseBool = [](const char *v) -> bool {
		return _stricmp(v, "1") == 0 || _stricmp(v, "true") == 0 ||
		       _stricmp(v, "on") == 0 || _stricmp(v, "yes") == 0;
	};
	auto clampF = [](float v, float lo, float hi) -> float {
		return (v < lo) ? lo : ((v > hi) ? hi : v);
	};

	char line[512];
	while (fgets(line, sizeof(line), f)) {
		char *p = line;
		if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF)
			p += 3;
		TrimStr(p);
		if (!p[0] || p[0] == ';' || p[0] == '#') continue;
		if (p[0] == '[') continue;
		char *eq = strchr(p, '=');
		if (!eq) continue;
		*eq = 0;
		char *key = p;
		char *val = eq + 1;
		TrimStr(key);
		TrimStr(val);

		if (_stricmp(key, "english") == 0) {
			g_cfg.english = parseBool(val);
		} else if (_stricmp(key, "backend") == 0) {
			if (_stricmp(val, "d3d9") == 0 || _stricmp(val, "dx9") == 0 || strcmp(val, "0") == 0)
				g_cfg.backend = RenderBackend::D3D9;
			else
				g_cfg.backend = RenderBackend::D3D11;
		} else if (_stricmp(key, "reflex") == 0) {
			if (_stricmp(val, "off") == 0 || strcmp(val, "0") == 0) g_cfg.reflex = ReflexMode::Off;
			else if (_stricmp(val, "on") == 0 || strcmp(val, "1") == 0) g_cfg.reflex = ReflexMode::On;
			else g_cfg.reflex = ReflexMode::Boost;
		} else if (_stricmp(key, "async_present") == 0) {
			g_cfg.asyncPresent = parseBool(val);
		} else if (_stricmp(key, "vsync") == 0) {
			g_cfg.vsync = parseBool(val);
		} else if (_stricmp(key, "native_resolution") == 0) {
			g_cfg.nativeResolution = parseBool(val);
		} else if (_stricmp(key, "direct_render_targets") == 0) {
			g_cfg.directRenderTargets = parseBool(val);
		} else if (_stricmp(key, "state_cache") == 0) {
			g_cfg.stateCache = parseBool(val);
		} else if (_stricmp(key, "smart_managed") == 0) {
			g_cfg.smartManaged = parseBool(val);
		} else if (_stricmp(key, "compressed_mip_cache") == 0) {
			g_cfg.compressedMipCache = parseBool(val);
		} else if (_stricmp(key, "hiz_cull") == 0) {
			g_cfg.hizCull = parseBool(val);
		} else if (_stricmp(key, "async_screenshot") == 0) {
			g_cfg.asyncScreenshot = parseBool(val);
		} else if (_stricmp(key, "fps_limit") == 0) {
			if (_stricmp(val, "auto") == 0 || _stricmp(val, "vrr") == 0) g_cfg.fpsLimit = -1;
			else if (_stricmp(val, "off") == 0) g_cfg.fpsLimit = 0;
			else {
				int n = atoi(val);
				g_cfg.fpsLimit = (n <= 0) ? 0 : (n < 20 ? 20 : (n > 1000 ? 1000 : n));
			}
		} else if (_stricmp(key, "bg_fps_limit") == 0) {
			int n = atoi(val);
			g_cfg.bgFpsLimit = (n <= 0) ? 0 : (n < 10 ? 10 : (n > 240 ? 240 : n));
		} else if (_stricmp(key, "scaling") == 0) {
			if (_stricmp(val, "aspect") == 0) g_cfg.scaling = ScalingMode::Aspect;
			else if (_stricmp(val, "integer") == 0) g_cfg.scaling = ScalingMode::Integer;
			else g_cfg.scaling = ScalingMode::Stretch;
		} else if (_stricmp(key, "overlay") == 0) {
			g_cfg.overlay = parseBool(val);
		} else if (_stricmp(key, "windowed") == 0) {
			g_cfg.forceWindowed = parseBool(val);
		} else if (_stricmp(key, "window_ui_fix") == 0) {
			g_cfg.windowUiFix = parseBool(val);
		} else if (_stricmp(key, "ao") == 0) {
			if (_stricmp(val, "off") == 0) g_cfg.aoQuality = 0;
			else if (_stricmp(val, "low") == 0) g_cfg.aoQuality = 1;
			else if (_stricmp(val, "med") == 0 || _stricmp(val, "medium") == 0) g_cfg.aoQuality = 2;
			else if (_stricmp(val, "high") == 0 || _stricmp(val, "ultra") == 0) g_cfg.aoQuality = 3;
			else {
				int n = atoi(val);
				g_cfg.aoQuality = (n < 0) ? 0 : (n > 3 ? 3 : n);
			}
		} else if (_stricmp(key, "ao_strength") == 0) {
			g_cfg.aoStrength = clampF((float)atof(val), 0.0f, 2.0f);
		} else if (_stricmp(key, "ao_radius") == 0) {
			g_cfg.aoRadius = clampF((float)atof(val), 0.15f, 3.0f);
		} else if (_stricmp(key, "ao_bias") == 0) {
			g_cfg.aoBias = clampF((float)atof(val), 0.0f, 0.30f);
		} else if (_stricmp(key, "ao_thickness") == 0) {
			g_cfg.aoThickness = clampF((float)atof(val), 0.0f, 1.0f);
		} else if (_stricmp(key, "ao_power") == 0) {
			g_cfg.aoPower = clampF((float)atof(val), 0.5f, 3.0f);
		} else if (_stricmp(key, "ao_fade_dist") == 0) {
			g_cfg.aoFadeDist = clampF((float)atof(val), 20.0f, 250.0f);
		} else if (_stricmp(key, "ao_multibounce") == 0) {
			g_cfg.aoMultiBounce = parseBool(val);
		} else if (_stricmp(key, "ao_temporal") == 0) {
			g_cfg.aoTemporal = parseBool(val);
		} else if (_stricmp(key, "ao_debug") == 0) {
			g_cfg.aoDebug = parseBool(val);
		}
	}
	fclose(f);
	RecordIniWriteTime();

	char fpsStr[16];
	FormatFpsLimit(g_cfg.fpsLimit, fpsStr, sizeof(fpsStr));
	Log("Config: path='%s'", path);
	Log("Config: backend=%s, reflex=%s, async=%d, vsync=%d, cache=%d, managed=%d, hiz=%d, shot=%d, fps=%s, bgfps=%d, scale=%s, hud=%d, win=%d | ao=%d (str=%.2f, rad=%.2fm, bias=%.3f, thick=%.2f, pow=%.2f, fade=%.0fm, mb=%d, temp=%d, dbg=%d)",
	    RenderBackendName(g_cfg.backend), ReflexModeName(g_cfg.reflex),
	    g_cfg.asyncPresent ? 1 : 0, g_cfg.vsync ? 1 : 0, g_cfg.stateCache ? 1 : 0,
	    g_cfg.smartManaged ? 1 : 0, g_cfg.hizCull ? 1 : 0, g_cfg.asyncScreenshot ? 1 : 0,
	    fpsStr, g_cfg.bgFpsLimit, ScalingModeName(g_cfg.scaling),
	    g_cfg.overlay ? 1 : 0, g_cfg.forceWindowed ? 1 : 0,
	    g_cfg.aoQuality, g_cfg.aoStrength, g_cfg.aoRadius, g_cfg.aoBias,
	    g_cfg.aoThickness, g_cfg.aoPower, g_cfg.aoFadeDist,
	    g_cfg.aoMultiBounce ? 1 : 0, g_cfg.aoTemporal ? 1 : 0, g_cfg.aoDebug ? 1 : 0);
	ConfigNotifyChanged();
}
