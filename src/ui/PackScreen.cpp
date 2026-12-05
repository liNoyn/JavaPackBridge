// The resource pack screen, drawn in ModMenu's "Classic" look (liNoyn/ModMenu src/Ui.cpp, MIT): a dimmed
// backdrop, a centered title, dark list wells, rows like ModMenu's mod list, stone buttons with
// drop-shadowed text, and a centered row of buttons at the bottom.
#include "ui/PackScreen.h"
#include "ui/Overlay.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <imgui.h>
#include <imgui_internal.h>
#include <stb_image.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace jpb::ui {
namespace {

// ------------------------------------------------------------------ texts
struct Texts {
    char const* title;
    char const* hint;
    char const* available;
    char const* active;
    char const* noneOn;
    char const* allOn;
    char const* openFolder;
    char const* reload;
    char const* cancel;
    char const* done;
    char const* note;
    char const* noDesc;
    char const* enable;
    char const* disable;
    char const* up;
    char const* down;
};
// 0 English, 1 Japanese, 2 Simplified Chinese, 3 Traditional Chinese
constexpr Texts kTexts[] = {
    {"Resource Packs", "Esc to close / double-click a pack to switch it", "Available", "Active (top wins)", "No packs active",
     "No other packs", "Open Java Pack Folder", "Reload Resources", "Cancel", "Done",
     "Done applies and reloads in the world. Java packs added to the folder appear after the next start.", "(no description)",
     "Activate", "Deactivate", "Move up", "Move down"},
    {"リソースパック", "Esc で閉じる / パックをダブルクリックして切り替え", "利用可能", "有効（上にあるものが優先）", "有効なパックはありません",
     "ほかのパックはありません", "Javaパックのフォルダーを開く", "リソースを再読み込み", "キャンセル", "完了",
     "「完了」でワールドを出ずに反映します。フォルダーに入れたJavaパックは次の起動で表示されます。", "説明はありません。", "有効にする",
     "無効にする", "上へ", "下へ"},
    {"资源包", "Esc 关闭 / 双击资源包切换", "可用", "已启用（上面的优先）", "没有启用的资源包", "没有其他资源包", "打开 Java 资源包文件夹",
     "重新加载资源", "取消", "完成", "按“完成”在世界中应用。放进文件夹的 Java 资源包在下次启动后显示。", "没有说明。", "启用", "停用",
     "上移", "下移"},
    {"資源包", "Esc 關閉 / 雙擊資源包切換", "可用", "已啟用（上面的優先）", "沒有啟用的資源包", "沒有其他資源包", "開啟 Java 資源包資料夾",
     "重新載入資源", "取消", "完成", "按「完成」在世界中套用。放進資料夾的 Java 資源包在下次啟動後顯示。", "沒有說明。", "啟用", "停用",
     "上移", "下移"},
};
std::atomic<int> gLang{0};
Texts const&     T() { return kTexts[std::clamp(gLang.load(), 0, 3)]; }

// ------------------------------------------------------------------ metrics and look (from ModMenu)
float unit = 1.f;
float s(float value) { return value * unit; }
float px() { return std::max(1.f, std::floor(unit * 1.5f)); }

namespace mc {
constexpr ImU32 rgb(unsigned hex, unsigned a = 255) { return IM_COL32((hex >> 16) & 0xFF, (hex >> 8) & 0xFF, hex & 0xFF, a); }
inline ImVec4   v4(ImU32 c) { return ImGui::ColorConvertU32ToFloat4(c); }

constexpr ImU32 White   = rgb(0xFFFFFF);
constexpr ImU32 Gray    = rgb(0xA8A8A8);
constexpr ImU32 Dim     = rgb(0x808080);
constexpr ImU32 Black   = rgb(0x000000);
constexpr ImU32 Warm    = rgb(0xFFFFA0);
constexpr ImU32 Well    = rgb(0x000000, 125);
constexpr ImU32 Stone   = rgb(0x6C6C6C);
constexpr ImU32 StoneHi = rgb(0xA6A6A6);
constexpr ImU32 StoneLo = rgb(0x464646);

ImFont* font(int role) {
    auto& fonts = ImGui::GetIO().Fonts->Fonts;
    return role < fonts.Size ? fonts[role] : ImGui::GetFont();
}
ImFont* body() { return font(0); }
ImFont* strong() { return font(2); }

ImU32 shade(ImU32 c, float k) {
    auto v = ImGui::ColorConvertU32ToFloat4(c);
    return ImGui::ColorConvertFloat4ToU32({v.x * k, v.y * k, v.z * k, v.w});
}
void say(ImDrawList* dl, ImFont* f, float size, ImVec2 p, ImU32 c, char const* text, float wrap = 0) {
    overlay::noteText(text);
    float o = px();
    dl->AddText(f, size, {p.x + o, p.y + o}, shade(c, .25f), text, nullptr, wrap);
    dl->AddText(f, size, p, c, text, nullptr, wrap);
}
void say(ImDrawList* dl, ImVec2 p, ImU32 c, std::string const& text, ImFont* f = nullptr) {
    f = f ? f : body();
    say(dl, f, f->FontSize, p, c, text.c_str());
}
ImVec2 measure(std::string const& text, ImFont* f = nullptr) {
    f = f ? f : body();
    return f->CalcTextSizeA(f->FontSize, FLT_MAX, 0, text.c_str());
}
std::string fit(ImFont* f, std::string value, float maxWidth) {
    if (auto nl = value.find('\n'); nl != std::string::npos) value.resize(nl);
    if (f->CalcTextSizeA(f->FontSize, FLT_MAX, 0, value.c_str()).x <= maxWidth) return value;
    float dots = f->CalcTextSizeA(f->FontSize, FLT_MAX, 0, "...").x;
    while (!value.empty() && f->CalcTextSizeA(f->FontSize, FLT_MAX, 0, value.c_str()).x + dots > maxWidth) {
        auto last = value.size() - 1;
        while (last && (static_cast<unsigned char>(value[last]) & 0xC0) == 0x80) --last;
        value.resize(last);
    }
    return value + "...";
}
void stone(ImDrawList* dl, ImVec2 a, ImVec2 b, bool hovered, bool enabled) {
    float o = px();
    dl->AddRectFilled(a, b, hovered ? White : Black);
    ImVec2 ia{a.x + o, a.y + o}, ib{b.x - o, b.y - o};
    if (!enabled) {
        dl->AddRectFilled(ia, ib, rgb(0x2C2C2C));
        return;
    }
    dl->AddRectFilled(ia, ib, Stone);
    dl->AddRectFilled(ia, {ib.x, ia.y + o}, StoneHi);
    dl->AddRectFilled(ia, {ia.x + o, ib.y}, rgb(0x8E8E8E));
    dl->AddRectFilled({ia.x, ib.y - o * 1.5f}, ib, StoneLo);
}
struct Hit {
    bool pressed, hovered;
};
Hit hit(char const* id, ImVec2 size, bool enabled) {
    ImGui::PushID(id);
    ImGui::BeginDisabled(!enabled);
    bool pressed = ImGui::InvisibleButton("##hit", size);
    ImGui::EndDisabled();
    Hit h{pressed && enabled, enabled && ImGui::IsItemHovered()};
    ImGui::PopID();
    if (h.hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    return h;
}
float buttonHeight() { return std::round(s(36)); }
bool  button(char const* id, std::string const& label, ImVec2 size, bool enabled = true) {
    ImVec2 a = ImGui::GetCursorScreenPos(), b{a.x + size.x, a.y + size.y};
    Hit    h  = hit(id, size, enabled);
    auto*  dl = ImGui::GetWindowDrawList();
    stone(dl, a, b, h.hovered, enabled);
    auto   t  = fit(body(), label, size.x - s(12));
    ImVec2 ts = measure(t);
    ImVec2 tp{std::round(a.x + (size.x - ts.x) * .5f), std::round(a.y + (size.y - ts.y) * .5f - px() * .5f)};
    if (!enabled) dl->AddText(tp, rgb(0xA0A0A0), t.c_str());
    else say(dl, body(), body()->FontSize, tp, h.hovered ? Warm : White, t.c_str());
    return h.pressed;
}
void tooltip(std::string const& value) {
    if (value.empty() || !ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) return;
    overlay::noteText(value);
    ImGui::BeginTooltip();
    ImGui::PushTextWrapPos(s(380));
    ImGui::TextUnformatted(value.c_str());
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
}
// A square stone button with a drawn glyph.
bool glyphButton(char const* id, float side, std::function<void(ImDrawList*, ImVec2, float, ImU32)> const& glyph, bool enabled = true) {
    ImVec2 a = ImGui::GetCursorScreenPos(), b{a.x + side, a.y + side};
    Hit    h  = hit(id, {side, side}, enabled);
    auto*  dl = ImGui::GetWindowDrawList();
    stone(dl, a, b, h.hovered, enabled);
    glyph(dl, {(a.x + b.x) * .5f, (a.y + b.y) * .5f - px() * .5f}, side, !enabled ? rgb(0x808080) : h.hovered ? Warm : White);
    return h.pressed;
}
void arrow(ImDrawList* dl, ImVec2 c, float side, ImU32 ink, int dir) { // 0 right, 1 left, 2 up, 3 down
    float r = side * .2f;
    switch (dir) {
    case 0: dl->AddTriangleFilled({c.x - r * .7f, c.y - r}, {c.x - r * .7f, c.y + r}, {c.x + r, c.y}, ink); break;
    case 1: dl->AddTriangleFilled({c.x + r * .7f, c.y - r}, {c.x + r * .7f, c.y + r}, {c.x - r, c.y}, ink); break;
    case 2: dl->AddTriangleFilled({c.x - r, c.y + r * .7f}, {c.x + r, c.y + r * .7f}, {c.x, c.y - r}, ink); break;
    default: dl->AddTriangleFilled({c.x - r, c.y - r * .7f}, {c.x + r, c.y - r * .7f}, {c.x, c.y + r}, ink); break;
    }
}
void well(ImDrawList* dl, ImVec2 a, ImVec2 b) {
    float o = px();
    dl->AddRectFilled(a, b, Well);
    dl->AddRectFilled({a.x, a.y - o}, {b.x, a.y}, rgb(0x000000, 200));
    dl->AddRectFilled({a.x, a.y}, {b.x, a.y + o}, rgb(0xFFFFFF, 40));
    dl->AddRectFilled({a.x, b.y - o}, {b.x, b.y}, rgb(0xFFFFFF, 40));
}
float tagSize() { return std::round(body()->FontSize * .78f); }
float tagHeight() { return tagSize() + std::round(s(4)); }
void  tag(ImDrawList* dl, ImVec2 p, std::string const& label, ImU32 fill, ImU32 edge) {
    float x = std::round(p.x), y = std::round(p.y), size = tagSize(), h = tagHeight();
    float w = std::round(body()->CalcTextSizeA(size, FLT_MAX, 0, label.c_str()).x + s(8));
    dl->AddRectFilled({x, y}, {x + w, y + h}, fill);
    dl->AddRect({x, y}, {x + w, y + h}, edge, 0, 0, px());
    dl->AddText(body(), size, {x + std::round(s(4)), std::round(y + (h - size) * .5f)}, White, label.c_str());
}
ImU32 tileColor(std::string const& name) {
    static ImU32 const palette[] = {rgb(0x2D6CDF), rgb(0xC0392B), rgb(0x27AE60), rgb(0x8E44AD), rgb(0xD35400), rgb(0x16A085)};
    unsigned           h         = 2166136261u;
    for (unsigned char c : name) h = (h ^ c) * 16777619u;
    return palette[h % std::size(palette)];
}
void applyStyle() {
    ImGuiStyle& st     = ImGui::GetStyle();
    st.WindowRounding  = st.ChildRounding = st.FrameRounding = st.PopupRounding = st.ScrollbarRounding = st.GrabRounding = st.TabRounding = 0;
    st.WindowBorderSize = 0;
    st.ChildBorderSize  = 0;
    st.PopupBorderSize  = px() * 1.5f;
    st.FrameBorderSize  = px();
    st.WindowPadding    = {s(10), s(8)};
    st.FramePadding     = {s(8), s(6)};
    st.ItemSpacing      = {s(6), s(6)};
    st.ItemInnerSpacing = {s(6), s(6)};
    st.ScrollbarSize    = std::round(s(7));
    ImVec4* c                        = st.Colors;
    c[ImGuiCol_Text]                 = v4(White);
    c[ImGuiCol_TextDisabled]         = v4(Dim);
    c[ImGuiCol_WindowBg]             = v4(rgb(0x101010, 240));
    c[ImGuiCol_ChildBg]              = {0, 0, 0, 0};
    c[ImGuiCol_PopupBg]              = v4(rgb(0x100010, 245));
    c[ImGuiCol_Border]               = v4(rgb(0x5000FF, 200));
    c[ImGuiCol_ScrollbarBg]          = v4(rgb(0x000000, 160));
    c[ImGuiCol_ScrollbarGrab]        = v4(rgb(0x808080));
    c[ImGuiCol_ScrollbarGrabHovered] = v4(rgb(0xC0C0C0));
    c[ImGuiCol_ScrollbarGrabActive]  = v4(rgb(0xC0C0C0));
    c[ImGuiCol_NavHighlight]         = v4(White);
}
} // namespace mc

// ------------------------------------------------------------------ state
struct Row {
    std::string                id, title, description;
    std::vector<unsigned char> pixels;
    int                        width = 0, height = 0;
    bool                       java  = false;
};

std::atomic<bool> gRequestOpen{false}, gRequestClose{false}, gOpen{false}, gOpenRequest{false};

// Render thread only.
std::vector<Row>         gOff, gOn;
std::vector<std::string> gBefore;
std::string              gSelected; // pack id
int                      gSelectedColumn = 0; // 0 available, 1 active
std::string              gScrollTo;
bool                     gHandOff = false; // Done changed the packs: hand the order over
bool                     gReloadPending = false; // Reload pressed: hand it over once the window is gone
std::vector<std::string> gPending;

std::mutex                    gInMutex; // gIn, gStatus
std::vector<packscreen::Pack> gIn;
std::string                   gStatus;

std::mutex               gOutMutex;
std::vector<std::string> gOut;
std::atomic<bool>        gOutReady{false}, gReloadOut{false}, gFolderOut{false};

std::string clean(std::string const& text) { // without § formatting codes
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
bool byTitle(Row const& a, Row const& b) { return a.title < b.title; }

void load() {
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
            (g.on ? gOn : gOff).push_back(std::move(p));
        }
    }
    std::stable_sort(gOff.begin(), gOff.end(), byTitle);
    gBefore.clear();
    for (auto const& p : gOn) gBefore.push_back(p.id);
    gSelectedColumn = gOn.empty() ? 0 : 1;
    gSelected       = gOn.empty() ? (gOff.empty() ? std::string{} : gOff.front().id) : gOn.front().id;
    logInfo("Pack screen: " + std::to_string(gOn.size()) + " pack(s) on, " + std::to_string(gOff.size()) + " off");
}

void finish(bool apply) {
    if (apply) {
        std::vector<std::string> now;
        for (auto const& p : gOn) now.push_back(p.id);
        if (now != gBefore) {
            gPending = std::move(now);
            gHandOff = true;
        }
    }
    logInfo(std::string("Pack screen: closed (") + (apply ? "Done" : "cancel") + ")");
    gOpen = false;
}

std::vector<Row>& listOf(int column) { return column ? gOn : gOff; }
int               indexOf(std::vector<Row> const& list, std::string const& id) {
    for (size_t i = 0; i < list.size(); ++i)
        if (list[i].id == id) return int(i);
    return -1;
}

// Moves a pack to the other list: a newly activated pack goes on top, as in Java Edition.
void toggle(int column, int index) {
    auto& from = listOf(column);
    if (index < 0 || index >= int(from.size())) return;
    Row moved = std::move(from[size_t(index)]);
    from.erase(from.begin() + index);
    gSelected = moved.id;
    gScrollTo = moved.id;
    if (column) {
        gOff.push_back(std::move(moved));
        std::stable_sort(gOff.begin(), gOff.end(), byTitle);
        gSelectedColumn = 0;
    } else {
        gOn.insert(gOn.begin(), std::move(moved));
        gSelectedColumn = 1;
    }
}
void move(int index, int by) {
    int to = index + by;
    if (index < 0 || to < 0 || to >= int(gOn.size())) return;
    std::swap(gOn[size_t(index)], gOn[size_t(to)]);
    gScrollTo = gOn[size_t(to)].id;
}

// Drag and drop: within the active list (order) and between the lists.
constexpr char const* kPayload = "KILN_PACK";
struct Drag {
    int column, index;
};
struct Move {
    bool   active = false;
    int    fromColumn = 0, toColumn = 0;
    size_t from = 0, to = 0;
};
Move gMove;
void dropTarget(int column, size_t to, ImVec2 lineMin, ImVec2 lineMax) {
    if (!ImGui::BeginDragDropTarget()) return;
    if (auto const* payload = ImGui::AcceptDragDropPayload(kPayload, ImGuiDragDropFlags_AcceptBeforeDelivery | ImGuiDragDropFlags_AcceptNoDrawDefaultRect)) {
        auto const& d = *static_cast<Drag const*>(payload->Data);
        ImGui::GetWindowDrawList()->AddRectFilled(lineMin, lineMax, mc::White);
        if (payload->IsDelivery()) gMove = {true, d.column, column, size_t(d.index), to};
    }
    ImGui::EndDragDropTarget();
}
void applyMove() {
    if (!gMove.active) return;
    Move const m = gMove;
    gMove        = {};
    auto& from   = listOf(m.fromColumn);
    auto& to     = listOf(m.toColumn);
    if (m.from >= from.size()) return;
    if (&from == &to) {
        if (!m.toColumn) return; // the available list keeps its name order
        size_t target = m.to > m.from ? m.to - 1 : m.to;
        if (target == m.from) return;
        Row moved = std::move(from[m.from]);
        from.erase(from.begin() + std::ptrdiff_t(m.from));
        from.insert(from.begin() + std::ptrdiff_t(std::min(target, from.size())), std::move(moved));
        return;
    }
    Row moved = std::move(from[m.from]);
    from.erase(from.begin() + std::ptrdiff_t(m.from));
    gSelected       = moved.id;
    gSelectedColumn = m.toColumn;
    if (m.toColumn) to.insert(to.begin() + std::ptrdiff_t(std::min(m.to, to.size())), std::move(moved));
    else {
        to.push_back(std::move(moved));
        std::stable_sort(to.begin(), to.end(), byTitle);
    }
}

// One row, laid out like ModMenu's mod list: icon, name, tags, description; stone arrow buttons on the right.
// Returns 1 toggle, 2 up, 3 down.
int packRow(Row& p, int column, size_t index, size_t count, float width) {
    auto*  dl     = ImGui::GetWindowDrawList();
    float  iconS  = std::round(s(40));
    float  lineH  = mc::body()->FontSize;
    float  height = std::max(iconS + s(10), s(4) + lineH + s(4) + mc::tagHeight() + s(3) + lineH + s(6));
    ImVec2 p0     = ImGui::GetCursorScreenPos();
    int    action = 0;
    ImGui::PushID(p.id.c_str());
    ImGui::SetNextItemAllowOverlap();
    if (ImGui::InvisibleButton("##row", {width, height})) {
        gSelected       = p.id;
        gSelectedColumn = column;
    }
    bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
    if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) action = 1;
    if (ImGui::BeginDragDropSource()) {
        Drag const d{column, int(index)};
        ImGui::SetDragDropPayload(kPayload, &d, sizeof d);
        ImGui::TextUnformatted(p.title.c_str());
        ImGui::EndDragDropSource();
    }
    {
        bool  after = ImGui::GetMousePos().y > p0.y + height * .5f;
        float y     = after ? p0.y + height + s(1) : p0.y - s(1);
        dropTarget(column, index + (after ? 1 : 0), {p0.x, y - px()}, {p0.x + width, y + px()});
    }
    if (gScrollTo == p.id) {
        ImGui::SetScrollHereY(.5f);
        gScrollTo.clear();
    }
    bool   active = gSelected == p.id;
    ImVec2 a = p0, b{p0.x + width, p0.y + height};
    if (active) {
        dl->AddRectFilled(a, b, mc::Black);
        dl->AddRect(a, b, mc::rgb(0x808080), 0, 0, px());
    } else if (hovered) dl->AddRectFilled(a, b, mc::rgb(0xFFFFFF, 22));

    // Icon (or a colored tile with the first letter, as ModMenu draws mods without one).
    ImVec2 ip{a.x + s(5), a.y + s(5)}, iq{ip.x + iconS, ip.y + iconS};
    void*  tex = p.pixels.empty() ? nullptr : overlay::texture(p.id, p.pixels.data(), p.width, p.height);
    if (tex) dl->AddImage((ImTextureID)(intptr_t)tex, ip, iq);
    else {
        dl->AddRectFilled(ip, iq, mc::tileColor(p.title));
        dl->AddRectFilled(ip, {iq.x, ip.y + px()}, mc::rgb(0xFFFFFF, 70));
        dl->AddRectFilled({ip.x, iq.y - px() * 2}, iq, mc::rgb(0x000000, 90));
        std::string shown = p.title.starts_with("Java: ") ? p.title.substr(6) : p.title;
        if (!shown.empty()) {
            unsigned    c   = 0;
            char const* beg = shown.c_str();
            int         n   = ImTextCharFromUtf8(&c, beg, beg + shown.size());
            std::string letter(beg, size_t(n > 0 ? n : 1));
            if (letter.size() == 1) letter[0] = char(std::toupper(static_cast<unsigned char>(letter[0])));
            ImFont* f  = mc::font(1);
            float   fs = iconS * .55f;
            ImVec2  ts = f->CalcTextSizeA(fs, FLT_MAX, 0, letter.c_str());
            mc::say(dl, f, fs, {ip.x + (iconS - ts.x) * .5f, ip.y + (iconS - ts.y) * .5f}, mc::White, letter.c_str());
        }
    }

    // Buttons on the right: activate, or move up / move down / deactivate.
    float side    = std::round(s(28));
    int   buttons = column ? 3 : 1;
    float right   = b.x - s(6);
    float bx      = right - buttons * (side + s(4)) + s(4);
    float by      = std::round(a.y + (height - side) * .5f);
    if (column) {
        ImGui::SetCursorScreenPos({bx, by});
        if (mc::glyphButton("up", side, [](ImDrawList* d, ImVec2 c, float sd, ImU32 ink) { mc::arrow(d, c, sd, ink, 2); }, index > 0)) action = 2;
        mc::tooltip(T().up);
        ImGui::SetCursorScreenPos({bx + side + s(4), by});
        if (mc::glyphButton("down", side, [](ImDrawList* d, ImVec2 c, float sd, ImU32 ink) { mc::arrow(d, c, sd, ink, 3); }, index + 1 < count))
            action = 3;
        mc::tooltip(T().down);
    }
    ImGui::SetCursorScreenPos({right - side, by});
    if (mc::glyphButton("toggle", side, [column](ImDrawList* d, ImVec2 c, float sd, ImU32 ink) { mc::arrow(d, c, sd, ink, column ? 1 : 0); }))
        action = 1;
    mc::tooltip(column ? T().disable : T().enable);

    float tx = ip.x + iconS + s(8), textRight = bx - s(8);
    dl->PushClipRect(a, {textRight, b.y}, true);
    float y = a.y + s(4);
    mc::say(dl, {tx, y}, mc::White, mc::fit(mc::body(), p.title, textRight - tx));
    y += lineH + s(4);
    if (p.java) mc::tag(dl, {tx, y}, "Java", mc::rgb(0x3D7A2F), mc::rgb(0x274F1E));
    else mc::tag(dl, {tx, y}, "Bedrock", mc::rgb(0x4A4A4A), mc::rgb(0x2E2E2E));
    y += mc::tagHeight() + s(3);
    std::string desc = p.description.empty() ? std::string(T().noDesc) : p.description;
    std::replace(desc.begin(), desc.end(), '\n', ' ');
    mc::say(dl, {tx, y}, mc::Dim, mc::fit(mc::body(), desc, textRight - tx));
    dl->PopClipRect();
    if (hovered && !p.description.empty() && !action && !ImGui::IsAnyItemActive()) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(s(380));
        ImGui::TextUnformatted(p.description.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
    ImGui::SetCursorScreenPos({p0.x, p0.y + height + s(2)});
    ImGui::PopID();
    return action;
}

void packList(char const* id, int column, ImVec2 a, ImVec2 b) {
    auto* dl   = ImGui::GetWindowDrawList();
    auto& list = listOf(column);
    mc::say(dl, {a.x, a.y}, mc::White, std::string(column ? T().active : T().available) + "  (" + std::to_string(list.size()) + ")");
    float y       = a.y + mc::body()->FontSize + s(10);
    float wellPad = s(6);
    mc::well(dl, {a.x - wellPad, y}, {b.x + wellPad, b.y});
    ImGui::SetCursorScreenPos({a.x - wellPad + s(2), y + s(4)});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {0, s(2)});
    ImGui::BeginChild(id, {b.x - a.x + wellPad * 2 - s(4), b.y - y - s(8)});
    float rowW = ImGui::GetContentRegionAvail().x - s(2);
    if (list.empty()) {
        ImGui::Dummy({0, s(10)});
        ImGui::SetCursorPosX(s(10));
        mc::say(ImGui::GetWindowDrawList(), ImGui::GetCursorScreenPos(), mc::Gray, column ? T().noneOn : T().allOn);
    }
    int    action = 0;
    size_t which  = 0;
    for (size_t i = 0; i < list.size(); ++i)
        if (int act = packRow(list[i], column, i, list.size(), rowW)) action = act, which = i;
    { // the rest of the well: dropping there puts the pack at the end
        ImVec2 at   = ImGui::GetCursorScreenPos();
        float  rest = std::max(s(24), ImGui::GetContentRegionAvail().y);
        ImGui::InvisibleButton("##tail", {rowW, rest});
        dropTarget(column, list.size(), {at.x, at.y - px()}, {at.x + rowW, at.y + px()});
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    if (action == 1) toggle(column, int(which));
    else if (action == 2) move(int(which), -1);
    else if (action == 3) move(int(which), 1);
}

void keyboard() {
    auto& io = ImGui::GetIO();
    if (io.WantTextInput || ImGui::GetActiveID() != 0) return;
    if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow, false) || ImGui::IsKeyPressed(ImGuiKey_RightArrow, false)) {
        int column = ImGui::IsKeyPressed(ImGuiKey_RightArrow, false) ? 1 : 0;
        if (column != gSelectedColumn && !listOf(column).empty()) {
            gSelectedColumn = column;
            gSelected       = listOf(column).front().id;
            gScrollTo       = gSelected;
        }
    }
    auto& list  = listOf(gSelectedColumn);
    int   index = indexOf(list, gSelected);
    if (index < 0) return;
    int delta = ImGui::IsKeyPressed(ImGuiKey_DownArrow) ? 1 : ImGui::IsKeyPressed(ImGuiKey_UpArrow) ? -1 : 0;
    if (delta && io.KeyCtrl && gSelectedColumn == 1) move(index, delta);
    else if (delta) {
        index     = std::clamp(index + delta, 0, int(list.size()) - 1);
        gSelected = list[size_t(index)].id;
        gScrollTo = gSelected;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Space, false) || ImGui::IsKeyPressed(ImGuiKey_Enter, false)) toggle(gSelectedColumn, index);
}

} // namespace

// ------------------------------------------------------------------ overlay callbacks
float fontScale(float height) { return std::clamp(height / 850.f, .72f, 1.7f); }
bool  needsFrame() { return gOpen || gRequestOpen || gHandOff || gReloadPending; }
bool  isOpen() { return gOpen; }
bool  blocksInput() { return gOpen; }
void  renderFailed() {
    gOpen         = false;
    gRequestOpen  = false;
}

std::string glyphText() {
    std::string out;
    for (auto const& t : kTexts)
        for (char const* str : {t.title, t.hint, t.available, t.active, t.noneOn, t.allOn, t.openFolder, t.reload, t.cancel, t.done, t.note,
                                t.noDesc, t.enable, t.disable, t.up, t.down})
            out += str;
    return out;
}

void draw(float displayW, float displayH) {
    if (gRequestClose.exchange(false) && gOpen) finish(false);
    if (gRequestOpen.exchange(false)) {
        load();
        gOpen = true;
    }
    if (!gOpen) {
        // The window is gone (this frame no longer draws it): hand Done's choice over to the main thread.
        if (gHandOff) {
            {
                std::lock_guard lock(gOutMutex);
                gOut = std::move(gPending);
            }
            gPending.clear();
            gHandOff  = false;
            gOutReady = true;
        }
        if (gReloadPending) {
            gReloadPending = false;
            gReloadOut     = true;
        }
        return;
    }

    unit = fontScale(displayH);
    ImGui::GetIO().FontGlobalScale = 1.f;
    mc::applyStyle();

    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_F6, false)) {
        finish(false);
        return;
    }
    keyboard();

    ImGui::SetNextWindowPos({0, 0});
    ImGui::SetNextWindowSize({displayW, displayH});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
    ImGui::Begin("##kiln_packs", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground
                     | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoScrollbar);
    ImGui::PopStyleVar();
    auto* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled({0, 0}, {displayW, displayH}, mc::rgb(0x000000, 140));
    dl->AddRectFilledMultiColor({0, 0}, {displayW, displayH * .18f}, mc::rgb(0, 70), mc::rgb(0, 70), mc::rgb(0, 0), mc::rgb(0, 0));

    float  margin = std::max(s(24), (displayW - s(1400)) * .5f);
    ImVec2 min{margin, 0}, max{displayW - margin, displayH};
    float  headerH = s(54), footerH = s(64);

    std::string title = T().title;
    ImVec2      tz    = mc::measure(title, mc::strong());
    mc::say(dl, {std::round((displayW - tz.x) * .5f), std::round((headerH - tz.y) * .5f + s(4))}, mc::White, title, mc::strong());
    std::string hint = T().hint;
    ImVec2      hz   = mc::measure(hint);
    mc::say(dl, {max.x - hz.x, std::round((headerH - hz.y) * .5f + s(4))}, mc::Dim, hint);

    std::string status;
    {
        std::lock_guard lock(gInMutex);
        status = gStatus;
    }
    std::string notice = status.empty() ? std::string(T().note) : status;
    ImVec2      bodyMin{min.x, headerH + s(8)}, bodyMax{max.x, displayH - footerH - mc::body()->FontSize - s(10)};
    float       gap  = s(28);
    float       colW = std::round((bodyMax.x - bodyMin.x - gap) * .5f);
    packList("##off", 0, bodyMin, {bodyMin.x + colW, bodyMax.y});
    packList("##on", 1, {bodyMin.x + colW + gap, bodyMin.y}, bodyMax);
    applyMove();

    // Footer: centered row of buttons, the notice above it.
    float side = mc::buttonHeight();
    float fy   = displayH - footerH + std::round((footerH - side) * .5f);
    bool  done = false, cancel = false, reload = false;
    struct Button {
        char const* id;
        std::string label;
        bool*       flag;
    };
    bool         folder = false;
    Button const buttons[]{
        {"folder", T().openFolder, &folder},
        {"reload", T().reload, &reload},
        {"cancel", T().cancel, &cancel},
        {"done", T().done, &done},
    };
    float bw    = std::round(s(220));
    float total = std::size(buttons) * bw + (std::size(buttons) - 1) * s(8);
    float x     = std::round((displayW - total) * .5f);
    for (auto const& bt : buttons) {
        ImGui::SetCursorScreenPos({x, fy});
        if (mc::button(bt.id, bt.label, {bw, side})) *bt.flag = true;
        x += bw + s(8);
    }
    ImVec2 nz = mc::measure(notice);
    mc::say(dl, {std::round((displayW - nz.x) * .5f), fy - nz.y - s(8)}, status.empty() ? mc::Dim : mc::rgb(0xFFFF55), notice);

    ImGui::End();
    if (folder) gFolderOut = true;
    if (done) finish(true);
    else if (reload) {
        gReloadPending = true;
        finish(false);
    } else if (cancel) finish(false);
}

// ------------------------------------------------------------------ API
namespace packscreen {

void setLanguage(int language) { gLang = std::clamp(language, 0, 3); }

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
