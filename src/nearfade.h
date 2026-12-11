#pragma once
// Scenery near the camera (statues, columns, stall roofs, tent cloth...) stays solid in first person.
//
// How the game does it (its shaders, 2026-12-11): every material pixel shader with the camera fade compares the pixel's
// distance from the eye with CameraTAAFadeStartDist (about 2 m) in the PassParams constant buffer; closer, and the
// material is flagged for it, every other pixel (a checkerboard) is thrown away, which the game's anti-aliasing blends
// into see-through. The game writes PassParams with Map(WRITE_DISCARD) on its DirectX 11 context; this module waits
// for the Unmap, checks the buffer really is PassParams seen from the first-person camera, and sets that distance to 0
// (never) while first person is drawn. Idea and offsets from another modder's fix (Ubisoft Connect build); checked
// against the Steam build's shaders.
#include <windows.h>

namespace nearfade {

// Hooks the game's device context once the overlay has the game's device. Call from the worker thread now and then:
// 0 = waiting for the device, 1 = hooked, -1 = could not hook (logged; the game's fade stays).
int TryInstall();
// NoSceneryFade (the ini / Mod Menu)
void SetEnabled(bool on);
// The camera thread: where the first-person camera is drawn this frame (world metres). The fade is changed only while
// this was called in the last half second, and only in buffers whose eye is near this spot.
void SetEye(float x, float y, float z);

struct Stats {
    unsigned maps = 0;        // constant buffers of PassParams' size written by Map (while first person was drawn)
    unsigned updates = 0;     // ... by UpdateSubresource
    unsigned changed = 0;     // PassParams buffers whose fade distance was set to 0
    unsigned otherEye = 0;    // PassParams-shaped, but seen from elsewhere (shadows, reflections, the game's own view)
    unsigned notShape = 0;    // that size, but not PassParams
    unsigned alreadyOff = 0;  // PassParams with the fade distance already 0
    float gameDist = 0.0f;    // the game's own fade distance, last seen
    unsigned bytes = 0;       // the buffer's size, last changed
    float eyeOff = 0.0f;      // m: the nearest "other eye" from the drawn camera (for the log)
};
// Since the last call (counts reset).
Stats TakeStats();

}  // namespace nearfade
