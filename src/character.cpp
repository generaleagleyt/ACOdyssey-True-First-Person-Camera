// The player's character and its world matrix (same method as the kit's player module, without its health hooks).
#include "common.h"

#include "herolink.h"
#include "log.h"
#include "sigscan.h"

namespace hc {
namespace {

// "inventory list" fingerprint: mov rcx,[rip+disp] at +0 -> the player-data pointer (reference section 3).
const char* kSigPlayerData =
    "48 8B 0D ?? ?? ?? ?? 41 B0 01 49 8B D6 E8 ?? ?? ?? ?? 48 85 C0 74 ?? 48 8B C8 E8 ?? ?? ?? ?? 4C 8B C6 48 89 44 "
    "24 ?? 48 8B D5 48 8D 4C 24 ?? E8 ?? ?? ?? ?? 85 C0 74 ??";
constexpr uintptr_t kHandleOffset = 0x1A50;  // player data + 0x1A50: handle to the character
constexpr uintptr_t kHandleFlags = 8;        // dword at handle + 8; bit 31 = valid
constexpr uint32_t kHandleValidBit = 0x80000000u;
constexpr uintptr_t kMatrixScan = 0x800;     // bytes of the character searched for its world matrix
constexpr float kRowLenMin = 0.81f, kRowLenMax = 1.21f, kMaxDot = 0.05f, kZeroEps = 1e-3f, kMaxCoord = 100000.0f;

uintptr_t g_dataGlobal = 0;
using TestCharFn = uintptr_t (*)();
TestCharFn g_testChar = nullptr;

}  // namespace

bool IsRigid(const float* m) {
    for (int r = 0; r < 3; ++r) {
        const float* a = m + 4 * r;
        const float len = a[0] * a[0] + a[1] * a[1] + a[2] * a[2];
        if (!(len >= kRowLenMin && len <= kRowLenMax) || !(std::fabs(a[3]) < kZeroEps)) return false;
        const float* b = m + 4 * ((r + 1) % 3);
        if (!(std::fabs(a[0] * b[0] + a[1] * b[1] + a[2] * b[2]) < kMaxDot)) return false;
    }
    const float* t = m + 12;
    for (int i = 0; i < 3; ++i)
        if (!(std::fabs(t[i]) < kMaxCoord)) return false;
    return std::fabs(t[3] - 1.0f) < kZeroEps;
}

size_t ReadSafe(uintptr_t addr, void* out, size_t n) {
    if (!Valid(addr)) return 0;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof mbi)) return 0;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return 0;
    // (PAGE_EXECUTE_WRITECOPY: the exe's .tls code section, marked writable, is mapped that way until written)
    if (!(mbi.Protect & (PAGE_READWRITE | PAGE_READONLY | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_READ |
                         PAGE_EXECUTE_WRITECOPY)))
        return 0;
    const uintptr_t end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    if (addr + n > end) n = end - addr;
    SIZE_T got = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(addr), out, n, &got)) return 0;
    return got;
}

bool InitCharacter() {
    g_testChar = reinterpret_cast<TestCharFn>(GetProcAddress(GetModuleHandleW(nullptr), "HeadCamTest_Character"));
    if (g_testChar) {
        LOG("character: using the test host's character");
        return true;
    }
    int count = 0;
    const uintptr_t at = sigscan::Find(kSigPlayerData, &count);
    if (count != 1) {
        LOG("character: player-data fingerprint has %d matches (need 1): no character, nothing will work", count);
        return false;
    }
    g_dataGlobal = at + 7 + *reinterpret_cast<const int32_t*>(at + 3);
    LOG("character: player data pointer at exe+0x%llX", static_cast<unsigned long long>(g_dataGlobal - ExeBase()));
    herolink::Init();  // the second way to the hero, for when the usual link is empty
    return true;
}

uintptr_t Character() {
    if (g_testChar) return g_testChar();
    if (!g_dataGlobal) return 0;
    const uintptr_t data = ReadPtr(g_dataGlobal);
    if (!data) return 0;
    const uintptr_t handle = ReadPtr(data + kHandleOffset);
    uint32_t flags = 0;
    if (Read(handle + kHandleFlags, &flags, sizeof flags) && (flags & kHandleValidBit)) {
        const uintptr_t ch = ReadPtr(handle);
        if (Valid(ch) && herolink::Plausible(ch)) return ch;
    }
    // On some game starts the usual link holds other data: then the game's own way, through the current world.
    return herolink::FromWorld(data, "character");
}

namespace {
std::atomic<uintptr_t> g_matChar{0};
std::atomic<int> g_matOff{-1};
}  // namespace

bool CharacterMatrix(uintptr_t ch, float* m) {
    if (g_matChar.load(std::memory_order_acquire) != ch) {
        // First call for this character: find the matrix (cheap: 0x800 bytes).
        alignas(16) float buf[kMatrixScan / 4];
        if (!Read(ch, buf, sizeof buf)) return false;
        int found = -1;
        for (uintptr_t o = 0; o + 64 <= kMatrixScan; o += 16) {
            const float* c = buf + o / 4;
            if (IsRigid(c) && (std::fabs(c[12]) + std::fabs(c[13]) > 0.01f)) {
                found = static_cast<int>(o);
                break;
            }
        }
        if (found < 0) return false;
        g_matOff.store(found);
        g_matChar.store(ch, std::memory_order_release);
    }
    return Read(ch + g_matOff.load(), m, 64) && IsRigid(m);
}

int CharacterMatrixOffset() { return g_matOff.load(); }

}  // namespace hc
