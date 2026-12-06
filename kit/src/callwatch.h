#pragma once
// Watching calls to a game routine without changing it (used by the torch rules and the research probes).
//
// Each watched routine gets a small machine-code stub: it saves the argument registers (rcx, rdx, r8, r9, also
// rax/r10/r11 and xmm0-5), calls the callback with them, restores everything and jumps on to the game's code. So any
// routine can be watched whatever its arguments are (floats, stack arguments), and the game never sees a difference.
// The stubs carry unwind data, so stack walks and crash reports pass through them.
#include <cstdint>

namespace callwatch {

// What the callback gets: the registers at the moment the routine was entered.
// regs[0..7] = r11, r10, rax, r9, r8, rdx, rcx, return address; regs[8..11] = the caller's shadow space;
// regs[12..] = stack arguments 5, 6...
enum Reg { R11 = 0, R10 = 1, RAX = 2, R9 = 3, R8 = 4, RDX = 5, RCX = 6, RET = 7, ARG5 = 12 };
using Callback = void (*)(int user, const uint64_t* regs);

// Hooks `target` (MinHook must be initialised). Returns false if it could not be hooked. Not thread-safe: call it
// during setup (under the plugin's hook-setup lock). `user` is handed back to the callback.
bool Watch(uintptr_t target, Callback cb, int user);

// How many stubs can still be made.
int Room();

}  // namespace callwatch
