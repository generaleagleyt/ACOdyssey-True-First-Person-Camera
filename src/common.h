#pragma once
// Small helpers shared by the head-camera experiment's files.
#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace hc {

struct V3 {
    float x = 0, y = 0, z = 0;
};
inline V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline V3 operator*(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
inline float Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline float Len(V3 a) { return std::sqrt(Dot(a, a)); }
inline V3 Cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }

inline bool Valid(uintptr_t p) { return p > 0x10000 && p < 0x7FFFFFFFFFFFull; }
inline uintptr_t ExeBase() { return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)); }

// Read of an address we already know (the camera's thread; fast). Plain data only, so SEH works.
inline bool Read(uintptr_t addr, void* out, size_t n) {
    if (!Valid(addr)) return false;
    __try {
        std::memcpy(out, reinterpret_cast<const void*>(addr), n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
inline uintptr_t ReadPtr(uintptr_t addr) {
    uintptr_t v = 0;
    return Read(addr, &v, sizeof v) ? v : 0;
}

// Read of an address found by following pointers (the searches): only plain committed memory, never a guard page
// (touching one would switch the guard off: thread stacks grow through guard pages), through ReadProcessMemory so a
// page freed meanwhile only fails the read. Returns the bytes read (0 = none); clips at the end of the region.
size_t ReadSafe(uintptr_t addr, void* out, size_t n);

// The player's character (0 = none: title screen, loading).
uintptr_t Character();
// Finds the player-data pointer (inventory fingerprint) or the stand-in's export. False = no character ever.
bool InitCharacter();
// The character's world matrix (4x4 floats, rows = axes, row 3 = position) at character + offset found at runtime.
bool CharacterMatrix(uintptr_t ch, float* m16);
// A rigid 4x4 transform (unit rows at right angles, w column 0 0 0 1).
bool IsRigid(const float* m);

}  // namespace hc
