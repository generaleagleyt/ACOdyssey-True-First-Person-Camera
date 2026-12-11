#include "dialoguelight.h"

#include <windows.h>

#include <MinHook.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "common.h"
#include "log.h"
#include "sigscan.h"
#include "startup.h"

namespace dialoguelight {
namespace {

// exe+0x2B719A0 (Steam 1.5.6): its prologue and first reads (lighting +0xB8, wanted +0x08). 1 match.
const char* kSigSync =
    "48 89 5C 24 20 55 56 57 41 54 41 55 41 56 41 57 48 8D 6C 24 D9 48 81 EC 00 01 00 00 48 8B 05 ?? ?? ?? ?? 48 33 "
    "C4 48 89 45 1F 44 8B A9 B8 00 00 00 48 8D 45 0B 45 8B 78 08";
constexpr uintptr_t kKeys = 0xB0, kKeyCount = 0xB8;  // lighting: the lit rigs' keys
constexpr uintptr_t kKeyHandle = 0x50, kKeyId = 0x58;  // a key / a wanted item: what they match on
constexpr unsigned kMaxRigs = 32;                     // more = a misread: left alone
constexpr unsigned kLogLinesMax = 300;

struct List {  // the game's array header: items, count << 17 (low bits: the game's own flags)
    uintptr_t* items;
    uint32_t word;
    uint32_t pad;
};
using SyncFn = uintptr_t (*)(uintptr_t, uintptr_t, List*, uintptr_t);
SyncFn g_orig = nullptr;
std::atomic<bool> g_keep{false};
std::atomic<unsigned> g_calls{0}, g_kept{0}, g_lines{0};
thread_local uintptr_t t_items[2 * kMaxRigs];
thread_local List t_list;
// What was logged last (one lighting object at a time is enough for the log)
std::atomic<uintptr_t> g_lastLighting{0};
std::atomic<uint64_t> g_lastSig{0};

struct Key {
    uintptr_t handle = 0;
    uint32_t id = 0;
};
bool ReadKey(uintptr_t p, Key& k) {
    return hc::Valid(p) && hc::Read(p + kKeyHandle, &k.handle, 8) && hc::Read(p + kKeyId, &k.id, 4);
}
// The items of a {items, count << 17} array, or -1 if unreadable / too many
int ReadItems(uintptr_t header, uintptr_t* out) {
    uintptr_t items = 0;
    uint32_t word = 0;
    if (!hc::Read(header, &items, 8) || !hc::Read(header + 8, &word, 4)) return -1;
    const unsigned n = word >> 17;
    if (n == 0) return 0;
    if (n > kMaxRigs || !hc::Read(items, out, 8ull * n)) return -1;
    return static_cast<int>(n);
}
void Ids(const uintptr_t* items, int n, char* out, size_t size) {
    size_t len = 0;
    out[0] = 0;
    for (int i = 0; i < n && len + 12 < size; ++i) {
        Key k;
        len += ReadKey(items[i], k) ? std::snprintf(out + len, size - len, "%s%08X", i ? " " : "", k.id)
                                    : std::snprintf(out + len, size - len, "%s?", i ? " " : "");
    }
    if (!n) std::snprintf(out, size, "none");
}

uintptr_t Hook(uintptr_t lighting, uintptr_t owner, List* wanted, uintptr_t r9) {
    g_calls.fetch_add(1, std::memory_order_relaxed);
    uintptr_t want[kMaxRigs], lit[kMaxRigs];
    const int nw = ReadItems(reinterpret_cast<uintptr_t>(wanted), want);
    const int nl = ReadItems(lighting + kKeys, lit);
    if (nw < 0 || nl < 0) return g_orig(lighting, owner, wanted, r9);
    // The lit rigs the game no longer wants (it would tear them down)
    int extra = 0;
    uintptr_t extras[kMaxRigs];
    for (int i = 0; i < nl; ++i) {
        Key a;
        if (!ReadKey(lit[i], a)) continue;
        bool found = false;
        for (int j = 0; j < nw && !found; ++j) {
            Key b;
            found = ReadKey(want[j], b) && a.id == b.id && a.handle == b.handle;
        }
        if (!found) extras[extra++] = lit[i];
    }
    const bool keep = g_keep.load(std::memory_order_relaxed) && extra > 0;
    // The log: when what the game wants or what is lit changes
    // (by the rigs' ids: the game builds its wanted list afresh every frame, new items each time)
    uint64_t sig = static_cast<uint64_t>(nw) << 56 ^ static_cast<uint64_t>(nl) << 48 ^ (keep ? 1ull << 40 : 0);
    for (int i = 0; i < nw; ++i) {
        Key k;
        sig = sig * 31 + (ReadKey(want[i], k) ? k.id : 0xFFFF);
    }
    for (int i = 0; i < nl; ++i) {
        Key k;
        sig = sig * 37 + (ReadKey(lit[i], k) ? k.id : 0xFFFF);
    }
    const bool newLighting = g_lastLighting.exchange(lighting) != lighting;
    const bool newSig = g_lastSig.exchange(sig) != sig;
    if ((newLighting || newSig) && g_lines.fetch_add(1, std::memory_order_relaxed) < kLogLinesMax) {
        char w[200], l[200];
        Ids(want, nw, w, sizeof w), Ids(lit, nl, l, sizeof l);
        LOG("dialogue light: the game wants rig(s) %s, lit now %s%s (lighting %p)", w, l,
            keep ? " - the ones no longer wanted stay lit (a first-person dialogue)"
                 : extra ? " - the ones no longer wanted go out" : "",
            reinterpret_cast<void*>(lighting));
    }
    if (!keep) return g_orig(lighting, owner, wanted, r9);
    for (int i = 0; i < nw; ++i) t_items[i] = want[i];
    for (int i = 0; i < extra; ++i) t_items[nw + i] = extras[i];
    t_list.items = t_items;
    t_list.word = static_cast<uint32_t>(nw + extra) << 17;
    t_list.pad = 0;
    g_kept.fetch_add(static_cast<unsigned>(extra), std::memory_order_relaxed);
    return g_orig(lighting, owner, &t_list, r9);
}

// ---- Each rig's light, every frame -------------------------------------------------------------------------------
// exe+0x2B7B5E0 (owner, on, snap, force, ?, frame, item, key, rig instance): places the rig's lights by the shot's
// frame (Place = exe+0x2B751E0: the item's offset through the frame's matrix) and sets their brightness (Bright =
// exe+0x2B708E0: every light's target +0x40), the game's brightness when the rig is on, 0 when off. This is the light
// coming and going with the speaker. While keeping: a rig the game puts out goes back to where and how bright it was
// the last time the game had it on (its frame copied then).
const char* kSigRig =
    "48 89 4C 24 08 53 55 41 54 41 55 41 56 48 83 EC 20 48 8B AC 24 90 00 00 00 45 0F B6 F1 45 0F B6 E0 44 0F B6 EA "
    "48 85 ED 0F 84 ?? ?? ?? ?? 48 8B 9C 24 80 00 00 00 48 89 74 24 58";
constexpr uintptr_t kRigPlaceCall = 0x124, kRigBrightJump = 0x15D;  // in it: call Place, jmp Bright
constexpr uintptr_t kInstLights = 0x18, kInstLightCount = 0x20, kLightTarget = 0x40;
constexpr size_t kFrameSize = 0x90;  // the shot's frame (flags, matrix +0x10..+0x4F, +0x60.., +0x8C): plain numbers
constexpr int kSlots = 32;

using RigFn = void (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
using PlaceFn = bool (*)(uintptr_t inst, uintptr_t frame, uintptr_t item);
using BrightFn = void (*)(uintptr_t inst, float value, bool snap);
RigFn g_rigOrig = nullptr;
PlaceFn g_place = nullptr;
BrightFn g_bright = nullptr;
struct Slot {
    uintptr_t inst = 0;
    uint32_t id = 0;
    bool lit = false;    // the game has had it on in this dialogue
    bool kept = false;   // put back on by us (log changes only)
    bool on = false;     // the game's own last say (log)
    float bright = 0;
    uint8_t frame[kFrameSize];
};
SRWLOCK g_slotLock = SRWLOCK_INIT;
Slot g_slots[kSlots];
bool g_slotsUsed = false;
std::atomic<unsigned> g_rigCalls{0}, g_rigKept{0}, g_rigLines{0};
std::atomic<float> g_refCam[3], g_refFeet[3];

// The first light's target brightness, or -1
float Target(uintptr_t inst) {
    uintptr_t arr = 0, light = 0;
    uint32_t word = 0;
    float v = -1;
    if (!hc::Read(inst + kInstLights, &arr, 8) || !hc::Read(inst + kInstLightCount, &word, 4) || (word >> 17) == 0 ||
        !hc::Read(arr, &light, 8) || !hc::Read(light + kLightTarget, &v, 4))
        return -1;
    return v;
}
bool HandleLive(uintptr_t item) {  // the rig's settings still there (what the game checks before placing)
    uintptr_t h = 0, obj = 0, word = 0;
    if (!hc::Read(item + kKeyHandle, &h, 8) || !hc::Valid(h) || !hc::Read(h, &obj, 8) || !hc::Read(h + 8, &word, 8))
        return false;
    return (static_cast<int64_t>(word << 32) >> 63 & obj) != 0;
}
void LogRig(const char* what, uint32_t id, const uint8_t* frame) {
    if (g_rigLines.fetch_add(1, std::memory_order_relaxed) >= kLogLinesMax) return;
    float o[3];
    std::memcpy(o, frame + 0x40, sizeof o);
    float dc = 0, df = 0;
    for (int i = 0; i < 3; ++i) {
        const float c = o[i] - g_refCam[i].load(std::memory_order_relaxed), f = o[i] - g_refFeet[i].load(std::memory_order_relaxed);
        dc += c * c, df += f * f;
    }
    LOG("dialogue light: rig %08X %s (the shot's frame at %.1f %.1f %.1f: %.1f m from the game's camera, %.1f m from "
        "the player's feet)", id, what, o[0], o[1], o[2], std::sqrt(dc), std::sqrt(df));
}

void RigHook(uintptr_t owner, uintptr_t on, uintptr_t snap, uintptr_t force, uintptr_t a5, uintptr_t frame,
             uintptr_t item, uintptr_t key, uintptr_t inst) {
    g_rigOrig(owner, on, snap, force, a5, frame, item, key, inst);
    g_rigCalls.fetch_add(1, std::memory_order_relaxed);
    const bool keep = g_keep.load(std::memory_order_relaxed);
    AcquireSRWLockExclusive(&g_slotLock);
    if (!keep) {
        if (g_slotsUsed) {
            for (Slot& s : g_slots) s = Slot{};
            g_slotsUsed = false;
        }
        ReleaseSRWLockExclusive(&g_slotLock);
        return;
    }
    Key k;
    const float target = inst ? Target(inst) : -1;
    if (!inst || target < 0 || !ReadKey(key, k)) {
        ReleaseSRWLockExclusive(&g_slotLock);
        return;
    }
    Slot* s = nullptr;
    for (Slot& x : g_slots)
        if (x.inst == inst && x.id == k.id) s = &x;
    if (!s)
        for (Slot& x : g_slots)
            if (!x.inst) {
                s = &x, s->inst = inst, s->id = k.id, g_slotsUsed = true;
                break;
            }
    if (!s) {
        ReleaseSRWLockExclusive(&g_slotLock);
        return;
    }
    if (target > 0) {  // the game has it on: remember where and how bright
        if (hc::Read(frame, s->frame, kFrameSize)) s->lit = true, s->bright = target;
        if (!s->on || s->kept) LogRig("on (the game's)", k.id, s->frame);
        s->on = true, s->kept = false;
    } else {
        if (s->on) {
            uint8_t now[kFrameSize] = {};
            hc::Read(frame, now, kFrameSize);
            LogRig(s->lit ? "put out by the game - put back where it was lit (a first-person dialogue)"
                          : "out (the game's; never lit in this dialogue)", k.id, now);
        }
        s->on = false;
        if (s->lit && HandleLive(item)) {
            alignas(16) uint8_t f[kFrameSize];  // (Place reads it with aligned SSE loads)
            std::memcpy(f, s->frame, kFrameSize);
            g_place(inst, reinterpret_cast<uintptr_t>(f), item);
            g_bright(inst, s->bright, false);
            s->kept = true;
            g_rigKept.fetch_add(1, std::memory_order_relaxed);
        }
    }
    ReleaseSRWLockExclusive(&g_slotLock);
}

uintptr_t Rel32(uintptr_t at) {  // the target of an E8/E9 rel32 at `at`
    int32_t rel = 0;
    std::memcpy(&rel, reinterpret_cast<const void*>(at + 1), 4);
    return at + 5 + rel;
}

bool InitRig() {
    int count = 0;
    const uintptr_t at = sigscan::Find(kSigRig, &count);
    const uint8_t* b = reinterpret_cast<const uint8_t*>(at);
    if (count != 1 || b[kRigPlaceCall] != 0xE8 || b[kRigBrightJump] != 0xE9) {
        LOG("dialogue light: the game's per-rig light routine has %d matches (need 1, with its two calls): the speaker "
            "light still goes out when someone else speaks", count);
        return false;
    }
    g_place = reinterpret_cast<PlaceFn>(Rel32(at + kRigPlaceCall));
    g_bright = reinterpret_cast<BrightFn>(Rel32(at + kRigBrightJump));
    if (MH_CreateHook(reinterpret_cast<void*>(at), reinterpret_cast<void*>(&RigHook), reinterpret_cast<void**>(&g_rigOrig)) != MH_OK ||
        MH_EnableHook(reinterpret_cast<void*>(at)) != MH_OK) {
        LOG("dialogue light: could not hook the per-rig light routine at exe+0x%llX",
            static_cast<unsigned long long>(at - hc::ExeBase()));
        return false;
    }
    LOG("dialogue light: hooked the game's per-rig light routine at exe+0x%llX (places at exe+0x%llX, brightness at "
        "exe+0x%llX): a speaker's light stays where it was lit until the dialogue is over",
        static_cast<unsigned long long>(at - hc::ExeBase()),
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(g_place) - hc::ExeBase()),
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(g_bright) - hc::ExeBase()));
    return true;
}

}  // namespace

void SetRefs(const float cam[3], const float feet[3]) {
    for (int i = 0; i < 3; ++i)
        g_refCam[i].store(cam[i], std::memory_order_relaxed), g_refFeet[i].store(feet[i], std::memory_order_relaxed);
}

bool Init() {
    int count = 0;
    const uintptr_t at = sigscan::Find(kSigSync, &count);
    if (count != 1) {
        LOG("dialogue light: the game's light-rig routine has %d matches (need 1): its speaker light is left as it is",
            count);
        return false;
    }
    startup::HookSetupLock lock;
    const MH_STATUS init = MH_Initialize();
    if ((init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) ||
        MH_CreateHook(reinterpret_cast<void*>(at), reinterpret_cast<void*>(&Hook), reinterpret_cast<void**>(&g_orig)) != MH_OK ||
        MH_EnableHook(reinterpret_cast<void*>(at)) != MH_OK) {
        LOG("dialogue light: could not hook the light-rig routine at exe+0x%llX: its speaker light is left as it is",
            static_cast<unsigned long long>(at - hc::ExeBase()));
        return false;
    }
    LOG("dialogue light: hooked the game's light-rig routine at exe+0x%llX (in first-person dialogues no rig is taken "
        "down until the dialogue is over)", static_cast<unsigned long long>(at - hc::ExeBase()));
    InitRig();
    return true;
}

void SetKeep(bool keep) { g_keep.store(keep, std::memory_order_relaxed); }

void TakeCounts(unsigned& calls, unsigned& kept, unsigned& rigCalls, unsigned& rigKept) {
    calls = g_calls.exchange(0), kept = g_kept.exchange(0);
    rigCalls = g_rigCalls.exchange(0), rigKept = g_rigKept.exchange(0);
}

}  // namespace dialoguelight
