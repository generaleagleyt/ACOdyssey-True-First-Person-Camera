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
// a ledge or climbing (0x0A), jumping, falling (0x1B, 0x29, 0x03 0x0F), swimming and in dialogues.
constexpr int kOnFoot = 0x04;
// Where the player is, as the game's own navigation filter asks it (exe+0x20EC6C0, NavigationSpaceFilter: 0x12, else
// 0x11, else 0x0F, else the ground) and its underwater bubble effect (UnderwaterBubbleFXComponent tests 0x12). The
// logs of 0.3.1 tests 10-16 agree for 0x0F: on between every jump's start (0x1B / 0x29) and its landing (0x3F).
constexpr int kInAir = 0x0F;
constexpr int kInWater = 0x11;     // swimming on the surface
constexpr int kUnderwater = 0x12;  // diving
// Hanging from a ledge or climbing (0x0A), and the moves onto and off a ledge (0x2A: dropping into a hang over an edge,
// letting go). Seen in the 0.3.1 test logs (test 13, 2026-12-12 08:02: 0x2A 0.5 s, then 0x0A).
constexpr int kClimbing = 0x0A;
constexpr int kLedgeMove = 0x2A;
// Moving about freely (0.3.2 test 2 log, 2026-12-12): on with 0x04 while standing, walking, running (with 0x06) and
// sneaking (with 0x09 0x18); off in every action: takedowns (0x15), the bow out / aiming (0x1D 0x2F 0x5B / 0x5C),
// landing (0x3F), fighting moves (0x04 alone, 0x64, 0x45, 0x4E), in the air, hanging, swimming.
constexpr int kFreeMove = 0x05;
constexpr int kLanding = 0x3F;  // with 0x04, the moment after a jump or a drop lands (0x0F off)
// A takedown (assassination) in progress: on for each of 5 in the test-2 log (sneaking, standing, from the air), with
// 0x16; 0x54 too for the sneaking one. The game's camera narrows its view and swings out meanwhile.
constexpr int kTakedown = 0x15;
// A high fall (sail/fall test 2, 2026-12-13: 4 of 4 jumps from tall places, with 0x0F): 0x31 for the first ~0.75 s,
// then 0x32 until the landing (0x04 0x3F). Plain jumps and drops are 0x03 0x0F only. The mid-air flip comes in the
// last ~0.5 s of 0x32; a landing roll follows in 0x3F (the head's pitch goes all the way round in both).
constexpr int kHighFall = 0x31;
constexpr int kHighFallLate = 0x32;
// On the big ship (sail tests, 2026-12-13): 0x23 0x25 0x53 on together while sailing (0x04 0x05 off); fast sailing
// changes none of them (only the camera's setup). 0x53 is the one tested.
constexpr int kOnShip = 0x53;
// Every state that is on (for the log), read without the game's lock (read-only, a torn read is only a wrong log
// line); camera thread only (it calls the game's lookup). False = no state object.
bool Read(uintptr_t character, uint64_t mask[2]);
// The state numbers in a mask, "0x05 0x4C ..." (names for the ones we know).
void Describe(const uint64_t mask[2], char* out, size_t outSize);
constexpr int kInDialogue = 0x4C;

}  // namespace gamestates
