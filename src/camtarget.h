#pragma once
// What the game's camera follows, as the game itself decides it (0.3.2).
//
// How (Steam 1.5.6; the game's code and test recordings, 2026-12-12): the gameplay camera is
// driven by "camera data" records (class CameraData), one per situation: running, sneaking, aiming, a takedown, the
// predator arrow's flight... Every frame the camera's code reads the records in use. One of its readers (in the .tls
// code, exe+0xE884260, found by its bytes) gets the record at [its second argument + 0x18] and reads the record's
// offsets (+0x5B0). Every record holds a "target tracker" at +0x6D0: the object that tells the camera what to look
// at. In the recording: MainBehaviorTargetTracker (the player) on foot, sneaking, aiming, in takedowns, hanging;
// RideableTargetTracker on a horse; MenuCameraTargetTracker in menus; EntityTargetTracker on loading screens; and
// ProjectileTargetTracker only for the predator arrow's flight (9 of 9 shots: in use from the shot to the arrow's
// end, both presets). TFPC watches that reader and checks the tracker's class (its type id: the vtable's slot 8
// returns it).
#include <cstdint>

namespace camtarget {

// Watches the game's reader (or the stand-in's, test\testhost.cpp). MinHook must be initialised; call during setup.
// Logs the result. False = not found (another game version): ArrowFlying() then answers -1.
bool Install();
// The game's camera follows the predator arrow: a record with a ProjectileTargetTracker was read within the last
// kFreshS. 1 yes, 0 no, -1 = can't tell (not watched).
int ArrowFlying();
// The game's camera is on the big ship's fast-sailing setup ("Trireme Travel ACD", the camera far behind the ship
// while sailing at full speed): a record holding its numbers was read within the last kFreshS. 1 yes, 0 no, -1 can't
// tell (not watched). The record is known by its numbers as the game data ships them (vanilla and Ascension; each
// set belongs to that one record in the game's data).
int FastSailing();
unsigned FastSailReads();
// Records read so far, and of them the arrow's (for the log)
unsigned Reads();
unsigned ArrowReads();

}  // namespace camtarget
