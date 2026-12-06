#include "sigscan.h"

#include <windows.h>

#include <cstring>
#include <string>
#include <vector>

namespace sigscan {
namespace {

struct Pattern {
    std::vector<uint8_t> bytes;
    std::vector<bool> mask;  // true = must match
};

Pattern Parse(const char* s) {
    Pattern p;
    while (*s) {
        while (*s == ' ') ++s;
        if (!*s) break;
        if (s[0] == '?') {
            p.bytes.push_back(0);
            p.mask.push_back(false);
            s += (s[1] == '?') ? 2 : 1;
        } else {
            char hex[3] = {s[0], s[1], 0};
            p.bytes.push_back(static_cast<uint8_t>(strtoul(hex, nullptr, 16)));
            p.mask.push_back(true);
            s += 2;
        }
    }
    return p;
}

bool Readable(DWORD protect) {
    if (protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;
    return (protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_READONLY | PAGE_READWRITE |
                       PAGE_EXECUTE_WRITECOPY | PAGE_WRITECOPY)) != 0;
}

// Walks the executable sections; `all` (optional) receives every match.
uintptr_t Scan(const char* pattern, int* count, std::vector<uintptr_t>* all) {
    Pattern p = Parse(pattern);
    if (count) *count = 0;
    if (p.bytes.empty()) return 0;
    auto base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    const size_t n = p.bytes.size();
    // first fixed byte is used as an anchor for a fast memchr scan
    size_t anchor = 0;
    while (anchor < n && !p.mask[anchor]) ++anchor;
    uintptr_t first = 0;
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if (!(sec->Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        uint8_t* start = base + sec->VirtualAddress;
        uint8_t* end = start + sec->Misc.VirtualSize;
        // walk committed, readable regions only
        for (uint8_t* region = start; region < end;) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (!VirtualQuery(region, &mbi, sizeof(mbi))) break;
            uint8_t* rEnd = static_cast<uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
            if (rEnd > end) rEnd = end;
            if (mbi.State == MEM_COMMIT && Readable(mbi.Protect) && rEnd - region >= static_cast<ptrdiff_t>(n)) {
                uint8_t* cur = region;
                uint8_t* last = rEnd - n;
                while (cur <= last) {
                    if (anchor < n) {
                        auto hit = static_cast<uint8_t*>(memchr(cur + anchor, p.bytes[anchor], (last - cur) + 1));
                        if (!hit) break;
                        cur = hit - anchor;
                    }
                    bool ok = true;
                    for (size_t k = 0; k < n; ++k)
                        if (p.mask[k] && cur[k] != p.bytes[k]) { ok = false; break; }
                    if (ok) {
                        if (!first) first = reinterpret_cast<uintptr_t>(cur);
                        if (count) ++*count;
                        if (all) all->push_back(reinterpret_cast<uintptr_t>(cur));
                    }
                    ++cur;
                }
            }
            region = rEnd;
        }
    }
    return first;
}

}  // namespace

uintptr_t Find(const char* pattern, int* count) { return Scan(pattern, count, nullptr); }

std::vector<uintptr_t> FindAll(const char* pattern) {
    std::vector<uintptr_t> all;
    Scan(pattern, nullptr, &all);
    return all;
}

uintptr_t FindFunction(const char* pattern, int* count, bool* hooked) {
    int n = 0;
    uintptr_t at = Scan(pattern, &n, nullptr);
    if (hooked) *hooked = false;
    if (n == 0) {
        // Skip the pattern's first 5 byte tokens and put the jump in their place.
        const char* rest = pattern;
        int tokens = 0;
        while (*rest && tokens < 5) {
            while (*rest == ' ') ++rest;
            while (*rest && *rest != ' ') ++rest;
            ++tokens;
        }
        if (tokens == 5) {
            const std::string again = std::string("E9 ?? ?? ?? ??") + rest;
            at = Scan(again.c_str(), &n, nullptr);
            if (hooked) *hooked = n > 0;
        }
    }
    if (count) *count = n;
    return at;
}
}  // namespace sigscan
