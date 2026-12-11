#include "nearfade.h"

#include <d3d11.h>

#include <MinHook.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

#include "log.h"
#include "overlay.h"
#include "startup.h"

namespace nearfade {
namespace {

// ---- Tuning ----
// The game's PassParams constant buffer (its shaders' reflection data: ShaderDataDX11.bin and the material shaders in
// DataPC*_DX11.forge; Steam 1.5.6, 2026-12-11). The shaders declare it as 1648 bytes (0x670); the game may allocate more
// (the Ubisoft Connect build: 2048).
constexpr UINT kMinBytes = 0x670, kMaxBytes = 0x1000;
constexpr size_t kAlphaDither = 0x00;  // uint alphaDitherEnabled (0 / 1)
constexpr size_t kTaaDither = 0x04;    // uint TAADitherEnabled (0 / 1)
constexpr size_t kFadeDist = 0x08;     // float CameraTAAFadeStartDist: closer than this = dithered (the shaders: "ge")
constexpr size_t kEye = 0x10;          // float4 eyePosition (world)
constexpr size_t kEyePrev = 0x20;      // float4 eyePositionPrevFrame
constexpr float kFadeOff = 0.0f;       // written instead: no pixel is ever that close (only a comparison reads it)
constexpr float kMaxGameDist = 50.0f;  // a fade distance above this is not the one (the game's: about 2 m)
constexpr float kEyeNear = 3.0f;       // m: eye vs last frame's eye, and vs the drawn camera (the renderer runs a frame behind)
constexpr ULONGLONG kEyeFreshMs = 500;  // first person drawn this recently = on
// ID3D11DeviceContext method table: Map, Unmap, UpdateSubresource
constexpr int kSlotMap = 14, kSlotUnmap = 15, kSlotUpdate = 48;
constexpr int kPending = 8;  // buffers mapped at once per thread that we keep track of

using MapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
using UnmapFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT);
using UpdateFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT);

MapFn g_origMap = nullptr;
UnmapFn g_origUnmap = nullptr;
UpdateFn g_origUpdate = nullptr;

std::atomic<int> g_state{0};
std::atomic<bool> g_enabled{true};
std::atomic<float> g_eyeX{0}, g_eyeY{0}, g_eyeZ{0};
std::atomic<ULONGLONG> g_eyeTick{0};

std::atomic<unsigned> g_maps{0}, g_updates{0}, g_changed{0}, g_otherEye{0}, g_notShape{0}, g_alreadyOff{0}, g_bytes{0};
std::atomic<float> g_gameDist{0}, g_eyeOff{1e9f};

struct Pending {
    ID3D11Resource* res;
    uint8_t* data;
    UINT bytes;
};
thread_local Pending t_pend[kPending];
thread_local int t_next = 0;

bool Active() {
    return g_enabled.load(std::memory_order_relaxed) &&
           GetTickCount64() - g_eyeTick.load(std::memory_order_relaxed) < kEyeFreshMs;
}

// A constant buffer of PassParams' size (its byte count in `bytes`)
bool IsCandidate(ID3D11Resource* r, UINT& bytes) {
    if (!r) return false;
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER) return false;
    D3D11_BUFFER_DESC d{};
    static_cast<ID3D11Buffer*>(r)->GetDesc(&d);
    if (!(d.BindFlags & D3D11_BIND_CONSTANT_BUFFER) || d.ByteWidth < kMinBytes || d.ByteWidth > kMaxBytes) return false;
    bytes = d.ByteWidth;
    return true;
}

float Dist(const float* a, const float* b) {
    const float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
    return std::sqrt(x * x + y * y + z * z);
}

// The game has just written the whole buffer at d: if it is PassParams seen from the first-person camera, the fade
// distance becomes 0.
void Patch(uint8_t* d, UINT bytes) {
    uint32_t alpha = 0, taa = 0;
    float dist = 0, eye[4], prev[4];
    std::memcpy(&alpha, d + kAlphaDither, 4);
    std::memcpy(&taa, d + kTaaDither, 4);
    std::memcpy(&dist, d + kFadeDist, 4);
    std::memcpy(eye, d + kEye, 16);
    std::memcpy(prev, d + kEyePrev, 16);
    bool finite = true;
    for (int k = 0; k < 3; ++k) finite = finite && std::isfinite(eye[k]) && std::isfinite(prev[k]);
    if (alpha > 1 || taa > 1 || !finite || !std::isfinite(dist) || dist < 0 || dist > kMaxGameDist ||
        !(Dist(eye, prev) < kEyeNear)) {
        g_notShape.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const float ours[3] = {g_eyeX.load(std::memory_order_relaxed), g_eyeY.load(std::memory_order_relaxed),
                           g_eyeZ.load(std::memory_order_relaxed)};
    const float off = Dist(eye, ours);
    if (!(off < kEyeNear)) {
        g_otherEye.fetch_add(1, std::memory_order_relaxed);
        if (off < g_eyeOff.load(std::memory_order_relaxed)) g_eyeOff.store(off, std::memory_order_relaxed);
        return;
    }
    if (dist <= kFadeOff) {
        g_alreadyOff.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    std::memcpy(d + kFadeDist, &kFadeOff, 4);
    g_gameDist.store(dist, std::memory_order_relaxed);
    g_bytes.store(bytes, std::memory_order_relaxed);
    g_changed.fetch_add(1, std::memory_order_relaxed);
}

HRESULT STDMETHODCALLTYPE HookMap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, D3D11_MAP type, UINT flags,
                                  D3D11_MAPPED_SUBRESOURCE* out) {
    const HRESULT hr = g_origMap(c, r, sub, type, flags, out);
    UINT bytes = 0;
    if (hr == S_OK && type == D3D11_MAP_WRITE_DISCARD && sub == 0 && out && out->pData && Active() && IsCandidate(r, bytes)) {
        g_maps.fetch_add(1, std::memory_order_relaxed);
        for (Pending& p : t_pend)
            if (p.res == r) p.res = nullptr;  // (mapped again without an Unmap we saw)
        t_pend[t_next] = {r, static_cast<uint8_t*>(out->pData), bytes};
        t_next = (t_next + 1) % kPending;
    }
    return hr;
}

void STDMETHODCALLTYPE HookUnmap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub) {
    if (r && sub == 0) {
        for (Pending& p : t_pend) {
            if (p.res != r) continue;
            p.res = nullptr;
            if (Active()) Patch(p.data, p.bytes);  // before the Unmap: the pointer is the game's until then
            break;
        }
    }
    g_origUnmap(c, r, sub);
}

void STDMETHODCALLTYPE HookUpdate(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, const D3D11_BOX* box, const void* src,
                                  UINT rowPitch, UINT depthPitch) {
    UINT bytes = 0;
    if (src && !box && sub == 0 && Active() && IsCandidate(r, bytes)) {
        g_updates.fetch_add(1, std::memory_order_relaxed);
        thread_local std::vector<uint8_t> copy;  // the game's own data is left alone: a copy goes to the GPU
        copy.assign(static_cast<const uint8_t*>(src), static_cast<const uint8_t*>(src) + bytes);
        const unsigned before = g_changed.load(std::memory_order_relaxed);
        Patch(copy.data(), bytes);
        if (g_changed.load(std::memory_order_relaxed) != before) {
            g_origUpdate(c, r, sub, box, copy.data(), rowPitch, depthPitch);
            return;
        }
    }
    g_origUpdate(c, r, sub, box, src, rowPitch, depthPitch);
}

// Second way in: the context's method table entries (when the functions can't be hooked in place)
bool HookTable(void** vt) {
    void** first = vt + kSlotMap;
    const SIZE_T span = (kSlotUpdate - kSlotMap + 1) * sizeof(void*);
    DWORD old = 0;
    if (!VirtualProtect(first, span, PAGE_READWRITE, &old)) return false;
    g_origMap = reinterpret_cast<MapFn>(vt[kSlotMap]);
    g_origUnmap = reinterpret_cast<UnmapFn>(vt[kSlotUnmap]);
    g_origUpdate = reinterpret_cast<UpdateFn>(vt[kSlotUpdate]);
    vt[kSlotMap] = reinterpret_cast<void*>(&HookMap);
    vt[kSlotUnmap] = reinterpret_cast<void*>(&HookUnmap);
    vt[kSlotUpdate] = reinterpret_cast<void*>(&HookUpdate);
    VirtualProtect(first, span, old, &old);
    return true;
}

std::string Where(void* p) {
    HMODULE m = nullptr;
    wchar_t name[MAX_PATH] = L"?";
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCWSTR>(p), &m))
        GetModuleFileNameW(m, name, MAX_PATH);
    const wchar_t* base = wcsrchr(name, L'\\');
    char out[300];
    std::snprintf(out, sizeof out, "%ls+0x%llX", base ? base + 1 : name,
                  static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(p) - reinterpret_cast<uintptr_t>(m)));
    return out;
}

}  // namespace

int TryInstall() {
    if (const int s = g_state.load(); s != 0) return s;
    auto* dev = static_cast<ID3D11Device*>(overlay::Device());
    if (!dev) return 0;
    ID3D11DeviceContext* ctx = nullptr;
    dev->GetImmediateContext(&ctx);
    if (!ctx) {
        LOG("scenery fade: the game's device has no context; the game's near-camera fade stays");
        g_state.store(-1);
        return -1;
    }
    void** vt = *reinterpret_cast<void***>(ctx);
    void* const targets[3] = {vt[kSlotMap], vt[kSlotUnmap], vt[kSlotUpdate]};
    void* const hooks[3] = {reinterpret_cast<void*>(&HookMap), reinterpret_cast<void*>(&HookUnmap), reinterpret_cast<void*>(&HookUpdate)};
    void** const origs[3] = {reinterpret_cast<void**>(&g_origMap), reinterpret_cast<void**>(&g_origUnmap),
                             reinterpret_cast<void**>(&g_origUpdate)};
    startup::HookSetupLock lock;
    const MH_STATUS init = MH_Initialize();
    bool ok = init == MH_OK || init == MH_ERROR_ALREADY_INITIALIZED;
    for (int i = 0; ok && i < 3; ++i) ok = MH_CreateHook(targets[i], hooks[i], origs[i]) == MH_OK;
    for (int i = 0; ok && i < 3; ++i) ok = MH_EnableHook(targets[i]) == MH_OK;
    if (ok) {
        LOG("scenery fade: hooked the game's Map / Unmap / UpdateSubresource (%s, %s, %s)", Where(targets[0]).c_str(),
            Where(targets[1]).c_str(), Where(targets[2]).c_str());
    } else {
        for (int i = 0; i < 3; ++i) MH_RemoveHook(targets[i]);  // (whatever was made of them)
        g_origMap = nullptr, g_origUnmap = nullptr, g_origUpdate = nullptr;
        ok = HookTable(vt);
        if (ok)
            LOG("scenery fade: hooked Map / Unmap / UpdateSubresource through the context's method table (%s)", Where(vt).c_str());
        else
            LOG("scenery fade: could not hook the game's Map / Unmap; the game's near-camera fade stays");
    }
    lock.Release();
    ctx->Release();
    g_state.store(ok ? 1 : -1);
    return ok ? 1 : -1;
}

void SetEnabled(bool on) { g_enabled.store(on); }

void SetEye(float x, float y, float z) {
    g_eyeX.store(x, std::memory_order_relaxed);
    g_eyeY.store(y, std::memory_order_relaxed);
    g_eyeZ.store(z, std::memory_order_relaxed);
    g_eyeTick.store(GetTickCount64(), std::memory_order_relaxed);
}

Stats TakeStats() {
    Stats s;
    s.maps = g_maps.exchange(0);
    s.updates = g_updates.exchange(0);
    s.changed = g_changed.exchange(0);
    s.otherEye = g_otherEye.exchange(0);
    s.notShape = g_notShape.exchange(0);
    s.alreadyOff = g_alreadyOff.exchange(0);
    s.gameDist = g_gameDist.load();
    s.bytes = g_bytes.load();
    s.eyeOff = g_eyeOff.exchange(1e9f);
    return s;
}

}  // namespace nearfade
