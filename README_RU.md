# ModernDisplay 3.0 (Trilogy Engine)

[![Latest Release](https://img.shields.io/github/v/release/xKumorio/ModernDisplay?style=flat-square)](https://github.com/xKumorio/ModernDisplay/releases/latest)
[![Downloads](https://img.shields.io/github/downloads/xKumorio/ModernDisplay/total?style=flat-square)](https://github.com/xKumorio/ModernDisplay/releases)
[![Build](https://img.shields.io/github/actions/workflow/status/xKumorio/ModernDisplay/build.yml?branch=trilogy&style=flat-square)](https://github.com/xKumorio/ModernDisplay/actions)

[English](README.md) | **Русский**

Нативный рендер-бэкенд **D3D9Ex -> D3D11 DXGI Flip Model** для **GTA: San Andreas 1.0 US**, **SA-MP (0.3.7 R1–R5, 0.3.DL)** и **open.mp**.

Убирает узкие места DirectX 9 2004 года (удваивает FPS в толпе игроков и срезает инпут-лаг через NVIDIA Reflex / ULL-DX11) и добавляет современный 3D-пайплайн графики поверх оригинального движка — без влияния на 2D-чат, ники, диалоги и HUD.

![ModernDisplay 3.0 - Las Venturas Strip](docs/media/hero_lv_strip.jpg)

**[Смотреть видео-демонстрацию на YouTube (1440p60)](https://www.youtube.com/watch?v=uHZbIHgrq50)**

> **По умолчанию (без `.ini`-файла)** плагин **не меняет графику вообще**, работают только оптимизации FPS, мгновенный Alt-Tab и снижение задержки. Нажмите **F11** (или `/md`) в игре, чтобы открыть меню настроек и переключиться на пресет **Trilogy Remaster**.

---

## Производительность

Замер на одинаковом детерминированном маршруте по 6 локациям (Першинг-сквер, Гроув-стрит, Даунтаун, Вайнвуд, дождевой проспект, Лас-Вентурас), 1920×1080, SA-MP 0.3.7-R1, без лимита FPS, RTX 5060 Ti:

![Результаты тестов производительности](docs/media/benchmark_rtx5060ti.png)

| Режим | Средний FPS | 1% low | Время кадра | Прирост |
| --- | ---: | ---: | ---: | ---: |
| Оригинал DirectX 9 | 254 | 172 | 3.94 мс | база |
| **ModernDisplay (без эффектов)** | **535** | **279** | **1.87 мс** | **+111%** |
| **ModernDisplay 2.0 Ultra (`1.50x SSAA`)** | **425** | **281** | **2.36 мс** | **+67%** |

За счёт чего идёт прирост:
- **GPU→CPU Hi-Z Occlusion Culling (`hiz_cull=1`)** — 7-уровневая консервативная пирамида глубины (`128×72`, асинхронный staging-ринг) отсекает 35–45% зданий, объектов, транспорта, педов и кастомных `RpAtomic` за стенами до отправки в RenderWare/D3D11 (в 2 раза меньше draw calls в плотной застройке и на рынках).
- **D3D11 DXGI Flip Model (`FLIP_DISCARD` + `Allow Tearing`) + Async Present** — вывод кадра вынесен в отдельный поток без блокировки основного потока игры на `Present()`.
- **SSE2 State Cache** — кэш состояний, матриц, света и шейдерных констант D3D9 отсекает десятки тысяч повторных вызовов RenderWare/SA-MP в драйвер.
- **Smart Managed Textures** — обновление изменённых прямоугольников (Dirty-Rect) и пропуск лишних заливок `D3DLOCK_READONLY` (убирает микрофризы от чата и 3D-текстов).
- **Асинхронные GPU-мипмапы + батчинг `DrawPrimitiveUP`** — 0 мс фризов при стриминге текстур.
- **NVIDIA Reflex (Boost) / Universal DX11 Low-Latency** — аппаратные маркеры кадра на NVIDIA, `MaxLatency=1` + pre-input sync на AMD и Intel.
- **Мгновенный Alt-Tab и F8-скриншоты** — нет `DeviceLost` при сворачивании, F8 сохраняет PNG в фоновом потоке за <1 мс.

---

## Графические эффекты (До / После)

Все эффекты работают строго по 3D-маске и Z-буферу — чат, ники, диалоги, радар и ImGui других плагинов остаются на 100% оригинальными.

### 1. Даунтаун на закате: тени CSM, отражения на транспорте и 4x MSAA
3-каскадные динамические тени от солнца, аппаратное 4x MSAA без мыла, GTAO + SSGI и живой 360-градусный cubemap на машинах.

| Оригинал GTA:SA | ModernDisplay 3.0 (`Trilogy Remaster`) |
| :---: | :---: |
| ![Downtown Before](docs/media/cmp_downtown_before.jpg) | ![Downtown After](docs/media/cmp_downtown_after.jpg) |

### 2. Гроув-стрит: естественное небо, контактные тени и четкие текстуры
Классический Лос-Сантос без кислотно-голубого неба и лесенок, с сохранением оригинальной атмосферы.

| Оригинал GTA:SA | ModernDisplay 3.0 (`Trilogy Remaster`) |
| :---: | :---: |
| ![Grove Street Before](docs/media/cmp_grove_before.jpg) | ![Grove Street After](docs/media/cmp_grove_after.jpg) |

### 3. Вайнвуд на закате: объемные облака, дымка и тонмаппинг ACES
Мягко растворяет резкую границу прорисовки и дальние LOD-ы в цвет неба (автоматически отключается в интерьерах).

| Оригинал GTA:SA | ModernDisplay 3.0 (`Trilogy Remaster`) |
| :---: | :---: |
| ![Sunset Before](docs/media/cmp_sunset_before.jpg) | ![Sunset After](docs/media/cmp_sunset_after.jpg) |

### 4. Мокрый асфальт, отражения SSR и объемный 3D-дождь
Читает `CWeather::Rain` и `CWeather::WetRoads` напрямую из памяти игры: в дождь лужи и асфальт отражают фонари, светофоры, вывески и фары машин, по воде расходятся круги от капель.

| Оригинал GTA:SA | ModernDisplay 3.0 (`Trilogy Remaster`) |
| :---: | :---: |
| ![Rain SSR Before](docs/media/cmp_rain_ssr_before.jpg) | ![Rain SSR After](docs/media/cmp_rain_ssr_after.jpg) |

### 5. Ночной Лас-Вентурас: неон, лужи и HDR Bloom
5-уровневый HDR Bloom и отражения в лужах работают только на 3D-мире (фары, неон, фонари), без засветов на чате и HUD.

| Оригинал GTA:SA | ModernDisplay 3.0 (`Trilogy Remaster`) |
| :---: | :---: |
| ![LV Night Before](docs/media/cmp_lv_night_before.jpg) | ![LV Night After](docs/media/cmp_lv_night_after.jpg) |

### 6. Переработанная вода и отражения (пирс Санта-Мария)
Сохраняет оригинальную текстуру на мелководье, добавляет поглощение света с глубиной, каустику, пену у берега и четкие отражения.

| Оригинал GTA:SA | ModernDisplay 3.0 (`Trilogy Remaster`) |
| :---: | :---: |
| ![Water Before](docs/media/cmp_water_before.jpg) | ![Water After](docs/media/cmp_water_after.jpg) |

---

## Установка

- **ОС:** Windows 10 / Windows 11
- **Игра:** GTA:SA 1.0 US (одиночная игра или SA-MP 0.3.7 R1 / R2 / R3-1 / R4 / R5-1 / 0.3.DL-R1)

1. Скачайте `ModernDisplay.asi` со страницы [Releases](https://github.com/xKumorio/ModernDisplay/releases).
2. Положите `ModernDisplay.asi` в корневую папку с `gta_sa.exe` (или в `scripts/`).
   - **Только буст FPS без графики:** больше ничего закидывать не нужно — плагин сам создаст чистый `ModernDisplay.ini`.
   - **Сразу с улучшенной графикой:** закиньте рядом готовый `ModernDisplay.ini` из релиза (каждая настройка внутри расписана на русском) либо напишите `/md on` в чате игры.
3. Если в папке игры лежит сторонний `d3d9.dll` (DXVK, ENB, ReShade) — уберите его, чтобы не было конфликтов.

---

## Управление прямо в игре (SA-MP)

Любую настройку можно менять без перезапуска игры — изменения сразу сохраняются в `ModernDisplay.ini`.

| Команда / Хоткей | Действие |
| --- | --- |
| `/md off` / `/md on` | Мгновенно выключить всю графику (оставить только буст FPS) / вернуть свой пресет |
| `/md compare` (`Alt+F9`) | Живая шторка сравнения «До / После» прямо в игре (`fixed`, `auto`, `mouse`, `off`) |
| `/md hud` (`Alt+F10`) | Вкл/выкл минималистичный HUD (FPS, время кадра, задержка Reflex, iFlip) |
| `Alt+Enter` | Мгновенное переключение окно / безрамочный полноэкранный режим |
| `/md ao <0..3>` | Качество контактных теней XeGTAO (`0` — выкл, `1` — low, `2` — med, `3` — high) |
| `/md aa <0..3>` | Сглаживание (`1` — SMAA Med, `2` — SMAA High, `3` — SMAA T2x) |
| `/md ssr <0..2>` | Отражения на воде и мокром асфальте (`1` — med, `2` — high) |
| `/md rainfx <0\|1>` | Лужи с отражениями и рябью при включённом SSR, капли в дождь |
| `/md raindrops <0\|1>` | Капли на объективе при включённом `rain_fx` |
| `/md rainlight <0\|1>` | Освещение погоды 8 и 16 по времени суток. Параметр `rain_lighting` независим от SSR |
| `/md spray <0\|1\|2>` | Брызги из-под колёс. `0` — выкл, `1` — оригинал, `2` — меньше брызг в воде |
| `/md gi <0..100>` | Сила глобального освещения SSGI |
| `/md bloom <0..100>` | Сила 3D HDR Bloom (`/md flare 0\|1` — анаморфные блики) |
| `/md fog <0..100>` | Сила объёмной дымки Aerial Perspective |
| `/md tonemap <0\|1\|2>` | Тонмаппинг (`0` — выкл, `1` — ACES Filmic, `2` — AgX Punchy) |
| `/md ssaa <1.0..2.0>` | Внутренний суперсэмплинг SSAA + Catmull-Rom даунскейл |
| `/md fps <0\|auto\|20..1000>` | Точный ограничитель FPS (`auto` = герцовка монитора - 3 для G-Sync/FreeSync) |
| `/md reflex <off\|on\|boost>` | Режим снижения задержки NVIDIA Reflex / ULL-DX11 |
| `/md lut <имя\|list\|off>` | Подключение `.cube` 3D LUT из папки `ModernDisplay\luts\` |

`ssgi_display_res=1` снижает разрешение непрямого света при SSAA. `compressed_mip_cache=1` хранит сжатые уровни DXT в локальной папке `ModernDisplay/mip-cache-v2`. `direct_render_targets=1` включает экспериментальную отрисовку в общие буферы при асинхронном выводе, без MSAA и с `D3DSWAPEFFECT_DISCARD`. Эти настройки по умолчанию выключены.

---

## Сборка из исходников

Требуется Visual Studio 2022 Build Tools с компонентом C++ x86 (Windows 10/11 SDK):

```bat
build.bat
```

Собранный плагин появится в `build\ModernDisplay.asi`.

---

## Ссылки

- **Оптимизация CPU и движка:** [ModernFpsBoost](https://github.com/xKumorio/ModernFpsBoost) — 60+ SSE2/SSE4.1 фиксов и встроенные профайлеры Lua/SA-MP/фризов (идеально работает в связке с ModernDisplay)
- **Тема на BlastHack:** https://www.blast.hk/threads/259505/
- **Discord (баги и предложения):** https://discord.gg/zXYwGDajBh
- **Telegram:** https://t.me/softik_inquisitor
- **YouTube:** https://www.youtube.com/@softikq
- **Автор:** Softik Inquisitor — https://vk.ru/miurawr
