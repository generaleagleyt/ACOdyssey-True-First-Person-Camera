#include "herolink.h"

#include <windows.h>

#include <atomic>
#include <cstring>

#include "log.h"
#include "sigscan.h"

namespace herolink {

// The current-world routine (exe+0x18E1460 on 1.5.6), up to `mov rcx,[rax+130h]`:
//   +0x04  mov rcx,[rip+x]      the world manager          (0 = no world: answer 0)
//   +0x14  cmp qword [rip+x],0  the world-transition manager (0 = ask the world manager)
//   +0x28  mov rcx,[rip+x]      the object with the transition flag's bit number at +0x56
const char* const kSigCurrentWorld =
    "48 83 EC 28 48 8B 0D ?? ?? ?? ?? 48 85 C9 0F 84 ?? ?? ?? ?? 48 83 3D ?? ?? ?? ?? 00 48 89 5C 24 20 74 ?? "
    "E8 ?? ?? ?? ?? 48 8B 0D ?? ?? ?? ?? 48 8B D8 0F B7 51 56 48 8B 88 30 01 00 00";

namespace {

constexpr size_t kAtWorlds = 0x04, kAtTransition = 0x14, kAtFlagIndex = 0x28;
constexpr size_t kMovLength = 7, kCmpLength = 8, kDispAt = 3;

// The world-transition manager.
constexpr uintptr_t kTransitionFlags = 0x130;  // pointer to a bit set
constexpr uintptr_t kFlagIndexWord = 0x56;     // in the flag-index object: the bit number (word)
constexpr uintptr_t kCurrentWorld = 0x160;     // handle: the current world
constexpr uintptr_t kTransitionTarget = 0x178; // handle: used while the flag is set, if loaded and its +0x28 byte is 0
constexpr uintptr_t kTargetBusy = 0x28;
// The world manager.
constexpr uintptr_t kWorldList = 0xB0, kWorldCount = 0xB8;      // list of world handles; dword >> 17 = count
constexpr uintptr_t kSkipList = 0xBC, kSkipCount = 0xC4;        // worlds left out (not 8-aligned, as in the game)
constexpr uintptr_t kFallbackWorld = 0xD0;                      // a world pointer when no listed one fits
constexpr uintptr_t kWorldSuspended = 0x1788;                   // in a world: a count above 0 = not this one
constexpr uint32_t kNoSkipBelow = 0x20000;                      // the game's own test (count 0 in the top bits)
// The player data's per-world records.
constexpr uintptr_t kRecords = 0x440, kRecordCount = 0x448;
constexpr uintptr_t kRecordSize = 0x28, kRecordWorld = 0x00, kRecordCharacter = 0x10;
// Lists: dword >> 17 = count (the game packs a flag into the low bits).
constexpr int kCountShift = 17;
constexpr uint32_t kMaxCount = 64;  // more is not a list
// Handles: [handle] = object, valid while bit 31 of the dword at handle+8 is set (the game's own check).
constexpr uintptr_t kHandleFlags = 8;
constexpr uint32_t kHandleValidBit = 0x80000000u;
constexpr uintptr_t kUsualLink = 0x1A50;  // the player data's usual link to the hero (for the log only)

bool Valid(uintptr_t p) { return p > 0x10000 && p < 0x7FFFFFFFFFFFull; }

struct Reader {
    ReadFn read;
    template <class T>
    T Get(uintptr_t at) const {
        T v{};
        if (!Valid(at) || !read(at, &v, sizeof v)) return T{};
        return v;
    }
    uintptr_t Ptr(uintptr_t at) const { return Get<uintptr_t>(at); }
    uint32_t Count(uintptr_t at) const {
        const uint32_t n = Get<uint32_t>(at) >> kCountShift;
        return n <= kMaxCount ? n : 0;
    }
    // The object a handle stands for, or 0 (the game's `shl 20h; sar 3Fh; and [h]`).
    uintptr_t Object(uintptr_t handle) const {
        if (!Valid(handle)) return 0;
        const uint32_t flags = Get<uint32_t>(handle + kHandleFlags);
        if (!(flags & kHandleValidBit)) return 0;
        const uintptr_t o = Ptr(handle);
        return Valid(o) ? o : 0;
    }
};

// The world manager's answer (exe+0x18E1500 on 1.5.6): its first listed world not suspended and not left out,
// else its fallback world unless that one is left out.
bool LeftOut(const Reader& r, uintptr_t mgr, uintptr_t world) {
    if (r.Get<uint32_t>(mgr + kSkipCount) < kNoSkipBelow) return false;
    const uint32_t n = r.Count(mgr + kSkipCount);
    const uintptr_t list = r.Ptr(mgr + kSkipList);
    for (uint32_t i = 0; i < n; ++i)
        if (r.Object(r.Ptr(list + 8 * i)) == world) return true;
    return false;
}

uintptr_t ManagerWorld(const Reader& r, uintptr_t mgr) {
    const uint32_t n = r.Count(mgr + kWorldCount);
    const uintptr_t list = r.Ptr(mgr + kWorldList);
    for (uint32_t i = 0; i < n; ++i) {
        const uintptr_t w = r.Object(r.Ptr(list + 8 * i));
        if (!w || r.Get<int32_t>(w + kWorldSuspended) > 0) continue;
        if (!LeftOut(r, mgr, w)) return w;
    }
    const uintptr_t w = r.Ptr(mgr + kFallbackWorld);
    return Valid(w) && !LeftOut(r, mgr, w) ? w : 0;
}

uintptr_t CurrentWorld(const Reader& r, const Globals& g) {
    const uintptr_t mgr = r.Ptr(g.worlds);
    if (!Valid(mgr)) return 0;
    const uintptr_t tm = r.Ptr(g.transition);
    if (!Valid(tm)) return ManagerWorld(r, mgr);
    const uint16_t bit = r.Get<uint16_t>(r.Ptr(g.flagIndex) + kFlagIndexWord);
    const uint32_t word = r.Get<uint32_t>(r.Ptr(tm + kTransitionFlags) + 4 * (bit >> 5));
    if (!(word & (1u << (bit & 31)))) return r.Object(r.Ptr(tm + kCurrentWorld));
    const uintptr_t target = r.Object(r.Ptr(tm + kTransitionTarget));
    if (target && r.Get<uint8_t>(target + kTargetBusy) == 0) return r.Object(r.Ptr(tm + kCurrentWorld));
    return ManagerWorld(r, mgr);
}

int32_t Disp(const uint8_t* p) {
    int32_t d;
    std::memcpy(&d, p, sizeof d);
    return d;
}

// Guarded reads in this process (plain data only, so structured exception handling can be used).
bool ReadHere(uintptr_t at, void* out, size_t n) {
    __try {
        std::memcpy(out, reinterpret_cast<const void*>(at), n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

Globals g_globals;
bool g_ready = false;
uintptr_t g_exe = 0, g_exeEnd = 0;  // the game's exe image
std::atomic<uintptr_t> g_lastAnswer{~uintptr_t(0)};

}  // namespace

bool Decode(const uint8_t* code, size_t n, uintptr_t at, Globals& out) {
    if (n < kSigBytes) return false;
    const uint8_t* w = code + kAtWorlds;
    const uint8_t* t = code + kAtTransition;
    const uint8_t* f = code + kAtFlagIndex;
    if (!(w[0] == 0x48 && w[1] == 0x8B && w[2] == 0x0D) || !(t[0] == 0x48 && t[1] == 0x83 && t[2] == 0x3D && t[7] == 0) ||
        !(f[0] == 0x48 && f[1] == 0x8B && f[2] == 0x0D))
        return false;
    out.worlds = at + kAtWorlds + kMovLength + Disp(w + kDispAt);
    out.transition = at + kAtTransition + kCmpLength + Disp(t + kDispAt);
    out.flagIndex = at + kAtFlagIndex + kMovLength + Disp(f + kDispAt);
    return true;
}

Found Find(ReadFn read, const Globals& g, uintptr_t playerData) {
    const Reader r{read};
    Found f;
    if (!Valid(playerData)) return f;
    f.world = CurrentWorld(r, g);
    const uint32_t n = r.Count(playerData + kRecordCount);
    const uintptr_t records = r.Ptr(playerData + kRecords);
    f.records = static_cast<int>(n);
    if (!f.world) return f;
    for (uint32_t i = 0; i < n; ++i) {
        const uintptr_t rec = records + kRecordSize * i;
        if (r.Object(r.Ptr(rec + kRecordWorld)) != f.world) continue;
        f.character = r.Object(r.Ptr(rec + kRecordCharacter));
        break;
    }
    return f;
}

bool Init() {
    if (g_ready) return true;
    int count = 0;
    const uintptr_t at = sigscan::Find(kSigCurrentWorld, &count);
    if (!at || count != 1) {
        LOG("herolink: the game's current-world routine was %s (%d matches): the second way to the hero is off",
            count ? "found more than once" : "not found", count);
        return false;
    }
    uint8_t code[kSigBytes];
    if (!ReadHere(at, code, sizeof code) || !Decode(code, sizeof code, at, g_globals)) {
        LOG("herolink: the current-world routine at %p has unexpected instructions: the second way to the hero is off",
            reinterpret_cast<void*>(at));
        return false;
    }
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    g_exe = base;
    g_exeEnd = base + nt->OptionalHeader.SizeOfImage;
    LOG("herolink: current-world routine at exe+0x%llX (world manager exe+0x%llX, transition manager exe+0x%llX, flag "
        "exe+0x%llX)",
        static_cast<unsigned long long>(at - base), static_cast<unsigned long long>(g_globals.worlds - base),
        static_cast<unsigned long long>(g_globals.transition - base), static_cast<unsigned long long>(g_globals.flagIndex - base));
    g_ready = true;
    return true;
}

bool Available() { return g_ready; }

bool Plausible(uintptr_t character) { return !g_ready || character < g_exe || character >= g_exeEnd; }

uintptr_t Peek(uintptr_t playerData) { return g_ready ? Find(&ReadHere, g_globals, playerData).character : 0; }

uintptr_t FromWorld(uintptr_t playerData, const char* who) {
    if (!g_ready) return 0;
    const Found f = Find(&ReadHere, g_globals, playerData);
    if (g_lastAnswer.exchange(f.character) != f.character) {
        uintptr_t usual = 0;
        ReadHere(playerData + kUsualLink, &usual, sizeof usual);
        if (f.character)
            LOG("%s: the usual link to the hero is empty or not a character (player data %p, +0x1A50 holds %p); found the "
                "hero through the current world's player record instead: character %p (world %p, %d record(s))",
                who, reinterpret_cast<void*>(playerData), reinterpret_cast<void*>(usual), reinterpret_cast<void*>(f.character),
                reinterpret_cast<void*>(f.world), f.records);
        else
            LOG("%s: no hero through the current world's player record either (world %p, %d record(s))", who,
                reinterpret_cast<void*>(f.world), f.records);
    }
    return f.character;
}

}  // namespace herolink
