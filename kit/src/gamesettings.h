#pragma once
// The game's own settings object in memory (Steam 1.5.6): the options menu and ACOdyssey.ini
// (Documents\Assassin's Creed Odyssey) fill it, and the game reads it while it runs.
//
// Field of view: FOVScale (the options' "Field of View" slider, 0.85-1.15 there; the ini takes more) is a float the
// camera code multiplies the field of view by each frame, unless AutoFOV (a byte) is on (reference doc, section 6b).
// Changing the float in memory changes the picture at once, exactly as the game's own setting does (cutscenes
// included or not, as the game decides), with no code patch.
//
// Found by the game's ini loader (fingerprint): the routine that reads "FOVScale" calls the settings getter
// (`mov rax, [rip+x]; ret`) and stores the value with `movss [rbx+0x344]` and AutoFOV with `mov [rbx+0x396], al`;
// the pointer and both offsets are taken from those instructions. In the stand-in game: its export
// SurvivalTest_GameSettings (a fake object with the same offsets).
#include <cstdint>

namespace gamesettings {

// Finds the settings object's pointer once (fingerprint; logged). False = not found: the functions below then do
// nothing and return false. Cheap after the first call.
bool Find();
// The game's FOVScale and AutoFOV now. False = not found, or the object does not exist yet (title screen, loading).
bool ReadFov(float& scale, bool& autoFov);
// Writes them (the game uses them from its next frame). False = not written.
bool WriteFov(float scale, bool autoFov);

}  // namespace gamesettings
