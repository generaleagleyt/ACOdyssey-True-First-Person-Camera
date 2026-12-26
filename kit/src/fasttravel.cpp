#include "fasttravel.h"

#include <windows.h>
#include <MinHook.h>

#include <atomic>
#include <cstdint>

#include "log.h"
#include "sigscan.h"

namespace fasttravel {
namespace {

// IsFastTravelLocked(FastTravelManager*) (exe+0x26AC340 on 1.5.6): true while a lock count at +0x7C is above zero,
// or in one special world, or when a game flag is set. The map's "Fast Travel" prompt is enabled only when it
// returns false; 12 places in the game ask it (map, travel prompt, gameplay). Found from the "Fast Travel Callback"
// text (exe+0x2EDA1C0): it gets the manager (exe+0x269DD80) and asks this check. The first instruction
// (mov [rsp+8],rbx) is 5 bytes, so sigscan::FindFunction also finds it when another plugin hooked it first.
const char* kSigIsLocked =
    "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 48 83 EC 20 48 8B 05 ?? ?? ?? ?? 40 32 FF 48 8B F1 "
    "48 85 C0 74 16 48 8B 40 30 48 B9";

using IsLockedFn = bool (*)(void* manager);
IsLockedFn g_orig = nullptr;
std::atomic<bool> g_allowed{true};
std::atomic<int> g_refusals{0};

bool DetourIsLocked(void* manager) {
    const bool locked = g_orig(manager);  // the game's own answer (or another plugin's hook, then the game's)
    if (locked || g_allowed.load(std::memory_order_relaxed)) return locked;
    g_refusals.fetch_add(1, std::memory_order_relaxed);
    return true;
}

}  // namespace

bool Install() {
    if (g_orig) return true;
    // The stand-in game (TestHost) offers its own check to hook.
    void* target = reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(nullptr), "SurvivalTest_IsFastTravelLocked"));
    bool hooked = false;
    if (!target) {
        int count = 0;
        const uintptr_t at = sigscan::FindFunction(kSigIsLocked, &count, &hooked);
        if (count != 1) {
            LOG("fast travel: the game's lock check found %d times (need 1); fast travel can't be switched off", count);
            return false;
        }
        target = reinterpret_cast<void*>(at);
    } else {
        hooked = *static_cast<const unsigned char*>(target) == 0xE9;  // the stand-in's check, hooked by another plugin
    }
    MH_STATUS st = MH_Initialize();
    if ((st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) ||
        MH_CreateHook(target, reinterpret_cast<void*>(&DetourIsLocked), reinterpret_cast<void**>(&g_orig)) != MH_OK ||
        MH_EnableHook(target) != MH_OK) {
        g_orig = nullptr;
        LOG("fast travel: could not hook the game's lock check; fast travel can't be switched off");
        return false;
    }
    LOG("fast travel: lock check hooked at exe+0x%llX%s", static_cast<unsigned long long>(
        reinterpret_cast<uintptr_t>(target) - reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr))),
        hooked ? " (another plugin hooked it first: both are asked, either one can lock)" : "");
    return true;
}

void SetAllowed(bool allowed) {
    if (g_allowed.exchange(allowed) != allowed) LOG("fast travel: %s", allowed ? "allowed" : "switched OFF (the game sees it as locked)");
}

bool Allowed() { return g_allowed.load(std::memory_order_relaxed); }

int TakeRefusals() { return g_refusals.exchange(0); }

}  // namespace fasttravel
