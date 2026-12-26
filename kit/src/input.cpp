#include "input.h"

#include <windows.h>
#include <MinHook.h>

#include <atomic>
#include <cstdint>

#include "log.h"

namespace input {
namespace {

using GetRawInputDataFn = UINT(WINAPI*)(HRAWINPUT, UINT, LPVOID, PUINT, UINT);
GetRawInputDataFn g_orig = nullptr;
// The stand-in game (TestHost) hands out raw input for its own fake handles: (handle, buffer, size) -> bytes, 0 = not its.
using TestRawFn = UINT (*)(HRAWINPUT, void*, UINT);
TestRawFn g_testRaw = nullptr;

// One bit per virtual-key code (256), shared between the game's input thread and the plugin's threads.
struct KeyBits {
    std::atomic<uint64_t> w[4];
    bool Get(unsigned vk) const { return vk < 256 && (w[vk >> 6].load(std::memory_order_relaxed) >> (vk & 63) & 1) != 0; }
    void Set(unsigned vk, bool on) {
        if (vk >= 256) return;
        const uint64_t bit = uint64_t(1) << (vk & 63);
        if (on) w[vk >> 6].fetch_or(bit, std::memory_order_relaxed);
        else w[vk >> 6].fetch_and(~bit, std::memory_order_relaxed);
    }
    void Clear() {
        for (auto& x : w) x.store(0, std::memory_order_relaxed);
    }
};
KeyBits g_blocked;   // SetBlocked
KeyBits g_held;      // held according to raw input (RawDown)
KeyBits g_hideHeld;  // presses (and repeats) kept from the game until the key is let go (after a capture ends)
bool Blocked(unsigned vk) { return g_blocked.Get(vk); }

std::atomic<int> g_keyboard{0}, g_mouse{0}, g_dropped{0};
std::atomic<bool> g_capture{false}, g_captureMove{false};
std::atomic<int> g_wheel{0};  // WHEEL_DELTA units
std::atomic<long> g_moveX{0}, g_moveY{0};
std::atomic<bool> g_moveSeen{false};
std::atomic<bool> g_passMove{false};  // SetMovementPass: movement reaches the game for now

// Mouse buttons: the raw-input "pressed" / "released" flags for each virtual-key code.
struct MouseButton {
    unsigned vk;
    USHORT down, up;
};
constexpr MouseButton kMouseButtons[] = {
    {VK_LBUTTON, RI_MOUSE_LEFT_BUTTON_DOWN, RI_MOUSE_LEFT_BUTTON_UP},
    {VK_RBUTTON, RI_MOUSE_RIGHT_BUTTON_DOWN, RI_MOUSE_RIGHT_BUTTON_UP},
    {VK_MBUTTON, RI_MOUSE_MIDDLE_BUTTON_DOWN, RI_MOUSE_MIDDLE_BUTTON_UP},
    {VK_XBUTTON1, RI_MOUSE_BUTTON_4_DOWN, RI_MOUSE_BUTTON_4_UP},
    {VK_XBUTTON2, RI_MOUSE_BUTTON_5_DOWN, RI_MOUSE_BUTTON_5_UP},
};
constexpr USHORT kButtonDowns = RI_MOUSE_LEFT_BUTTON_DOWN | RI_MOUSE_RIGHT_BUTTON_DOWN | RI_MOUSE_MIDDLE_BUTTON_DOWN |
                                RI_MOUSE_BUTTON_4_DOWN | RI_MOUSE_BUTTON_5_DOWN;

void Filter(RAWINPUT* ri, UINT r) {
    const bool capture = g_capture.load(std::memory_order_relaxed);
    if (ri->header.dwType == RIM_TYPEKEYBOARD && r >= sizeof(RAWINPUTHEADER) + sizeof(RAWKEYBOARD)) {
        g_keyboard.fetch_add(1, std::memory_order_relaxed);
        RAWKEYBOARD& k = ri->data.keyboard;
        const bool press = !(k.Flags & RI_KEY_BREAK);
        g_held.Set(k.VKey, press);
        if (!press) {
            g_hideHeld.Set(k.VKey, false);  // let go: its next press reaches the game again
        } else if (capture || Blocked(k.VKey) || g_hideHeld.Get(k.VKey)) {
            // The game sees the key being released instead of pressed.
            k.Flags |= RI_KEY_BREAK;
            if (k.Message == WM_KEYDOWN) k.Message = WM_KEYUP;
            else if (k.Message == WM_SYSKEYDOWN) k.Message = WM_SYSKEYUP;
            if (capture) g_hideHeld.Set(k.VKey, true);
            else if (Blocked(k.VKey)) g_dropped.fetch_add(1, std::memory_order_relaxed);
        }
    } else if (ri->header.dwType == RIM_TYPEMOUSE && r >= sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE)) {
        g_mouse.fetch_add(1, std::memory_order_relaxed);
        RAWMOUSE& m = ri->data.mouse;
        for (const MouseButton& b : kMouseButtons) {
            if (m.usButtonFlags & b.up) g_held.Set(b.vk, false), g_hideHeld.Set(b.vk, false);
            if (m.usButtonFlags & b.down) g_held.Set(b.vk, true);
        }
        if (capture) {
            if (m.usButtonFlags & RI_MOUSE_WHEEL) {
                g_wheel.fetch_add(static_cast<SHORT>(m.usButtonData), std::memory_order_relaxed);
                m.usButtonFlags = static_cast<USHORT>(m.usButtonFlags & ~RI_MOUSE_WHEEL);
                m.usButtonData = 0;
            }
            for (const MouseButton& b : kMouseButtons)
                if (m.usButtonFlags & b.down) g_hideHeld.Set(b.vk, true);
            m.usButtonFlags = static_cast<USHORT>(m.usButtonFlags & ~kButtonDowns);  // releases still reach the game
            // Movement (relative only: an absolute position, as from a remote desktop, can't be "no movement").
            if (g_captureMove.load(std::memory_order_relaxed) && !(m.usFlags & MOUSE_MOVE_ABSOLUTE)) {
                g_moveSeen.store(true, std::memory_order_relaxed);
                if ((m.lLastX || m.lLastY) && !g_passMove.load(std::memory_order_relaxed)) {
                    g_moveX.fetch_add(m.lLastX, std::memory_order_relaxed);
                    g_moveY.fetch_add(m.lLastY, std::memory_order_relaxed);
                    m.lLastX = m.lLastY = 0;
                }
            }
        } else {
            for (const MouseButton& b : kMouseButtons)
                if ((m.usButtonFlags & b.down) && (Blocked(b.vk) || g_hideHeld.Get(b.vk))) {
                    m.usButtonFlags = static_cast<USHORT>(m.usButtonFlags & ~b.down);
                    if (Blocked(b.vk)) g_dropped.fetch_add(1, std::memory_order_relaxed);
                }
        }
    }
}

UINT WINAPI DetourGetRawInputData(HRAWINPUT h, UINT cmd, LPVOID data, PUINT size, UINT headerSize) {
    UINT r = g_orig(h, cmd, data, size, headerSize);
    if (r == static_cast<UINT>(-1) && g_testRaw && cmd == RID_INPUT && data && size)
        if (const UINT t = g_testRaw(h, data, *size)) r = t;  // a stand-in game event
    if (cmd != RID_INPUT || !data || r == static_cast<UINT>(-1) || r < sizeof(RAWINPUTHEADER)) return r;
    Filter(static_cast<RAWINPUT*>(data), r);
    return r;
}

}  // namespace

bool Install() {
    g_testRaw = reinterpret_cast<TestRawFn>(GetProcAddress(GetModuleHandleW(nullptr), "SurvivalTest_RawInput"));
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    void* target = user32 ? reinterpret_cast<void*>(GetProcAddress(user32, "GetRawInputData")) : nullptr;
    MH_STATUS st = MH_Initialize();
    if (!target || (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) ||
        MH_CreateHook(target, reinterpret_cast<void*>(&DetourGetRawInputData), reinterpret_cast<void**>(&g_orig)) != MH_OK ||
        MH_EnableHook(target) != MH_OK) {
        g_orig = nullptr;
        LOG("input: GetRawInputData could not be hooked; keys can't be kept from the game");
        return false;
    }
    LOG("input: GetRawInputData hooked (keys can be kept from the game)");
    return true;
}

void SetBlocked(const std::vector<int>& vks) {
    uint64_t bits[4] = {};
    for (int vk : vks)
        if (vk > 0 && vk < 256) bits[vk >> 6] |= uint64_t(1) << (vk & 63);
    for (int i = 0; i < 4; ++i) g_blocked.w[i].store(bits[i], std::memory_order_relaxed);
}

void SetCapture(bool on, bool movement) {
    if (!on) {
        // Keys and buttons held right now stay hidden until let go: the press that closed the menu may still be on
        // its way to the game, and auto-repeat would send it again.
        for (unsigned vk = 1; vk < 256; ++vk)
            if ((GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) || g_held.Get(vk)) g_hideHeld.Set(vk, true);
    }
    const bool move = on && movement;
    if (g_captureMove.exchange(move) != move) {
        g_moveX.store(0);
        g_moveY.store(0);
        g_moveSeen.store(false);
    }
    if (g_capture.exchange(on) != on) g_wheel.store(0);
}

void SetMovementPass(bool on) { g_passMove.store(on, std::memory_order_relaxed); }

float TakeWheel() { return static_cast<float>(g_wheel.exchange(0)) / WHEEL_DELTA; }

bool TakeMovement(long& dx, long& dy) {
    dx = g_moveX.exchange(0);
    dy = g_moveY.exchange(0);
    return g_moveSeen.load(std::memory_order_relaxed);
}

bool RawDown(int vk) { return vk > 0 && vk < 256 && g_held.Get(static_cast<unsigned>(vk)); }

Stats TakeStats() {
    Stats s;
    s.keyboard = g_keyboard.exchange(0);
    s.mouse = g_mouse.exchange(0);
    s.blocked = g_dropped.exchange(0);
    return s;
}

}  // namespace input
