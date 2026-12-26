#include "overlay.h"

#include <d3d11.h>
#include <dxgi.h>

#include <MinHook.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>

#include "backends/imgui_impl_dx11.h"
#include "backends/imgui_impl_win32.h"
#include "imgui.h"
#include "log.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);
extern "C" IMAGE_DOS_HEADER __ImageBase;  // this plugin's own module

namespace overlay {
namespace {

// ---- Tuning ------------------------------------------------------------------
constexpr float kFontSize = 20.0f;
constexpr int kMinWidth = 640, kMinHeight = 360;  // smaller windows are splash screens and helpers
constexpr int kMaxSamples = 4;
constexpr int kPresentSlot = 8, kResizeSlot = 13;  // IDXGISwapChain::Present / ResizeBuffers in the method table

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using ResizeBuffersFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);

PresentFn g_origPresent = nullptr;
ResizeBuffersFn g_origResize = nullptr;
void* g_presentTarget = nullptr;
void* g_resizeTarget = nullptr;
void** g_vtable = nullptr;    // the swap chain class's method table (shared by every swap chain of that class)
bool g_vtableHooked = false;  // hooked by replacing the table's entries (when hooking the code itself failed)

HWND g_targetWindow = nullptr;
std::wstring g_fontPath;
std::function<void(float, HWND)> g_draw;

IDXGISwapChain* g_swap = nullptr;  // the swapchain we draw on (not owned)
ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;
ID3D11RenderTargetView* g_rtv = nullptr;
HWND g_hwnd = nullptr;
bool g_imguiReady = false;
bool g_failed = false;
std::atomic<void*> g_deviceOut{nullptr};  // Device(): set once the overlay is ready
std::chrono::steady_clock::time_point g_last;

// ---- Pixel sampling (SetSamplePoints): a 4x1 CPU-readable copy of chosen back-buffer pixels ----
std::vector<std::pair<float, float>> g_points;
std::vector<unsigned> g_colors;
ID3D11Texture2D* g_staging = nullptr;
DXGI_FORMAT g_stagingFormat = DXGI_FORMAT_UNKNOWN;
bool g_copyPending = false;
bool g_formatLogged = false;

bool Readable(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_UNORM ||
           f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || f == DXGI_FORMAT_R10G10B10A2_UNORM;
}

unsigned ToRgb(DXGI_FORMAT f, uint32_t px) {
    if (f == DXGI_FORMAT_R10G10B10A2_UNORM)
        return ((px >> 2) & 0xFF) << 16 | ((px >> 12) & 0xFF) << 8 | ((px >> 22) & 0xFF);
    const unsigned a = px & 0xFF, b = (px >> 8) & 0xFF, c = (px >> 16) & 0xFF;
    if (f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) return c << 16 | b << 8 | a;  // B,G,R in memory
    return a << 16 | b << 8 | c;  // R,G,B in memory
}

// Collects the copy made last frame (if the GPU is done with it), then copies this frame's pixels.
void SamplePixels() {
    if (g_points.empty()) return;
    ID3D11Texture2D* back = nullptr;
    if (FAILED(g_swap->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back))) || !back) return;
    D3D11_TEXTURE2D_DESC bd{};
    back->GetDesc(&bd);
    if (!Readable(bd.Format) || bd.SampleDesc.Count != 1) {
        if (!g_formatLogged) LOG("overlay: picture format %d (samples %u) can't be read; pixel reading off", bd.Format, bd.SampleDesc.Count);
        g_formatLogged = true;
        back->Release();
        return;
    }
    if (g_staging && g_stagingFormat != bd.Format) {
        g_staging->Release();
        g_staging = nullptr;
        g_copyPending = false;
    }
    if (!g_staging) {
        D3D11_TEXTURE2D_DESC sd{};
        sd.Width = kMaxSamples;
        sd.Height = 1;
        sd.MipLevels = 1;
        sd.ArraySize = 1;
        sd.Format = bd.Format;
        sd.SampleDesc.Count = 1;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(g_device->CreateTexture2D(&sd, nullptr, &g_staging))) {
            back->Release();
            return;
        }
        g_stagingFormat = bd.Format;
        if (!g_formatLogged) LOG("overlay: reading the picture (format %d)", bd.Format);
        g_formatLogged = true;
    }
    if (g_copyPending) {
        D3D11_MAPPED_SUBRESOURCE m{};
        if (g_context->Map(g_staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m) == S_OK) {
            const auto* px = static_cast<const uint32_t*>(m.pData);
            g_colors.clear();
            for (size_t i = 0; i < g_points.size() && i < kMaxSamples; ++i) g_colors.push_back(ToRgb(g_stagingFormat, px[i]));
            g_context->Unmap(g_staging, 0);
            g_copyPending = false;
        }
    }
    if (!g_copyPending) {
        for (size_t i = 0; i < g_points.size() && i < kMaxSamples; ++i) {
            const UINT x = static_cast<UINT>(std::min(0.9999f, std::max(0.0f, g_points[i].first)) * bd.Width);
            const UINT y = static_cast<UINT>(std::min(0.9999f, std::max(0.0f, g_points[i].second)) * bd.Height);
            D3D11_BOX box{x, y, 0, x + 1, y + 1, 1};
            g_context->CopySubresourceRegion(g_staging, 0, static_cast<UINT>(i), 0, 0, back, 0, &box);
        }
        g_copyPending = true;
    }
    back->Release();
}

// ---- Menu input (SetMenuInput): the game window's messages while a mod's window takes input. Keyboard messages
// are queued for ImGui (fed on the render thread: ImGui is not thread-safe) and kept from the game; mouse buttons
// and the wheel are kept from the game (the window reads buttons itself). Releases always reach the game.
WNDPROC g_gameProc = nullptr;
std::atomic<bool> g_menuInput{false};
struct QueuedMsg {
    UINT msg;
    WPARAM w;
    LPARAM l;
};
std::mutex g_queueLock;
std::vector<QueuedMsg> g_queue;
std::atomic<unsigned> g_keyMsgs{0}, g_charMsgs{0};  // KeyMessages / CharMessages

LRESULT CALLBACK MenuProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (g_menuInput.load(std::memory_order_relaxed)) {
        switch (m) {
            case WM_KEYDOWN:
            case WM_SYSKEYDOWN:
            case WM_KEYUP:
            case WM_SYSKEYUP:
            case WM_CHAR: {
                if (m == WM_CHAR) ++g_charMsgs;
                else if (m == WM_KEYDOWN || m == WM_SYSKEYDOWN) ++g_keyMsgs;
                std::lock_guard<std::mutex> lock(g_queueLock);
                if (g_queue.size() < 256) g_queue.push_back({m, w, l});
                if (m == WM_KEYUP || m == WM_SYSKEYUP) break;
                return 0;
            }
            case WM_LBUTTONDOWN:
            case WM_LBUTTONDBLCLK:
            case WM_RBUTTONDOWN:
            case WM_RBUTTONDBLCLK:
            case WM_MBUTTONDOWN:
            case WM_MBUTTONDBLCLK:
            case WM_XBUTTONDOWN:
            case WM_XBUTTONDBLCLK:
            case WM_MOUSEWHEEL:
            case WM_MOUSEHWHEEL:
                return 0;
            case WM_SETFOCUS:
            case WM_KILLFOCUS: {  // ImGui forgets held keys when the window loses focus (Alt-Tab's Alt goes elsewhere)
                std::lock_guard<std::mutex> lock(g_queueLock);
                if (g_queue.size() < 256) g_queue.push_back({m, w, l});
                break;  // the game gets them too
            }
            default:
                break;
        }
    }
    return CallWindowProcW(g_gameProc, h, m, w, l);
}

// SetPointer: the pointer position the mod wants ImGui to use (render thread only).
bool g_ownPointer = false;
float g_pointerX = 0.0f, g_pointerY = 0.0f;

void FeedQueuedKeys() {
    std::vector<QueuedMsg> q;
    {
        std::lock_guard<std::mutex> lock(g_queueLock);
        q.swap(g_queue);
    }
    // A key let go while no menu took input never reached ImGui, which then keeps it held: the Esc that closed a
    // menu went on "repeating" and ended typing in a text box at once (Mod Menu 1.2.0). Each menu starts with none.
    static bool wasOn = false;
    const bool on = g_menuInput.load(std::memory_order_relaxed);
    if (on && !wasOn) ImGui::GetIO().ClearInputKeys();
    wasOn = on;
    if (!on) return;
    for (const QueuedMsg& e : q) ImGui_ImplWin32_WndProcHandler(g_hwnd, e.msg, e.w, e.l);
}

// ---- Drawing ----

void CreateRtv() {
    ID3D11Texture2D* back = nullptr;
    if (SUCCEEDED(g_swap->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back))) && back) {
        g_device->CreateRenderTargetView(back, nullptr, &g_rtv);
        back->Release();
    }
}

bool InitImGui(IDXGISwapChain* swap) {
    DXGI_SWAP_CHAIN_DESC desc{};
    if (FAILED(swap->GetDesc(&desc))) return false;
    // Only draw on a real game window: ours (this process), visible, and big enough.
    HWND out = desc.OutputWindow;
    DWORD pid = 0;
    GetWindowThreadProcessId(out, &pid);
    RECT rc{};
    GetClientRect(out, &rc);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(out) || rc.right - rc.left < kMinWidth || rc.bottom - rc.top < kMinHeight)
        return false;
    if (g_targetWindow && out != g_targetWindow && GetAncestor(out, GA_ROOT) != g_targetWindow) return false;
    if (FAILED(swap->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&g_device)))) {
        LOG("overlay: swapchain is not DirectX 11; overlay disabled");
        g_failed = true;
        return false;
    }
    g_device->GetImmediateContext(&g_context);
    g_swap = swap;
    g_hwnd = desc.OutputWindow;
    CreateRtv();

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;  // no imgui.ini next to the game
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange | ImGuiConfigFlags_NoMouse;
    if (!g_fontPath.empty() && GetFileAttributesW(g_fontPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        char utf8[MAX_PATH * 3];
        WideCharToMultiByte(CP_UTF8, 0, g_fontPath.c_str(), -1, utf8, sizeof utf8, nullptr, nullptr);
        if (io.Fonts->AddFontFromFileTTF(utf8, kFontSize)) LOG("overlay: font %ls", g_fontPath.c_str());
        else LOG("overlay: could not load font %ls; using built-in", g_fontPath.c_str());
    } else if (!g_fontPath.empty()) {
        LOG("overlay: font file %ls not found; using built-in", g_fontPath.c_str());
    }
    if (!ImGui_ImplWin32_Init(g_hwnd) || !ImGui_ImplDX11_Init(g_device, g_context)) {
        LOG("overlay: ImGui backend init failed; overlay disabled");
        g_failed = true;
        return false;
    }
    g_last = std::chrono::steady_clock::now();
    g_imguiReady = true;
    g_deviceOut.store(g_device, std::memory_order_release);
    LOG("overlay: ready on window %p (%ux%u)", g_hwnd, desc.BufferDesc.Width, desc.BufferDesc.Height);
    return true;
}

HRESULT STDMETHODCALLTYPE HookPresent(IDXGISwapChain* swap, UINT sync, UINT flags) {
    if (!g_failed && !(flags & DXGI_PRESENT_TEST)) {
        if (!g_imguiReady) InitImGui(swap);
        if (g_imguiReady && swap == g_swap) {
            auto now = std::chrono::steady_clock::now();
            float dt = std::chrono::duration<float>(now - g_last).count();
            g_last = now;
            if (!g_rtv) CreateRtv();
            FeedQueuedKeys();
            SamplePixels();  // the game's picture, before we draw on it
            ImGui_ImplDX11_NewFrame();
            ImGui_ImplWin32_NewFrame();
            // After the backend (which queues the Windows pointer when the window has focus), so this one wins.
            if (g_ownPointer) ImGui::GetIO().AddMousePosEvent(g_pointerX, g_pointerY);
            ImGui::NewFrame();
            if (g_draw) g_draw(dt, g_hwnd);
            ImGui::Render();
            if (g_rtv) {
                g_context->OMSetRenderTargets(1, &g_rtv, nullptr);
                ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
            }
        }
    }
    return g_origPresent(swap, sync, flags);
}

HRESULT STDMETHODCALLTYPE HookResize(IDXGISwapChain* swap, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags) {
    if (swap == g_swap && g_rtv) {
        g_rtv->Release();
        g_rtv = nullptr;  // recreated on the next Present
    }
    return g_origResize(swap, count, w, h, fmt, flags);
}

LRESULT CALLBACK DummyProc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }

// A throwaway device + swapchain on a hidden window, just to read the vtable addresses. The window class name
// carries this plugin's address, so two plugins built from the kit never share it.
bool FindSwapchainVtable(void*** table, void** present, void** resize) {
    wchar_t className[64];
    std::swprintf(className, 64, L"ACOModKitDummyDX11-%p", static_cast<void*>(&__ImageBase));
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = DummyProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = className;
    RegisterClassExW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPED, 0, 0, 8, 8, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) return false;
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 1;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    IDXGISwapChain* swap = nullptr;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    D3D_FEATURE_LEVEL fl;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd,
                                               &swap, &dev, &fl, &ctx);
    const bool ok = SUCCEEDED(hr) && swap;
    if (ok) {
        void** vtbl = *reinterpret_cast<void***>(swap);
        *table = vtbl;
        *present = vtbl[kPresentSlot];
        *resize = vtbl[kResizeSlot];
    } else {
        LOG("overlay: dummy D3D11 device failed (0x%08X)", static_cast<unsigned>(hr));
    }
    if (swap) swap->Release();
    if (ctx) ctx->Release();
    if (dev) dev->Release();
    DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return ok;
}

void CopyCode(const void* p, unsigned char* out, size_t n) {
    __try {
        memcpy(out, p, n);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// "dxgi.dll+0x1F910: 48 89 5C 24 ..." for the log: where code is and how it starts.
std::string DescribeCode(void* p) {
    char out[160];
    HMODULE m = nullptr;
    wchar_t name[MAX_PATH] = L"?";
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCWSTR>(p), &m)) {
        GetModuleFileNameW(m, name, MAX_PATH);
    }
    const wchar_t* base = wcsrchr(name, L'\\');
    int n = std::snprintf(out, sizeof out, "%ls+0x%llX:", base ? base + 1 : name,
                          static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(p) - reinterpret_cast<uintptr_t>(m)));
    unsigned char b[16] = {};
    CopyCode(p, b, sizeof b);
    for (unsigned char c : b) n += std::snprintf(out + n, sizeof out - n, " %02X", c);
    return out;
}

// Second way in: point the method table's Present / ResizeBuffers entries at ours. Works whatever the functions'
// first bytes are (e.g. another program already patched them in a way MinHook can't copy).
bool HookVtable() {
    void** slots = g_vtable + kPresentSlot;
    const SIZE_T bytes = (kResizeSlot - kPresentSlot + 1) * sizeof(void*);
    DWORD old = 0;
    if (!VirtualProtect(slots, bytes, PAGE_READWRITE, &old)) return false;
    g_origPresent = reinterpret_cast<PresentFn>(g_vtable[kPresentSlot]);
    g_origResize = reinterpret_cast<ResizeBuffersFn>(g_vtable[kResizeSlot]);
    g_vtable[kPresentSlot] = reinterpret_cast<void*>(&HookPresent);
    g_vtable[kResizeSlot] = reinterpret_cast<void*>(&HookResize);
    VirtualProtect(slots, bytes, old, &old);
    g_vtableHooked = true;
    return true;
}

}  // namespace

bool Install(HWND targetWindow, std::function<void(float, HWND)> drawFn, const std::wstring& fontPath) {
    g_targetWindow = targetWindow;
    g_fontPath = fontPath;
    g_draw = std::move(drawFn);
    if (!FindSwapchainVtable(&g_vtable, &g_presentTarget, &g_resizeTarget)) return false;
    MH_STATUS st = MH_Initialize();
    if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) {
        LOG("overlay: MinHook init failed (%d)", st);
        return false;
    }
    // The stand-in game can ask for the second way (TestHost export; SURVIVAL_TEST_VTABLE_HOOK=1).
    using TestFn = int (*)();
    const auto vtableOnly = reinterpret_cast<TestFn>(GetProcAddress(GetModuleHandleW(nullptr), "SurvivalTest_OverlayVtableOnly"));
    if (vtableOnly && vtableOnly()) {
        if (HookVtable()) {
            LOG("overlay: stand-in: hooked Present through the swap chain's method table (%s)", DescribeCode(g_vtable).c_str());
            return true;
        }
        LOG("overlay: could not hook Present/ResizeBuffers");
        return false;
    }
    // First way: hook the functions themselves (every caller, however it reaches them).
    const MH_STATUS a = MH_CreateHook(g_presentTarget, reinterpret_cast<void*>(&HookPresent), reinterpret_cast<void**>(&g_origPresent));
    const MH_STATUS b = a != MH_OK ? MH_UNKNOWN
                        : MH_CreateHook(g_resizeTarget, reinterpret_cast<void*>(&HookResize), reinterpret_cast<void**>(&g_origResize));
    const MH_STATUS c = b != MH_OK ? MH_UNKNOWN : MH_EnableHook(g_presentTarget);
    const MH_STATUS d = c != MH_OK ? MH_UNKNOWN : MH_EnableHook(g_resizeTarget);
    if (d == MH_OK) {
        LOG("overlay: hooked Present at %p", g_presentTarget);
        return true;
    }
    LOG("overlay: could not hook Present/ResizeBuffers in place (%s, %s, %s, %s); Present %s; ResizeBuffers %s",
        MH_StatusToString(a), MH_StatusToString(b), MH_StatusToString(c), MH_StatusToString(d), DescribeCode(g_presentTarget).c_str(),
        DescribeCode(g_resizeTarget).c_str());
    MH_RemoveHook(g_presentTarget);  // whatever was made of it
    MH_RemoveHook(g_resizeTarget);
    g_origPresent = nullptr;
    g_origResize = nullptr;
    if (HookVtable()) {
        LOG("overlay: hooked Present through the swap chain's method table instead (%s)", DescribeCode(g_vtable).c_str());
        return true;
    }
    LOG("overlay: could not hook Present/ResizeBuffers");
    return false;
}

void Uninstall() {
    if (g_vtableHooked) {
        void** slots = g_vtable + kPresentSlot;
        const SIZE_T bytes = (kResizeSlot - kPresentSlot + 1) * sizeof(void*);
        DWORD old = 0;
        if (VirtualProtect(slots, bytes, PAGE_READWRITE, &old)) {
            if (g_vtable[kPresentSlot] == reinterpret_cast<void*>(&HookPresent)) g_vtable[kPresentSlot] = reinterpret_cast<void*>(g_origPresent);
            if (g_vtable[kResizeSlot] == reinterpret_cast<void*>(&HookResize)) g_vtable[kResizeSlot] = reinterpret_cast<void*>(g_origResize);
            VirtualProtect(slots, bytes, old, &old);
        }
        g_vtableHooked = false;
        return;
    }
    if (g_presentTarget) MH_DisableHook(g_presentTarget);
    if (g_resizeTarget) MH_DisableHook(g_resizeTarget);
}

uint64_t CreateTexture(const uint32_t* rgba, int w, int h) {
    if (!g_device || !rgba || w <= 0 || h <= 0) return 0;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(w);
    td.Height = static_cast<UINT>(h);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{rgba, static_cast<UINT>(w) * 4, 0};
    ID3D11Texture2D* tex = nullptr;
    if (FAILED(g_device->CreateTexture2D(&td, &init, &tex))) {
        LOG("overlay: could not make a %dx%d picture", w, h);
        return 0;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC vd{};
    vd.Format = td.Format;
    vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    vd.Texture2D.MipLevels = 1;
    ID3D11ShaderResourceView* view = nullptr;
    const HRESULT hr = g_device->CreateShaderResourceView(tex, &vd, &view);
    tex->Release();  // the view keeps it
    if (FAILED(hr)) {
        LOG("overlay: could not make a view of a %dx%d picture", w, h);
        return 0;
    }
    return reinterpret_cast<uint64_t>(view);
}

void ReleaseTexture(uint64_t id) {
    if (id) reinterpret_cast<ID3D11ShaderResourceView*>(id)->Release();
}

void SetSamplePoints(const std::vector<std::pair<float, float>>& points) {
    if (points == g_points) return;
    g_points = points;
    g_colors.clear();
    g_copyPending = false;
}

bool SampledColors(std::vector<unsigned>& out) {
    if (g_colors.size() != g_points.size() || g_colors.empty()) return false;
    out = g_colors;
    return true;
}

void SetMenuInput(bool on, bool drawCursor) {
    if (!g_imguiReady) return;
    static bool tried = false;
    if (on && !tried && g_hwnd) {
        tried = true;
        g_gameProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&MenuProc)));
        if (g_gameProc) LOG("overlay: listening to the game window's messages for the menu");
        else LOG("overlay: could not listen to the game window (%lu); the menu works with the mouse only", GetLastError());
    }
    g_menuInput.store(on && g_gameProc != nullptr);
    ImGuiIO& io = ImGui::GetIO();
    if (on) io.ConfigFlags &= ~ImGuiConfigFlags_NoMouse;
    else io.ConfigFlags |= ImGuiConfigFlags_NoMouse;
    io.MouseDrawCursor = on && drawCursor;
}

unsigned KeyMessages() { return g_keyMsgs.load(); }
unsigned CharMessages() { return g_charMsgs.load(); }

void* Device() { return g_deviceOut.load(std::memory_order_acquire); }

void SetPointer(bool own, float x, float y) {
    g_ownPointer = own;
    g_pointerX = x;
    g_pointerY = y;
}

}  // namespace overlay
