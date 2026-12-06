#pragma once
// The game's camera position data in memory: "IdealOffsetData" objects (reference doc, section 6b). Each one is a
// vtable pointer, the header 01 00 01 01 00 00 00 00, then 12 positions (sideways, back, up) as 36 floats at +0x10.
// One object per camera situation and angle; about 500 exist from the title screen on.
//
// Objects are found by their class (vtable + header), never by the numbers they hold: memory that merely holds
// similar numbers is other game data (writing to it crashed the game, ACO Research 1.1.0).
#include <windows.h>

#include <cstdint>
#include <vector>

namespace camdata {

constexpr size_t kArrayAt = 0x10;  // the 12 positions start here
constexpr int kFloats = 36;        // 12 x (sideways, back, up)
constexpr size_t kObjectBytes = kArrayAt + kFloats * 4;

// The class's vtable: the stand-in game's (TestHost export SurvivalTest_CameraVtable), the known Steam 1.5.6 address
// if it checks out, else searched for (another game build). 0 = not found (logged). Remembered after the first call.
uintptr_t Vtable();

struct ScanStats {
    double seconds = 0, gigabytes = 0;
    int regions = 0;
    size_t badHeader = 0, badNumbers = 0;  // vtable matches that were not camera data
};
// Every object of the class in the game's writable memory, in address order (a few seconds; call from a background
// thread). Skips every thread's stack (a copy there is not camera data, and changing it can end the game).
std::vector<uintptr_t> FindObjects(ScanStats* stats = nullptr, size_t maxObjects = 20000);

// One object's 36 numbers. False = it is no longer a camera data object (freed, reused) or unreadable.
bool Read(uintptr_t obj, float* out);
// Writes 36 numbers, only if the object is still one of the class right before. False = not written.
bool Write(uintptr_t obj, const float* numbers);

// Copies that may fail (memory freed meanwhile) without crashing.
bool SafeRead(uintptr_t from, void* to, size_t n);
bool SafeWrite(uintptr_t to, const void* from, size_t n);

}  // namespace camdata
