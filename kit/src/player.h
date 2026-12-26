#pragma once
#include <string>
// Finding the player's character in memory (Steam 1.5.6).
//
// The game keeps one "player data" object behind a fixed pointer (exe+0x5B01C48 on 1.5.6, the same
// pointer the inventory code uses). In it:
//   +0x140   the player's stat calculator: the max-health routine gets it only for the player
//   +0x1A50  a handle to the player's character in the world: [handle] = character, valid while
//            bit 31 of the dword at handle+8 is set (the game's own check; also the trainer's).
//            On some game starts this place holds other data; then the character is found the game's own
//            way, through the current world's player record (the herolink module: add it to aco_kit_use).
// The character's world position is a 4x4 matrix inside it; its offset is found at runtime (the
// first time a character is seen) and written to the log. See the developer notes.
#include <cstdint>

namespace player {

struct Vec3 {
    float x, y, z;
};

// Finds the player-data pointer (from the inventory fingerprint: call inventory::Init() first) and hooks the
// max-health routine (observe only). False = nothing found; the rest of the mod works without it.
bool Init();

// The player's character, or 0 (title screen, loading, not found).
uintptr_t Character();

// The character's world position in metres. False = not known right now.
bool Position(Vec3& out);
// True once Position has worked this session (so a false from it means "not now", not "never").
bool PositionEverFound();

// The player's health as the game last computed it: base health and maximum health.
// False until the game has recomputed the player's stats once (equipment change, level up, load...).
bool Health(int& base, float& max);

// The player's health right now (whole numbers, like the game). False until the game has changed the
// player's health once since the character appeared (taking a hit, regenerating...).
bool CurrentHealth(int& cur, int& max);
// True if the game's set-health routine is hooked (starving damage and blocked healing can work).
bool HealthAvailable();
// Share of every rise of the player's health that is kept (regeneration, healing): 1 = normal, 0 = none.
// A rise from 0 or below (respawn) is never cut.
void SetHealingFactor(float factor);
// Rises of the player's health since the last call: kept (count, health) and cut (count, health removed).
struct HealthStats {
    int rose = 0, roseHp = 0, cut = 0, cutHp = 0;
};
HealthStats TakeHealthStats();
// Lowers the player's health by `amount` with the game's own routine, never below `floorHp` (0 allowed).
// Returns the health now, or -1 if it isn't known.
int Hurt(int amount, int floorHp);
// Sets the player's health with the game's own routine.
bool SetHealthTo(int value);
// A defeat: the next time the game itself changes the player's health (on its own thread), the value becomes -1,
// which the game treats as death. KillNow does it at once from the calling thread (fallback).
void RequestKill();
bool KillPending();
bool KillNow();
// The player's level (0 = not seen yet; the game reports it when it recomputes the player's stats).
int Level();
// The player character's time scale (1 = normal, 0.85 = everything 15% slower: moving, animations, attacks).
// Leaves the value alone while the game uses it for its own effects. Cheap to call every frame.
bool SetSpeed(float factor);

// Whether the player is in water (Steam 1.5.6: two flag bytes in the character's FireComponent, found by its vtable;
// where they were found is logged once per character). Cheap after the first call for a character.
enum class Water { Unknown, Land, Swimming, Wading };  // Swimming includes diving; Wading = feet/knees in a river
Water WaterState();
// The candidate bytes behind WaterState, for the log (research).
std::string WaterDebug();

// Writes a memory snapshot for research (finding the swimming state): the character object (0x1000 bytes),
// 0x200 bytes behind every pointer in it, and the player data object (0x2000 bytes). False = no character.
bool DumpProbe(const wchar_t* path);

// One log line with everything the module knows now (character, position, health).
void LogState(const char* why);

}  // namespace player
