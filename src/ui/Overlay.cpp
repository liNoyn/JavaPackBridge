// From Tessera (AFAlimru/Tessera, LGPL-3.0), adapted from ModMenuBE's overlay (MIT): hooks through LeviLamina instead of
// MinHook, the camera lock through a LeviLamina type hook, and D3D12 drawn directly (no
// D3D11On12 layer, which crashed next to other D3D12 overlays).
#include "ui/Overlay.h"

#include "ui/Fonts.h"
#include "ui/UiCommon.h"


#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <imm.h>
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_dx12.h>
#include <imgui_impl_win32.h>

#include <atomic>
#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace jpb::ui::overlay {

// InputGuard.cpp (kept apart: the game headers clash with the system D3D12 header).
bool installInputGuard();
void uninstallInputGuard();
// LeviLamina's hook, from the same file.
bool llHook(void* target, void* detour, void** original);
void llUnhook(void* target, void* detour);

namespace {

template <class T>
void safeRelease(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

using PresentFn        = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn       = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, DXGI_PRESENT_PARAMETERS const*);
using ResizeBuffersFn  = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using ResizeBuffers1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT, UINT const*,
                                                     IUnknown* const*);
using ExecuteCommandListsFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
using SetCursorPosFn        = BOOL(WINAPI*)(int, int);
using ClipCursorFn          = BOOL(WINAPI*)(RECT const*);

constexpr size_t kPresentIndex             = 8;
constexpr size_t kResizeBuffersIndex       = 13;
constexpr size_t kPresent1Index            = 22;
constexpr size_t kResizeBuffers1Index      = 39;
constexpr size_t kExecuteCommandListsIndex = 10;

PresentFn             oPresent{};
Present1Fn            oPresent1{};
ResizeBuffersFn       oResizeBuffers{};
ResizeBuffers1Fn      oResizeBuffers1{};
ExecuteCommandListsFn oExecuteCommandLists{};
SetCursorPosFn        oSetCursorPos{};
ClipCursorFn          oClipCursor{};

std::vector<std::pair<void*, void*>> gHookTargets; // target, detour
std::atomic<bool>  gInstalled{false};
std::recursive_mutex gRenderMutex; // frame rendering vs. teardown (resize / F11 / uninstall)

// Graphics state, guarded by gRenderMutex.
IDXGISwapChain*     gSwapChain{};
ID3D12CommandQueue* gCapturedQueue{}; // from ExecuteCommandLists (fallback)
bool                gIsD3D12        = false;
bool                gImGuiReady     = false;
bool                gGraphicsFailed = false;

// D3D11 swap chains (rare): the immediate context draws.
ID3D11Device*                         gDevice11{};
ID3D11DeviceContext*                  gContext11{};
std::vector<ID3D11RenderTargetView*>  gRtv11;

// D3D12 swap chains: our own command list on the game's queue.
ID3D12Device*              gDevice12{};
ID3D12CommandQueue*        gQueue{};
ID3D12DescriptorHeap*      gRtvHeap{};
ID3D12DescriptorHeap*      gSrvHeap{};
UINT                       gRtvStep = 0, gSrvStep = 0;
constexpr UINT             kSrvSlots = 256;
std::vector<bool>          gSrvUsed(kSrvSlots, false);
ID3D12GraphicsCommandList* gList{};
ID3D12Fence*               gFence{};
HANDLE                     gFenceEvent{};
UINT64                     gFenceValue = 0;
DXGI_FORMAT                gFormat     = DXGI_FORMAT_R8G8B8A8_UNORM;
struct Frame {
    ID3D12CommandAllocator* allocator{};
    ID3D12Resource*         buffer{}; // held only while the window is drawn
    UINT64                  done = 0; // fence value of its last list
};
std::vector<Frame> gFrames;
struct Texture12 {
    ID3D12Resource* resource{};
    UINT            slot = 0;
};
std::map<ImTextureID, Texture12> gTextures12;

HWND    gWindow{};
WNDPROC gOriginalWndProc{};

// ImGui is not thread-safe: the window thread queues messages, the render thread feeds them to ImGui.
struct QueuedMessage {
    UINT   msg;
    WPARAM wParam;
    LPARAM lParam;
};
std::mutex                 gMessageMutex;
std::vector<QueuedMessage> gMessages;

// Bedrock keeps the IME detached from its window outside its own text fields. While one of our text
// fields has focus we attach the default IME context (window thread), and detach it again afterwards.
constexpr UINT kImeMessage = WM_APP + 0x4D4D;
bool           gImeRequested = false; // render thread: last state posted
bool           gImeForced    = false; // window thread: we attached the context

void setImeEnabled(HWND hwnd, bool on) {
    if (on) {
        if (HIMC himc = ImmGetContext(hwnd)) { // the game already has one attached
            ImmReleaseContext(hwnd, himc);
            return;
        }
        gImeForced = ImmAssociateContextEx(hwnd, nullptr, IACE_DEFAULT) != FALSE;
        log::info("overlay: IME context attached for text input: {}", gImeForced);
    } else if (gImeForced) {
        ImmAssociateContext(hwnd, nullptr);
        gImeForced = false;
    }
}

void requestIme(bool on) {
    if (on == gImeRequested || !gWindow) return;
    gImeRequested = on;
    PostMessageW(gWindow, kImeMessage, on ? 1 : 0, 0);
}

void queueMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    std::lock_guard lock(gMessageMutex);
    if (gMessages.size() < 4096) gMessages.push_back({msg, wParam, lParam});
}

void drainMessages() {
    std::vector<QueuedMessage> pending;
    {
        std::lock_guard lock(gMessageMutex);
        pending.swap(gMessages);
    }
    for (auto const& m : pending) {
        if (m.msg == WM_CHAR && m.wParam >= 0x80 && (m.wParam < 0xD800 || m.wParam > 0xDFFF)) {
            wchar_t w = wchar_t(m.wParam);
            char    utf8[8]{};
            if (int n = WideCharToMultiByte(CP_UTF8, 0, &w, 1, utf8, sizeof(utf8), nullptr, nullptr); n > 0)
                ui::fonts::note(std::string_view(utf8, size_t(n))); // typed CJK outside the preloaded set
        }
        ImGui_ImplWin32_WndProcHandler(gWindow, m.msg, m.wParam, m.lParam);
    }
}

// Mouse buttons straight from the input state. Another mod's window procedure installed after
// ours may keep button messages from reaching it (the menu then hovers but never clicks), so
// while the menu is drawn and the game window is in front the buttons are read every frame.
// ImGui drops repeated states, so buttons that also arrive as messages are not doubled.
void pollMouseButtons() {
    HWND const fg = GetForegroundWindow();
    if (!gWindow || (fg != gWindow && !IsChild(fg, gWindow) && !IsChild(gWindow, fg))) return;
    bool const swapped = GetSystemMetrics(SM_SWAPBUTTON) != 0; // the async state is the physical button
    int const  left = swapped ? VK_RBUTTON : VK_LBUTTON, right = swapped ? VK_LBUTTON : VK_RBUTTON;
    ImGuiIO&   io   = ImGui::GetIO();
    io.AddMouseButtonEvent(0, (GetAsyncKeyState(left) & 0x8000) != 0);
    io.AddMouseButtonEvent(1, (GetAsyncKeyState(right) & 0x8000) != 0);
    io.AddMouseButtonEvent(2, (GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0);
}

LRESULT CALLBACK wndProcHook(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

// Logs which module's window procedure sits in front of ours (it sees every message first).
void reportWindowChain() {
    static LONG_PTR last = 0;
    LONG_PTR const  top  = GetWindowLongPtrW(gWindow, GWLP_WNDPROC);
    if (top == last) return;
    last = top;
    if (top == reinterpret_cast<LONG_PTR>(&wndProcHook)) {
        log::info("overlay: Kiln's window procedure is first in the chain");
        return;
    }
    HMODULE owner = nullptr;
    wchar_t name[MAX_PATH]{};
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(top), &owner))
        GetModuleFileNameW(owner, name, MAX_PATH);
    char utf8[MAX_PATH * 3]{};
    WideCharToMultiByte(CP_UTF8, 0, name, -1, utf8, sizeof(utf8), nullptr, nullptr);
    log::info("overlay: {} is in front of Kiln's window procedure (sees messages first)", utf8);
}

void waitIdle() {
    if (!gQueue || !gFence) return;
    UINT64 const v = ++gFenceValue;
    if (FAILED(gQueue->Signal(gFence, v))) return;
    if (gFence->GetCompletedValue() < v && SUCCEEDED(gFence->SetEventOnCompletion(v, gFenceEvent)))
        WaitForSingleObject(gFenceEvent, 2000);
}

void releaseBackBuffers() {
    if (gIsD3D12) {
        bool any = false;
        for (auto const& f : gFrames) any |= f.buffer != nullptr;
        if (any) waitIdle(); // our lists may still use them
        for (auto& f : gFrames) safeRelease(f.buffer);
        return;
    }
    if (gContext11) gContext11->OMSetRenderTargets(0, nullptr, nullptr);
    for (auto*& rtv : gRtv11) safeRelease(rtv);
    gRtv11.clear();
    if (gContext11) gContext11->Flush();
}

void srvAlloc(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu);
void srvFree(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12_GPU_DESCRIPTOR_HANDLE);

bool allocSlot(UINT& slot) {
    for (UINT i = 1; i < kSrvSlots; ++i) // slot 0: ImGui's font
        if (!gSrvUsed[i]) {
            gSrvUsed[i] = true;
            slot        = i;
            return true;
        }
    return false;
}
D3D12_CPU_DESCRIPTOR_HANDLE cpuSlot(UINT slot) {
    auto h = gSrvHeap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += SIZE_T(slot) * gSrvStep;
    return h;
}
D3D12_GPU_DESCRIPTOR_HANDLE gpuSlot(UINT slot) {
    auto h = gSrvHeap->GetGPUDescriptorHandleForHeapStart();
    h.ptr += UINT64(slot) * gSrvStep;
    return h;
}
// ImGui's font texture: slot 0, kept for it alone (this backend version asks for one descriptor;
// a slot it gave back may still be in use by it, so slot 0 is never handed to anything else).
void srvAlloc(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu) {
    *cpu = cpuSlot(0);
    *gpu = gpuSlot(0);
}
void srvFree(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_GPU_DESCRIPTOR_HANDLE) {}

void releaseGraphics() {
    std::lock_guard lock(gRenderMutex);
    if (gImGuiReady) log::info("overlay: releasing the renderer");
    if (gImGuiReady) {
        if (gIsD3D12) waitIdle();
        ui::onDeviceLost();
        if (gIsD3D12) ImGui_ImplDX12_Shutdown();
        else ImGui_ImplDX11_Shutdown();
        gImGuiReady = false;
    }
    releaseBackBuffers();
    for (auto& [id, t] : gTextures12) safeRelease(t.resource);
    gTextures12.clear();
    for (auto& f : gFrames) safeRelease(f.allocator);
    gFrames.clear();
    safeRelease(gList);
    safeRelease(gFence);
    if (gFenceEvent) CloseHandle(gFenceEvent), gFenceEvent = nullptr;
    safeRelease(gRtvHeap);
    safeRelease(gSrvHeap);
    safeRelease(gQueue);
    safeRelease(gDevice12);
    std::fill(gSrvUsed.begin(), gSrvUsed.end(), false);
    safeRelease(gContext11);
    safeRelease(gDevice11);
    gSwapChain = nullptr;
}

bool createBackBuffers(IDXGISwapChain* swapChain) {
    if (!gIsD3D12) {
        ID3D11Texture2D* tex{};
        if (FAILED(swapChain->GetBuffer(0, IID_PPV_ARGS(&tex)))) return false;
        ID3D11RenderTargetView* rtv{};
        HRESULT const           hr = gDevice11->CreateRenderTargetView(tex, nullptr, &rtv);
        tex->Release();
        if (FAILED(hr)) return false;
        gRtv11.push_back(rtv);
        return true;
    }
    for (UINT i = 0; i < gFrames.size(); ++i) {
        if (FAILED(swapChain->GetBuffer(i, IID_PPV_ARGS(&gFrames[i].buffer)))) return false;
        D3D12_RENDER_TARGET_VIEW_DESC rtv{};
        rtv.Format        = gFormat;
        rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        auto h            = gRtvHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += SIZE_T(i) * gRtvStep;
        gDevice12->CreateRenderTargetView(gFrames[i].buffer, &rtv, h);
    }
    return true;
}

bool fail(char const* what, HRESULT hr = S_OK) {
    log::error("overlay: {} failed (0x{:08X})", what, unsigned(hr));
    gGraphicsFailed = true;
    return false;
}

bool initGraphics(IDXGISwapChain* swapChain) {
    gSwapChain = swapChain;
    DXGI_SWAP_CHAIN_DESC desc{};
    if (FAILED(swapChain->GetDesc(&desc))) return false;
    if (SUCCEEDED(swapChain->GetDevice(IID_PPV_ARGS(&gDevice12)))) {
        gIsD3D12 = true;
        // A D3D12 swap chain was created from a command queue; DXGI hands it back.
        if (FAILED(swapChain->GetDevice(IID_PPV_ARGS(&gQueue)))) {
            gQueue = gCapturedQueue;
            if (gQueue) gQueue->AddRef();
        }
        if (!gQueue) {
            safeRelease(gDevice12);
            return false; // wait for ExecuteCommandLists to capture one
        }
        safeRelease(gCapturedQueue); // gQueue holds its own reference
        // An sRGB view of a plain format is what the game shows; keep the swap chain's format.
        gFormat = desc.BufferDesc.Format;
        UINT const count = std::max(desc.BufferCount, 1u);
        HRESULT    hr;
        D3D12_DESCRIPTOR_HEAP_DESC rh{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, count, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        if (FAILED(hr = gDevice12->CreateDescriptorHeap(&rh, IID_PPV_ARGS(&gRtvHeap)))) return fail("RTV heap", hr);
        D3D12_DESCRIPTOR_HEAP_DESC sh{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSrvSlots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        if (FAILED(hr = gDevice12->CreateDescriptorHeap(&sh, IID_PPV_ARGS(&gSrvHeap)))) return fail("SRV heap", hr);
        gRtvStep = gDevice12->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        gSrvStep = gDevice12->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        gFrames.resize(count);
        for (auto& f : gFrames)
            if (FAILED(hr = gDevice12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&f.allocator))))
                return fail("command allocator", hr);
        if (FAILED(hr = gDevice12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, gFrames[0].allocator, nullptr, IID_PPV_ARGS(&gList))))
            return fail("command list", hr);
        gList->Close();
        if (FAILED(hr = gDevice12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gFence)))) return fail("fence", hr);
        gFenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ImGui_ImplDX12_InitInfo info;
        info.Device               = gDevice12;
        info.CommandQueue         = gQueue;
        info.NumFramesInFlight    = int(count);
        info.RTVFormat            = gFormat;
        info.DSVFormat            = DXGI_FORMAT_UNKNOWN;
        info.SrvDescriptorHeap    = gSrvHeap;
        info.SrvDescriptorAllocFn = &srvAlloc;
        info.SrvDescriptorFreeFn  = &srvFree;
        if (!ImGui_ImplDX12_Init(&info)) return fail("ImGui_ImplDX12_Init");
    } else {
        gIsD3D12 = false;
        if (FAILED(swapChain->GetDevice(IID_PPV_ARGS(&gDevice11)))) return fail("swap chain device (neither D3D12 nor D3D11)");
        gDevice11->GetImmediateContext(&gContext11);
        if (!ImGui_ImplDX11_Init(gDevice11, gContext11)) return fail("ImGui_ImplDX11_Init");
    }
    gImGuiReady = true;
    log::info("overlay: renderer ready ({})", gIsD3D12 ? "D3D12" : "D3D11");
    return true;
}

void barrier(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource   = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter  = to;
    gList->ResourceBarrier(1, &b);
}

void submit() {
    ID3D12CommandList* lists[] = {gList};
    // Straight to the queue's own function: our hook on it only looks for a queue.
    (oExecuteCommandLists ? oExecuteCommandLists : [](ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* l) {
        q->ExecuteCommandLists(n, l);
    })(gQueue, 1, lists);
}

LRESULT CALLBACK wndProcHook(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_KEYDOWN && wParam == VK_F11) {
        log::info("overlay: F11 (fullscreen toggle)");
        // Fullscreen toggles can rebuild the swap chain outside ResizeBuffers;
        // drop every buffer reference first.
        std::lock_guard lock(gRenderMutex);
        releaseBackBuffers();
    }
    if (msg == kImeMessage) {
        setImeEnabled(hwnd, wParam != 0);
        return 0;
    }
    if (ui::handleWindowMessage(msg, wParam, lParam)) return 0;

    if (ui::wantsFrame() && msg != WM_SETCURSOR && msg != WM_INPUT) queueMessage(msg, wParam, lParam);
    if (ui::blocksGameInput()) {
        switch (msg) {
        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT) {
                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
                return TRUE;
            }
            break;
        case WM_INPUT:
            // Raw mouse/keyboard: keep it from the game but let Windows clean up.
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN:
        case WM_RBUTTONUP:
        case WM_RBUTTONDBLCLK:
        case WM_MBUTTONDOWN:
        case WM_MBUTTONUP:
        case WM_MBUTTONDBLCLK:
        case WM_XBUTTONDOWN:
        case WM_XBUTTONUP:
        case WM_XBUTTONDBLCLK:
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL:
        case WM_KEYDOWN:
        case WM_KEYUP:
        case WM_SYSKEYDOWN:
        case WM_SYSKEYUP:
        case WM_CHAR:
        case WM_SYSCHAR:
        case WM_UNICHAR:
        case WM_IME_CHAR:
        case WM_IME_COMPOSITION:
        case WM_IME_STARTCOMPOSITION:
        case WM_IME_ENDCOMPOSITION:
            if (msg == WM_SYSKEYDOWN && wParam == VK_F4) break; // keep Alt+F4
            // Composition and WM_IME_CHAR go to DefWindowProc: it turns the committed text into the WM_CHAR
            // messages ImGui reads (returning 0 for WM_IME_CHAR used to drop every IME character).
            return msg == WM_IME_COMPOSITION || msg == WM_IME_STARTCOMPOSITION || msg == WM_IME_ENDCOMPOSITION
                        || msg == WM_IME_CHAR
                     ? DefWindowProcW(hwnd, msg, wParam, lParam)
                     : 0;
        default: break;
        }
    }
    return CallWindowProcW(gOriginalWndProc, hwnd, msg, wParam, lParam);
}

void attachWindow(HWND hwnd) {
    if (!hwnd || gWindow == hwnd) return;
    gWindow          = hwnd;
    gOriginalWndProc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&wndProcHook))
    );
    if (!ImGui::GetCurrentContext()) {
        ImGui::CreateContext();
        ImGuiIO& io    = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        // No keyboard navigation: Tab switches the window's tabs.
    }
    ImGui_ImplWin32_Init(hwnd);
    log::info("overlay: attached to game window {:p}", static_cast<void*>(hwnd));
}

void renderFrame(IDXGISwapChain* swapChain) {
    if (!gWindow) {
        // Attach early so the hotkey works before the menu was ever drawn.
        DXGI_SWAP_CHAIN_DESC desc{};
        if (SUCCEEDED(swapChain->GetDesc(&desc)) && IsWindow(desc.OutputWindow)) attachWindow(desc.OutputWindow);
    }
    if (!ui::wantsFrame()) {
        requestIme(false);
        {
            std::lock_guard lock(gMessageMutex);
            gMessages.clear();
        }
        // Hold nothing of the game's graphics while the window is closed: no back buffer, and no
        // reference to its device or command queue. A resource reload can rebuild the game's
        // renderer, and with its old device still held that fails and the game falls back to
        // OpenGL (and crashes).
        {
            std::lock_guard lock(gRenderMutex);
            bool const held = gImGuiReady || gDevice12 || gQueue || gDevice11 || gCapturedQueue;
            if (held) {
                releaseGraphics();
                safeRelease(gCapturedQueue);
                log::info("overlay: window closed, graphics released");
            }
        }
        ui::graphicsReleased();
        return;
    }
    std::lock_guard lock(gRenderMutex);
    if (gGraphicsFailed) return;
    if (gSwapChain && gSwapChain != swapChain) releaseGraphics();
    if (!gWindow) return;
    if (!gImGuiReady && !initGraphics(swapChain)) return;
    bool const noBuffers = gIsD3D12 ? (gFrames.empty() || !gFrames[0].buffer) : gRtv11.empty();
    if (noBuffers && !createBackBuffers(swapChain)) {
        releaseBackBuffers();
        return;
    }

    size_t index = 0;
    if (gIsD3D12) {
        IDXGISwapChain3* sc3{};
        if (FAILED(swapChain->QueryInterface(IID_PPV_ARGS(&sc3)))) return;
        index = sc3->GetCurrentBackBufferIndex();
        sc3->Release();
        if (index >= gFrames.size() || !gFrames[index].buffer) {
            releaseBackBuffers();
            return;
        }
    }

    RECT rc{};
    GetClientRect(gWindow, &rc);
    float const width  = float(rc.right - rc.left);
    float const height = float(rc.bottom - rc.top);
    if (width <= 0 || height <= 0) return;

    if (ui::prepareFrame(width, height)) { // the font atlas changed
        if (gIsD3D12) {
            waitIdle();
            ImGui_ImplDX12_InvalidateDeviceObjects();
        } else ImGui_ImplDX11_InvalidateDeviceObjects();
    }
    if (gIsD3D12) ImGui_ImplDX12_NewFrame();
    else ImGui_ImplDX11_NewFrame();
    drainMessages();
    pollMouseButtons();
    reportWindowChain();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    ui::drawFrame();
    ImGui::Render();
    requestIme(ImGui::GetIO().WantTextInput);

    if (!gIsD3D12) {
        gContext11->OMSetRenderTargets(1, &gRtv11[0], nullptr);
        D3D11_VIEWPORT vp{0, 0, width, height, 0, 1};
        gContext11->RSSetViewports(1, &vp);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        return;
    }
    Frame& f = gFrames[index];
    if (gFence->GetCompletedValue() < f.done && SUCCEEDED(gFence->SetEventOnCompletion(f.done, gFenceEvent)))
        WaitForSingleObject(gFenceEvent, 1000);
    if (FAILED(f.allocator->Reset()) || FAILED(gList->Reset(f.allocator, nullptr))) return;
    barrier(f.buffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    auto rtv = gRtvHeap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += SIZE_T(index) * gRtvStep;
    gList->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    ID3D12DescriptorHeap* heaps[] = {gSrvHeap};
    gList->SetDescriptorHeaps(1, heaps);
    ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), gList);
    barrier(f.buffer, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    if (FAILED(gList->Close())) return;
    static unsigned frames = 0;
    if (++frames % 600 == 1) log::info("overlay: drawing (frame {}, buffer {})", frames, index);
    submit();
    f.done = ++gFenceValue;
    gQueue->Signal(gFence, f.done);
}

HRESULT STDMETHODCALLTYPE presentHook(IDXGISwapChain* swapChain, UINT sync, UINT flags) {
    static bool seen = false;
    if (!seen) seen = true, log::info("overlay: first Present (swap chain {:p})", static_cast<void*>(swapChain));
    if (!(flags & DXGI_PRESENT_TEST)) renderFrame(swapChain);
    return oPresent(swapChain, sync, flags);
}

HRESULT STDMETHODCALLTYPE present1Hook(IDXGISwapChain1* swapChain, UINT sync, UINT flags,
                                       DXGI_PRESENT_PARAMETERS const* params) {
    static bool seen = false;
    if (!seen) seen = true, log::info("overlay: first Present1 (swap chain {:p})", static_cast<void*>(swapChain));
    if (!(flags & DXGI_PRESENT_TEST)) renderFrame(swapChain);
    return oPresent1(swapChain, sync, flags, params);
}

HRESULT STDMETHODCALLTYPE resizeBuffersHook(IDXGISwapChain* swapChain, UINT count, UINT w, UINT h, DXGI_FORMAT fmt,
                                            UINT flags) {
    log::info("overlay: ResizeBuffers {}x{} ({} buffers)", w, h, count);
    {
        std::lock_guard lock(gRenderMutex);
        releaseBackBuffers();
    }
    return oResizeBuffers(swapChain, count, w, h, fmt, flags);
}

HRESULT STDMETHODCALLTYPE resizeBuffers1Hook(IDXGISwapChain3* swapChain, UINT count, UINT w, UINT h, DXGI_FORMAT fmt,
                                             UINT flags, UINT const* mask, IUnknown* const* queues) {
    {
        std::lock_guard lock(gRenderMutex);
        releaseBackBuffers();
    }
    return oResizeBuffers1(swapChain, count, w, h, fmt, flags, mask, queues);
}

void STDMETHODCALLTYPE executeCommandListsHook(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists) {
    // Only while the window waits for a queue to draw with (kept no longer than that).
    if (!gCapturedQueue && ui::wantsFrame() && !gImGuiReady && queue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        queue->AddRef();
        gCapturedQueue = queue;
    }
    oExecuteCommandLists(queue, count, lists);
}

// While the menu holds the mouse, the game must not re-center or confine it.
BOOL WINAPI setCursorPosHook(int x, int y) {
    if (ui::blocksGameInput()) return TRUE;
    return oSetCursorPos(x, y);
}

BOOL WINAPI clipCursorHook(RECT const* rect) {
    if (ui::blocksGameInput()) return oClipCursor(nullptr);
    return oClipCursor(rect);
}

bool hook(void* target, void* detour, void** original) {
    if (!target) return false;
    if (!llHook(target, detour, original)) return false;
    gHookTargets.emplace_back(target, detour);
    return true;
}

LRESULT CALLBACK dummyProc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }


} // namespace

bool install() {
    if (gInstalled) return true;

    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc   = dummyProc;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"KilnOverlayDummy";
    RegisterClassExW(&wc);
    HWND dummy = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr,
                                 wc.hInstance, nullptr);
    if (!dummy) return false;

    bool ok = false;
    IDXGIFactory4*      factory{};
    ID3D12Device*       device{};
    ID3D12CommandQueue* queue{};
    IDXGISwapChain1*    swapChain{};
    do {
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) break;
        if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) break;
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) break;
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width       = 64;
        sd.Height      = 64;
        sd.Format      = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.SampleDesc  = {1, 0};
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect  = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        if (FAILED(factory->CreateSwapChainForHwnd(queue, dummy, &sd, nullptr, nullptr, &swapChain))) break;

        void** scVtable    = *reinterpret_cast<void***>(swapChain);
        void** queueVtable = *reinterpret_cast<void***>(queue);
        log::info("overlay: Present at {:p}, Present1 at {:p}", scVtable[kPresentIndex], scVtable[kPresent1Index]);
        ok = hook(scVtable[kPresentIndex], reinterpret_cast<void*>(&presentHook), reinterpret_cast<void**>(&oPresent))
          && hook(scVtable[kResizeBuffersIndex], reinterpret_cast<void*>(&resizeBuffersHook),
                  reinterpret_cast<void**>(&oResizeBuffers));
        // Present1 / ResizeBuffers1 are optional extras.
        hook(scVtable[kPresent1Index], reinterpret_cast<void*>(&present1Hook), reinterpret_cast<void**>(&oPresent1));
        hook(scVtable[kResizeBuffers1Index], reinterpret_cast<void*>(&resizeBuffers1Hook),
             reinterpret_cast<void**>(&oResizeBuffers1));
        hook(queueVtable[kExecuteCommandListsIndex], reinterpret_cast<void*>(&executeCommandListsHook),
             reinterpret_cast<void**>(&oExecuteCommandLists));
    } while (false);
    safeRelease(swapChain);
    safeRelease(queue);
    safeRelease(device);
    safeRelease(factory);
    DestroyWindow(dummy);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);

    if (!ok) {
        log::error("overlay: could not hook DXGI Present");
        return false;
    }
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    hook(reinterpret_cast<void*>(GetProcAddress(user32, "SetCursorPos")), reinterpret_cast<void*>(&setCursorPosHook),
         reinterpret_cast<void**>(&oSetCursorPos));
    hook(reinterpret_cast<void*>(GetProcAddress(user32, "ClipCursor")), reinterpret_cast<void*>(&clipCursorHook),
         reinterpret_cast<void**>(&oClipCursor));
    if (!installInputGuard()) log::warn("overlay: the camera is not locked while the window is open");
    gInstalled = true;
    log::info("overlay: DXGI hooks installed");
    return true;
}

void uninstall() {
    if (!gInstalled) return;
    for (auto const& [t, d] : gHookTargets) llUnhook(t, d);
    gHookTargets.clear();
    uninstallInputGuard();
    if (gWindow && gOriginalWndProc) {
        SetWindowLongPtrW(gWindow, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(gOriginalWndProc));
    }
    releaseGraphics();
    gInstalled = false;
}

HWND gameWindow() { return gWindow; }
bool installed() { return gInstalled; }

ImTextureID createTexture(void const* rgba, int width, int height) {
    if (!rgba || width <= 0 || height <= 0) return 0;
    if (!gIsD3D12) {
        if (!gDevice11) return 0;
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width            = UINT(width);
        desc.Height           = UINT(height);
        desc.MipLevels        = 1;
        desc.ArraySize        = 1;
        desc.Format           = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage            = D3D11_USAGE_DEFAULT;
        desc.BindFlags        = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA data{rgba, UINT(width * 4), 0};
        ID3D11Texture2D*       tex{};
        if (FAILED(gDevice11->CreateTexture2D(&desc, &data, &tex))) return 0;
        ID3D11ShaderResourceView* srv{};
        gDevice11->CreateShaderResourceView(tex, nullptr, &srv);
        tex->Release();
        return reinterpret_cast<ImTextureID>(srv);
    }
    if (!gDevice12 || !gQueue) return 0;
    UINT slot = 0;
    if (!allocSlot(slot)) return 0;
    // The picture goes through an upload buffer into a texture the GPU reads.
    D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC   td{};
    td.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width            = UINT64(width);
    td.Height           = UINT(height);
    td.DepthOrArraySize = 1;
    td.MipLevels        = 1;
    td.Format           = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    ID3D12Resource* tex{};
    if (FAILED(gDevice12->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&tex)))) {
        gSrvUsed[slot] = false;
        return 0;
    }
    UINT const pitch = (UINT(width) * 4 + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width            = UINT64(pitch) * UINT64(height);
    bd.Height           = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels        = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* upload{};
    void*           mapped{};
    if (FAILED(gDevice12->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload)))
        || FAILED(upload->Map(0, nullptr, &mapped))) {
        safeRelease(upload);
        tex->Release();
        gSrvUsed[slot] = false;
        return 0;
    }
    for (int y = 0; y < height; ++y)
        std::memcpy(static_cast<char*>(mapped) + size_t(y) * pitch, static_cast<char const*>(rgba) + size_t(y) * size_t(width) * 4,
                    size_t(width) * 4);
    upload->Unmap(0, nullptr);
    waitIdle(); // the list and its allocator are free
    Frame& f = gFrames[0];
    bool   ok = SUCCEEDED(f.allocator->Reset()) && SUCCEEDED(gList->Reset(f.allocator, nullptr));
    if (ok) {
        D3D12_TEXTURE_COPY_LOCATION dst{tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}}, src{upload, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        src.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, UINT(width), UINT(height), 1, pitch};
        gList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        barrier(tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        ok = SUCCEEDED(gList->Close());
    }
    if (ok) {
        submit();
        waitIdle();
    }
    upload->Release();
    if (!ok) {
        tex->Release();
        gSrvUsed[slot] = false;
        return 0;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format                  = DXGI_FORMAT_R8G8B8A8_UNORM;
    srv.ViewDimension           = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels     = 1;
    gDevice12->CreateShaderResourceView(tex, &srv, cpuSlot(slot));
    ImTextureID const id = ImTextureID(gpuSlot(slot).ptr);
    gTextures12[id]      = {tex, slot};
    return id;
}

void releaseTexture(ImTextureID texture) {
    if (!texture) return;
    if (!gIsD3D12) {
        reinterpret_cast<ID3D11ShaderResourceView*>(texture)->Release();
        return;
    }
    auto it = gTextures12.find(texture);
    if (it == gTextures12.end()) return;
    waitIdle(); // the last frame may still draw it
    safeRelease(it->second.resource);
    gSrvUsed[it->second.slot] = false;
    gTextures12.erase(it);
}

} // namespace jpb::ui::overlay
