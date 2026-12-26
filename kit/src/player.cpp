#include "player.h"

#include <windows.h>
#include <MinHook.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "herolink.h"
#include "inventory.h"
#include "log.h"
#include "sigscan.h"

namespace player {
namespace {

// ---- Game layout (Steam 1.5.6) -------------------------------------------------------
constexpr uintptr_t kStatCalcOffset = 0x140;   // player data + 0x140: the player's stat calculator
constexpr uintptr_t kHandleOffset = 0x1A50;    // player data + 0x1A50: handle to the character
constexpr uintptr_t kHandleFlags = 8;          // dword at handle + 8; bit 31 = handle is valid
constexpr uint32_t kHandleValidBit = 0x80000000u;
constexpr uintptr_t kBaseHealth = 0x00;        // in the stat block the max-health routine fills: int
constexpr uintptr_t kMaxHealth = 0x10;         // ... and the resulting maximum health: float

// The max-health routine (exe+0x2894F50 on 1.5.6): MaxHealth(statCalc, statBlock, gearBonus, ...).
// It writes base * (1 + gear bonus) to statBlock+0x10. The player's call passes playerData+0x140.
const char* kSigMaxHealth = "48 89 5C 24 08 55 56 57 48 83 EC 30 0F 29 74 24 20 49 8B E9 49 8B F8 48 8B DA 48 8B F1 E8";

// ---- Current health (the character's health component) --------------------------------
constexpr uintptr_t kCurrentHealth = 0x130;    // int; max health is computed from +0x134..+0x140
// The routine that stores health (vtable+0xF0 of the health component, exe+0x22D6E60 on 1.5.6) sends the game's
// "died" message when the new value is below 0 (a defeated character shows -1). Setting 0 does nothing.
constexpr int kDeadHealth = -1;
// SetHealth(health, value) (exe+0x235B140 on 1.5.6): every change of a character's health goes through it
// (healing, regeneration, gear changes...). It stores the value and updates the health bar.
const char* kSigSetHealth = "48 89 5C 24 10 56 48 83 EC 20 48 8B 01 45 33 C0 48 8B D9 FF 90 F0 00 00 00 48 8B CB E8";
constexpr uintptr_t kOwnerCallAt = 0x1C;       // in SetHealth: call Owner(health) -> the character it belongs to
constexpr uintptr_t kMaxCallAt = 0x41;         // in SetHealth: call MaxHealth(health)
constexpr int kMaxOwnersLogged = 6;            // other characters' health written to the log while searching

// ---- Speed -----------------------------------------------------------------------------
// Each character has a small "time scale" block at character+0x1E8 (made on demand by exe+0xFE6DA60, reached
// through the thunk exe+0x16736B0); its float at +0x10 multiplies the character's time step: movement,
// animations and attacks. 1.0 = normal. The trainer's mercenary speed uses the same value.
constexpr uintptr_t kTimeScaleBlock = 0x1E8;
constexpr uintptr_t kTimeScale = 0x10;
constexpr float kScaleEps = 0.001f;

// ---- Level ---------------------------------------------------------------------------
// GetLevel(xpTable, progression) (exe+0x28B7A10 on 1.5.6): counts the XP thresholds passed (+1). The player's
// table is player data + 0x108; the game asks whenever it recomputes the player's stats (load, level up, gear).
const char* kSigLevel =
    "48 89 5C 24 08 57 48 83 EC 20 48 8B F9 48 8B 0D ?? ?? ?? ?? 48 8D 99 4C 04 00 00 4C 8B C3 E8 ?? ?? ?? ?? 8B 53 08 "
    "33 C9 C1 EA 11 C1 E2 03 48 03 13 48 3B C2 74 0C 48 8B 00 44 8B 88 64 06 00 00";
constexpr uintptr_t kXpTableOffset = 0x108;
constexpr int kMaxLevel = 1000;                // anything above is not a level

// ---- Finding the position matrix inside the character ------------------------------
constexpr uintptr_t kScanBytes = 0x800;        // bytes of the character searched for a matrix
constexpr uintptr_t kPointerScanBytes = 0x200; // if none: pointers in this range are followed once...
constexpr uintptr_t kPointedScanBytes = 0x200; // ...and this much of each is searched
constexpr int kMaxCandidatesLogged = 8;
constexpr float kRowLenMin = 0.81f, kRowLenMax = 1.21f;  // squared length of each rotation row
constexpr float kMaxDot = 0.05f;                         // rotation rows are at right angles
constexpr float kZeroEps = 1e-3f;
constexpr float kMaxCoord = 100000.0f;                   // metres; the map is about +-10 km
constexpr float kMinOffOrigin = 0.01f;                   // a matrix at exactly 0,0 is a local one
constexpr uintptr_t kNoPointer = ~uintptr_t(0);
constexpr ULONGLONG kRescanMs = 5000;                    // when no matrix is found, look again this often

uintptr_t g_dataGlobal = 0;  // address of the player-data pointer
bool g_test = false;         // TestHost stand-in

// Where the position matrix was found: [character + via] + off, or character + off when via = kNoPointer.
uintptr_t g_matrixChar = 0;  // the character it was found in
uintptr_t g_matrixVia = kNoPointer;
uintptr_t g_matrixOff = 0;
bool g_matrixKnown = false;
bool g_loggedNoMatrix = false;
ULONGLONG g_lastScan = 0;

using StatsFn = uintptr_t (*)(uintptr_t calc, uintptr_t block, uintptr_t bonus, uintptr_t extra);
StatsFn g_origStats = nullptr;
std::atomic<int> g_baseHealth{0};
std::atomic<float> g_maxHealth{0.0f};
std::atomic<bool> g_healthKnown{false};
std::atomic<uintptr_t> g_statBlock{0};

using SetHealthFn = uintptr_t (*)(uintptr_t health, int value);
using OwnerFn = uintptr_t (*)(uintptr_t health);
using MaxFn = int (*)(uintptr_t health);
SetHealthFn g_origSetHealth = nullptr;
OwnerFn g_ownerOf = nullptr;
MaxFn g_maxOf = nullptr;
std::atomic<uintptr_t> g_health{0};       // the player's health component, once seen
std::atomic<uintptr_t> g_healthChar{0};   // ...for this character
std::atomic<float> g_healingFactor{1.0f};  // share of each rise of the player's health that is kept
std::atomic<int> g_cutCount{0};
std::atomic<int> g_cutHp{0};
std::atomic<int> g_roseCount{0};
std::atomic<int> g_roseHp{0};

using LevelFn = int (*)(uintptr_t table, uintptr_t progression);
LevelFn g_origLevel = nullptr;
std::atomic<int> g_level{0};

float g_speedWritten = 1.0f;     // the time scale the plugin last wrote
uintptr_t g_speedBlock = 0;      // ...into this block
bool g_loggedSpeedBlock = false;
std::atomic<int> g_ownersLogged{0};
std::atomic<long long> g_healthOffset{0};  // health - character, learnt once (0 = not yet)
std::atomic<bool> g_haveHealthOffset{false};
thread_local bool t_ownCall = false;      // our own SetHealth call: never blocked
std::atomic<bool> g_killPending{false};   // the next game change of the player's health becomes a defeat

bool Valid(uintptr_t p) { return p > 0x10000 && p < 0x7FFFFFFFFFFFull; }
uintptr_t Base() { return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)); }

// Guarded memory reads (plain data only, so structured exception handling can be used).
bool Write(uintptr_t addr, const void* in, size_t n) {
    if (!Valid(addr)) return false;
    __try {
        std::memcpy(reinterpret_cast<void*>(addr), in, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool Read(uintptr_t addr, void* out, size_t n) {
    if (!Valid(addr)) return false;
    __try {
        std::memcpy(out, reinterpret_cast<const void*>(addr), n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

uintptr_t ReadPtr(uintptr_t addr) {
    uintptr_t v = 0;
    return Read(addr, &v, sizeof v) ? v : 0;
}

uintptr_t Data() { return g_dataGlobal ? ReadPtr(g_dataGlobal) : 0; }

// A rigid 4x4 transform (rows = axes, last row = position with w = 1) away from the origin.
bool IsMatrix(const float* m) {
    for (int r = 0; r < 3; ++r) {
        const float* a = m + 4 * r;
        const float len = a[0] * a[0] + a[1] * a[1] + a[2] * a[2];
        if (!(len >= kRowLenMin && len <= kRowLenMax) || !(std::fabs(a[3]) < kZeroEps)) return false;
    }
    for (int r = 0; r < 3; ++r) {
        const float* a = m + 4 * r;
        const float* b = m + 4 * ((r + 1) % 3);
        if (!(std::fabs(a[0] * b[0] + a[1] * b[1] + a[2] * b[2]) < kMaxDot)) return false;
    }
    const float* t = m + 12;
    if (!(std::fabs(t[3] - 1.0f) < kZeroEps)) return false;
    for (int i = 0; i < 3; ++i)
        if (!std::isfinite(t[i]) || std::fabs(t[i]) > kMaxCoord) return false;
    return std::fabs(t[0]) + std::fabs(t[1]) > kMinOffOrigin;
}

float Size(const float* m) { return std::fabs(m[12]) + std::fabs(m[13]) + std::fabs(m[14]); }

// Searches `bytes` at `at` for matrices; keeps the one furthest from the origin (world, not local).
// Logs each one found. Returns true if any.
bool ScanBlock(uintptr_t at, uintptr_t bytes, uintptr_t via, uintptr_t& bestOff, float& bestSize, int& logged) {
    alignas(16) static float buf[kScanBytes / sizeof(float)];
    if (bytes > sizeof buf || !Read(at, buf, bytes)) return false;
    bool any = false;
    for (uintptr_t off = 0; off + 64 <= bytes; off += 16) {
        const float* m = buf + off / sizeof(float);
        if (!IsMatrix(m)) continue;
        any = true;
        if (logged++ < kMaxCandidatesLogged) {
            if (via == kNoPointer)
                LOG("player: position matrix candidate at character+0x%llX: (%.2f, %.2f, %.2f)",
                    static_cast<unsigned long long>(off), m[12], m[13], m[14]);
            else
                LOG("player: position matrix candidate at [character+0x%llX]+0x%llX: (%.2f, %.2f, %.2f)",
                    static_cast<unsigned long long>(via), static_cast<unsigned long long>(off), m[12], m[13], m[14]);
        }
        if (Size(m) > bestSize) bestSize = Size(m), bestOff = off;
    }
    return any;
}

void FindMatrix(uintptr_t ch) {
    g_matrixKnown = false;
    int logged = 0;
    uintptr_t off = 0;
    float size = -1.0f;
    if (ScanBlock(ch, kScanBytes, kNoPointer, off, size, logged)) {
        g_matrixChar = ch, g_matrixVia = kNoPointer, g_matrixOff = off, g_matrixKnown = true;
        LOG("player: using the position at character+0x%llX", static_cast<unsigned long long>(off));
        return;
    }
    uintptr_t bestVia = kNoPointer;
    for (uintptr_t p = 0; p < kPointerScanBytes; p += sizeof(uintptr_t)) {
        const uintptr_t target = ReadPtr(ch + p);
        if (!Valid(target) || target == ch) continue;
        const float before = size;
        if (ScanBlock(target, kPointedScanBytes, p, off, size, logged) && size > before) bestVia = p, g_matrixOff = off;
    }
    if (bestVia != kNoPointer) {
        g_matrixChar = ch, g_matrixVia = bestVia, g_matrixKnown = true;
        LOG("player: using the position at [character+0x%llX]+0x%llX", static_cast<unsigned long long>(bestVia),
            static_cast<unsigned long long>(g_matrixOff));
        return;
    }
    if (!g_loggedNoMatrix) {
        g_loggedNoMatrix = true;
        LOG("player: no position matrix found in the character (%p); fast-travel distance stays off", reinterpret_cast<void*>(ch));
    }
}

bool ReadMatrix(uintptr_t ch, float* m) {
    const uintptr_t at = g_matrixVia == kNoPointer ? ch + g_matrixOff : ReadPtr(ch + g_matrixVia) + g_matrixOff;
    return Read(at, m, 64) && IsMatrix(m);
}

uintptr_t SafeOwner(uintptr_t health) {
    __try {
        return g_ownerOf(health);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

bool SafeMax(uintptr_t health, int& max) {
    __try {
        max = g_maxOf(health);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeSetHealth(uintptr_t health, int value) {
    __try {
        g_origSetHealth(health, value);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Is this health component the player's? Asks the game whose it is until the player's is seen once.
bool IsPlayerHealth(uintptr_t health, uintptr_t ch) {
    if (g_healthChar.load() == ch) return health == g_health.load();
    const uintptr_t owner = SafeOwner(health);
    if (owner == ch) {
        g_health = health;
        g_healthChar = ch;
        g_healthOffset = static_cast<long long>(health - ch);
        g_haveHealthOffset = true;
        int cur = 0, max = 0;
        Read(health + kCurrentHealth, &cur, sizeof cur);
        SafeMax(health, max);
        LOG("player: health found at %p (character%+lld): %d / %d", reinterpret_cast<void*>(health),
            static_cast<long long>(health - ch), cur, max);
        return true;
    }
    if (g_ownersLogged.fetch_add(1) < kMaxOwnersLogged)
        LOG("player: health %p belongs to %p, not the player (%p)", reinterpret_cast<void*>(health), reinterpret_cast<void*>(owner),
            reinterpret_cast<void*>(ch));
    return false;
}

uintptr_t DetourSetHealth(uintptr_t health, int value) {
    if (!t_ownCall) {
        const uintptr_t ch = Character();
        int cur = 0;
        if (ch && g_killPending.load(std::memory_order_relaxed) && IsPlayerHealth(health, ch) && g_killPending.exchange(false)) {
            LOG("player: defeat sent with the game's own health change (%d -> %d)", value, kDeadHealth);
            return g_origSetHealth(health, kDeadHealth);
        }
        // Rises of the player's health. Never cut from 0 or below: that is a respawn after a defeat.
        if (ch && IsPlayerHealth(health, ch) && Read(health + kCurrentHealth, &cur, sizeof cur) && cur > 0 && value > cur) {
            const float f = g_healingFactor.load(std::memory_order_relaxed);
            const int kept = f >= 1.0f ? value - cur : static_cast<int>(static_cast<float>(value - cur) * (f > 0.0f ? f : 0.0f));
            if (kept < value - cur) {
                g_cutCount.fetch_add(1, std::memory_order_relaxed);
                g_cutHp.fetch_add(value - cur - kept, std::memory_order_relaxed);
                value = cur + kept;
            }
            if (kept > 0) {
                g_roseCount.fetch_add(1, std::memory_order_relaxed);
                g_roseHp.fetch_add(kept, std::memory_order_relaxed);
            }
        }
    }
    return g_origSetHealth(health, value);
}

int DetourLevel(uintptr_t table, uintptr_t progression) {
    const int level = g_origLevel(table, progression);
    const uintptr_t data = Data();
    if (data && table == data + kXpTableOffset && level > 0 && level < kMaxLevel) {
        const int was = g_level.exchange(level);
        if (was != level) LOG("player: level %d%s", level, was ? "" : " (first seen)");
    }
    return level;
}

uintptr_t DetourStats(uintptr_t calc, uintptr_t block, uintptr_t bonus, uintptr_t extra) {
    const uintptr_t r = g_origStats(calc, block, bonus, extra);
    const uintptr_t data = Data();
    if (data && calc == data + kStatCalcOffset) {
        int base = 0;
        float max = 0.0f;
        if (Read(block + kBaseHealth, &base, sizeof base) && Read(block + kMaxHealth, &max, sizeof max)) {
            g_baseHealth.store(base, std::memory_order_relaxed);
            g_maxHealth.store(max, std::memory_order_relaxed);
            const bool first = !g_healthKnown.exchange(true);
            const uintptr_t was = g_statBlock.exchange(block);
            if (first || was != block) {
                const uintptr_t ch = Character();
                LOG("player: stats computed: base health %d, max health %.0f (stat block %p = character%+lld)", base, max,
                    reinterpret_cast<void*>(block), ch ? static_cast<long long>(block - ch) : 0LL);
            }
        }
    }
    return r;
}

bool HookSetHealth(uintptr_t fn) {
    MH_STATUS st = MH_Initialize();
    if ((st == MH_OK || st == MH_ERROR_ALREADY_INITIALIZED) &&
        MH_CreateHook(reinterpret_cast<void*>(fn), reinterpret_cast<void*>(&DetourSetHealth), reinterpret_cast<void**>(&g_origSetHealth)) == MH_OK &&
        MH_EnableHook(reinterpret_cast<void*>(fn)) == MH_OK)
        return true;
    g_origSetHealth = nullptr;
    return false;
}

// Finds the FireComponent / FireParticle vtables (water state); defined with the water code below.
void FindFireClasses(HMODULE exe);

uintptr_t CallTarget(uintptr_t insn) {
    if (*reinterpret_cast<const uint8_t*>(insn) != 0xE8) return 0;
    return insn + 5 + *reinterpret_cast<const int32_t*>(insn + 1);
}

}  // namespace

bool Init() {
    using TestDataFn = uintptr_t* (*)();
    HMODULE exe = GetModuleHandleW(nullptr);
    if (auto test = reinterpret_cast<TestDataFn>(GetProcAddress(exe, "SurvivalTest_PlayerData"))) {
        g_dataGlobal = reinterpret_cast<uintptr_t>(test());
        g_test = true;
        LOG("player: using the TestHost stand-in character");
        g_ownerOf = reinterpret_cast<OwnerFn>(GetProcAddress(exe, "SurvivalTest_HealthOwner"));
        g_maxOf = reinterpret_cast<MaxFn>(GetProcAddress(exe, "SurvivalTest_HealthMax"));
        auto set = reinterpret_cast<uintptr_t>(GetProcAddress(exe, "SurvivalTest_SetHealth"));
        if (g_ownerOf && g_maxOf && set && HookSetHealth(set)) LOG("player: stand-in health routine hooked");
        using TestLevelFn = int (*)();
        if (auto lv = reinterpret_cast<TestLevelFn>(GetProcAddress(exe, "SurvivalTest_PlayerLevel"))) {
            g_level = lv();
            LOG("player: stand-in level %d", g_level.load());
        }
        FindFireClasses(exe);
        return true;
    }
    g_dataGlobal = inventory::ManagerGlobal();
    if (!g_dataGlobal) {
        LOG("player: the player-data pointer wasn't found (inventory fingerprint); player features are off");
        return false;
    }
    LOG("player: player data pointer at exe+0x%llX", static_cast<unsigned long long>(g_dataGlobal - Base()));
    herolink::Init();  // the second way to the hero, for when the usual link is empty
    FindFireClasses(exe);
    int count = 0;
    bool hooked = false;  // another plugin hooked the routine first
    const uintptr_t fn = sigscan::FindFunction(kSigMaxHealth, &count, &hooked);
    if (hooked) LOG("player: max-health routine is already hooked by another plugin; hooking after it");
    if (count == 1) {
        MH_STATUS st = MH_Initialize();
        if ((st == MH_OK || st == MH_ERROR_ALREADY_INITIALIZED) &&
            MH_CreateHook(reinterpret_cast<void*>(fn), reinterpret_cast<void*>(&DetourStats), reinterpret_cast<void**>(&g_origStats)) == MH_OK &&
            MH_EnableHook(reinterpret_cast<void*>(fn)) == MH_OK) {
            LOG("player: max-health routine at exe+0x%llX hooked (watching only)", static_cast<unsigned long long>(fn - Base()));
        } else {
            g_origStats = nullptr;
            LOG("player: max-health routine could not be hooked");
        }
    } else {
        LOG("player: max-health routine has %d matches (need 1); health not watched", count);
    }
    const uintptr_t lv = sigscan::FindFunction(kSigLevel, &count, &hooked);
    if (hooked) LOG("player: level routine is already hooked by another plugin; hooking after it");
    if (count == 1) {
        MH_STATUS st = MH_Initialize();
        if ((st == MH_OK || st == MH_ERROR_ALREADY_INITIALIZED) &&
            MH_CreateHook(reinterpret_cast<void*>(lv), reinterpret_cast<void*>(&DetourLevel), reinterpret_cast<void**>(&g_origLevel)) == MH_OK &&
            MH_EnableHook(reinterpret_cast<void*>(lv)) == MH_OK)
            LOG("player: level routine at exe+0x%llX hooked (watching only)", static_cast<unsigned long long>(lv - Base()));
        else
            LOG("player: level routine could not be hooked; fast travel uses level 1");
    } else {
        LOG("player: level routine has %d matches (need 1); fast travel uses level 1", count);
    }
    const uintptr_t set = sigscan::FindFunction(kSigSetHealth, &count, &hooked);
    if (hooked) LOG("player: set-health routine is already hooked by another plugin; hooking after it");
    if (count == 1) {
        g_ownerOf = reinterpret_cast<OwnerFn>(CallTarget(set + kOwnerCallAt));
        g_maxOf = reinterpret_cast<MaxFn>(CallTarget(set + kMaxCallAt));
        if (g_ownerOf && g_maxOf && HookSetHealth(set))
            LOG("player: set-health routine at exe+0x%llX hooked", static_cast<unsigned long long>(set - Base()));
        else
            LOG("player: set-health routine could not be hooked; starving health effects are off");
    } else {
        LOG("player: set-health routine has %d matches (need 1); starving health effects are off", count);
    }
    return true;
}

// The character through the usual link (player data + 0x1A50), or 0.
uintptr_t UsualCharacter(uintptr_t data) {
    const uintptr_t handle = ReadPtr(data + kHandleOffset);
    uint32_t flags = 0;
    if (!Read(handle + kHandleFlags, &flags, sizeof flags) || !(flags & kHandleValidBit)) return 0;
    const uintptr_t ch = ReadPtr(handle);
    return Valid(ch) && herolink::Plausible(ch) ? ch : 0;
}

uintptr_t Character() {
    const uintptr_t data = Data();
    if (!data) return 0;
    if (const uintptr_t ch = UsualCharacter(data)) return ch;
    // On some game starts the usual link holds other data: then the game's own way, through the current world.
    return g_test ? 0 : herolink::FromWorld(data, "player");
}

bool g_positionEverFound = false;

bool Position(Vec3& out) {
    const uintptr_t ch = Character();
    if (!ch) return false;
    alignas(16) float m[16];
    if (!g_matrixKnown || g_matrixChar != ch || !ReadMatrix(ch, m)) {
        if (!g_matrixKnown && g_matrixChar == ch && GetTickCount64() - g_lastScan < kRescanMs) return false;
        g_lastScan = GetTickCount64();
        if (g_matrixKnown && g_matrixChar != ch) LOG("player: the character changed (%p -> %p); finding its position again",
                                                     reinterpret_cast<void*>(g_matrixChar), reinterpret_cast<void*>(ch));
        else if (g_matrixKnown) LOG("player: the position matrix stopped looking like one; searching again");
        FindMatrix(ch);
        g_matrixChar = ch;  // don't search the same character every frame when nothing is found
        if (!g_matrixKnown || !ReadMatrix(ch, m)) return false;
    }
    out = {m[12], m[13], m[14]};
    g_positionEverFound = true;
    return true;
}

bool PositionEverFound() { return g_positionEverFound; }

bool Health(int& base, float& max) {
    if (!g_healthKnown.load()) return false;
    base = g_baseHealth.load(std::memory_order_relaxed);
    max = g_maxHealth.load(std::memory_order_relaxed);
    return true;
}

bool HealthAvailable() { return g_origSetHealth != nullptr; }

// A new character (a save was loaded): its health is likely at the same distance as before; check it.
void TryKnownOffset(uintptr_t ch) {
    static uintptr_t tried = 0;  // one try per character
    if (!g_haveHealthOffset.load() || !g_ownerOf || g_healthChar.load() == ch || tried == ch) return;
    tried = ch;
    const uintptr_t guess = ch + static_cast<uintptr_t>(g_healthOffset.load());
    if (Valid(guess) && SafeOwner(guess) == ch) {
        g_health = guess;
        g_healthChar = ch;
        LOG("player: health of the new character found at the same place (character%+lld)", g_healthOffset.load());
    }
}

bool CurrentHealth(int& cur, int& max) {
    const uintptr_t ch = Character();
    if (!ch) return false;
    TryKnownOffset(ch);
    const uintptr_t h = g_health.load();
    if (!h || !g_maxOf || g_healthChar.load() != ch) return false;
    return Read(h + kCurrentHealth, &cur, sizeof cur) && SafeMax(h, max) && max > 0;
}

void SetHealingFactor(float factor) {
    if (!(factor >= 0.0f)) factor = 0.0f;
    g_healingFactor.store(factor, std::memory_order_relaxed);
}

HealthStats TakeHealthStats() {
    HealthStats h;
    h.rose = g_roseCount.exchange(0);
    h.roseHp = g_roseHp.exchange(0);
    h.cut = g_cutCount.exchange(0);
    h.cutHp = g_cutHp.exchange(0);
    return h;
}

int Level() { return g_level.load(); }

bool SetSpeed(float factor) {
    if (!(factor > 0.05f && factor <= 10.0f)) factor = 1.0f;
    const uintptr_t ch = Character();
    const uintptr_t block = ch ? ReadPtr(ch + kTimeScaleBlock) : 0;
    if (!block) return factor == 1.0f;
    if (!g_loggedSpeedBlock) {
        g_loggedSpeedBlock = true;
        float now = 0.0f;
        Read(block + kTimeScale, &now, sizeof now);
        LOG("player: time scale block %p (character+0x%llX), scale now %.2f", reinterpret_cast<void*>(block),
            static_cast<unsigned long long>(kTimeScaleBlock), now);
    }
    if (block != g_speedBlock) {  // a new character: nothing of ours is in it yet
        g_speedBlock = block;
        g_speedWritten = 1.0f;
    }
    float now = 1.0f;
    if (!Read(block + kTimeScale, &now, sizeof now)) return false;
    // Only change the value when it is the normal 1.0 or ours: leave the game's own slow-motion effects alone.
    const bool ours = std::fabs(now - g_speedWritten) < kScaleEps || std::fabs(now - 1.0f) < kScaleEps;
    if (!ours || std::fabs(now - factor) < kScaleEps) return true;
    if (!Write(block + kTimeScale, &factor, sizeof factor)) return false;
    g_speedWritten = factor;
    LOG("player: speed x%.2f", factor);
    return true;
}

bool SetHealthTo(int value) {
    if (!g_origSetHealth || !g_health.load() || g_healthChar.load() != Character()) return false;
    t_ownCall = true;
    const bool ok = SafeSetHealth(g_health.load(), value);
    t_ownCall = false;
    return ok;
}

void RequestKill() { g_killPending = true; }

bool KillPending() { return g_killPending.load(); }

bool KillNow() {
    g_killPending = false;
    return SetHealthTo(kDeadHealth);
}

int Hurt(int amount, int floorHp) {
    int cur = 0, max = 0;
    if (!g_origSetHealth || !CurrentHealth(cur, max)) return -1;
    if (amount <= 0 || cur <= floorHp || cur <= 0) return cur;  // already as low as starving takes you
    int to = cur - amount;
    if (to < floorHp) to = floorHp;
    if (to < 0) to = 0;
    return SetHealthTo(to) ? to : -1;
}

namespace {

// ---- Water -----------------------------------------------------------------------------
// "In water" is kept by the character's FireComponent (a burning character; water puts the fire out). It has two
// FireParticle objects (two points on the body), each holding a small water block: 8 bytes FF, at +0x28 two floats
// 1.0, at +0x34 the float 0.6, and the flag byte at +0x3F (1 = in water). The first particle (lower on the body) is
// in water whenever the character is (knee-deep, swimming, diving), the second only in deeper water. Both 0 on land,
// wet or not, and in puddles.
// The FireComponent sits inside the character, after a part of the character whose size differs from one load to
// the next (0x330 in one session, 0x8D0 in another): so it is found by its vtable, and checked by its owner pointer
// (+0x10 = the character). Each particle points back at its FireComponent (+0x38). Found from memory snapshots of
// the 2026-11-29 swim research (SurvivalSaves\probe*). Survival 0.3.0 scanned only the first 0x2000 bytes of the
// character for the block's shape, and found nothing once that first part had grown (a long play session with
// several loads): the waterskin then never refilled until the game was restarted.
constexpr const char* kFireComponentClass = "FireComponent";
constexpr const char* kFireParticleClass = "FireParticle";
constexpr uintptr_t kFireOwnerAt = 0x10;          // FireComponent + 0x10: the character it belongs to
constexpr uintptr_t kParticleOwnerAt = 0x38;      // FireParticle + 0x38: its FireComponent
constexpr uintptr_t kParticleBlockAt = 0xF0;      // FireParticle + 0xF0: its water block
constexpr size_t kFireScanBytes = 0x10000;        // how far into the character the FireComponent is looked for
constexpr size_t kParticleScanBytes = 0x2000;     // how far after the FireComponent its particles are looked for
constexpr size_t kWaterShapeScanBytes = 0x2000;   // fallback (no vtables): the block's shape in the character
constexpr size_t kWaterChunk = 0x1000;            // memory is read in pieces this size
constexpr size_t kMaxWaterFlags = 4;
constexpr uint64_t kWaterSigFF = ~0ull;
constexpr uintptr_t kWaterSigOnesAt = 0x28;
constexpr uint64_t kWaterSigOnes = 0x3F8000003F800000ull;
constexpr uintptr_t kWaterSigPointSixAt = 0x34;
constexpr uint32_t kWaterSigPointSix = 0x3F19999Au;
constexpr uintptr_t kWaterFlagAt = 0x3F;
constexpr size_t kWaterBlockBytes = kWaterFlagAt + 1;

uintptr_t g_fireVt = 0, g_particleVt = 0;  // 0 = not found: the shape scan is used instead

// Where the water flags of the last character were found (offsets from the character). Checked again on every use,
// searched again when the check fails or the character changed.
std::mutex g_waterMutex;
uintptr_t g_waterChar = 0;
uintptr_t g_fireAt = 0;          // the FireComponent's offset (0 = found by shape, or not at all)
std::vector<uintptr_t> g_waterFlags;
uintptr_t g_waterLoggedChar = 0; // the character the search result was last written to the log for

bool IsWaterBlock(const uint8_t* b) {
    uint64_t ff, ones;
    uint32_t six;
    std::memcpy(&ff, b, 8);
    std::memcpy(&ones, b + kWaterSigOnesAt, 8);
    std::memcpy(&six, b + kWaterSigPointSixAt, 4);
    return ff == kWaterSigFF && ones == kWaterSigOnes && six == kWaterSigPointSix && b[kWaterFlagAt] <= 1;
}

// The first `want` bytes of the character (fewer if its memory ends sooner).
std::vector<uint8_t> ReadCharacter(uintptr_t ch, size_t want) {
    std::vector<uint8_t> buf(want);
    size_t got = 0;
    while (got < want && Read(ch + got, &buf[got], kWaterChunk)) got += kWaterChunk;
    buf.resize(got);
    return buf;
}

uint64_t Qword(const std::vector<uint8_t>& b, size_t at) {
    uint64_t v = 0;
    if (at + 8 <= b.size()) std::memcpy(&v, &b[at], 8);
    return v;
}

// Through the FireComponent: the flag offsets in body order (lower point first). Writes the component's offset.
std::vector<uintptr_t> FindFireFlags(uintptr_t ch, uintptr_t& fireAt) {
    std::vector<uintptr_t> out;
    fireAt = 0;
    const std::vector<uint8_t> b = ReadCharacter(ch, kFireScanBytes);
    for (size_t o = 0; o + 8 <= b.size(); o += 8)
        if (Qword(b, o) == g_fireVt && Qword(b, o + kFireOwnerAt) == ch) {
            fireAt = o;
            break;
        }
    if (!fireAt) return out;
    const uint64_t fireAddr = ch + fireAt;
    const size_t end = (std::min)(b.size(), fireAt + kParticleScanBytes);
    for (size_t p = fireAt + 8; p + kParticleBlockAt + kWaterBlockBytes <= end && out.size() < kMaxWaterFlags; p += 8)
        if (Qword(b, p) == g_particleVt && Qword(b, p + kParticleOwnerAt) == fireAddr && IsWaterBlock(&b[p + kParticleBlockAt]))
            out.push_back(p + kParticleBlockAt + kWaterFlagAt);
    return out;
}

// Fallback without the vtables (the stand-in without its fire classes, or a game version where they moved): the
// block's shape in the first part of the character (0.3.0's way).
std::vector<uintptr_t> FindShapeFlags(uintptr_t ch) {
    std::vector<uintptr_t> out;
    const std::vector<uint8_t> b = ReadCharacter(ch, kWaterShapeScanBytes);
    for (size_t o = 0; o + kWaterBlockBytes <= b.size() && out.size() < kMaxWaterFlags; o += 8)
        if (IsWaterBlock(&b[o])) out.push_back(o + kWaterFlagAt);
    return out;
}

// Still the same blocks? (The character may have been rebuilt at the same address.)
bool StillWaterFlags(uintptr_t ch) {
    if (g_waterFlags.empty()) return false;
    if (g_fireAt) {
        uint64_t vt = 0, owner = 0;
        if (!Read(ch + g_fireAt, &vt, 8) || !Read(ch + g_fireAt + kFireOwnerAt, &owner, 8) || vt != g_fireVt || owner != ch) return false;
    }
    for (uintptr_t f : g_waterFlags) {
        uint8_t b[kWaterBlockBytes];
        if (!Read(ch + f - kWaterFlagAt, b, sizeof b) || !IsWaterBlock(b)) return false;
    }
    return true;
}

// The flag offsets of the water blocks in the character now (empty = not found). Caller holds g_waterMutex.
const std::vector<uintptr_t>& WaterFlags(uintptr_t ch) {
    if (ch == g_waterChar && StillWaterFlags(ch)) return g_waterFlags;
    g_waterChar = ch;
    g_fireAt = 0;
    g_waterFlags.clear();
    if (g_fireVt && g_particleVt) g_waterFlags = FindFireFlags(ch, g_fireAt);
    const bool byFire = !g_waterFlags.empty();
    if (!byFire) g_waterFlags = FindShapeFlags(ch);
    if (ch != g_waterLoggedChar) {  // once per character: where the flags are, or why not
        g_waterLoggedChar = ch;
        std::string at;
        for (uintptr_t f : g_waterFlags) {
            char b[24];
            std::snprintf(b, sizeof b, "%s+0x%llX", at.empty() ? "" : ", ", static_cast<unsigned long long>(f));
            at += b;
        }
        if (byFire)
            LOG("player: water flags at character %s (its FireComponent at +0x%llX)", at.c_str(), static_cast<unsigned long long>(g_fireAt));
        else if (!g_waterFlags.empty())
            LOG("player: water flags at character %s (found by their shape)", at.c_str());
        else if (g_fireVt && g_particleVt)
            LOG("player: no water flags in the character (FireComponent %s within 0x%llX bytes)", g_fireAt ? "found, but not its particles" : "not found",
                static_cast<unsigned long long>(kFireScanBytes));
        else
            LOG("player: no water flags in the character (shape scan of 0x%llX bytes)", static_cast<unsigned long long>(kWaterShapeScanBytes));
    }
    return g_waterFlags;
}

void FindFireClasses(HMODULE exe) {
    using TestFireFn = void (*)(uintptr_t* component, uintptr_t* particle);
    if (auto test = reinterpret_cast<TestFireFn>(GetProcAddress(exe, "SurvivalTest_FireClasses"))) {
        test(&g_fireVt, &g_particleVt);
        LOG("player: stand-in fire classes (water state through the FireComponent)");
        return;
    }
    if (g_test) {
        LOG("player: the stand-in has no fire classes; water state by the blocks' shape");
        return;
    }
    int fns = 0, vts = 0;
    g_fireVt = sigscan::FindVtable(kFireComponentClass, &fns, &vts);
    if (!g_fireVt) LOG("player: %s vtable not found (type functions %d, vtables %d)", kFireComponentClass, fns, vts);
    g_particleVt = sigscan::FindVtable(kFireParticleClass, &fns, &vts);
    if (!g_particleVt) LOG("player: %s vtable not found (type functions %d, vtables %d)", kFireParticleClass, fns, vts);
    if (g_fireVt && g_particleVt)
        LOG("player: water state through %s (vtable exe+0x%llX) and %s (exe+0x%llX)", kFireComponentClass,
            static_cast<unsigned long long>(g_fireVt - Base()), kFireParticleClass, static_cast<unsigned long long>(g_particleVt - Base()));
    else
        LOG("player: water state by the blocks' shape in the first 0x%llX bytes of the character (may miss them)",
            static_cast<unsigned long long>(kWaterShapeScanBytes));
}

}  // namespace

Water WaterState() {
    const uintptr_t ch = Character();
    if (!ch) return Water::Unknown;
    std::lock_guard<std::mutex> lock(g_waterMutex);
    const std::vector<uintptr_t>& flags = WaterFlags(ch);
    if (flags.empty()) return Water::Unknown;
    uint8_t any = 0, deep = 0;
    for (size_t i = 0; i < flags.size(); ++i) {
        uint8_t v = 0;
        Read(ch + flags[i], &v, 1);
        any |= v;
        if (i > 0) deep |= v;
    }
    if (!any) return Water::Land;
    // Two blocks and only the first set: shallow water (knee-deep); otherwise swimming or diving.
    if (flags.size() >= 2 && !deep) return Water::Wading;
    return Water::Swimming;
}

std::string WaterDebug() {
    const uintptr_t ch = Character();
    if (!ch) return "no character";
    std::lock_guard<std::mutex> lock(g_waterMutex);
    std::string s;
    for (uintptr_t f : WaterFlags(ch)) {
        uint8_t v = 0;
        Read(ch + f, &v, 1);
        char b[32];
        std::snprintf(b, sizeof b, "%s+0x%llX=%u", s.empty() ? "" : " ", static_cast<unsigned long long>(f), v);
        s += b;
    }
    return s.empty() ? "no water block found" : "water flags " + s;
}

bool DumpProbe(const wchar_t* path) {
    constexpr size_t kMain = 0x1000, kSub = 0x200, kData = 0x2000, kChunk = 0x100;
    const uintptr_t ch = Character();
    if (!ch) return false;
    std::vector<uint8_t> buf(kMain + (kMain / 8) * kSub + kData, 0);
    for (size_t off = 0; off < kMain; off += kChunk) Read(ch + off, &buf[off], kChunk);
    for (size_t i = 0; i < kMain / 8; ++i) {
        uintptr_t p = 0;
        std::memcpy(&p, &buf[i * 8], 8);
        if (Valid(p) && (p & 7) == 0)
            for (size_t off = 0; off < kSub; off += kChunk) Read(p + off, &buf[kMain + i * kSub + off], kChunk);
    }
    const uintptr_t data = Data();
    for (size_t off = 0; off < kData; off += kChunk) Read(data + off, &buf[kMain + (kMain / 8) * kSub + off], kChunk);
    FILE* f = nullptr;
    if (_wfopen_s(&f, path, L"wb") != 0 || !f) return false;
    std::fwrite(buf.data(), 1, buf.size(), f);
    std::fclose(f);
    return true;
}

void LogState(const char* why) {
    if (!g_dataGlobal) return;
    const uintptr_t data = Data();
    const uintptr_t ch = Character();
    char pos[64] = "unknown";
    Vec3 p{};
    if (Position(p)) std::snprintf(pos, sizeof pos, "(%.1f, %.1f, %.1f)", p.x, p.y, p.z);
    char hp[96] = "not computed yet";
    int base = 0;
    float max = 0.0f;
    if (Health(base, max)) std::snprintf(hp, sizeof hp, "base %d, max %.0f", base, max);
    int cur = 0, top = 0;
    if (CurrentHealth(cur, top)) std::snprintf(hp + std::strlen(hp), sizeof hp - std::strlen(hp), ", now %d/%d", cur, top);
    LOG("player (%s): data %p, character %p (usual link %p, current world's record %p), position %s, health %s", why,
        reinterpret_cast<void*>(data), reinterpret_cast<void*>(ch), reinterpret_cast<void*>(data ? UsualCharacter(data) : 0),
        reinterpret_cast<void*>(data && !g_test ? herolink::Peek(data) : 0), pos, hp);
}

}  // namespace player
