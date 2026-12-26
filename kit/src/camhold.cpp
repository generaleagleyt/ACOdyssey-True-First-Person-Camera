#include "camhold.h"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>

namespace camhold {
namespace {

constexpr uint32_t kMagic = 0x444C4843;  // "CHLD"
constexpr size_t kNameChars = 48;

struct Block {
    uint32_t magic;
    volatile LONG released;
    volatile LONG64 owner;  // the holding plugin's token (0 = nobody)
    char name[kNameChars];
};

// A token unique to this plugin in the game process: the address of something of its own.
char g_me = 0;  // (not const: constants may be merged)
LONG64 Me() { return static_cast<LONG64>(reinterpret_cast<uintptr_t>(&g_me)); }

Block* Shared() {
    static Block* block = [] {
        wchar_t name[64];
        std::swprintf(name, 64, L"Local\\ACOModKit.CameraHold.%lu", GetCurrentProcessId());
        HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Block), name);
        if (!h) return static_cast<Block*>(nullptr);
        auto* b = static_cast<Block*>(MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Block)));  // (kept open)
        if (b && b->magic != kMagic) InterlockedCompareExchange(reinterpret_cast<volatile LONG*>(&b->magic), kMagic, 0);
        return b;
    }();
    return block;
}

}  // namespace

bool Take(const char* who) {
    Block* b = Shared();
    if (!b) return true;  // no shared block: nobody else can be told either
    const LONG64 was = InterlockedCompareExchange64(&b->owner, Me(), 0);
    if (was != 0 && was != Me()) return false;
    if (was == 0) {
        std::strncpy(b->name, who ? who : "?", kNameChars - 1);
        b->name[kNameChars - 1] = 0;
    }
    return true;
}

void Give() {
    Block* b = Shared();
    if (b && InterlockedCompareExchange64(&b->owner, 0, Me()) == Me()) InterlockedIncrement(&b->released);
}

bool HeldByOther(std::string* who) {
    Block* b = Shared();
    if (!b) return false;
    const LONG64 owner = b->owner;
    if (owner == 0 || owner == Me()) return false;
    if (who) who->assign(b->name, strnlen(b->name, kNameChars));
    return true;
}

unsigned Released() {
    Block* b = Shared();
    return b ? static_cast<unsigned>(b->released) : 0;
}

}  // namespace camhold
