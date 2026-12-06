#include "gameevents.h"

#include <MinHook.h>
#include <intrin.h>

#include <array>
#include <cstdio>
#include <mutex>
#include <utility>

#include "log.h"
#include "sigscan.h"

namespace gameevents {
namespace {

// ---- Tuning ------------------------------------------------------------------
constexpr ULONGLONG kMergeMs = 250;   // same event again within this = the same event
constexpr int kMaxCtorsPerEvent = 4;  // more matches than this = the search is not specific
constexpr const char* kStandInMarker = "SurvivalTest_EventBase";  // exported only by the stand-in game (TestHost)

const Watch* g_table = nullptr;
int g_count = 0;

uint32_t Crc32(const char* s) {  // standard CRC-32 (same as zlib.crc32)
    uint32_t c = 0xFFFFFFFFu;
    for (; *s; ++s) {
        c ^= static_cast<uint8_t>(*s);
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

// Event constructors start "push rbx; sub rsp,20h; mov rbx,rcx; call BaseEvent::ctor". Before the
// function ends ("pop rbx; ret" or int3 padding) they load their table ("lea rax,[table]") and store
// it ("mov [rbx],rax"), sometimes with a field write in between. The right constructor is the one
// whose table's slot 8 is the type function "mov eax, <type id>; ret".
// (Steam 1.5.6: 9617 functions start like this; each event matches 1 or 2.)
const char* kSigCtorStart = "40 53 48 83 EC 20 48 8B D9 E8 ?? ?? ?? ??";
// The same instructions encoded differently ("push rbx" without prefix, "mov rbx,rcx" as 48 89 CB),
// found in the second code section (Steam 1.5.6: 1522 functions; Start/EndLoadingEvent are here).
const char* kSigCtorStartAlt = "53 48 83 EC 20 48 89 CB E8 ?? ?? ?? ??";
// The same two starts after another plugin hooked the function: MinHook writes a 5-byte jump ("E9 rel32") over the
// first bytes and leaves the rest, so the constructor is still found (Survival Mode and the ACO Mod Menu both
// hook the menu events; whichever starts second found nothing before 2026-12-04).
const char* kSigCtorStartHooked = "E9 ?? ?? ?? ?? 20 48 8B D9 E8 ?? ?? ?? ??";
const char* kSigCtorStartAltHooked = "E9 ?? ?? ?? ?? 48 89 CB E8 ?? ?? ?? ??";  // the jump covers "53 48 83 EC 20"
constexpr int kCtorScanFrom = 13;  // the table load follows the call: +14 (first form) or +13 (second)
constexpr int kCtorScanTo = 64;
constexpr int kTypeFnSlot = 8;

// A class's deleting destructor is slot 0 of the table its constructor stores
// (BladePage: exe+0x2E87030 = "call real destructor; if (flags & 1) free").
constexpr int kDeletingDtorSlot = 0;

using CtorFn = uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
CtorFn g_orig[kMaxKinds][kMaxCtorsPerEvent] = {};
uintptr_t g_base[kMaxKinds] = {};  // what each kind's constructor calls first (for the object log)

std::mutex g_mutex;
std::vector<Event> g_events;
ULONGLONG g_lastTick[kMaxKinds] = {};

uintptr_t Base() { return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)); }

bool InGame(uintptr_t a) {
    static const uintptr_t size = [] {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(Base());
        return static_cast<uintptr_t>(reinterpret_cast<const IMAGE_NT_HEADERS64*>(Base() + dos->e_lfanew)->OptionalHeader.SizeOfImage);
    }();
    return a >= Base() && a < Base() + size;
}

// The game code that built the object. When another plugin hooks the same constructor and its hook runs first, the
// direct caller is that plugin's hook: then the first game address further up the call chain is the one wanted.
uintptr_t GameCaller(void* returnAddress) {
    const auto direct = reinterpret_cast<uintptr_t>(returnAddress);
    if (InGame(direct)) return direct - Base();
    void* frames[12];
    const USHORT n = RtlCaptureStackBackTrace(1, 12, frames, nullptr);
    for (USHORT i = 0; i < n; ++i)
        if (InGame(reinterpret_cast<uintptr_t>(frames[i]))) return reinterpret_cast<uintptr_t>(frames[i]) - Base();
    return direct - Base();
}

void Record(int kind, void* returnAddress) {
    const uintptr_t caller = GameCaller(returnAddress);
    const ULONGLONG now = GetTickCount64();
    std::lock_guard<std::mutex> lock(g_mutex);
    const bool repeat = g_lastTick[kind] && now - g_lastTick[kind] < kMergeMs;
    g_lastTick[kind] = now;
    if (!repeat && g_events.size() < 64)
        g_events.push_back({kind, now, caller});
}

// One detour per (event, constructor) so each knows its original.
template <int K, int N>
uintptr_t Detour(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d) {
    uintptr_t r = g_orig[K][N](a, b, c, d);
    Record(K, _ReturnAddress());
    return r;
}

template <size_t... I>
constexpr std::array<CtorFn, sizeof...(I)> MakeDetours(std::index_sequence<I...>) {
    return {&Detour<static_cast<int>(I / kMaxCtorsPerEvent), static_cast<int>(I % kMaxCtorsPerEvent)>...};
}
constexpr auto kDetours = MakeDetours(std::make_index_sequence<kMaxKinds * kMaxCtorsPerEvent>());

void* DetourFor(int k, int n) { return reinterpret_cast<void*>(kDetours[k * kMaxCtorsPerEvent + n]); }

uintptr_t ReadPtr(uintptr_t at) {
    __try {
        return *reinterpret_cast<uintptr_t*>(at);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

// "mov eax, <id>; ret" = B8 <id> C3
uintptr_t FindTypeFn(uint32_t id) {
    char pattern[32];
    std::snprintf(pattern, sizeof pattern, "B8 %02X %02X %02X %02X C3", id & 0xFF, (id >> 8) & 0xFF, (id >> 16) & 0xFF, id >> 24);
    int count = 0;
    uintptr_t at = sigscan::Find(pattern, &count);
    return count == 1 ? at : 0;
}

// The table a constructor at `c` stores, if that table's slot 8 is `typeFn` (else 0).
uintptr_t TableOfCtor(uintptr_t c, uintptr_t typeFn) {
    const auto* p = reinterpret_cast<const uint8_t*>(c);
    // Stop at this function's end: without this, a short constructor of another event matched
    // the next function's table (Survival 0.3.1 bug, MeditationEnd at exe+0x2B80080).
    auto atEnd = [p](int i) { return (p[i] == 0x5B && p[i + 1] == 0xC3) || (p[i] == 0xCC && p[i + 1] == 0xCC); };
    for (int i = kCtorScanFrom; i < kCtorScanTo && !atEnd(i); ++i) {
        if (!(p[i] == 0x48 && p[i + 1] == 0x8D && p[i + 2] == 0x05)) continue;  // lea rax,[rip+rel32]
        uintptr_t table = c + i + 7 + *reinterpret_cast<const int32_t*>(p + i + 3);
        if (ReadPtr(table + kTypeFnSlot * 8) != typeFn) continue;  // some other value; keep looking
        for (int k = i + 7; k < kCtorScanTo && !atEnd(k); ++k)
            if (p[k] == 0x48 && p[k + 1] == 0x89 && p[k + 2] == 0x03) return table;  // mov [rbx],rax
        return 0;
    }
    return 0;
}

// Constructors (start of function) whose table has `typeFn` in slot 8.
std::vector<uintptr_t> FindCtors(const std::vector<uintptr_t>& starts, uintptr_t typeFn) {
    std::vector<uintptr_t> out;
    for (uintptr_t c : starts)
        if (TableOfCtor(c, typeFn)) out.push_back(c);
    return out;
}

// The deleting destructor: slot 0 of the table the class's constructor stores.
std::vector<uintptr_t> FindDtors(const std::vector<uintptr_t>& ctors, uintptr_t typeFn) {
    if (ctors.empty()) return {};
    const uintptr_t table = TableOfCtor(ctors[0], typeFn);
    const uintptr_t dtor = table ? ReadPtr(table + kDeletingDtorSlot * 8) : 0;
    if (dtor <= Base() || dtor >= Base() + 0x20000000) return {};
    return {dtor};
}

bool HookAt(int k, int n, void* target) {
    return MH_CreateHook(target, DetourFor(k, n), reinterpret_cast<void**>(&g_orig[k][n])) == MH_OK && MH_EnableHook(target) == MH_OK;
}

}  // namespace

const char* Name(int k) {
    if (k < 0 || k >= g_count) return "?";
    return g_table[k].label ? g_table[k].label : g_table[k].className;
}

int Install(const Watch* table, int count, bool* watch) {
    if (count > kMaxKinds) {
        LOG("events: %d kinds asked for, at most %d can be watched; the rest are not", count, kMaxKinds);
        count = kMaxKinds;
    }
    g_table = table;
    g_count = count;
    bool all[kMaxKinds];
    if (!watch) {
        for (int k = 0; k < count; ++k) all[k] = true;
        watch = all;
    }
    MH_STATUS st = MH_Initialize();
    if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) {
        for (int k = 0; k < count; ++k) watch[k] = false;
        return 0;
    }
    int watched = 0;
    HMODULE exe = GetModuleHandleW(nullptr);
    if (GetProcAddress(exe, kStandInMarker)) {  // running in the stand-in game (TestHost)
        for (int k = 0; k < count; ++k) {
            if (!watch[k]) continue;
            FARPROC f = table[k].testExport ? GetProcAddress(exe, table[k].testExport) : nullptr;
            watch[k] = f && HookAt(k, 0, reinterpret_cast<void*>(f));
            watched += watch[k];
            LOG("events: %s %s (TestHost stand-in)", watch[k] ? "watching" : "NOT watching", Name(k));
        }
        return watched;
    }
    std::vector<uintptr_t> starts = sigscan::FindAll(kSigCtorStart);
    for (const char* sig : {kSigCtorStartAlt, kSigCtorStartHooked, kSigCtorStartAltHooked}) {
        const std::vector<uintptr_t> more = sigscan::FindAll(sig);
        starts.insert(starts.end(), more.begin(), more.end());
    }
    for (int k = 0; k < count; ++k) {
        if (!watch[k]) continue;
        watch[k] = false;
        const bool dtor = table[k].destructor;
        const uintptr_t typeFn = FindTypeFn(Crc32(table[k].className));
        const std::vector<uintptr_t> fns = !typeFn ? std::vector<uintptr_t>{}
                                           : dtor  ? FindDtors(FindCtors(starts, typeFn), typeFn)
                                                   : FindCtors(starts, typeFn);
        const char* what = dtor ? "destructor" : "constructor";
        if (fns.empty() || fns.size() > kMaxCtorsPerEvent) {
            LOG("events: %s %s not found (%zu matches); not watched", table[k].className, what, fns.size());
            continue;
        }
        if (!dtor) {  // constructors start "...; call Base": remember Base (before hooking changes the start)
            const auto* p = reinterpret_cast<const uint8_t*>(fns[0]);
            if (p[0] == 0x40 && p[9] == 0xE8) g_base[k] = fns[0] + 14 + *reinterpret_cast<const int32_t*>(p + 10);
            else if (p[0] == 0x53 && p[8] == 0xE8) g_base[k] = fns[0] + 13 + *reinterpret_cast<const int32_t*>(p + 9);
            else if (p[0] == 0xE9 && p[8] == 0xD9 && p[9] == 0xE8) g_base[k] = fns[0] + 14 + *reinterpret_cast<const int32_t*>(p + 10);  // already hooked by another plugin
            else if (p[0] == 0xE9 && p[7] == 0xCB && p[8] == 0xE8) g_base[k] = fns[0] + 13 + *reinterpret_cast<const int32_t*>(p + 9);
        }
        int hooked = 0;
        for (size_t n = 0; n < fns.size(); ++n) {
            const bool ok = HookAt(k, static_cast<int>(n), reinterpret_cast<void*>(fns[n]));
            hooked += ok;
            LOG("events: %s %s at exe+0x%llX %s", table[k].className, what, static_cast<unsigned long long>(fns[n] - Base()),
                ok ? "hooked" : "could NOT be hooked");
        }
        watch[k] = hooked > 0;
        watched += watch[k];
    }
    return watched;
}

uintptr_t BaseOf(int k) { return k >= 0 && k < g_count ? g_base[k] : 0; }

std::vector<Event> Poll() {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::vector<Event> out;
    out.swap(g_events);
    return out;
}

}  // namespace gameevents
