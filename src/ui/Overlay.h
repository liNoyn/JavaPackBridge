// ImGui overlay drawn over the game. From Tessera (AFAlimru/Tessera, LGPL-3.0), which adapted ModMenuBE's overlay (MIT).
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <imgui.h>

namespace jpb::ui::overlay {

// Hooks DXGI Present/ResizeBuffers (draws with D3D12 directly, or D3D11), the game window's
// window procedure and the game's mouse feed. Safe to call again; false when it cannot draw.
bool install();
void uninstall();
bool installed();

HWND gameWindow();

// Render thread only (inside the screen's frame callbacks).
// An RGBA picture for ImGui::Image / AddImage; 0 when it cannot be made.
ImTextureID createTexture(void const* rgba, int width, int height);
void        releaseTexture(ImTextureID texture);

} // namespace jpb::ui::overlay

// Callbacks from the overlay into the screen. All run on the render thread except
// handleWindowMessage (window thread) and blocksGameInput (any thread).
namespace jpb::ui {
bool wantsFrame();
// Before ImGui::NewFrame: rebuild fonts if needed. true when the font atlas changed.
bool prepareFrame(float width, float height);
void drawFrame();
void onDeviceLost();
bool handleWindowMessage(UINT msg, WPARAM wParam, LPARAM lParam);
bool blocksGameInput();
// Render thread, every frame while the window is closed, once nothing of the game's graphics is
// held any more.
void graphicsReleased();
} // namespace jpb::ui
