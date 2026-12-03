// ModernDisplay - Copyright (c) 2026 Softik Inquisitor (https://vk.ru/miurawr). All rights reserved.
#pragma once

#include <windows.h>
#include <d3d11.h>

// Native D3D11 in-game settings menu (F11 to toggle, ESC to close).
// Safe to call from both D3D11 native backend and D3D9->D3D11 presenter path.

void MenuInitD3D11(HWND hwnd, ID3D11Device *dev, ID3D11DeviceContext *ctx);
void MenuShutdownD3D11();
void MenuOnResize(UINT swapW, UINT swapH);
void MenuRenderD3D11(ID3D11DeviceContext *ctx, ID3D11RenderTargetView *rtv,
                     UINT swapW, UINT swapH, float fps, float frameTimeMs);

// Main-thread hooks & polling
bool MenuIsOpen();
bool MenuUsesSoftwareCursor();
void MenuPollMainThread(HWND hwnd);
bool MenuHandleWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
