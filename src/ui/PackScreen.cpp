// The resource pack screen. Layout, drag and drop and the release-before-reload order follow Tessera's
// pack screen (AFAlimru/Tessera, LGPL-3.0).
#include "ui/PackScreen.h"

#include "ui/Fonts.h"
#include "ui/OreTheme.h"
#include "ui/Overlay.h"
#include "ui/UiCommon.h"

#include <imgui.h>
#include <imgui_internal.h>
#include <stb_image.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <string>
#include <vector>

namespace jpb::ui {
namespace {

namespace col = ore::color;
using ore::s;

struct Texts {
    char const* title;
    char const* available;
    char const* selected;
    char const* noneOn;
    char const* allOn;
    char const* openFolder;
    char const* reload;
    char const* cancel;
    char const* done;
    char const* note;
    char const* noDesc;
    char const* badge;
    char const* helpTitle;
    char const* help;
};
// 0 English, 1 Japanese, 2 Simplified Chinese, 3 Traditional Chinese
constexpr Texts kTexts[] = {
    {
        "Resource Packs",
        "Available",
        "Active (top wins)",
        "No packs active",
        "No other packs",
        "Open Java pack folder",
        "Reload resources",
        "Cancel",
        "Done",
        "Done applies and reloads. Java packs dropped into the folder appear after the next start.",
        "(no description)",
        "Java",
        "Help",
        "The same list as the game's Settings > Global Resources. Packs tagged \"Java\" were converted by Kiln from the Java "
        "resource packs in mods/Kiln/packs.\n\n"
        "Click the arrows or drag to switch packs on and off and to reorder them; the top one wins. Done applies and reloads "
        "without leaving the world; Cancel or Esc keeps everything as it was.\n\n"
        "In a world, F6 or F3+P opens this window and F3+R reloads the resource packs.",
    },
    {
        "リソースパック",
        "利用可能",
        "有効（上にあるものが優先）",
        "有効なパックはありません",
        "ほかのパックはありません",
        "Javaパックのフォルダーを開く",
        "リソースを再読み込み",
        "キャンセル",
        "完了",
        "「完了」で反映して読み込み直します。フォルダーに入れたJavaパックは次の起動で表示されます。",
        "（説明なし）",
        "Java",
        "ヘルプ",
        "ゲームの「設定 → グローバルリソース」と同じ一覧です。「Java」と付いたパックは、mods/Kiln/packs のJavaリソースパックをKilnが変換したものです。\n\n"
        "矢印を押すかドラッグして、パックの有効・無効と順番を変えます（上が優先）。「完了」でワールドを出ずに反映し、"
        "「キャンセル」かEscで元のままにします。\n\n"
        "ワールド内では F6 か F3+P でこの画面を開き、F3+R でリソースパックを読み込み直します。",
    },
    {
        "资源包",
        "可用",
        "已启用（上面的优先）",
        "没有启用的资源包",
        "没有其他资源包",
        "打开 Java 资源包文件夹",
        "重新加载资源",
        "取消",
        "完成",
        "按“完成”应用并重新加载。放进文件夹的 Java 资源包在下次启动后显示。",
        "（没有说明）",
        "Java",
        "说明",
        "与游戏“设置 → 全局资源”是同一份列表。标着“Java”的是 Kiln 从 mods/Kiln/packs 中的 Java 资源包转换的。\n\n"
        "点击箭头或拖动来启用、停用资源包并调整顺序，上面的优先。“完成”在不离开世界的情况下应用；“取消”或 Esc 保持原样。\n\n"
        "在世界中按 F6 或 F3+P 打开此窗口，按 F3+R 重新加载资源包。",
    },
    {
        "資源包",
        "可用",
        "已啟用（上面的優先）",
        "沒有啟用的資源包",
        "沒有其他資源包",
        "開啟 Java 資源包資料夾",
        "重新載入資源",
        "取消",
        "完成",
        "按「完成」套用並重新載入。放進資料夾的 Java 資源包在下次啟動後顯示。",
        "（沒有說明）",
        "Java",
        "說明",
        "與遊戲「設定 → 全域資源」是同一份清單。標著「Java」的是 Kiln 從 mods/Kiln/packs 中的 Java 資源包轉換的。\n\n"
        "點擊箭頭或拖曳來啟用、停用資源包並調整順序，上面的優先。「完成」在不離開世界的情況下套用；「取消」或 Esc 保持原樣。\n\n"
        "在世界中按 F6 或 F3+P 開啟此視窗，按 F3+R 重新載入資源包。",
    },
};
std::atomic<int> gLang{0};
Texts const&     T() { return kTexts[std::clamp(gLang.load(), 0, 3)]; }

enum class Arrow { Right, Left, Up, Down };

// A square button with an arrow drawn on it (the font may lack arrow glyphs).
bool arrowButton(char const* id, Arrow arrow, ore::Variant variant, float size, bool disabled = false) {
    bool const   pressed = ore::iconButton(id, "", variant, size, disabled);
    ImVec2 const a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    float const  lip = s(4);
    ImVec2 const c{(a.x + b.x) * 0.5f, (a.y + b.y - lip) * 0.5f};
    float const  r     = size * 0.2f;
    ImU32 const  color = disabled ? col::TextDim : col::Text;
    ImDrawList*  dl    = ImGui::GetWindowDrawList();
    switch (arrow) {
    case Arrow::Right: dl->AddTriangleFilled({c.x - r * 0.7f, c.y - r}, {c.x - r * 0.7f, c.y + r}, {c.x + r, c.y}, color); break;
    case Arrow::Left: dl->AddTriangleFilled({c.x + r * 0.7f, c.y - r}, {c.x + r * 0.7f, c.y + r}, {c.x - r, c.y}, color); break;
    case Arrow::Up: dl->AddTriangleFilled({c.x - r, c.y + r * 0.7f}, {c.x + r, c.y + r * 0.7f}, {c.x, c.y - r}, color); break;
    case Arrow::Down: dl->AddTriangleFilled({c.x - r, c.y - r * 0.7f}, {c.x + r, c.y - r * 0.7f}, {c.x, c.y + r}, color); break;
    }
    return pressed;
}

struct Row {
    std::string                id, title, description;
    std::vector<unsigned char> pixels;
    int                        width = 0, height = 0;
    ImTextureID                texture      = 0;
    bool                       textureTried = false;
    bool                       java         = false;
};

std::atomic<bool> gRequestOpen{false}, gRequestClose{false}, gOpen{false}, gOpenRequest{false};
bool              gShowHelp = false; // render thread

// Render thread only.
std::vector<Row>         gOff, gOn;
std::vector<std::string> gBefore;        // ids switched on when the window opened
std::vector<std::string> gPending;       // chosen at Done, handed over once released
bool                     gPendingSet    = false;
bool                     gReloadPending = false; // Reload pressed: handed over once released
float                    gAppliedScale  = 0;

std::mutex               gInMutex; // guards gIn and gStatus
std::vector<packscreen::Pack> gIn;
std::string              gStatus;

std::mutex               gOutMutex;
std::vector<std::string> gOut;
std::atomic<bool>        gOutReady{false}, gReloadOut{false}, gFolderOut{false};

// Text without § formatting codes.
std::string clean(std::string const& text) {
    std::string out;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text.compare(i, 2, "\xC2\xA7") == 0 && i + 2 < text.size()) {
            i += 2;
            continue;
        }
        out += text[i];
    }
    return out;
}

void releaseTextures() {
    for (auto* list : {&gOff, &gOn})
        for (auto& p : *list) {
            overlay::releaseTexture(p.texture);
            p.texture      = 0;
            p.textureTried = false;
        }
}

bool byTitle(Row const& a, Row const& b) { return a.title < b.title; }

void load() {
    releaseTextures();
    gOff.clear();
    gOn.clear();
    {
        std::lock_guard lock(gInMutex);
        for (auto const& g : gIn) {
            Row p;
            p.id          = g.id;
            p.title       = clean(g.name);
            p.description = clean(g.description);
            p.java        = g.java;
            if (!g.iconPng.empty()) {
                int   w = 0, h = 0, n = 0;
                auto* data = stbi_load_from_memory(reinterpret_cast<unsigned char const*>(g.iconPng.data()), int(g.iconPng.size()), &w, &h, &n, 4);
                if (data && w > 0 && h > 0 && w <= 1024 && h <= 1024) {
                    p.pixels.assign(data, data + size_t(w) * h * 4);
                    p.width  = w;
                    p.height = h;
                }
                if (data) stbi_image_free(data);
            }
            fonts::note(p.title);
            fonts::note(p.description);
            (g.on ? gOn : gOff).push_back(std::move(p));
        }
    }
    std::stable_sort(gOff.begin(), gOff.end(), byTitle);
    gBefore.clear();
    for (auto const& p : gOn) gBefore.push_back(p.id);
    log::info("pack screen: {} pack(s) on, {} off", gOn.size(), gOff.size());
}

void finish(bool apply) {
    log::info("pack screen: closed ({})", apply ? "Done" : "cancel");
    if (apply) {
        std::vector<std::string> now;
        for (auto const& p : gOn) now.push_back(p.id);
        if (now != gBefore) {
            gPending    = std::move(now);
            gPendingSet = true;
        }
    }
    gOpen = false;
    // The icons are freed by the overlay (onDeviceLost) once the GPU is done with this frame.
}

ImTextureID textureOf(Row& p) {
    if (!p.textureTried) {
        p.textureTried = true;
        if (!p.pixels.empty()) p.texture = overlay::createTexture(p.pixels.data(), p.width, p.height);
    }
    return p.texture;
}

// Drag and drop: a row can be dragged within the active list (order) and between the lists.
constexpr char const* kPayload = "KILN_PACK";
struct DragPack {
    int on;
    int index;
};
struct Move {
    bool   active = false;
    bool   fromOn = false, toOn = false;
    size_t from = 0, to = 0; // to: insert before this index
};
Move gMove;

void dropTarget(bool on, size_t to, ImVec2 lineMin, ImVec2 lineMax) {
    if (!ImGui::BeginDragDropTarget()) return;
    if (auto const* payload = ImGui::AcceptDragDropPayload(kPayload, ImGuiDragDropFlags_AcceptBeforeDelivery | ImGuiDragDropFlags_AcceptNoDrawDefaultRect)) {
        auto const& d = *static_cast<DragPack const*>(payload->Data);
        ImGui::GetWindowDrawList()->AddRectFilled(lineMin, lineMax, col::Selection);
        if (payload->IsDelivery()) gMove = {true, d.on != 0, on, size_t(d.index), to};
    }
    ImGui::EndDragDropTarget();
}

void applyMove() {
    if (!gMove.active) return;
    Move const m = gMove;
    gMove        = {};
    auto& from   = m.fromOn ? gOn : gOff;
    auto& to     = m.toOn ? gOn : gOff;
    if (m.from >= from.size()) return;
    if (&from == &to) {
        if (!m.toOn) return; // the available list keeps its name order
        size_t target = m.to > m.from ? m.to - 1 : m.to;
        if (target == m.from) return;
        Row moved = std::move(from[m.from]);
        from.erase(from.begin() + std::ptrdiff_t(m.from));
        from.insert(from.begin() + std::ptrdiff_t(std::min(target, from.size())), std::move(moved));
        return;
    }
    Row moved = std::move(from[m.from]);
    from.erase(from.begin() + std::ptrdiff_t(m.from));
    if (m.toOn) to.insert(to.begin() + std::ptrdiff_t(std::min(m.to, to.size())), std::move(moved));
    else {
        to.push_back(std::move(moved));
        std::stable_sort(to.begin(), to.end(), byTitle);
    }
}

// One pack row; returns the button pressed: 0 none, 1 enable/disable, 2 up, 3 down.
int row(Row& p, bool on, size_t index, size_t count, float width) {
    float const  h  = s(68);
    ImVec2 const at = ImGui::GetCursorScreenPos();
    ImDrawList*  dl = ImGui::GetWindowDrawList();
    ImGui::PushID(p.id.c_str());
    ImGui::SetNextItemAllowOverlap();
    ImGui::InvisibleButton("##row", {width, h});
    bool const hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
    if (ImGui::BeginDragDropSource()) {
        DragPack const d{on ? 1 : 0, int(index)};
        ImGui::SetDragDropPayload(kPayload, &d, sizeof d);
        ImGui::TextUnformatted(p.title.c_str());
        ImGui::EndDragDropSource();
    }
    {
        bool const  after = ImGui::GetMousePos().y > at.y + h * 0.5f;
        float const y     = after ? at.y + h + s(2) : at.y - s(2);
        dropTarget(on, index + (after ? 1 : 0), {at.x, y - s(2)}, {at.x + width, y + s(2)});
    }
    dl->AddRectFilled(at, {at.x + width, at.y + h}, hovered ? col::PanelLight : col::Inset);
    dl->AddRect(at, {at.x + width, at.y + h}, col::Outline, 0, 0, s(1));

    float const  icon = h - s(12);
    ImVec2 const iconMin{at.x + s(6), at.y + s(6)};
    if (ImTextureID tex = textureOf(p)) dl->AddImage(tex, iconMin, {iconMin.x + icon, iconMin.y + icon});
    else {
        dl->AddRectFilled(iconMin, {iconMin.x + icon, iconMin.y + icon}, col::Panel);
        dl->AddRect(iconMin, {iconMin.x + icon, iconMin.y + icon}, col::PanelEdge, 0, 0, s(1));
    }

    float const btn     = s(30);
    int const   buttons = on ? 3 : 1;
    float const right   = at.x + width - s(8);
    float       textMax = right - buttons * (btn + s(4)) - s(6);
    int         pressed = 0;
    auto        place   = [&](int slot) { ImGui::SetCursorScreenPos({right - (slot + 1) * (btn + s(4)) + s(4), at.y + (h - btn) * 0.5f}); };
    if (p.java) {
        float const bw = ore::badgeWidth(T().badge);
        float const bx = right - buttons * (btn + s(4)) - bw - s(6);
        ore::badge(dl, {bx, at.y + s(8)}, T().badge, col::Green);
        textMax = bx - s(10);
    }
    place(0);
    if (arrowButton("##toggle", on ? Arrow::Left : Arrow::Right, on ? ore::Variant::Dark : ore::Variant::Primary, btn)) pressed = 1;
    if (on) {
        place(2);
        if (arrowButton("##up", Arrow::Up, ore::Variant::Dark, btn, index == 0)) pressed = 2;
        place(1);
        if (arrowButton("##down", Arrow::Down, ore::Variant::Dark, btn, index + 1 >= count)) pressed = 3;
    }

    float const tx   = iconMin.x + icon + s(10);
    ImFont*     bold = fonts::bold() ? fonts::bold() : ImGui::GetFont();
    ImFont*     body = fonts::body() ? fonts::body() : ImGui::GetFont();
    // The title, then at most two lines of the description (the whole text is in the tooltip).
    float const descY = at.y + s(10) + bold->FontSize;
    dl->PushClipRect({tx, at.y}, {textMax, std::min(at.y + h, descY + body->FontSize * 2.0f)}, true);
    dl->AddText(bold, bold->FontSize, {tx, at.y + s(8)}, col::Text, p.title.c_str());
    std::string const desc = p.description.empty() ? std::string(T().noDesc) : p.description;
    dl->AddText(body, body->FontSize, {tx, descY}, col::TextDim, desc.c_str(), nullptr, textMax - tx);
    dl->PopClipRect();
    if (hovered && !p.description.empty() && pressed == 0 && !ImGui::IsAnyItemActive()) ore::tooltip(p.description.c_str());

    ImGui::SetCursorScreenPos({at.x, at.y + h + s(4)});
    ImGui::PopID();
    return pressed;
}

void column(char const* id, char const* title, std::vector<Row>& list, bool on, ImVec2 min, ImVec2 max, char const* emptyText) {
    ImDrawList* dl   = ImGui::GetWindowDrawList();
    ImFont*     bold = fonts::bold() ? fonts::bold() : ImGui::GetFont();
    dl->AddText(bold, bold->FontSize, min, col::Text, title);
    float const top = min.y + bold->FontSize + s(8);
    ore::panel(dl, {min.x, top}, max, col::Inset, false);
    ImGui::SetCursorScreenPos({min.x + s(6), top + s(6)});
    ImGui::BeginChild(id, {max.x - min.x - s(12), max.y - top - s(12)}, ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
    float const width = ImGui::GetContentRegionAvail().x;
    if (list.empty()) ore::textWrapped(emptyText, col::TextDim);
    int    action = 0;
    size_t which  = 0;
    for (size_t i = 0; i < list.size(); ++i)
        if (int a = row(list[i], on, i, list.size(), width)) action = a, which = i;
    {
        ImVec2 const at   = ImGui::GetCursorScreenPos();
        float const  rest = std::max(s(24), ImGui::GetContentRegionAvail().y);
        ImGui::InvisibleButton("##tail", {width, rest});
        dropTarget(on, list.size(), {at.x, at.y - s(4)}, {at.x + width, at.y});
    }
    ImGui::EndChild();
    if (!action) return;
    if (action == 1) {
        Row moved = std::move(list[which]);
        list.erase(list.begin() + std::ptrdiff_t(which));
        if (on) {
            gOff.push_back(std::move(moved));
            std::stable_sort(gOff.begin(), gOff.end(), byTitle);
        } else gOn.insert(gOn.begin(), std::move(moved)); // newly enabled goes on top, as in Java
    } else if (action == 2 && which > 0) std::swap(list[which], list[which - 1]);
    else if (action == 3 && which + 1 < list.size()) std::swap(list[which], list[which + 1]);
}

} // namespace

// ---------------------------------------------------------------------------
// Overlay callbacks
// ---------------------------------------------------------------------------
bool wantsFrame() { return gOpen || gRequestOpen; }

bool prepareFrame(float width, float height) {
    if (gRequestClose.exchange(false) && gOpen) finish(false);
    if (gRequestOpen.exchange(false)) {
        log::info("pack screen: opening");
        load();
        gShowHelp = false;
        gOpen     = true;
        ClipCursor(nullptr); // in a world the game keeps the cursor confined
    }
    float scale = std::clamp(height / 960.0f, 0.6f, 3.0f);
    scale       = std::round(scale * 20.0f) / 20.0f;
    bool const rebuilt = fonts::update(scale);
    if (rebuilt || std::abs(gAppliedScale - scale) > 0.001f) {
        ore::applyStyle(scale);
        gAppliedScale = scale;
    }
    (void)width;
    return rebuilt;
}

void drawFrame() {
    if (!gOpen) return;
    ImGuiIO&   io = ImGui::GetIO();
    CURSORINFO ci{sizeof(ci)};
    io.MouseDrawCursor = GetCursorInfo(&ci) && !(ci.flags & CURSOR_SHOWING); // in a world the game hides the cursor

    if ((ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_F6, false)) && ImGui::GetActiveID() == 0) {
        if (gShowHelp && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) gShowHelp = false;
        else {
            finish(false);
            return;
        }
    }

    ImVec2 const display = io.DisplaySize;
    ImGui::SetNextWindowPos({0, 0});
    ImGui::SetNextWindowSize(display);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
    ImGui::Begin("##kiln_packs", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground
                     | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled({0, 0}, display, col::Dim);

    float const  margin = std::max(s(24), display.y * 0.05f);
    float const  width  = std::min(display.x - margin * 2, s(1100));
    float const  height = display.y - margin * 2;
    ImVec2 const min{(display.x - width) * 0.5f, margin};
    ImVec2 const max{min.x + width, min.y + height};
    ore::panel(dl, min, max, col::Panel, true);

    // Header
    float const headerH = s(60), footerH = s(64), pad = s(16);
    ore::panel(dl, min, {max.x, min.y + headerH}, col::PanelLight, true);
    ImFont* title = fonts::title() ? fonts::title() : ImGui::GetFont();
    dl->AddText(title, title->FontSize, {min.x + s(16), min.y + (headerH - title->FontSize) * 0.5f}, col::Text, T().title);
    ImGui::SetCursorScreenPos({max.x - s(48), min.y + (headerH - s(38)) * 0.5f});
    bool const closed = ore::iconButton("##close", "X", ore::Variant::Dark, s(38));
    ImGui::SetCursorScreenPos({max.x - s(94), min.y + (headerH - s(38)) * 0.5f});
    if (ore::iconButton("##help", "?", gShowHelp ? ore::Variant::Primary : ore::Variant::Dark, s(38))) gShowHelp = !gShowHelp;

    // Two columns, with the status line under them
    std::string status;
    {
        std::lock_guard lock(gInMutex);
        status = gStatus;
    }
    fonts::note(status);
    ImVec2 const bodyMin{min.x + pad, min.y + headerH + pad};
    float const  noteH = ImGui::GetFontSize() + s(10);
    ImVec2 const bodyMax{max.x - pad, max.y - footerH - noteH};
    {
        std::string const& line = status.empty() ? std::string(T().note) : status;
        dl->PushClipRect({bodyMin.x, bodyMax.y}, {bodyMax.x, bodyMax.y + noteH}, true);
        dl->AddText({bodyMin.x, bodyMax.y + s(6)}, status.empty() ? col::TextDim : col::Yellow, line.c_str());
        dl->PopClipRect();
    }
    float const gap  = s(16);
    float const colW = (bodyMax.x - bodyMin.x - gap) * 0.5f;
    if (gShowHelp) {
        ore::panel(dl, bodyMin, bodyMax, col::PanelLight, true);
        ImFont* bold = fonts::bold() ? fonts::bold() : ImGui::GetFont();
        dl->AddText(bold, bold->FontSize, {bodyMin.x + s(20), bodyMin.y + s(16)}, col::Text, T().helpTitle);
        ImGui::SetCursorScreenPos({bodyMin.x + s(20), bodyMin.y + s(24) + bold->FontSize});
        ImGui::BeginChild("##help_text", {bodyMax.x - bodyMin.x - s(40), bodyMax.y - bodyMin.y - s(40) - bold->FontSize}, ImGuiChildFlags_None,
                          ImGuiWindowFlags_NoBackground);
        ore::textWrapped(T().help, col::Text);
        ImGui::EndChild();
    } else {
        column("##off", T().available, gOff, false, bodyMin, {bodyMin.x + colW, bodyMax.y}, T().allOn);
        column("##on", T().selected, gOn, true, {bodyMin.x + colW + gap, bodyMin.y}, bodyMax, T().noneOn);
        applyMove();
    }

    // Footer
    float const by = max.y - footerH + (footerH - s(42)) * 0.5f;
    ImGui::SetCursorScreenPos({min.x + pad, by});
    if (ore::button("##folder", T().openFolder, ore::Variant::Dark, {0, s(42)})) gFolderOut = true;
    ImGui::SameLine(0, s(12));
    bool const reload = ore::button("##reload", T().reload, ore::Variant::Dark, {0, s(42)});
    ImGui::SetCursorScreenPos({max.x - pad - s(260), by});
    bool const cancel = ore::button("##cancel", T().cancel, ore::Variant::Secondary, {s(120), s(42)});
    ImGui::SameLine(0, s(20));
    bool const done = ore::button("##done", T().done, ore::Variant::Primary, {s(120), s(42)});

    ImGui::End();
    if (done) finish(true);
    else if (reload) {
        gReloadPending = true;
        finish(false);
    } else if (closed || cancel) finish(false);
}

void onDeviceLost() { releaseTextures(); }

void graphicsReleased() {
    if (gPendingSet) {
        {
            std::lock_guard lock(gOutMutex);
            gOut = std::move(gPending);
        }
        gPending.clear();
        gPendingSet    = false;
        gReloadPending = false; // the stack change reloads anyway
        gOutReady      = true;
        log::info("pack screen: graphics released, applying the packs");
    } else if (gReloadPending) {
        gReloadPending = false;
        gReloadOut     = true;
        log::info("pack screen: graphics released, reloading");
    }
}

bool handleWindowMessage(UINT, WPARAM, LPARAM) { return false; }

bool blocksGameInput() { return gOpen; }

std::vector<std::string> allStrings() {
    std::vector<std::string> out{"X", "?"};
    for (auto const& t : kTexts)
        for (char const* str : {t.title, t.available, t.selected, t.noneOn, t.allOn, t.openFolder, t.reload, t.cancel, t.done, t.note,
                                t.noDesc, t.badge, t.helpTitle, t.help})
            out.emplace_back(str);
    return out;
}

// ---------------------------------------------------------------------------
// API
// ---------------------------------------------------------------------------
namespace packscreen {

void setLanguage(int language) {
    language = std::clamp(language, 0, 3);
    gLang    = language;
    fonts::setScript(language == 1 ? 2 : language == 2 ? 1 : language == 3 ? 0 : 2);
}

void setPacks(std::vector<Pack> packs) {
    std::lock_guard lock(gInMutex);
    gIn = std::move(packs);
}

bool open() {
    if (!overlay::install()) return false;
    gRequestClose = false;
    gRequestOpen  = true;
    return true;
}

void requestOpen() { gOpenRequest = true; }
bool takeOpenRequest() { return gOpenRequest.exchange(false); }
void close() { gRequestClose = true; }
bool isOpen() { return gOpen || gRequestOpen; }

bool takeOrder(std::vector<std::string>& ids) {
    if (!gOutReady.exchange(false)) return false;
    std::lock_guard lock(gOutMutex);
    ids = std::move(gOut);
    gOut.clear();
    return true;
}
bool takeReload() { return gReloadOut.exchange(false); }
bool takeOpenFolder() { return gFolderOut.exchange(false); }

void setStatus(std::string text) {
    std::lock_guard lock(gInMutex);
    gStatus = std::move(text);
}

} // namespace packscreen
} // namespace jpb::ui
