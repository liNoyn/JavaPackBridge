// The overlay's LeviLamina side: raw hooks for the renderer, the mouse guard and the log. Kept apart from
// Overlay.cpp because the game headers clash with the system D3D12 headers.
#include "ui/Overlay.h"

#include "ll/api/memory/Hook.h"
#include "ll/api/mod/NativeMod.h"
#include "mc/deps/input/MouseDevice.h"

namespace jpb::ui {

void logInfo(std::string const& text) { ll::mod::NativeMod::current()->getLogger().info("{}", text); }
void logWarn(std::string const& text) { ll::mod::NativeMod::current()->getLogger().warn("{}", text); }

namespace overlay {
namespace {

// Bedrock reads mouse look and clicks through MouseDevice::feed (raw deltas the window procedure cannot
// stop). While the window is open, presses go to the window; a press the game already owns is released
// to the game, without camera motion (as ModMenu does).
LL_TYPE_INSTANCE_HOOK(
    KilnMouseFeedHook, ll::memory::HookPriority::Normal, MouseDevice, &MouseDevice::feed, void, char button, schar state,
    short x, short y, short dx, short dy, bool still
) {
    static bool gameHeld[4]{};
    bool const  blocked = blocksInput();
    if (button >= 1 && button <= 3 && (state == 0 || state == 1)) {
        bool& held = gameHeld[int(button)];
        if (state == 1) {
            if (blocked) return;
            held = true;
        } else {
            if (!held && blocked) return;
            held = false;
        }
    } else if (blocked) {
        return;
    }
    origin(button, state, x, y, blocked ? 0 : dx, blocked ? 0 : dy, blocked ? true : still);
}

bool gMouseHooked = false;

} // namespace

bool hookAddress(void* target, void* detour, void** original) {
    return ll::memory::hook(target, detour, original, ll::memory::HookPriority::Normal) == 0;
}
void unhookAddress(void* target, void* detour) { ll::memory::unhook(target, detour); }

bool installMouseGuard() {
    if (!gMouseHooked) gMouseHooked = KilnMouseFeedHook::hook() == 0;
    return gMouseHooked;
}
void uninstallMouseGuard() {
    if (gMouseHooked) KilnMouseFeedHook::unhook();
    gMouseHooked = false;
}

} // namespace overlay
} // namespace jpb::ui
