#include "gamestates.h"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>

#include "common.h"
#include "log.h"
#include "sigscan.h"

namespace gamestates {
namespace {

// exe+0x21E3AB0 (Steam 1.5.6): sub rsp,28h / mov rcx,rdx / call Resolve / test rax,rax / jz / mov edx,4Ch /
// mov rcx,rax / call Test / test al,al / jz / mov al,1 / add rsp,28h / ret / xor al,al / add rsp,28h / ret. 1 match.
const char* kSigInDialogue =
    "48 83 EC 28 48 8B CA E8 ?? ?? ?? ?? 48 85 C0 74 ?? BA 4C 00 00 00 48 8B C8 E8 ?? ?? ?? ?? 84 C0 74 ?? B0 01 48 "
    "83 C4 28 C3 32 C0 48 83 C4 28 C3";
constexpr int kResolveCall = 7;  // the "call Resolve" in the routine (E8 rel32)
constexpr int kTestCall = 25;    // the "call Test" (state object, state number): the game's own test, with its lock
constexpr uintptr_t kSetList = 0xB00, kSetCount = 0xB08;
constexpr unsigned kMaxSets = 64;  // more would be a misread
constexpr uintptr_t kCharacterReadable = 0x200;  // bytes of the character the game's lookup reads (+0x18 .. +0x1D2)

using InDialogueFn = unsigned char (*)(uintptr_t, uintptr_t);
using ResolveFn = uintptr_t (*)(uintptr_t);
using TestFn = unsigned char (*)(uintptr_t, int);
InDialogueFn g_inDialogue = nullptr;
ResolveFn g_resolve = nullptr;
TestFn g_test = nullptr;
std::atomic<bool> g_failed{false};

bool Readable(uintptr_t ch) {
    unsigned char b[kCharacterReadable];
    return hc::Read(ch, b, sizeof b);
}

// (no C++ objects here: __try needs a plain function)
int CallInDialogue(uintptr_t ch) {
    __try {
        return g_inDialogue(0, ch) ? 1 : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -2;
    }
}
int CallHas(uintptr_t ch, int state) {
    __try {
        const uintptr_t obj = g_resolve(ch);
        return obj ? (g_test(obj, state) ? 1 : 0) : -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -2;
    }
}
int CallResolve(uintptr_t ch, uintptr_t* out) {
    __try {
        *out = g_resolve(ch);
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -2;
    }
}

void Fail(const char* what) {
    if (!g_failed.exchange(true))
        LOG("game states: the game's %s failed (an exception, caught): no longer asked; dialogues are told by the "
            "camera cut from now on", what);
}

}  // namespace

bool Init() {
    int count = 0;
    const uintptr_t at = sigscan::Find(kSigInDialogue, &count);
    if (count != 1) {
        LOG("game states: the game's \"in a dialogue?\" routine has %d matches (need 1): dialogues are told by the "
            "camera cut (a narrow lens, as before 0.3.1)", count);
        return false;
    }
    g_inDialogue = reinterpret_cast<InDialogueFn>(at);
    g_resolve = reinterpret_cast<ResolveFn>(at + kResolveCall + 5 + *reinterpret_cast<const int32_t*>(at + kResolveCall + 1));
    g_test = reinterpret_cast<TestFn>(at + kTestCall + 5 + *reinterpret_cast<const int32_t*>(at + kTestCall + 1));
    LOG("game states: the game's \"in a dialogue?\" routine at exe+0x%llX (state 0x%X, what its AI asks), its state "
        "lookup at exe+0x%llX: dialogues are the game's own state",
        static_cast<unsigned long long>(at - hc::ExeBase()), kInDialogue,
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(g_resolve) - hc::ExeBase()));
    return true;
}

int InDialogue(uintptr_t ch) {
    if (!g_inDialogue || g_failed.load(std::memory_order_relaxed)) return -1;
    if (!Readable(ch)) return -1;
    const int r = CallInDialogue(ch);
    if (r < 0) {
        Fail("\"in a dialogue?\" routine");
        return -1;
    }
    return r;
}

int Has(uintptr_t ch, int state) {
    if (!g_test || g_failed.load(std::memory_order_relaxed) || !Readable(ch)) return -1;
    const int r = CallHas(ch, state);
    if (r == -2) {
        Fail("state test");
        return -1;
    }
    return r;
}

bool Read(uintptr_t ch, uint64_t mask[2]) {
    mask[0] = mask[1] = 0;
    if (!g_resolve || g_failed.load(std::memory_order_relaxed) || !Readable(ch)) return false;
    uintptr_t obj = 0;
    if (CallResolve(ch, &obj) < 0) {
        Fail("state lookup");
        return false;
    }
    if (!hc::Valid(obj)) return false;
    uint32_t countWord = 0;
    const uintptr_t list = hc::ReadPtr(obj + kSetList);
    if (!list || !hc::Read(obj + kSetCount, &countWord, 4)) return false;
    const unsigned n = countWord >> 17;
    if (n > kMaxSets) return false;
    for (unsigned i = 0; i < n; ++i) {
        const uintptr_t set = hc::ReadPtr(list + 8ull * i);
        uint64_t m[2];
        if (set && hc::Read(set + 8, m, sizeof m)) mask[0] |= m[0], mask[1] |= m[1];
    }
    return true;
}

void Describe(const uint64_t mask[2], char* out, size_t outSize) {
    // The game's bit for state s (exe+0x209E6C0): s < 64 -> +0x08 bit s-1; s >= 64 -> +0x10 bit (s-1) & 63.
    size_t len = 0;
    out[0] = 0;
    auto add = [&](int s) {
        if (len + 40 >= outSize) return;
        const char* name = s == kInDialogue  ? " (in a dialogue)"
                           : s == kOnFoot     ? " (on foot)"
                           : s == kInAir      ? " (in the air)"
                           : s == kInWater    ? " (in water)"
                           : s == kUnderwater ? " (under water)"
                           : s == kClimbing   ? " (hanging / climbing)"
                           : s == kLedgeMove  ? " (onto / off a ledge)"
                           : s == kFreeMove   ? " (moving freely)"
                           : s == kLanding    ? " (landing)"
                           : s == kTakedown   ? " (takedown)"
                           : s == kHighFall   ? " (high fall)"
                           : s == kHighFallLate ? " (high fall, later)"
                                              : "";
        len += std::snprintf(out + len, outSize - len, "%s0x%02X%s", len ? " " : "", s, name);
    };
    for (int b = 0; b < 63; ++b)
        if (mask[0] >> b & 1) add(b + 1);
    if (mask[1] >> 63 & 1) add(64);
    for (int b = 0; b < 63; ++b)
        if (mask[1] >> b & 1) add(65 + b);
    if (!len) std::snprintf(out, outSize, "none");
}

}  // namespace gamestates
