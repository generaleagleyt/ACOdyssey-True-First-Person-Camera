#pragma once
#include <cstddef>
#include <cstdint>
// Finding the hero's character the way the game itself does (Steam 1.5.6), for when the usual link is empty.
//
// Every mod finds the hero through one handle in the player data (PlayerProgressionManager + 0x1A50, filled
// lazily by the game). On some game starts that place holds unrelated inventory data instead (seen 2026-12-19 and
// 2026-12-24; a restart fixes it): every mod sees "no hero", or takes a piece of the game's code for the hero
// (a True First Person Camera player's log, 2026-12-19: "character" 00007FF69324F4E0, inside the exe), while the
// game plays on. The game itself finds
// its player through the current world:
//   - the current world: the routine at exe+0x18E1460 on 1.5.6 (the game's player-reset code asks it). It reads
//     the world-transition manager (a pointer in the exe; its +0x160 = the current world's handle) and, while a
//     transition flag is set, a world manager's list of worlds instead.
//   - the player data keeps one 0x28-byte record per world at +0x440 (dword +0x448 >> 17 = count): +0 the world,
//     +8 the hero in use, +0x10 the hero's character in that world (handles). The game's player reset rebuilds
//     the character at +0x10.
// Everything here only reads memory, through the reader it is given; nothing calls game code.

namespace herolink {

// Where the game keeps the three pointers the current-world routine reads (addresses inside the exe).
struct Globals {
    uintptr_t worlds = 0;      // the world manager (its list of worlds)
    uintptr_t transition = 0;  // the world-transition manager (the current world)
    uintptr_t flagIndex = 0;   // an object whose +0x56 word is the transition flag's bit number
};

// Reads n bytes at an address; false = could not be read.
using ReadFn = bool (*)(uintptr_t at, void* out, size_t n);

// The current-world routine's first bytes (unique in the 1.5.6 exe), and how long the pattern is.
extern const char* const kSigCurrentWorld;
constexpr size_t kSigBytes = 0x3D;

// Reads the three pointers' addresses out of the routine's code (`code` = its first kSigBytes bytes, found at
// `at`). False = the bytes are not the expected instructions.
bool Decode(const uint8_t* code, size_t n, uintptr_t at, Globals& out);

struct Found {
    uintptr_t world = 0;      // the current world (0 = none)
    uintptr_t character = 0;  // the hero's character in it (0 = none)
    int records = 0;          // per-world records in the player data
};
// The hero's character through the current world's record. `playerData` = the PlayerProgressionManager.
Found Find(ReadFn read, const Globals& g, uintptr_t playerData);

// Finds the routine in this process (call once at start; needs the sigscan module). False = not found (another
// game version, or a test stand-in): FromWorld then always answers 0.
bool Init();
bool Available();
// False for a "character" inside the game's exe image (what a broken usual link gives when the unrelated data there
// happens to pass the handle check). Always true when Init has not found the routine (stand-ins keep their own
// characters in the test host's image).
bool Plausible(uintptr_t character);
// Find() in this process with guarded reads: the hero's character, or 0. Cheap enough to call every frame. Logs
// (once per change) when the answer changes, as "<who>: ...".
uintptr_t FromWorld(uintptr_t playerData, const char* who);
// The same answer without the log line (for a mod's own state log: both ways side by side).
uintptr_t Peek(uintptr_t playerData);

}  // namespace herolink
