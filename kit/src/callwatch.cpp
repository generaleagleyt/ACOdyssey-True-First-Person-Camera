#include "callwatch.h"

#include <windows.h>
#include <MinHook.h>

#include <cstring>
#include <initializer_list>

namespace callwatch {
namespace {

// ---- Tuning ------------------------------------------------------------------
constexpr int kMaxStubs = 640;
constexpr size_t kStubSize = 160;        // the code below is 147 bytes plus the 8-byte jump target
constexpr uint8_t kStubPrologSize = 18;  // the 7 pushes and "sub rsp,80h" (see Emit and kUnwindInfo)

// Unwind data for every stub. Codes in reverse order of the prolog: sub rsp,80h (ends at 18), push r11 (11),
// r10 (9), rax (7), r9 (6), r8 (4), rdx (2), rcx (1). UWOP_ALLOC_SMALL = 2 (size = info*8+8), UWOP_PUSH_NONVOL = 0.
const uint8_t kUnwindInfo[4 + 16] = {0x01, kStubPrologSize, 8, 0x00,
                                     18, 0x02 | (15 << 4), 11, 0x00 | (11 << 4), 9, 0x00 | (10 << 4), 7, 0x00 | (0 << 4),
                                     6,  0x00 | (9 << 4),  4,  0x00 | (8 << 4),  2, 0x00 | (2 << 4),  1, 0x00 | (1 << 4)};

uint8_t* g_mem = nullptr;  // [stubs][unwind info][one RUNTIME_FUNCTION per stub]
size_t g_unwindAt = 0, g_tableAt = 0;
int g_used = 0;

bool Prepare() {
    if (g_mem) return true;
    g_unwindAt = kMaxStubs * kStubSize;  // DWORD aligned
    g_tableAt = g_unwindAt + 64;
    const size_t total = g_tableAt + kMaxStubs * sizeof(RUNTIME_FUNCTION);
    g_mem = static_cast<uint8_t*>(VirtualAlloc(nullptr, total, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!g_mem) return false;
    std::memcpy(g_mem + g_unwindAt, kUnwindInfo, sizeof kUnwindInfo);
    return true;
}

// push rcx/rdx/r8/r9/rax/r10/r11; sub rsp,80h; save xmm0-5; cb(user, rsp+80h); restore; jmp [orig]
void Emit(uint8_t* at, int user, Callback cb, uint8_t** origSlot) {
    uint8_t* p = at;
    auto put = [&p](std::initializer_list<uint8_t> b) {
        for (uint8_t x : b) *p++ = x;
    };
    put({0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x50, 0x41, 0x52, 0x41, 0x53});  // 7 pushes: rsp now 16-aligned
    put({0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00});                          // sub rsp, 0x80
    for (uint8_t r = 0; r < 6; ++r) put({0xF3, 0x0F, 0x7F, static_cast<uint8_t>(0x44 | (r << 3)), 0x24, static_cast<uint8_t>(0x20 + 16 * r)});
    put({0xB9});  // mov ecx, user
    std::memcpy(p, &user, 4);
    p += 4;
    put({0x48, 0x8D, 0x94, 0x24, 0x80, 0x00, 0x00, 0x00});  // lea rdx, [rsp+0x80]
    put({0x48, 0xB8});                                      // mov rax, cb
    const uint64_t fn = reinterpret_cast<uint64_t>(cb);
    std::memcpy(p, &fn, 8);
    p += 8;
    put({0xFF, 0xD0});  // call rax
    for (uint8_t r = 0; r < 6; ++r) put({0xF3, 0x0F, 0x6F, static_cast<uint8_t>(0x44 | (r << 3)), 0x24, static_cast<uint8_t>(0x20 + 16 * r)});
    put({0x48, 0x81, 0xC4, 0x80, 0x00, 0x00, 0x00});                          // add rsp, 0x80
    put({0x41, 0x5B, 0x41, 0x5A, 0x58, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x59});  // pop in reverse
    put({0xFF, 0x25, 0x00, 0x00, 0x00, 0x00});                                // jmp [rip+0]
    *origSlot = p;                                                            // the trampoline's address goes here
    std::memset(p, 0, 8);
}

}  // namespace

int Room() { return kMaxStubs - g_used; }

bool Watch(uintptr_t target, Callback cb, int user) {
    if (!target || !cb || g_used >= kMaxStubs || !Prepare()) return false;
    uint8_t* stub = g_mem + g_used * kStubSize;
    uint8_t* slot = nullptr;
    Emit(stub, user, cb, &slot);
    FlushInstructionCache(GetCurrentProcess(), stub, kStubSize);
    void* orig = nullptr;
    if (MH_CreateHook(reinterpret_cast<void*>(target), stub, &orig) != MH_OK) return false;
    std::memcpy(slot, &orig, 8);
    if (MH_EnableHook(reinterpret_cast<void*>(target)) != MH_OK) {
        MH_RemoveHook(reinterpret_cast<void*>(target));
        return false;  // the stub's slot is reused by the next Watch
    }
    auto* rf = reinterpret_cast<RUNTIME_FUNCTION*>(g_mem + g_tableAt) + g_used;
    *rf = {static_cast<DWORD>(g_used * kStubSize), static_cast<DWORD>(g_used * kStubSize + kStubSize - 8), static_cast<DWORD>(g_unwindAt)};
    RtlAddFunctionTable(rf, 1, reinterpret_cast<DWORD64>(g_mem));
    ++g_used;
    return true;
}

}  // namespace callwatch
