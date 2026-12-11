#pragma once
// The game's own states of a character, as its AI asks them: "is the player in a dialogue?" and the like.
//
// How (Steam 1.5.6, read from the game's code 2026-12-11):
// every character has a state object (the game finds it from the character through one of its components). It keeps a
// list of state sets (+0xB00, count dword +0xB08 >> 17), each a 128-bit mask (+0x08 states 1-63, +0x10 states 64-127),
// guarded by a reader lock (+0x898). A state is on when any set has it. The states are numbered 1..~104; 0x4C is
// "in a dialogue": the AI condition GOAPPlayerInDialogueCondition and GOAPWaitForDialogueParams test it, and the game
// has a ready routine for it, exe+0x21E3AB0 = bool (unused, character) { obj = Resolve(character); return obj &&
// Test(obj, 0x4C); }. TFPC calls that routine (found by its bytes) on the camera thread, so it asks exactly what the
// game asks, with the game's lock.
#include <cstdint>

namespace gamestates {

// Finds the game's routines by their bytes; logs what it found. False = not found (other game version).
bool Init();
// The game's answer, on the game's camera thread only (the game's lookup keeps a per-thread cache): 1 = in a
// dialogue, 0 = not, -1 = cannot ask (not found, or it failed once: then never again).
int InDialogue(uintptr_t character);
// One state, through the game's own test (with its lock): 1 on, 0 off, -1 = can't ask. Camera thread only.
int Has(uintptr_t character, int state);
// On foot on the ground (test 13 log, 2026-12-11): on while walking, running, sneaking, aiming; off while hanging from
// a ledge or climbing (0x0A), jumping or falling (0x29, 0x1B), swimming (0x03 0x0F) and in dialogues.
constexpr int kOnFoot = 0x04;
// Every state that is on (for the log), read without the game's lock (read-only, a torn read is only a wrong log
// line); camera thread only (it calls the game's lookup). False = no state object.
bool Read(uintptr_t character, uint64_t mask[2]);
// The state numbers in a mask, "0x05 0x4C ..." (names for the ones we know).
void Describe(const uint64_t mask[2], char* out, size_t outSize);
constexpr int kInDialogue = 0x4C;

}  // namespace gamestates
