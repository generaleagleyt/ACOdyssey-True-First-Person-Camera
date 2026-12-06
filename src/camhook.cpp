#include "camhook.h"

#include <windows.h>

#include <cstring>
#include <vector>

#include "log.h"
#include "sigscan.h"

namespace camhook {
namespace {

// movdqa [rsi+90h],xmm0 / movdqa [rdi],xmm1 (rdi = rsi+0A0h) / mov [rsi+0B0h],eax: 18 bytes, no rip-relative
// operands, so they can run from anywhere. Matched in full (1 match in Steam 1.5.6, exe+0xF6C0885).
const char* kSigCopy = "66 0F 7F 86 90 00 00 00 66 0F 7F 0F 89 86 B0 00 00 00";
constexpr size_t kSiteLen = 18;

bool g_installed = false;

void Put(std::vector<uint8_t>& v, std::initializer_list<uint8_t> b) { v.insert(v.end(), b); }
void Put64(std::vector<uint8_t>& v, uint64_t x) {
    for (int i = 0; i < 8; ++i) v.push_back(static_cast<uint8_t>(x >> (8 * i)));
}

}  // namespace

bool Installed() { return g_installed; }

bool Install(Callback cb) {
    int count = 0;
    const uintptr_t site = sigscan::Find(kSigCopy, &count);
    if (count != 1) {
        LOG("camera hook: the camera copy has %d matches (need 1): head camera off", count);
        return false;
    }
    const uintptr_t back = site + kSiteLen;

    // The stub: save the registers the callback may change, call cb(rsi, &xmm0, &xmm1, &eax), put them back (with the
    // callback's changes to xmm0/xmm1/eax), run the game's 3 instructions, jump back. The stack is aligned by hand
    // (rbp keeps the old rsp), so it works whatever the game's alignment is there.
    std::vector<uint8_t> s;
    Put(s, {0x55});                                      // push rbp
    Put(s, {0x48, 0x89, 0xE5});                          // mov rbp, rsp
    Put(s, {0x48, 0x83, 0xE4, 0xF0});                    // and rsp, -16
    Put(s, {0x48, 0x81, 0xEC, 0xC0, 0x00, 0x00, 0x00});  // sub rsp, 0C0h
    Put(s, {0xF3, 0x0F, 0x7F, 0x44, 0x24, 0x20});        // movdqu [rsp+20h], xmm0
    Put(s, {0xF3, 0x0F, 0x7F, 0x4C, 0x24, 0x30});        // movdqu [rsp+30h], xmm1
    Put(s, {0xF3, 0x0F, 0x7F, 0x54, 0x24, 0x40});        // movdqu [rsp+40h], xmm2
    Put(s, {0xF3, 0x0F, 0x7F, 0x5C, 0x24, 0x50});        // movdqu [rsp+50h], xmm3
    Put(s, {0xF3, 0x0F, 0x7F, 0x64, 0x24, 0x60});        // movdqu [rsp+60h], xmm4
    Put(s, {0xF3, 0x0F, 0x7F, 0x6C, 0x24, 0x70});        // movdqu [rsp+70h], xmm5
    Put(s, {0x48, 0x89, 0x84, 0x24, 0x80, 0, 0, 0});     // mov [rsp+80h], rax
    Put(s, {0x48, 0x89, 0x8C, 0x24, 0x88, 0, 0, 0});     // mov [rsp+88h], rcx
    Put(s, {0x48, 0x89, 0x94, 0x24, 0x90, 0, 0, 0});     // mov [rsp+90h], rdx
    Put(s, {0x4C, 0x89, 0x84, 0x24, 0x98, 0, 0, 0});     // mov [rsp+98h], r8
    Put(s, {0x4C, 0x89, 0x8C, 0x24, 0xA0, 0, 0, 0});     // mov [rsp+0A0h], r9
    Put(s, {0x4C, 0x89, 0x94, 0x24, 0xA8, 0, 0, 0});     // mov [rsp+0A8h], r10
    Put(s, {0x4C, 0x89, 0x9C, 0x24, 0xB0, 0, 0, 0});     // mov [rsp+0B0h], r11
    Put(s, {0x48, 0x89, 0xF1});                          // mov rcx, rsi
    Put(s, {0x48, 0x8D, 0x54, 0x24, 0x20});              // lea rdx, [rsp+20h]
    Put(s, {0x4C, 0x8D, 0x44, 0x24, 0x30});              // lea r8, [rsp+30h]
    Put(s, {0x4C, 0x8D, 0x8C, 0x24, 0x80, 0, 0, 0});     // lea r9, [rsp+80h] (the saved rax: eax = the field of view)
    Put(s, {0x48, 0xB8});                                // mov rax, imm64
    Put64(s, reinterpret_cast<uint64_t>(cb));
    Put(s, {0xFF, 0xD0});                                // call rax
    Put(s, {0xF3, 0x0F, 0x6F, 0x44, 0x24, 0x20});        // movdqu xmm0, [rsp+20h]
    Put(s, {0xF3, 0x0F, 0x6F, 0x4C, 0x24, 0x30});        // movdqu xmm1, [rsp+30h]
    Put(s, {0xF3, 0x0F, 0x6F, 0x54, 0x24, 0x40});        // movdqu xmm2, [rsp+40h]
    Put(s, {0xF3, 0x0F, 0x6F, 0x5C, 0x24, 0x50});        // movdqu xmm3, [rsp+50h]
    Put(s, {0xF3, 0x0F, 0x6F, 0x64, 0x24, 0x60});        // movdqu xmm4, [rsp+60h]
    Put(s, {0xF3, 0x0F, 0x6F, 0x6C, 0x24, 0x70});        // movdqu xmm5, [rsp+70h]
    Put(s, {0x48, 0x8B, 0x84, 0x24, 0x80, 0, 0, 0});     // mov rax, [rsp+80h]
    Put(s, {0x48, 0x8B, 0x8C, 0x24, 0x88, 0, 0, 0});     // mov rcx, [rsp+88h]
    Put(s, {0x48, 0x8B, 0x94, 0x24, 0x90, 0, 0, 0});     // mov rdx, [rsp+90h]
    Put(s, {0x4C, 0x8B, 0x84, 0x24, 0x98, 0, 0, 0});     // mov r8, [rsp+98h]
    Put(s, {0x4C, 0x8B, 0x8C, 0x24, 0xA0, 0, 0, 0});     // mov r9, [rsp+0A0h]
    Put(s, {0x4C, 0x8B, 0x94, 0x24, 0xA8, 0, 0, 0});     // mov r10, [rsp+0A8h]
    Put(s, {0x4C, 0x8B, 0x9C, 0x24, 0xB0, 0, 0, 0});     // mov r11, [rsp+0B0h]
    Put(s, {0x48, 0x89, 0xEC});                          // mov rsp, rbp
    Put(s, {0x5D});                                      // pop rbp
    const uint8_t* orig = reinterpret_cast<const uint8_t*>(site);
    s.insert(s.end(), orig, orig + kSiteLen);            // the game's 3 instructions
    Put(s, {0xFF, 0x25, 0, 0, 0, 0});                    // jmp [rip+0]
    Put64(s, back);

    auto* stub = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!stub) {
        LOG("camera hook: no memory for the stub");
        return false;
    }
    std::memcpy(stub, s.data(), s.size());
    DWORD old = 0;
    VirtualProtect(stub, 4096, PAGE_EXECUTE_READ, &old);
    FlushInstructionCache(GetCurrentProcess(), stub, s.size());

    // The jump over the site: jmp [rip+0] + address (14 bytes) + 4 nops. Written so a thread arriving meanwhile
    // never runs half of it: first a 2-byte "jump to itself" (one store), then the rest, then the real first bytes.
    uint8_t patch[kSiteLen];
    patch[0] = 0xFF, patch[1] = 0x25, patch[2] = patch[3] = patch[4] = patch[5] = 0;
    const uint64_t to = reinterpret_cast<uint64_t>(stub);
    std::memcpy(patch + 6, &to, 8);
    patch[14] = patch[15] = patch[16] = patch[17] = 0x90;
    if (!VirtualProtect(reinterpret_cast<void*>(site), kSiteLen, PAGE_EXECUTE_READWRITE, &old)) {
        LOG("camera hook: the game's code can't be made writable");
        return false;
    }
    volatile uint16_t* first = reinterpret_cast<volatile uint16_t*>(site);
    *first = 0xFEEB;  // EB FE
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(site), kSiteLen);
    std::memcpy(reinterpret_cast<uint8_t*>(site) + 2, patch + 2, kSiteLen - 2);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(site), kSiteLen);
    *first = static_cast<uint16_t>(patch[0] | (patch[1] << 8));
    DWORD tmp = 0;
    VirtualProtect(reinterpret_cast<void*>(site), kSiteLen, old, &tmp);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(site), kSiteLen);
    g_installed = true;
    LOG("camera hook: installed at exe+0x%llX (stub %p, %zu bytes)",
        static_cast<unsigned long long>(site - reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr))), stub, s.size());
    return true;
}

}  // namespace camhook
