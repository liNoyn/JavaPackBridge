// The resource pack screen: Kiln's own window (ImGui overlay) for the game's global resource packs,
// laid out like Java's resource pack screen. The layout follows Tessera's pack screen (LGPL-3.0).
#pragma once

#include <string>
#include <vector>

namespace jpb::ui::packscreen {

// A global resource pack as the window shows it.
struct Pack {
    std::string id; // pack UUID
    std::string name, description;
    std::string iconPng; // pack_icon.png, may be empty
    bool        on   = false; // in the global stack
    bool        java = false; // converted by Kiln
};

// 0 English, 1 Japanese, 2 Simplified Chinese, 3 Traditional Chinese.
void setLanguage(int language);

// Main thread, before open(): every pack, switched-on ones top first.
void setPacks(std::vector<Pack> packs);
// Main thread. Opens the window, setting up the overlay the first time; false when it cannot draw.
bool open();
// Any thread (ModMenu's Config button calls on the render thread): open on the next main-thread frame.
void requestOpen();
bool takeOpenRequest();
// Any thread. Closes without applying.
void close();
bool isOpen();

// Main thread: true once after Done changed the packs (ids of the switched-on ones, top first). Handed
// over only after the window let go of the game's graphics; the caller applies the stack.
bool takeOrder(std::vector<std::string>& ids);
// Main thread: true once after "Reload resources" was pressed (handed over the same way).
bool takeReload();
// Main thread: true once after "Open pack folder" was pressed.
bool takeOpenFolder();

// Any thread: the line shown under the lists (reload progress, errors).
void setStatus(std::string text);

} // namespace jpb::ui::packscreen
