#include "mod/PackPanel.h"
#include "mod/PackSwitch.h"

#include <Windows.h>
#include <ShlObj.h>
#include <algorithm>
#include <chrono>
#include <memory>
#include <mutex>
#include <unordered_set>
#include <vector>

#ifdef small
#undef small
#endif
#include "ll/api/event/EventBus.h"
#include "ll/api/event/input/KeyInputEvent.h"
#include "ll/api/event/input/MouseInputEvent.h"
#include "ll/api/event/render/UIRenderEvent.h"
#include "ll/api/memory/Hook.h"
#include "ll/api/service/TargetedBedrock.h"
#include "mc/client/game/ClientInstance.h"
#include "mc/client/game/IMinecraftGame.h"
#include "mc/client/game/MinecraftGame.h"
#include "mc/client/gui/CaretMeasureData.h"
#include "mc/client/gui/Font.h"
#include "mc/client/gui/FontHandle.h"
#include "mc/client/gui/FontRepository.h"
#include "mc/client/gui/GuiData.h"
#include "mc/client/gui/TextAlignment.h"
#include "mc/client/gui/TextMeasureData.h"
#include "mc/client/gui/screens/AbstractScene.h"
#include "mc/client/gui/screens/SceneFactory.h"
#include "mc/client/gui/screens/UIScene.h"
#include "mc/client/gui/screens/interfaces/ISceneStack.h"
#include "mc/deps/core/file/Path.h"
#include "mc/deps/core/file/PathView.h"
#include "mc/deps/core/math/Color.h"
#include "mc/deps/core/resource/ResourceLocation.h"
#include "mc/deps/core/string/HashedString.h"
#include "mc/deps/input/MouseAction.h"
#include "mc/deps/input/RectangleArea.h"
#include "mc/deps/minecraft_renderer/renderer/BedrockTextureData.h"
#include "mc/deps/minecraft_renderer/renderer/TexturePtr.h"

namespace jpb {
namespace {

std::recursive_mutex                 gMutex;
PackPanelHost                        gHost;
GlobalPackList                       gDraft; // inactive = available, active = enabled (top first)
std::shared_ptr<AbstractScene>       gScene, gRetired;
std::vector<ll::event::ListenerPtr>  gListeners;
std::vector<std::function<void()>>   gTasks;
bool                                 gInstalled = false, gVisible = false, gApplying = false;
int                                  gPane = 0, gAvailableIndex = 0, gEnabledIndex = 0, gAvailableScroll = 0, gEnabledScroll = 0;
float                                gPointerX = 0, gPointerY = 0;
std::string                          gMessage;
std::unordered_set<int>              gHeld;
thread_local ScreenView*             tPanelView = nullptr;
struct Hit {
    float x, y, w, h;
    int   action, index;
};
std::vector<Hit> gHits;
enum Action { SelectAvailable, SelectEnabled, Toggle, MoveUp, MoveDown, Apply, Cancel, OpenFolder, Reload };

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

GlobalPack* focused() {
    auto& rows  = gPane == 0 ? gDraft.inactive : gDraft.active;
    int   index = gPane == 0 ? gAvailableIndex : gEnabledIndex;
    return index >= 0 && index < (int)rows.size() ? &rows[index] : nullptr;
}

bool owns(AbstractScene const* scene) {
    std::lock_guard lock(gMutex);
    return gScene && gScene.get() == scene;
}

void enqueue(std::function<void()> task) {
    std::lock_guard lock(gMutex);
    if (gInstalled) gTasks.push_back(std::move(task));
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

void dismiss() {
    std::lock_guard lock(gMutex);
    gVisible     = false;
    auto closing = gScene;
    if (!closing) return;
    enqueue([closing] {
        auto client = ll::service::getClientInstance();
        if (!client) return;
        auto stack = client->getCurrentSceneStack();
        if (stack.operator->() && stack->getTopScene() == closing.get()) stack->schedulePopScreen(1);
    });
}

void openPanel() {
    enqueue([] {
        std::lock_guard lock(gMutex);
        if (!gInstalled || gVisible || gScene) return;
        auto client = ll::service::getClientInstance();
        if (!client) return;
        auto stack = client->getCurrentSceneStack();
        if (!stack.operator->()) return;
        auto created = client->getSceneFactory().createCommonDialogInfoScreen("", "");
        if (!created) return;
        gDraft   = readGlobalPacks(gHost.isJava);
        gMessage = gDraft.error.empty() ? std::string{} : tr("Cannot read the resource pack list", "リソースパックの一覧を読めません", "无法读取资源包列表", "無法讀取資源包清單");
        gApplying = false;
        gPane = gAvailableIndex = gEnabledIndex = gAvailableScroll = gEnabledScroll = 0;
        gScene   = std::move(created);
        gVisible = true;
        stack->pushScreen(gScene, false);
    });
}

std::string shortText(std::string text, size_t limit) {
    size_t count = 0, end = 0;
    for (; end < text.size(); ++end) {
        if (text[end] == '\n' || text[end] == '\r') break;
        if ((static_cast<unsigned char>(text[end]) & 0xc0) != 0x80 && ++count > limit) break;
    }
    return text.substr(0, end) + (end < text.size() ? "..." : "");
}

void act(int action, int index = -1) {
    std::lock_guard lock(gMutex);
    if (gApplying) return;
    switch (action) {
    case SelectAvailable: gPane = 0; gAvailableIndex = index; return;
    case SelectEnabled: gPane = 1; gEnabledIndex = index; return;
    case Cancel: dismiss(); return;
    case OpenFolder: ShellExecuteW(nullptr, L"open", gHost.packsDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL); return;
    case Reload:
        if (resourceReloadBusy()) return;
        requestResourceReload();
        dismiss();
        return;
    case Toggle: {
        auto* row = focused();
        if (!row) return;
        if (gPane == 0) {
            gDraft.active.insert(gDraft.active.begin(), *row);
            gDraft.inactive.erase(gDraft.inactive.begin() + gAvailableIndex);
            gAvailableIndex = std::min(gAvailableIndex, (int)gDraft.inactive.size() - 1);
            gPane           = 1;
            gEnabledIndex = gEnabledScroll = 0;
        } else {
            gDraft.inactive.push_back(*row);
            gDraft.active.erase(gDraft.active.begin() + gEnabledIndex);
            gEnabledIndex = std::min(gEnabledIndex, (int)gDraft.active.size() - 1);
        }
        gMessage = tr("Press Done to apply", "「完了」で反映します", "按“完成”应用", "按「完成」套用");
        return;
    }
    case MoveUp:
    case MoveDown: {
        if (gPane != 1 || gEnabledIndex < 0 || gEnabledIndex >= (int)gDraft.active.size()) return;
        int to = gEnabledIndex + (action == MoveUp ? -1 : 1);
        if (to < 0 || to >= (int)gDraft.active.size()) return;
        std::swap(gDraft.active[gEnabledIndex], gDraft.active[to]);
        gEnabledIndex  = to;
        gEnabledScroll = std::max(0, gEnabledIndex - 3);
        gMessage       = tr("Press Done to apply", "「完了」で反映します", "按“完成”应用", "按「完成」套用");
        return;
    }
    case Apply: {
        if (resourceReloadBusy()) return;
        gApplying   = true;
        gMessage    = reloadText("reload-queued");
        auto chosen = gDraft.active;
        enqueue([chosen = std::move(chosen)] {
            auto error = applyGlobalPacks(chosen);
            std::lock_guard lock(gMutex);
            gApplying = false;
            if (error.empty()) dismiss();
            else gMessage = tr("Cannot apply the packs: ", "パックを反映できません: ", "无法应用资源包：", "無法套用資源包：") + error;
        });
        return;
    }
    default: return;
    }
}

void draw(MinecraftUIRenderContext& ctx, float w, float h) {
    std::lock_guard lock(gMutex);
    if (!gVisible || w < 200 || h < 150) return;
    auto repository = ctx.mClient.getMinecraftGame_DEPRECATED().getFontRepository();
    auto fontHandle = repository->getFontFromFontType("default");
    auto fontPtr    = fontHandle.mDefaultFont.get();
    if (auto it = repository->mOverriddenFonts->find(fontHandle.mFontId); it != repository->mOverriddenFonts->end()) fontPtr = it->second.get();
    else if (auto it = repository->mOriginalMinecraftFonts->find(fontHandle.mFontId); it != repository->mOriginalMinecraftFonts->end())
        fontPtr = it->second.get();
    if (!fontPtr) return;
    auto& font = *fontPtr;
    struct Label {
        float       x, y, w, size;
        std::string text;
        mce::Color  color;
    };
    struct Icon {
        float                 x, y;
        std::filesystem::path path;
    };
    std::vector<Label> labels;
    std::vector<Icon>  icons;
    gHits.clear();
    auto fill = [&](float x, float y, float width, float height, mce::Color color) {
        ctx.fillRectangle(RectangleArea{x, x + width, y, y + height}, color, color.a);
    };
    auto text = [&](float x, float y, float width, std::string value, float size = .85f, mce::Color color = {1.f, 1.f, 1.f, 1.f}) {
        labels.push_back({x, y, width, size, std::move(value), color});
    };
    auto button = [&](float x, float y, float width, std::string title, int action, bool enabled = true) {
        bool hover = gPointerX >= x && gPointerX < x + width && gPointerY >= y && gPointerY < y + 20;
        fill(x, y, width, 20, enabled ? (hover ? mce::Color{.27f, .40f, .25f, 1.f} : mce::Color{.23f, .24f, .26f, 1.f}) : mce::Color{.12f, .13f, .14f, 1.f});
        text(x + 6, y + 6, width - 12, std::move(title), .8f, enabled ? mce::Color{1.f, 1.f, 1.f, 1.f} : mce::Color{.5f, .5f, .5f, 1.f});
        if (enabled) gHits.push_back({x, y, width, 20, action, -1});
    };
    bool const busy  = gApplying || resourceReloadBusy();
    float      width = std::min(w - 20.f, 650.f), height = std::min(h - 16.f, 390.f);
    float      x = (w - width) * .5f, y = (h - height) * .5f;
    fill(0, 0, w, h, {.015f, .02f, .025f, .92f});
    fill(x, y, width, height, {.07f, .08f, .09f, 1.f});
    text(x + 12, y + 9, width - 24, tr("Resource packs", "リソースパック", "资源包", "資源包"), 1.2f);
    auto status = reloadText(resourceReloadStatus());
    text(x + 12, y + 27, width - 24, status.empty() ? tr("Global resources, switched in the world", "グローバル リソースをワールドの中で切り替えます", "在世界中切换全局资源", "在世界中切換全域資源") : status,
         .75f, {.65f, .76f, .70f, 1.f});
    button(x + 12, y + 45, 150, tr("Open Java pack folder", "Java パックのフォルダ", "打开 Java 资源包文件夹", "開啟 Java 資源包資料夾"), OpenFolder, !busy);
    button(x + 168, y + 45, 120, tr("Reload resources", "読み込み直す", "重新加载", "重新載入"), Reload, !busy);
    float top = y + 87, bottom = y + height - 91, col = (width - 34) / 2;
    int   count = std::max(1, (int)((bottom - top) / 32));
    text(x + 12, y + 72, col, tr("Available", "利用可能", "可用", "可用"), .8f);
    text(x + 22 + col, y + 72, col, tr("Active (top has priority)", "有効（上ほど優先）", "已启用（越上越优先）", "已啟用（越上越優先）"), .8f);
    auto column = [&](std::vector<GlobalPack> const& rows, float cx, int which, int& scroll, int selection) {
        fill(cx, top, col, bottom - top, {.035f, .04f, .045f, 1.f});
        scroll = std::clamp(scroll, 0, std::max(0, (int)rows.size() - count));
        for (int i = scroll; i < (int)rows.size() && i < scroll + count; ++i) {
            auto const& row = rows[i];
            float       ry  = top + (i - scroll) * 32;
            fill(cx + 1, ry + 1, col - 2, 30, gPane == which && selection == i ? mce::Color{.16f, .28f, .22f, 1.f} : mce::Color{.10f, .11f, .12f, 1.f});
            if (!row.icon.empty()) icons.push_back({cx + 5, ry + 5, row.icon});
            else {
                fill(cx + 5, ry + 5, 22, 22, row.java ? mce::Color{.31f, .42f, .30f, 1.f} : mce::Color{.24f, .30f, .44f, 1.f});
                text(cx + 10, ry + 12, 18, row.java ? "J" : "B", .8f);
            }
            text(cx + 33, ry + 6, col - 39, shortText(row.name, (size_t)std::max(12.f, col / 6)), .78f);
            text(cx + 33, ry + 18, col - 39, row.java ? tr("Java pack (Kiln)", "Java パック（Kiln）", "Java 资源包（Kiln）", "Java 資源包（Kiln）") : tr("Bedrock pack", "統合版パック", "基岩版资源包", "基岩版資源包"), .65f,
                 {.6f, .66f, .65f, 1.f});
            gHits.push_back({cx, ry, col, 32, which == 0 ? SelectAvailable : SelectEnabled, i});
        }
        if ((int)rows.size() > count)
            text(cx + 4, bottom - 8, col - 8, std::to_string(scroll + 1) + " / " + std::to_string(rows.size()), .6f);
    };
    column(gDraft.inactive, x + 12, 0, gAvailableScroll, gAvailableIndex);
    column(gDraft.active, x + 22 + col, 1, gEnabledScroll, gEnabledIndex);
    float by = y + height - 84;
    button(x + 12, by, 120, gPane == 0 ? tr("Activate ->", "有効にする →", "启用 →", "啟用 →") : tr("<- Deactivate", "← 無効にする", "← 停用", "← 停用"), Toggle, focused() && !busy);
    button(x + width - 124, by, 52, tr("Up", "上へ", "上移", "上移"), MoveUp, gPane == 1 && gEnabledIndex > 0 && !busy);
    button(x + width - 66, by, 52, tr("Down", "下へ", "下移", "下移"), MoveDown,
           gPane == 1 && gEnabledIndex >= 0 && gEnabledIndex + 1 < (int)gDraft.active.size() && !busy);
    if (auto* row = focused()) text(x + 12, y + height - 55, width - 24, shortText(row->description, (size_t)(width / 5.5f)), .7f, {.7f, .75f, .72f, 1.f});
    button(x + 12, y + height - 27, 110, tr("Cancel", "キャンセル", "取消", "取消"), Cancel, !gApplying);
    button(x + width - 138, y + height - 27, 126, busy ? tr("Applying...", "反映中…", "正在应用…", "正在套用…") : tr("Done", "完了", "完成", "完成"), Apply, !busy);
    text(x + 132, y + height - 20, width - 280, tr("Tab: switch list / Space: toggle / F6: close", "Tab: 一覧切替 / Space: 有効切替 / F6: 閉じる", "Tab：切换列表 / 空格：启用切换 / F6：关闭", "Tab：切換清單 / 空白鍵：啟用切換 / F6：關閉"), .6f,
         {.6f, .65f, .63f, 1.f});
    if (!gMessage.empty()) text(x + 12, y + height - 40, width - 24, shortText(gMessage, (size_t)(width / 5.5f)), .72f, {.9f, .8f, .55f, 1.f});
    ctx.flushImages({1.f, 1.f, 1.f, 1.f}, 1, HashedString{"ui_fillColor"});
    for (auto const& icon : icons) {
        auto location = ResourceLocation(Core::Path(icon.path.string()), ResourceFileSystem::Raw);
        auto texture  = ctx.getTexture(location, false);
        if (auto data = texture.mClientTexture.get()) {
            ctx.drawImage(data->mClientTexture.get(), {icon.x, icon.y}, {22, 22}, {0, 0}, {1, 1}, false);
            ctx.flushImages({1.f, 1.f, 1.f, 1.f}, 1, HashedString{"ui_textured_and_glcolor"});
        }
    }
    for (auto const& label : labels) {
        TextMeasureData measure{label.size, 0, false, false, false, ::ui::TextAlignment::Left};
        CaretMeasureData caret{-1, false};
        ctx.drawText(font, RectangleArea{label.x, label.x + label.w, label.y, label.y + 15}, label.text, label.color, label.size,
                     ::ui::TextAlignment::Left, measure, caret);
    }
    ctx.flushText(0, std::nullopt);
}

LL_TYPE_INSTANCE_HOOK(JpbPanelRenderHook, ll::memory::HookPriority::Normal, UIScene, &UIScene::$render, void, ScreenContext& context,
                      FrameRenderObject const& object) {
    auto* previous = tPanelView;
    tPanelView     = owns(this) ? mScreenView.get() : nullptr;
    origin(context, object);
    tPanelView = previous;
}

LL_TYPE_INSTANCE_HOOK(JpbPanelUpdateHook, ll::memory::HookPriority::Normal, MinecraftGame, &MinecraftGame::$update, void) {
    origin();
    std::vector<std::function<void()>> ready;
    {
        std::lock_guard lock(gMutex);
        ready.swap(gTasks);
        gRetired.reset();
    }
    for (auto& task : ready) {
        try {
            task();
        } catch (std::exception const& e) {
            std::lock_guard lock(gMutex);
            gApplying = false;
            gMessage  = e.what();
        }
    }
}

LL_TYPE_INSTANCE_HOOK(JpbPanelEntranceHook, ll::memory::HookPriority::Normal, UIScene, &UIScene::$onScreenEntrance, void, bool revisit,
                      bool transitions) {
    origin(revisit, owns(this) ? false : transitions);
}

LL_TYPE_INSTANCE_HOOK(JpbPanelExitHook, ll::memory::HookPriority::Normal, UIScene, &UIScene::$onScreenExit, void, bool popping,
                      bool transitions, std::shared_ptr<AbstractScene> next) {
    bool ours = owns(this);
    origin(popping, ours ? false : transitions, std::move(next));
    if (ours && popping) {
        std::lock_guard lock(gMutex);
        gVisible = false;
        gRetired = std::move(gScene);
    }
}

} // namespace

void installPackPanel(PackPanelHost host) {
    std::lock_guard lock(gMutex);
    gHost      = std::move(host);
    gInstalled = true;
    JpbPanelUpdateHook::hook();
    JpbPanelRenderHook::hook();
    JpbPanelEntranceHook::hook();
    JpbPanelExitHook::hook();
    auto& bus = ll::event::EventBus::getInstance();
    gListeners.push_back(bus.emplaceListener<ll::event::render::BeforeUIRenderEvent>([](auto& event) {
        if (tPanelView != &event.screenView()) return;
        event.cancel();
        gPointerX = event.screenView().mPointerLocationPrevious->x;
        gPointerY = event.screenView().mPointerLocationPrevious->y;
        draw(event.uiRenderContext(), event.screenView().mSize->x, event.screenView().mSize->y);
    }));
    gListeners.push_back(bus.emplaceListener<ll::event::input::KeyInputEvent>([](auto& event) {
        std::lock_guard lock(gMutex);
        int  key   = event.keyCode();
        bool down  = event.isDown();
        bool first = down && gHeld.insert(key).second;
        if (!down) gHeld.erase(key);
        // F3+R reloads resources and F3+P opens this screen, as in Java Edition (Tessera uses the same keys)
        if (!gVisible && down && gHeld.count(VK_F3) && !typing() && (key == 'R' || key == 'P')) {
            if (first) {
                if (key == 'R') {
                    if (!resourceReloadBusy()) requestResourceReload();
                } else openPanel();
            }
            event.cancel();
            return;
        }
        if (key == VK_F6 && (gVisible || !typing())) {
            if (first) {
                if (gVisible) act(Cancel);
                else openPanel();
            }
            event.cancel();
            return;
        }
        if (!gVisible) return;
        event.cancel();
        if (!first || gApplying) return;
        if (key == VK_ESCAPE) return act(Cancel);
        if (key == VK_TAB) {
            gPane = 1 - gPane;
            return;
        }
        auto& index  = gPane == 0 ? gAvailableIndex : gEnabledIndex;
        auto& rows   = gPane == 0 ? gDraft.inactive : gDraft.active;
        auto& scroll = gPane == 0 ? gAvailableScroll : gEnabledScroll;
        if (key == VK_UP) index = std::max(0, index - 1);
        if (key == VK_DOWN) index = std::min((int)rows.size() - 1, index + 1);
        scroll = std::max(0, index - 3);
        if (key == VK_SPACE) act(Toggle);
        if (key == VK_RETURN) act(Apply);
        if (key == VK_LEFT) act(MoveUp);
        if (key == VK_RIGHT) act(MoveDown);
    }));
    gListeners.push_back(bus.emplaceListener<ll::event::input::MouseInputEvent>([](auto& event) {
        std::lock_guard lock(gMutex);
        if (!gVisible) return;
        if (event.actionButtonId() == MouseAction::ActionMove || event.actionButtonId() == MouseAction::ActionMoveRelative) return;
        event.cancel();
        float scale = 1;
        if (auto client = ll::service::getClientInstance()) scale = client->getGuiData()->mInvGuiScale;
        float x = event.x() * scale, y = event.y() * scale;
        gPointerX = x;
        gPointerY = y;
        if (event.actionButtonId() == MouseAction::ActionWheel) {
            int& scroll = gPane == 0 ? gAvailableScroll : gEnabledScroll;
            scroll      = std::max(0, scroll + (event.buttonData() > 0 ? -1 : 1));
            return;
        }
        if (event.actionButtonId() != MouseAction::ActionLeft || event.buttonData() != MouseAction::DataDown) return;
        auto matched = std::find_if(gHits.rbegin(), gHits.rend(), [&](Hit const& h) { return x >= h.x && x < h.x + h.w && y >= h.y && y < h.y + h.h; });
        if (matched != gHits.rend()) {
            auto hit = *matched;
            act(hit.action, hit.index);
        }
    }));
}

void uninstallPackPanel() {
    std::lock_guard lock(gMutex);
    gInstalled = false;
    gVisible   = false;
    if (gScene) {
        if (auto client = ll::service::getClientInstance()) {
            auto stack = client->getCurrentSceneStack();
            if (stack.operator->() && stack->getTopScene() == gScene.get()) stack->schedulePopScreen(1);
        }
        gRetired = std::move(gScene);
    }
    auto& bus = ll::event::EventBus::getInstance();
    for (auto const& listener : gListeners)
        if (listener) bus.removeListener(listener);
    gListeners.clear();
    gHeld.clear();
    gTasks.clear();
    JpbPanelUpdateHook::unhook();
    JpbPanelExitHook::unhook();
    JpbPanelEntranceHook::unhook();
    JpbPanelRenderHook::unhook();
}

} // namespace jpb
