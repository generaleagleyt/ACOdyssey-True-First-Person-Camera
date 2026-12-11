#pragma once
// The player's head, hair, beard, eyes and headgear are not drawn in first person, but still cast their shadow.
//
// How (Steam 1.5.6, read from the game's code and game-tested 2026-12-11): the character's mesh holder (character +0x158) keeps one LODSelectorInstance per
// worn piece (+0x90 its asset: which piece; +0x98 up to 5 MeshInstanceData, one per level of detail). Each
// MeshInstanceData has a render proxy (+0x68, bit 0 a tag) pointing at two lists of draw records (+0x30, +0x38). A
// record's +0x88 (bits 0-16) says which passes draw it; pass 2 is the shadow. The proxy prepares its drawing from the
// records and keeps it: after a change it is told to drop it (vtable slot 4 with 1).
// The records belong to the MESH, not to the character: the same addresses through gear changes, the inventory and a
// rebuilt character (only the eyes get new ones each time), shared by every character wearing that mesh. So what is
// taken is remembered by record address and given back by address, checked against the passes the game itself
// would give the record (its material's, adjusted by its flags).
// When: taken every frame first person is drawn; given back on the first frame it is not (dialogue cameras, first
// person off), or when the camera thread goes silent (menus) for kCameraQuietMs.
#include <windows.h>

#include <cstdint>

namespace headhide {

// The game's camera thread, at the end of every call for a camera: firstPerson = this frame is drawn in first person
// (main.cpp decides; a short grace for calls that are neither). Takes or gives back the passes.
void Frame(uintptr_t character, bool firstPerson);
// The worker thread, every loop (~15 ms): gives back if the camera thread went silent; every ~250 ms (at once when a
// piece is gone) finds the head pieces and logs what the character wears when that changes.
void Tick(uintptr_t character);
// HideHead (the ini / Mod Menu); passes = the pass bits taken from the head pieces (0 = all but the shadow pass; a
// test setting, [Test] HeadPasses).
void SetEnabled(bool on, uint32_t passes);

}  // namespace headhide
