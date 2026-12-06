#pragma once
// Hearing about moments in the game (a menu opened, meditation started, a loading screen began...) by hooking the
// constructors of the game's event objects, found by class name (reference doc: "Game events"). Each mod hands in
// its own list of classes; an event's kind is its index in that list.
//
// A mod keeps its list next to an enum of the same order, e.g.
//     enum Kind : int { MenuEnter, MenuExit, kKindCount };
//     const gameevents::Watch kEvents[kKindCount] = {{"OnEnterMenuEvent", "SurvivalTest_MenuEnterCtor"}, ...};
#include <windows.h>

#include <cstdint>
#include <vector>

namespace gameevents {

constexpr int kMaxKinds = 96;  // longest list one plugin may hand in

struct Watch {
    const char* className;          // the game class (its type id = CRC32 of the name)
    const char* testExport;         // the stand-in game's (TestHost) constructor export; nullptr = none
    bool destructor = false;        // hook the class's deleting destructor instead (the object going away)
    const char* label = nullptr;    // name in the log; nullptr = className
};

// Finds and hooks each entry's constructor (or destructor). `watch[i]`: in = wanted, out = watched; nullptr = all
// wanted. Returns how many are watched. Call once, with at most kMaxKinds entries; the table must stay alive.
int Install(const Watch* table, int count, bool* watch = nullptr);

// The entry's label (or class name).
const char* Name(int kind);

// The shared starting routine the constructor of `kind` calls first (0 = unknown). For the research object log.
uintptr_t BaseOf(int kind);

struct Event {
    int kind;
    ULONGLONG tick;    // GetTickCount64 when the game created the event
    uintptr_t caller;  // exe offset of the code that created it (for the log)
};
// Events since the last call. Repeats of the same kind within a moment are merged (the game builds each event
// more than once).
std::vector<Event> Poll();

}  // namespace gameevents
