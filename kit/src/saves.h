#pragma once
#include <vector>

// Watches the game's save/load calls (Ubisoft Connect's UPLAY_SAVE_* functions in
// uplay_r1_loader64.dll, which runs inside the game) to know which save slot was
// loaded or written. Calls are only observed and passed through unchanged.
// Two plugins may both use it (Survival's meters and Character Editor's choices per save): the second one hooks over the
// first and each hears every call. A stand-in uplay_r1_loader64.dll is in Survival's test folder (test/fake_uplay.cpp).
namespace saves {

struct Event {
    enum Kind { Loaded, Saved } kind;
    unsigned slot;
};

// minBytes: reads/writes smaller than this are not game saves (slot 1 = 8 KB profile file).
// quietMs: a read only counts as "loaded" if no other save is read within this time.
//          The main menu reads every save at once to build its list; that burst is ignored.
bool Install(unsigned minBytes, unsigned quietMs);
// Returns and clears the events since the last call (thread-safe).
std::vector<Event> Poll();

}  // namespace saves
