#pragma once
// The game's own states of a character, as its AI asks them: "is the player in a dialogue?" and the like.
// (First written for True First Person Camera 0.3.1;
// game-confirmed 2026-12-11: state 0x4C goes on and off with every conversation.)
//
// How (Steam 1.5.6): every character has a state object (the game finds it from the character through one of its
// components). It keeps a list of state sets (+0xB00, count dword +0xB08 >> 17), each a 128-bit mask (+0x08 states
// 1-63, +0x10 states 64-127), guarded by a reader lock (+0x898). A state is on when any set has it. 0x4C is "in a
// dialogue": the AI condition GOAPPlayerInDialogueCondition tests it, and the game has a ready routine for it,
// exe+0x21E3AB0 = bool (unused, character). This module calls that routine (found by its bytes).
//
// Threads: call from a game thread (a camera hook, or the render thread in Present). The game's state lookup keeps a
// per-thread cache: compiler thread-local storage (there on every thread) holding a 24-byte block the engine's
// allocator makes the first time a thread asks. Never from a thread the mod made itself.
#include <cstddef>
#include <cstdint>

namespace gamestates {

constexpr int kInDialogue = 0x4C;

// Finds the game's routines by their bytes; logs what it found. False = not found (other game version).
bool Init();
// The game's answer for this character (player::Character()): 1 = in a dialogue, 0 = not, -1 = cannot ask (not
// found, no character, or the routine failed once: then never again; logged).
int InDialogue(uintptr_t character);
// Every state that is on (for logs), read without the game's lock (a torn read is only a wrong log line).
// False = no state object.
bool Read(uintptr_t character, uint64_t mask[2]);
// The state numbers in a mask, "0x05 0x4C ..." (names for the ones we know).
void Describe(const uint64_t mask[2], char* out, size_t outSize);

}  // namespace gamestates
