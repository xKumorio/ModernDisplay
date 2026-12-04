// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
#pragma once

#include <windows.h>

#define MD_NAME        "ModernDisplay"
#define MD_VERSION     "3.0.4"
#define MD_AUTHOR      "Softik Inquisitor"
#define MD_AUTHOR_URL  "https://t.me/softik_inquisitor"
#define MD_TG_URL      "https://t.me/softik_inquisitor"
#define MD_TIKTOK_URL  "https://www.tiktok.com/@softik_inquisitor"
#define MD_YOUTUBE_URL "https://www.youtube.com/@softikq"
#define MD_DISCORD_URL "https://discord.gg/zXYwGDajBh"

extern HMODULE g_module;
extern char    g_dir[MAX_PATH];
extern wchar_t g_dirW[MAX_PATH];

void LogInit();
void Log(const char *fmt, ...);
