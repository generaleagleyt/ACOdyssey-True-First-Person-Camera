#pragma once
#include <cstdint>
#include <vector>

namespace sigscan {
// Finds an IDA-style pattern ("48 8B ?? ...") in the executable sections of the main module.
// Returns the address of the first match and writes the match count to *count.
uintptr_t Find(const char* pattern, int* count = nullptr);
// Every match of the pattern (same search as Find).
std::vector<uintptr_t> FindAll(const char* pattern);
// Like Find, for a pattern that starts at a function's first byte. If nothing matches, searches again with the
// first 5 bytes allowed to be "E9 rel32": the jump MinHook (and most hook libraries) write over a function another
// plugin already hooked. *hooked = found that way. Hooking it again chains after the other plugin's hook.
// Only for patterns whose first instructions take exactly 5 bytes or more in whole instructions.
uintptr_t FindFunction(const char* pattern, int* count = nullptr, bool* hooked = nullptr);
// A game class's vtable, by the class's name. Every game class has a "type function" (`mov eax, <CRC32 of the
// name>; ret`) in slot 8 of its vtable; the vtable is the one place in the exe's data that points at it. Returns 0
// unless the type function and then the vtable are each found exactly once; *typeFns / *vtables (optional) get the
// counts, for the log. Scans the whole exe: call it once at start, not every frame.
uintptr_t FindVtable(const char* className, int* typeFns = nullptr, int* vtables = nullptr);
}
