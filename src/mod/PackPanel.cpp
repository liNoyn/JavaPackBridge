// The in-game resource pack screen: keys, ModMenu / ModMenuBE registration, and the bridge between the
// window (ui/PackScreen, drawn on the render thread) and the pack switch (main thread).
#include "mod/PackPanel.h"
#include "mod/PackSwitch.h"
#include "ui/PackScreen.h"
#include "ui/UiCommon.h"
#include "ui/Overlay.h"

#include "modmenu/ModMenuApi.h" // third_party/modmenu (MIT): a plain C ABI, looked up at run time

#include <Windows.h>
#include <shellapi.h>

#include <algorithm>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_set>
#include <vector>

#include "ll/api/event/EventBus.h"
#include "ll/api/event/input/KeyInputEvent.h"
#include "ll/api/mod/NativeMod.h"
#include "ll/api/service/TargetedBedrock.h"
#include "mc/client/game/ClientInstance.h"
#include "mc/client/gui/screens/AbstractScene.h"
#include "mc/client/gui/screens/interfaces/ISceneStack.h"

namespace jpb {
namespace {

std::mutex                          gMutex;
PackPanelHost                       gHost;
bool                                gInstalled = false;
std::vector<ll::event::ListenerPtr> gListeners;
std::unordered_set<int>             gHeld;
std::vector<GlobalPack>             gShown; // the packs of the open window, to map ids back (main thread)
std::string                         gLastStatus;

// 0 English, 1 Japanese, 2 Simplified Chinese, 3 Traditional Chinese (from the Windows display language)
int uiLanguage() {
    static int const lang = [] {
        LANGID const id = GetUserDefaultUILanguage();
        if (PRIMARYLANGID(id) == LANG_JAPANESE) return 1;
        if (PRIMARYLANGID(id) == LANG_CHINESE) {
            auto const sub = SUBLANGID(id);
            return sub == SUBLANG_CHINESE_TRADITIONAL || sub == SUBLANG_CHINESE_HONGKONG || sub == SUBLANG_CHINESE_MACAU ? 3 : 2;
        }
        return 0;
    }();
    return lang;
}
std::string tr(char const* en, char const* ja, char const* zhHans, char const* zhHant) {
    switch (uiLanguage()) {
    case 1: return ja;
    case 2: return zhHans;
    case 3: return zhHant;
    default: return en;
    }
}

std::string reloadText(std::string const& code) {
    if (code == "reload-queued" || code == "reload-running") return tr("Reloading resources...", "リソースを読み込み直しています…", "正在重新加载资源…", "正在重新載入資源…");
    if (code == "reload-done") return tr("Resources reloaded", "リソースを読み込み直しました", "资源已重新加载", "資源已重新載入");
    if (code == "reload-timeout") return tr("The reload did not finish. Restart the game if textures look wrong.", "読み込み直しが終わりませんでした。表示がおかしい場合はゲームを再起動してください", "重新加载未完成。如果材质显示异常，请重启游戏", "重新載入未完成。如果材質顯示異常，請重新啟動遊戲");
    if (code == "reload-failed") return tr("The reload failed. Restart the game.", "読み込み直しに失敗しました。ゲームを再起動してください", "重新加载失败。请重启游戏", "重新載入失敗。請重新啟動遊戲");
    return {};
}

std::string readFile(std::filesystem::path const& path) {
    std::ifstream     in(path, std::ios::binary);
    std::stringstream text;
    if (in) text << in.rdbuf();
    return text.str();
}

bool typing() {
    auto client = ll::service::getClientInstance();
    if (!client) return true;
    auto  stack = client->getCurrentSceneStack();
    auto* top   = stack.operator->() ? stack->getTopScene() : nullptr;
    if (!top) return false;
    for (auto name : {"chat_screen", "sign_screen", "anvil_screen", "book_screen", "command_block_screen"})
        if (top->containsScreenNameSubstring(name)) return true;
    return false;
}

// Main thread.
void openScreen() {
    if (ui::packscreen::isOpen()) return;
    auto list = readGlobalPacks(gHost.isJava);
    if (!list.error.empty()) {
        ui::log::warn("pack screen: cannot read the resource pack list ({})", list.error);
        return;
    }
    std::vector<ui::packscreen::Pack> packs;
    gShown.clear();
    for (bool on : {true, false})
        for (auto const& p : on ? list.active : list.inactive) {
            ui::packscreen::Pack row;
            row.id          = p.id;
            row.name        = p.name;
            row.description = p.description;
            row.on          = on;
            row.java        = p.java;
            if (!p.icon.empty()) row.iconPng = readFile(p.icon);
            packs.push_back(std::move(row));
            gShown.push_back(p);
        }
    ui::packscreen::setLanguage(uiLanguage());
    ui::packscreen::setPacks(std::move(packs));
    ui::packscreen::setStatus({});
    gLastStatus = resourceReloadStatus(); // only changes from now on are shown
    if (!ui::packscreen::open()) ui::log::warn("pack screen: the overlay cannot draw");
}

// ---- ModMenu (liNoyn/ModMenu) and ModMenuBE (AFAlimru/ModMenuBE): their Config button opens the screen.
constexpr char const* kModName = "Kiln"; // the "name" in manifest.json
ModMenuApi const*     gMenuApi = nullptr;
int                   gMenuTries = 0;

void openFromMenu(void*) { ui::packscreen::requestOpen(); } // render thread: open on the next main-thread frame

void pollModMenu() {
    if (gMenuApi || gMenuTries > 600) return; // about ten seconds of frames, checked every 30
    if (gMenuTries++ % 30 != 0) return;
    for (auto const* dll : {L"ModMenu.dll", L"ModMenuBE.dll"}) {
        HMODULE const menu = GetModuleHandleW(dll);
        if (!menu) continue;
        auto const        get = reinterpret_cast<ModMenu_GetApiFn>(GetProcAddress(menu, "ModMenu_GetApi"));
        ModMenuApi const* api = get ? get(1) : nullptr;
        if (!api || !api->setExternalScreen(kModName, &openFromMenu, nullptr)) continue;
        gMenuApi = api;
        ui::log::info("{}: Kiln's Config button opens the resource pack screen", dll == std::wstring_view(L"ModMenu.dll") ? "ModMenu" : "ModMenuBE");
        return;
    }
}

// Main thread, once a frame.
void frame() {
    {
        std::lock_guard lock(gMutex);
        if (!gInstalled) return;
    }
    pollModMenu();
    if (ui::packscreen::takeOpenRequest()) openScreen();
    if (std::vector<std::string> ids; ui::packscreen::takeOrder(ids)) {
        std::vector<GlobalPack> chosen;
        for (auto const& id : ids) {
            auto it = std::find_if(gShown.begin(), gShown.end(), [&](GlobalPack const& p) { return p.id == id; });
            if (it != gShown.end()) chosen.push_back(*it);
        }
        auto const error = applyGlobalPacks(chosen);
        if (!error.empty()) ui::log::warn("pack screen: cannot apply the packs ({})", error);
    }
    if (ui::packscreen::takeReload() && !resourceReloadBusy()) requestResourceReload();
    if (ui::packscreen::takeOpenFolder()) {
        auto dir = gHost.packsDir;
        std::thread([dir] { ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL); }).detach();
    }
    if (auto status = resourceReloadStatus(); status != gLastStatus) {
        gLastStatus = status;
        ui::packscreen::setStatus(reloadText(status));
    }
}

} // namespace

void installPackPanel(PackPanelHost host) {
    std::lock_guard lock(gMutex);
    if (gInstalled) return;
    gHost      = std::move(host);
    gInstalled = true;
    ui::setLogger(&ll::mod::NativeMod::current()->getLogger());
    setFrameCallback(frame);
    auto& bus = ll::event::EventBus::getInstance();
    gListeners.push_back(bus.emplaceListener<ll::event::input::KeyInputEvent>([](auto& event) {
        int  key   = event.keyCode();
        bool down  = event.isDown();
        bool first = false;
        {
            std::lock_guard lock(gMutex);
            first = down && gHeld.insert(key).second;
            if (!down) gHeld.erase(key);
        }
        if (ui::packscreen::isOpen()) return; // the window takes its own keys
        bool const f3 = [&] {
            std::lock_guard lock(gMutex);
            return gHeld.count(VK_F3) != 0;
        }();
        // F3+R reloads resources and F3+P opens the screen, as in Java Edition (Tessera uses the same keys)
        if (down && f3 && (key == 'R' || key == 'P') && !typing()) {
            if (first) {
                if (key == 'R') {
                    if (!resourceReloadBusy()) requestResourceReload();
                } else ui::packscreen::requestOpen();
            }
            event.cancel();
            return;
        }
        if (key == VK_F6 && !typing()) {
            if (first) ui::packscreen::requestOpen();
            event.cancel();
        }
    }));
}

void uninstallPackPanel() {
    {
        std::lock_guard lock(gMutex);
        if (!gInstalled) return;
        gInstalled = false;
        auto& bus  = ll::event::EventBus::getInstance();
        for (auto const& listener : gListeners)
            if (listener) bus.removeListener(listener);
        gListeners.clear();
        gHeld.clear();
    }
    setFrameCallback(nullptr);
    if (gMenuApi) gMenuApi->unregister(kModName);
    gMenuApi = nullptr;
    ui::packscreen::close();
    ui::overlay::uninstall();
    ui::setLogger(nullptr);
}

} // namespace jpb
