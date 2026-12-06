#pragma once
// Finding the player's skeleton in memory.
//
// Nothing about the skeleton's layout is known yet (the Skeleton/SkeletonComponent classes live in the obfuscated
// code). So the search is by shape: it follows pointers out of the player's character (up to 4 steps) and looks for
// arrays of 12+ transforms in a row (4x4 matrices, 3x4 matrices or quaternion + position) whose positions sit on the
// player's body: within 2.6 m of the character's feet in the world ("world" space), or within 2.6 m of 0,0,0 ("model"
// space, relative to the character). It only reads memory, never writes.
#include <cstdint>
#include <string>
#include <vector>

#include "common.h"

namespace bones {

enum Kind : int {
    Mat44 = 0,    // 4x4 rows, position at +0x30, stride 0x40
    QuatPos,      // quaternion +0x00, position +0x10, stride 0x20
    QuatPosScale, // quaternion +0x00, position +0x10, scale +0x20, stride 0x30
    Mat34T,       // 3 rows of 4 (rotation | position): position at +0x0C, +0x1C, +0x2C, stride 0x30
    Mat43,        // 4 rows of 3 (rotation rows, then position): position at +0x24, stride 0x30
    kKinds
};
const char* KindName(int k);
int Stride(int k);

struct Run {
    uintptr_t addr = 0;  // first transform
    int kind = 0;
    int count = 0;
    bool model = false;  // positions relative to the character (else world positions)
    float zMin = 0, zMax = 0;  // heights above the character's feet when found
    int depth = 0;
    std::string path;    // how it was reached from the character (for the log)
};

// Reads the position of transform `index` of a run (raw: model or world, as stored). Fast (camera thread).
bool Position(uintptr_t entry, int kind, hc::V3& out);

// The full search (worker thread; ~1 s). Fills `all` with every run found, best first. Returns false if none.
bool Search(uintptr_t character, std::vector<Run>& all);

}  // namespace bones
