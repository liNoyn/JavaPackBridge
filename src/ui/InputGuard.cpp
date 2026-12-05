// Keeps mouse look and clicks from the game while the pack screen is open (from Tessera, LGPL-3.0).
// Apart from Overlay.cpp: the game headers clash with the system D3D12 header (so LeviLamina's
// hook for the overlay lives here too).
#include "ui/UiCommon.h"

#include "ll/api/memory/Hook.h"
#include "mc/deps/input/MouseDevice.h"

namespace jpb::ui {
bool blocksGameInput();
}

namespace jpb::ui::overlay {
namespace {

// Bedrock reads mouse look and clicks through MouseDevice::feed (raw deltas the window message
// filter cannot stop): dropped while the window holds the input.
LL_TYPE_INSTANCE_HOOK(
    MouseFeedHook, ll::memory::HookPriority::Highest, MouseDevice, &MouseDevice::feed, void, char button, schar data,
    short x, short y, short dx, short dy, bool motionless
) {
    if (ui::blocksGameInput()) return;
    origin(button, data, x, y, dx, dy, motionless);
}

bool gHooked = false;

} // namespace

bool llHook(void* target, void* detour, void** original) {
    return ll::memory::hook(target, detour, original, ll::memory::HookPriority::Normal) == 0;
}
void llUnhook(void* target, void* detour) { ll::memory::unhook(target, detour); }

bool installInputGuard() {
    if (gHooked) return true;
    gHooked = MouseFeedHook::hook() == 0;
    return gHooked;
}

void uninstallInputGuard() {
    if (gHooked) MouseFeedHook::unhook();
    gHooked = false;
}

} // namespace jpb::ui::overlay
