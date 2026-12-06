#pragma once
// The game's final camera position (Steam 1.5.6).
//
// Each frame the game's camera works out where it is (camera object +0x60 position, +0x70 rotation quaternion,
// +0x80 field of view) and then copies those into +0x90 / +0xA0 / +0xB0, which the picture is drawn from
// (exe+0xF6C0885, the spot Otis_Inf's photo-mode camera tools for ACO use, found by their published pattern).
// Install() puts a jump over that copy into our own code: the callback sees the camera object and the values about
// to be copied, and may change them. (Since 0.4.0 the head camera also writes +0x60 while aiming, so the game's
// aim line starts on the player's line of view; the game recomputes it every frame.)
#include <cstdint>

namespace camhook {

// cam = the camera object; pos = 4 floats (x, y, z, w); quat = 4 floats (rotation); fov = the field of view about
// to be drawn (eax, from +0x80). Runs on one of the game's worker threads (not always the same one: keep no
// per-thread state), once per camera per frame: keep it short and never throw.
using Callback = void (*)(uintptr_t cam, float* pos, float* quat, float* fov);

bool Install(Callback cb);
bool Installed();

}  // namespace camhook
