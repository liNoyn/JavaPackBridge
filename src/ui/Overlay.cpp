// Ported from ModMenu's renderer (liNoyn/ModMenu src/Graphics.cpp, MIT, Copyright (c) 2026 Noyn): the same
// Present / ResizeBuffers / ExecuteCommandLists hooks, D3D11On12 drawing, window procedure, IME handling and
// font set. Hooks go through LeviLamina (Hooks.cpp) instead of MinHook, and the menu's own parts are left out.
#include "ui/Overlay.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <d3d11.h>
#include <d3d11on12.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <imm.h>

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <map>
#include <mutex>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace jpb::ui::overlay {

bool hookAddress(void* target, void* detour, void** original);
void unhookAddress(void* target, void* detour);
bool installMouseGuard();
void uninstallMouseGuard();

namespace {
namespace fs = std::filesystem;

std::string utf8(std::wstring_view text) {
    if (text.empty()) return {};
    int         n = WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0, nullptr, nullptr);
    std::string out(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), out.data(), n, nullptr, nullptr);
    return out;
}

// Japanese and Simplified Chinese plus punctuation, arrows and shapes. Characters met later (pack names and
// descriptions) are added by noteText().
std::vector<ImWchar> extraChars;
std::vector<bool>    requestedGlyphs(0x10000), knownGlyphs;
bool                 glyphsDirty{};
ULONGLONG            lastGlyphBuild{};
ImWchar const* glyphRanges(ImGuiIO& io) {
    static ImVector<ImWchar> ranges;
    static size_t            built = size_t(-1);
    if (built != extraChars.size()) {
        ranges.clear();
        ImFontGlyphRangesBuilder builder;
        builder.AddRanges(io.Fonts->GetGlyphRangesJapanese());
        builder.AddRanges(io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
        builder.AddText(glyphText().c_str());
        static ImWchar const extra[]{0x2000, 0x206F, 0x2190, 0x21FF, 0x2500, 0x257F, 0x25A0, 0x25FF, 0};
        builder.AddRanges(extra);
        for (auto c : extraChars) builder.AddChar(c);
        builder.BuildRanges(&ranges);
        built = extraChars.size();
    }
    return ranges.Data;
}
ImWchar const* extraRanges() {
    static ImVector<ImWchar> ranges;
    static size_t            built = size_t(-1);
    if (built != extraChars.size()) {
        ranges.clear();
        ImFontGlyphRangesBuilder builder;
        for (auto c : extraChars) builder.AddChar(c);
        builder.BuildRanges(&ranges);
        built = extraChars.size();
    }
    return ranges.Data;
}

template <class T>
void release(T*& object) {
    if (object) {
        object->Release();
        object = nullptr;
    }
}
struct Buffer {
    ID3D11Resource*         resource{};
    ID3D11RenderTargetView* view{};
};
std::vector<Buffer>                       surfaces;
ID3D11Device*                             device{};
ID3D11DeviceContext*                      context{};
ID3D11On12Device*                         bridge{};
IDXGISwapChain*                           activeChain{};
std::atomic<ID3D12CommandQueue*>          commandQueue{};
std::recursive_mutex                      drawing;
HWND                                      window{};
WNDPROC                                   previousProcedure{};
bool                                      backend{}, using12{}, platform{};
std::map<std::string, ID3D11ShaderResourceView*> pictures;
std::vector<std::pair<void*, void*>>      hooked; // target, detour
bool                                      installed{};
std::mutex                                installing; // not `drawing`: Present may run while the hooks go in

// IME: the game turns the input method off for its window outside its own text boxes.
std::atomic<bool> wantIme{};
std::atomic<int>  imeX{}, imeY{}, imeHeight{};
bool              imeActive{}, imeWasOff{};
void              syncIme(HWND hwnd) {
    bool want = wantIme.load() && isOpen();
    if (want == imeActive) return;
    if (want) {
        HIMC himc = ImmGetContext(hwnd);
        imeWasOff = himc == nullptr;
        if (himc) ImmReleaseContext(hwnd, himc);
        if (imeWasOff) ImmAssociateContextEx(hwnd, nullptr, IACE_DEFAULT);
    } else if (imeWasOff) ImmAssociateContext(hwnd, nullptr);
    imeActive = want;
}
void placeIme(HWND hwnd) {
    HIMC himc = ImmGetContext(hwnd);
    if (!himc) return;
    POINT           at{imeX.load(), imeY.load()};
    COMPOSITIONFORM composition{CFS_FORCE_POSITION, at, {}};
    ImmSetCompositionWindow(himc, &composition);
    CANDIDATEFORM candidate{0, CFS_EXCLUDE, at, {at.x, at.y, at.x + 1, at.y + imeHeight.load()}};
    ImmSetCandidateWindow(himc, &candidate);
    ImmReleaseContext(hwnd, himc);
}
void setImeData(ImGuiContext*, ImGuiViewport*, ImGuiPlatformImeData* data) {
    imeX      = int(data->InputPos.x);
    imeY      = int(data->InputPos.y);
    imeHeight = int(data->InputLineHeight);
    wantIme   = data->WantVisible;
}

using Present  = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1 = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, DXGI_PRESENT_PARAMETERS const*);
using Resize   = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using Resize1  = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT, UINT const*, IUnknown* const*);
using Execute  = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
Present                originalPresent{};
Present1               originalPresent1{};
Resize                 originalResize{};
Resize1                originalResize1{};
Execute                originalExecute{};
decltype(&SetCursorPos) originalSetCursor{};
decltype(&ClipCursor)   originalClip{};

void clearSurfaces() {
    if (context && bridge) context->Flush();
    for (auto& surface : surfaces) {
        release(surface.view);
        release(surface.resource);
    }
    surfaces.clear();
}
void clearDevice() {
    clearSurfaces();
    for (auto& [key, image] : pictures) release(image);
    pictures.clear();
    if (backend) ImGui_ImplDX11_Shutdown();
    backend = false;
    release(bridge);
    release(context);
    release(device);
    activeChain = nullptr;
}

// A release belongs to the recipient of its press, even if the window opened or closed in between.
struct Ownership {
    enum Owner : unsigned char { None, Game, Window };
    Owner held[256]{};
    bool  forward(unsigned code, bool down, bool blocked) {
        if (code >= 256) return !blocked;
        auto& owner = held[code];
        if (down) {
            if (owner == None) owner = blocked ? Window : Game;
            return !blocked && owner == Game;
        }
        auto previous = owner;
        owner         = None;
        return previous == Game || (previous == None && !blocked);
    }
};

// Button presses do not always arrive as window messages in Bedrock (raw input), so the physical state is
// also read each frame while the game window is in front. ImGui drops events that do not change a state.
void pollMouseButtons() {
    HWND const front = GetForegroundWindow();
    if (!window || !isOpen() || (front != window && !IsChild(front, window) && !IsChild(window, front))) return;
    bool const swapped = GetSystemMetrics(SM_SWAPBUTTON) != 0;
    int const  left = swapped ? VK_RBUTTON : VK_LBUTTON, right = swapped ? VK_LBUTTON : VK_RBUTTON;
    ImGuiIO&   io   = ImGui::GetIO();
    io.AddMouseButtonEvent(0, (GetAsyncKeyState(left) & 0x8000) != 0);
    io.AddMouseButtonEvent(1, (GetAsyncKeyState(right) & 0x8000) != 0);
    io.AddMouseButtonEvent(2, (GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0);
}

LRESULT CALLBACK procedure(HWND hwnd, UINT msg, WPARAM w, LPARAM l) {
    syncIme(hwnd);
    if (msg == WM_KEYDOWN && w == VK_F11) {
        std::lock_guard lock(drawing);
        clearSurfaces();
    }
    bool             blocked = blocksInput();
    static Ownership keys, buttons;
    bool             paired = false, forward = false;
    if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYUP) {
        paired  = true;
        forward = keys.forward(unsigned(w), msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN, blocked);
    }
    unsigned button = 0;
    bool     down   = false;
    switch (msg) {
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK: button = 1, down = true; break;
    case WM_LBUTTONUP: button = 1; break;
    case WM_RBUTTONDOWN:
    case WM_RBUTTONDBLCLK: button = 2, down = true; break;
    case WM_RBUTTONUP: button = 2; break;
    case WM_MBUTTONDOWN:
    case WM_MBUTTONDBLCLK: button = 3, down = true; break;
    case WM_MBUTTONUP: button = 3; break;
    case WM_XBUTTONDOWN:
    case WM_XBUTTONDBLCLK: button = 3 + GET_XBUTTON_WPARAM(w), down = true; break;
    case WM_XBUTTONUP: button = 3 + GET_XBUTTON_WPARAM(w); break;
    default: break;
    }
    if (button) {
        paired  = true;
        forward = buttons.forward(button, down, blocked);
    }
    // Releases and focus changes still reach ImGui while closed: otherwise an Esc held during close stays down.
    bool released = msg == WM_KEYUP || msg == WM_SYSKEYUP || (button && !down);
    if (blocked || released || msg == WM_SETFOCUS || msg == WM_KILLFOCUS || msg == WM_CAPTURECHANGED) {
        std::lock_guard lock(drawing);
        if (ImGui::GetCurrentContext()) ImGui_ImplWin32_WndProcHandler(hwnd, msg, w, l);
    }
    if (msg == WM_SYSKEYDOWN && w == VK_F4) return CallWindowProcW(previousProcedure, hwnd, msg, w, l);
    if (paired && forward) return CallWindowProcW(previousProcedure, hwnd, msg, w, l);
    if (paired) return 0;
    if (blocked && (msg == WM_IME_STARTCOMPOSITION || msg == WM_IME_ENDCOMPOSITION || msg == WM_IME_COMPOSITION)) {
        if (msg != WM_IME_ENDCOMPOSITION) placeIme(hwnd);
        return DefWindowProcW(hwnd, msg, w, l);
    }
    if (blocked && msg >= WM_IME_SETCONTEXT && msg <= WM_IME_KEYUP) return DefWindowProcW(hwnd, msg, w, l);
    if (blocked) {
        if (msg == WM_SETCURSOR) {
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            return TRUE;
        }
        if (msg == WM_INPUT) return DefWindowProcW(hwnd, msg, w, l);
        bool keyboard = msg >= WM_KEYFIRST && msg <= WM_KEYLAST;
        bool mouse    = msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST;
        if (keyboard || mouse || msg == WM_CHAR) return 0;
    }
    return CallWindowProcW(previousProcedure, hwnd, msg, w, l);
}

void bindWindow(HWND target) {
    if (window == target || !target) return;
    if (window && previousProcedure) SetWindowLongPtrW(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(previousProcedure));
    if (ImGui::GetCurrentContext()) {
        if (platform) ImGui_ImplWin32_Shutdown();
    } else {
        ImGui::CreateContext();
        auto& io        = ImGui::GetIO();
        io.IniFilename  = nullptr;
        io.LogFilename  = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    }
    window            = target;
    previousProcedure = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(procedure)));
    platform          = ImGui_ImplWin32_Init(window);
    ImGui::GetPlatformIO().Platform_SetImeDataFn = setImeData;
}

bool initialize(IDXGISwapChain* chain) {
    if (activeChain && activeChain != chain) clearDevice();
    if (backend) return true;
    ID3D12Device* d12{};
    using12 = SUCCEEDED(chain->GetDevice(IID_PPV_ARGS(&d12)));
    if (using12) {
        auto queue = commandQueue.load();
        if (!queue) {
            release(d12);
            return false;
        }
        IUnknown* queues[]{queue};
        auto hr = D3D11On12CreateDevice(d12, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, queues, 1, 0, &device, &context, nullptr);
        release(d12);
        if (FAILED(hr) || FAILED(device->QueryInterface(IID_PPV_ARGS(&bridge)))) return false;
    } else {
        if (FAILED(chain->GetDevice(IID_PPV_ARGS(&device)))) return false;
        device->GetImmediateContext(&context);
    }
    backend     = ImGui_ImplDX11_Init(device, context);
    activeChain = chain;
    if (backend) logInfo(std::string("Pack screen renderer ready (") + (using12 ? "D3D12" : "D3D11") + ")");
    return backend;
}

bool makeSurfaces(IDXGISwapChain* chain) {
    DXGI_SWAP_CHAIN_DESC description{};
    if (FAILED(chain->GetDesc(&description))) return false;
    unsigned count = using12 ? description.BufferCount : 1;
    if (!count || count > 16) return false;
    for (unsigned index = 0; index < count; ++index) {
        Buffer surface;
        if (using12) {
            ID3D12Resource* resource{};
            if (FAILED(chain->GetBuffer(index, IID_PPV_ARGS(&resource)))) {
                clearSurfaces();
                return false;
            }
            D3D11_RESOURCE_FLAGS flags{};
            flags.BindFlags = D3D11_BIND_RENDER_TARGET;
            auto hr = bridge->CreateWrappedResource(resource, &flags, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT,
                                                    IID_PPV_ARGS(&surface.resource));
            release(resource);
            if (FAILED(hr)) {
                clearSurfaces();
                return false;
            }
        } else if (FAILED(chain->GetBuffer(index, IID_PPV_ARGS(&surface.resource)))) return false;
        if (FAILED(device->CreateRenderTargetView(surface.resource, nullptr, &surface.view))) {
            release(surface.resource);
            clearSurfaces();
            return false;
        }
        surfaces.push_back(surface);
    }
    return true;
}

void frame(IDXGISwapChain* chain) {
    std::lock_guard      lock(drawing);
    DXGI_SWAP_CHAIN_DESC desc{};
    if (FAILED(chain->GetDesc(&desc)) || !IsWindow(desc.OutputWindow)) return;
    bindWindow(desc.OutputWindow);
    if (!needsFrame()) {
        clearSurfaces();
        return;
    }
    if (!initialize(chain)) {
        // Right after the hooks go in, the game's command queue may not have been seen yet: wait a little.
        static int waited = 0;
        if (!backend && using12 && !commandQueue.load() && ++waited < 120) return;
        waited = 0;
        renderFailed();
        logWarn("Pack screen: the renderer is unavailable");
        return;
    }
    if (surfaces.empty() && !makeSurfaces(chain)) {
        renderFailed();
        return;
    }
    unsigned index = 0;
    if (using12) {
        IDXGISwapChain3* version3{};
        if (FAILED(chain->QueryInterface(IID_PPV_ARGS(&version3)))) {
            renderFailed();
            return;
        }
        index = version3->GetCurrentBackBufferIndex();
        release(version3);
    }
    if (index >= surfaces.size()) return;
    // Rasterize for the actual display size; rebuild only when the size or the needed characters change.
    RECT client{};
    GetClientRect(window, &client);
    int        pixels = int(std::round(18.f * fontScale(float(client.bottom - client.top))));
    static int fontPixels{};
    if (glyphsDirty && GetTickCount64() - lastGlyphBuild > 250) fontPixels = -1;
    if (fontPixels != pixels) {
        ImGui_ImplDX11_InvalidateDeviceObjects();
        auto& io = ImGui::GetIO();
        io.Fonts->Clear();
        wchar_t system[MAX_PATH]{};
        GetWindowsDirectoryW(system, MAX_PATH);
        auto folder = fs::path(system) / L"Fonts";
        auto add    = [&](wchar_t const* file, float size, ImFontConfig& options, ImWchar const* ranges) {
            if (!fs::is_regular_file(folder / file)) return false;
            auto path = utf8((folder / file).wstring());
            return io.Fonts->AddFontFromFileTTF(path.c_str(), size, &options, ranges) != nullptr;
        };
        for (int role : {0, 1, 2}) { // body, large, strong
            ImFontConfig options;
            options.OversampleH = 3;
            options.OversampleV = 2;
            options.PixelSnapH  = false;
            float size          = float(role == 1 ? std::round(pixels * 1.42f) : pixels);
            auto  loaded        = add(role ? L"segoeuib.ttf" : L"segoeui.ttf", size, options, nullptr);
            options.MergeMode   = loaded;
            if (!add(L"meiryo.ttc", size, options, glyphRanges(io)) && !loaded) io.Fonts->AddFontDefault();
            options.MergeMode = true;
            add(L"msyh.ttc", size, options, glyphRanges(io));
            if (!extraChars.empty()) { // characters the Japanese and Chinese fonts lack
                options.OversampleH = 2;
                options.OversampleV = 1;
                for (auto file : {L"msjh.ttc", L"malgun.ttf", L"seguisym.ttf", L"Nirmala.ttc", L"ebrima.ttf"})
                    add(file, size, options, extraRanges());
            }
        }
        io.Fonts->Build();
        fontPixels = pixels;
        knownGlyphs.assign(0x10000, false);
        if (!io.Fonts->Fonts.empty())
            for (unsigned c = 0; c < 0x10000; ++c) knownGlyphs[c] = io.Fonts->Fonts[0]->FindGlyphNoFallback(ImWchar(c)) != nullptr;
        glyphsDirty    = false;
        lastGlyphBuild = GetTickCount64();
    }
    ImGui_ImplDX11_NewFrame();
    ImGui::GetIO().MouseDrawCursor = false; // Win32 already shows the pointer
    pollMouseButtons();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    auto size = ImGui::GetIO().DisplaySize;
    draw(size.x, size.y);
    ImGui::Render();
    if (!isOpen()) {
        auto& io = ImGui::GetIO();
        io.ClearEventsQueue();
        io.ClearInputKeys();
        io.ClearInputMouse();
        ImGui::SetWindowFocus(nullptr);
    }
    auto& surface = surfaces[index];
    if (using12) bridge->AcquireWrappedResources(&surface.resource, 1);
    ID3D11RenderTargetView* savedTarget{};
    ID3D11DepthStencilView* savedDepth{};
    context->OMGetRenderTargets(1, &savedTarget, &savedDepth);
    context->OMSetRenderTargets(1, &surface.view, nullptr);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    context->OMSetRenderTargets(1, &savedTarget, savedDepth);
    release(savedTarget);
    release(savedDepth);
    if (using12) {
        bridge->ReleaseWrappedResources(&surface.resource, 1);
        context->Flush();
    }
}

HRESULT STDMETHODCALLTYPE present(IDXGISwapChain* chain, UINT sync, UINT flags) {
    if (!(flags & DXGI_PRESENT_TEST)) try {
            frame(chain);
        } catch (...) {
            renderFailed();
        }
    return originalPresent(chain, sync, flags);
}
HRESULT STDMETHODCALLTYPE present1(IDXGISwapChain1* chain, UINT sync, UINT flags, DXGI_PRESENT_PARAMETERS const* params) {
    if (!(flags & DXGI_PRESENT_TEST)) try {
            frame(chain);
        } catch (...) {
            renderFailed();
        }
    return originalPresent1(chain, sync, flags, params);
}
HRESULT STDMETHODCALLTYPE resize(IDXGISwapChain* chain, UINT count, UINT w, UINT h, DXGI_FORMAT format, UINT flags) {
    {
        std::lock_guard lock(drawing);
        clearSurfaces();
    }
    return originalResize(chain, count, w, h, format, flags);
}
HRESULT STDMETHODCALLTYPE resize1(IDXGISwapChain3* chain, UINT count, UINT w, UINT h, DXGI_FORMAT format, UINT flags, UINT const* masks,
                                  IUnknown* const* queues) {
    {
        std::lock_guard lock(drawing);
        clearSurfaces();
    }
    return originalResize1(chain, count, w, h, format, flags, masks, queues);
}
void STDMETHODCALLTYPE execute(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists) {
    if (!commandQueue.load() && queue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        queue->AddRef();
        ID3D12CommandQueue* expected{};
        if (!commandQueue.compare_exchange_strong(expected, queue)) queue->Release();
    }
    originalExecute(queue, count, lists);
}
BOOL WINAPI cursor(int x, int y) { return blocksInput() ? TRUE : originalSetCursor(x, y); }
BOOL WINAPI clip(RECT const* rect) { return originalClip(blocksInput() ? nullptr : rect); }
LRESULT CALLBACK dummyProcedure(HWND hwnd, UINT msg, WPARAM w, LPARAM l) { return DefWindowProcW(hwnd, msg, w, l); }

HMODULE selfModule() {
    HMODULE self{};
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&dummyProcedure), &self);
    return self;
}

} // namespace

void noteText(std::string_view text) {
    if (knownGlyphs.empty()) return;
    auto const* p   = reinterpret_cast<unsigned char const*>(text.data());
    auto const* end = p + text.size();
    while (p < end) {
        unsigned c = *p;
        if (c < 0x80) {
            ++p;
            continue;
        }
        int length = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
        if (end - p < length) break;
        if (length == 2) c = ((c & 0x1F) << 6) | (p[1] & 0x3F);
        else if (length == 3) c = ((c & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
        else c = 0x10000; // outside the 16-bit glyph table
        p += length;
        if (c < 0x10000 && c >= 0x20 && !knownGlyphs[c] && !requestedGlyphs[c]) {
            requestedGlyphs[c] = true;
            extraChars.push_back(ImWchar(c));
            glyphsDirty = true;
        }
    }
}

void* texture(std::string const& key, unsigned char const* rgba, int width, int height) {
    if (!device || !rgba || width <= 0 || height <= 0) return nullptr;
    if (auto it = pictures.find(key); it != pictures.end()) return it->second;
    ID3D11ShaderResourceView* view{};
    D3D11_TEXTURE2D_DESC      description{};
    description.Width            = UINT(width);
    description.Height           = UINT(height);
    description.MipLevels        = 1;
    description.ArraySize        = 1;
    description.Format           = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.SampleDesc.Count = 1;
    description.Usage            = D3D11_USAGE_IMMUTABLE;
    description.BindFlags        = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA initial{rgba, UINT(width * 4), 0};
    ID3D11Texture2D*       tex{};
    if (SUCCEEDED(device->CreateTexture2D(&description, &initial, &tex))) {
        device->CreateShaderResourceView(tex, nullptr, &view);
        release(tex);
    }
    pictures[key] = view;
    return view;
}

bool install() {
    std::lock_guard lock(installing);
    if (installed) return true;
    HMODULE   module = selfModule();
    WNDCLASSW cls{};
    cls.lpfnWndProc   = dummyProcedure;
    cls.hInstance     = module;
    cls.lpszClassName = L"KilnGraphicsProbe";
    RegisterClassW(&cls);
    HWND dummy = CreateWindowW(cls.lpszClassName, L"", WS_POPUP, 0, 0, 32, 32, nullptr, nullptr, module, nullptr);
    if (!dummy) return false;
    ID3D12Device*       d12{};
    ID3D12CommandQueue* queue{};
    IDXGIFactory4*      factory{};
    IDXGISwapChain1*    chain{};
    IDXGISwapChain3*    chain3{};
    bool                ok     = false;
    auto                attach = [&](void* target, void* detour, void** original) {
        if (!target || !hookAddress(target, detour, original)) return false;
        hooked.emplace_back(target, detour);
        return true;
    };
    if (SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d12))) && SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        D3D12_COMMAND_QUEUE_DESC q{};
        q.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (SUCCEEDED(d12->CreateCommandQueue(&q, IID_PPV_ARGS(&queue)))) {
            DXGI_SWAP_CHAIN_DESC1 d{};
            d.Width = d.Height = 32;
            d.Format           = DXGI_FORMAT_R8G8B8A8_UNORM;
            d.SampleDesc.Count = 1;
            d.BufferUsage      = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            d.BufferCount      = 2;
            d.SwapEffect       = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            if (SUCCEEDED(factory->CreateSwapChainForHwnd(queue, dummy, &d, nullptr, nullptr, &chain))
                && SUCCEEDED(chain->QueryInterface(IID_PPV_ARGS(&chain3)))) {
                auto methods = *reinterpret_cast<void***>(chain3);
                auto queues  = *reinterpret_cast<void***>(queue);
                ok = attach(methods[8], (void*)present, (void**)&originalPresent) && attach(methods[13], (void*)resize, (void**)&originalResize)
                  && attach(queues[10], (void*)execute, (void**)&originalExecute);
                if (ok) {
                    attach(methods[22], (void*)present1, (void**)&originalPresent1);
                    attach(methods[39], (void*)resize1, (void**)&originalResize1);
                }
            }
        }
    }
    if (ok) {
        auto user = GetModuleHandleW(L"user32.dll");
        attach((void*)GetProcAddress(user, "SetCursorPos"), (void*)cursor, (void**)&originalSetCursor);
        attach((void*)GetProcAddress(user, "ClipCursor"), (void*)clip, (void**)&originalClip);
        installMouseGuard();
    } else {
        for (auto [target, detour] : hooked) unhookAddress(target, detour);
        hooked.clear();
    }
    release(chain3);
    release(chain);
    release(factory);
    release(queue);
    release(d12);
    DestroyWindow(dummy);
    installed = ok;
    if (!ok) logWarn("Pack screen: could not hook the renderer");
    return ok;
}

void uninstall() {
    uninstallMouseGuard();
    {
        std::lock_guard lock(installing);
        for (auto [target, detour] : hooked) unhookAddress(target, detour);
        hooked.clear();
        installed = false;
    }
    std::lock_guard lock(drawing);
    if (window && previousProcedure) SetWindowLongPtrW(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(previousProcedure));
    window            = nullptr;
    previousProcedure = nullptr;
    clearDevice();
    if (ImGui::GetCurrentContext()) {
        if (platform) ImGui_ImplWin32_Shutdown();
        platform = false;
        ImGui::DestroyContext();
    }
    if (auto queue = commandQueue.exchange(nullptr)) queue->Release();
}

} // namespace jpb::ui::overlay
