#include "gamesettings.h"

#include <windows.h>

#include <cstring>

#include "log.h"
#include "sigscan.h"

namespace {

// The routine that reads FOVScale / AutoFOV from ACOdyssey.ini (exe+0x36F45F0 on Steam 1.5.6): it starts by calling
// the settings getter (the E8 at +0x15).
constexpr char kLoaderStart[] =
    "40 53 48 83 EC 60 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 44 24 50 E8 ?? ?? ?? ?? 48 8B D8 48 85 C0 0F 84 ?? ?? ?? ?? "
    "33 C0 66 89 44 24 30";
constexpr size_t kGetterCallAt = 0x15;
// Further in the same routine: atof, then movss [rbx+FOVScale], ..., then mov [rbx+AutoFOV], al.
constexpr char kLoaderStores[] =
    "E8 ?? ?? ?? ?? 0F 57 C9 F2 0F 5A C8 F3 0F 11 8B ?? ?? ?? ?? E8 ?? ?? ?? ?? 4C 8B C8 48 8D 15 ?? ?? ?? ?? 45 33 C0 "
    "48 8D 0D ?? ?? ?? ?? FF 15 ?? ?? ?? ?? 85 C0 0F 95 C0 88 83";
constexpr size_t kFovOffsetAt = 16;    // the disp32 of movss [rbx+disp]
constexpr size_t kAutoOffsetAt = 58;   // the disp32 of mov [rbx+disp], al
constexpr size_t kMaxStoresDistance = 0x100;  // the stores come this close after the loader's start
// Stand-in game: its fake settings object has the game's offsets.
constexpr char kTestExport[] = "SurvivalTest_GameSettings";
constexpr uint32_t kTestFovOffset = 0x344, kTestAutoOffset = 0x396;
constexpr uint32_t kMaxOffset = 0x10000;  // a sane field offset

bool g_tried = false, g_found = false;
uintptr_t* g_pointer = nullptr;  // the game's global that holds the settings object's address
void* g_testObject = nullptr;    // the stand-in's object
uint32_t g_fovOffset = 0, g_autoOffset = 0;

bool SafeCopy(void* to, const void* from, size_t n) {
    __try {
        memcpy(to, from, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

int32_t Rel32(uintptr_t at) {
    int32_t v = 0;
    memcpy(&v, reinterpret_cast<const void*>(at), 4);
    return v;
}

uintptr_t Object() {
    if (g_testObject) return reinterpret_cast<uintptr_t>(g_testObject);
    uintptr_t obj = 0;
    if (!g_pointer || !SafeCopy(&obj, g_pointer, sizeof obj)) return 0;
    return obj;
}

}  // namespace

namespace gamesettings {

bool Find() {
    if (g_tried) return g_found;
    g_tried = true;
    using TestFn = void* (*)();
    if (auto test = reinterpret_cast<TestFn>(GetProcAddress(GetModuleHandleW(nullptr), kTestExport))) {
        g_testObject = test();
        g_fovOffset = kTestFovOffset, g_autoOffset = kTestAutoOffset;
        g_found = g_testObject != nullptr;
        LOG("game settings: the stand-in game's (%p)", g_testObject);
        return g_found;
    }
    int n = 0;
    const uintptr_t loader = sigscan::Find(kLoaderStart, &n);
    if (n != 1) {
        LOG("game settings: the ini loader's fingerprint matched %d times (1 expected): the game's settings will not be read or changed", n);
        return false;
    }
    int m = 0;
    const uintptr_t stores = sigscan::Find(kLoaderStores, &m);
    if (m != 1 || stores < loader || stores - loader > kMaxStoresDistance) {
        LOG("game settings: the FOVScale store's fingerprint matched %d times, %s: the game's settings will not be read or changed", m,
            m == 1 ? "not inside the loader" : "1 expected");
        return false;
    }
    // The getter: mov rax, [rip+disp32]; ret
    const uintptr_t call = loader + kGetterCallAt;
    const uintptr_t getter = call + 5 + Rel32(call + 1);
    unsigned char g[8] = {};
    if (!SafeCopy(g, reinterpret_cast<const void*>(getter), sizeof g) || g[0] != 0x48 || g[1] != 0x8B || g[2] != 0x05 || g[7] != 0xC3) {
        LOG("game settings: the settings getter at exe+0x%llX is not 'mov rax, [rip+x]; ret': the game's settings will not be read or changed",
            static_cast<unsigned long long>(getter - reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr))));
        return false;
    }
    g_pointer = reinterpret_cast<uintptr_t*>(getter + 7 + Rel32(getter + 3));
    g_fovOffset = static_cast<uint32_t>(Rel32(stores + kFovOffsetAt));
    g_autoOffset = static_cast<uint32_t>(Rel32(stores + kAutoOffsetAt));
    if (g_fovOffset >= kMaxOffset || g_autoOffset >= kMaxOffset) {
        LOG("game settings: odd field offsets 0x%X / 0x%X: the game's settings will not be read or changed", g_fovOffset, g_autoOffset);
        return false;
    }
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    LOG("game settings: object pointer at exe+0x%llX, FOVScale at +0x%X, AutoFOV at +0x%X",
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(g_pointer) - base), g_fovOffset, g_autoOffset);
    g_found = true;
    return true;
}

bool ReadFov(float& scale, bool& autoFov) {
    if (!Find()) return false;
    const uintptr_t obj = Object();
    if (!obj) return false;
    unsigned char a = 0;
    if (!SafeCopy(&scale, reinterpret_cast<const void*>(obj + g_fovOffset), 4) ||
        !SafeCopy(&a, reinterpret_cast<const void*>(obj + g_autoOffset), 1))
        return false;
    autoFov = a != 0;
    return true;
}

bool WriteFov(float scale, bool autoFov) {
    if (!Find()) return false;
    const uintptr_t obj = Object();
    if (!obj) return false;
    const unsigned char a = autoFov ? 1 : 0;
    return SafeCopy(reinterpret_cast<void*>(obj + g_fovOffset), &scale, 4) &&
           SafeCopy(reinterpret_cast<void*>(obj + g_autoOffset), &a, 1);
}

}  // namespace gamesettings
