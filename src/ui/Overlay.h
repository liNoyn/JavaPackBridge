// ImGui overlay drawn over the game. Ported from ModMenu's renderer (liNoyn/ModMenu, MIT): DXGI Present is
// hooked, D3D12 swap chains are drawn through D3D11On12, and the game window's input goes to the window while
// it is open.
#pragma once

#include <string>
#include <string_view>

namespace jpb::ui {

// Implemented by the screen (PackScreen.cpp). draw runs on the render thread inside an ImGui frame.
bool        needsFrame();
bool        isOpen();
bool        blocksInput();
void        draw(float width, float height);
void        renderFailed(); // the renderer cannot draw: give the input back
float       fontScale(float height);
std::string glyphText(); // every fixed string the screen shows

// Kiln's log (Hooks.cpp).
void logInfo(std::string const& text);
void logWarn(std::string const& text);

namespace overlay {
// Hooks the renderer. Safe to call again; false when it cannot draw.
bool install();
void uninstall();
// An RGBA picture for ImGui, cached under `key`; nullptr while there is no device. Render thread.
void* texture(std::string const& key, unsigned char const* rgba, int width, int height);
// Records text about to be drawn so missing characters are added to the font.
void noteText(std::string_view text);
} // namespace overlay

} // namespace jpb::ui
