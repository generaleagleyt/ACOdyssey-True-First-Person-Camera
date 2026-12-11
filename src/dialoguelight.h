#pragma once
// The game's dialogue light ("light rig"): in a dialogue the game lights the one who speaks with a rig of lights; when
// the speaker changes it takes the old rig away and puts up the new one. In first-person dialogues (DialogueFirstPerson
// with the head camera on) every rig put up stays lit until the dialogue is over, so the NPCs stay visible.
//
// How (Steam 1.5.6, read from the game's code 2026-12-11): the
// dialogue's lighting object keeps its rigs in two parallel arrays (+0xB0 keys, count dword +0xB8 >> 17; +0x08 rig
// instances, DialogueLightRigInstance). exe+0x2B719A0 (lighting, owner, wanted list) syncs them to the wanted list
// ({items, count << 17}; an item and a key match on +0x58 dword and +0x50 qword): kept, built (the light appears),
// or torn down (vtable +0x60, then deleted: the light goes). Hooked: while keeping, the rigs already lit are added to
// the wanted list, so none is torn down; the game's own list goes through untouched otherwise.
// Game test 11 (2026-12-11): that sync runs every frame and one rig set can serve a whole dialogue: the light comes
// and goes INSIDE each rig. exe+0x2B7B5E0 updates each rig every frame: places its lights by the shot's frame and sets
// their brightness (0 = off). Hooked too: while keeping, a rig the game puts out is placed by the frame it had when
// last lit, at its brightness then.
#include <cstdint>

namespace dialoguelight {

// Finds and hooks the routine; logs what it found. False = not found (other game version): the game's light as is.
bool Init();
// The worker, every loop: true while a dialogue is drawn in first person (keep every rig lit).
void SetKeep(bool keep);
// The camera hook, every frame: the game's camera and the player's feet (the log says where a light's shot is).
void SetRefs(const float cam[3], const float feet[3]);
// For the stats line, counts since the last call: sync calls, rigs kept lit by the sync; per-rig updates, rigs put
// back on.
void TakeCounts(unsigned& calls, unsigned& kept, unsigned& rigCalls, unsigned& rigKept);

}  // namespace dialoguelight
