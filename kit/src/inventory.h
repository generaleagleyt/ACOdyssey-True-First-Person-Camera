#pragma once
// Reading the player's bag and removing one item, using the game's own routines.
// How the routines are called was learned from the Hash Item Remover (an unobfuscated
// .NET tool) and checked by disassembling Steam 1.5.6; see the developer notes.
#include <cstdint>
#include <string>
#include <vector>

namespace inventory {

// Finds the game's inventory code by fingerprint and logs what it found.
// Returns false (eating stays off, meters still work) if anything is missing.
bool Init();
bool Available();
// Address of the game's player-data pointer (exe+0x5B01C48 on 1.5.6), or 0 if not found / stand-in.
uintptr_t ManagerGlobal();

// True while a background removal is running (one at a time).
bool Busy();

// Holds back the jobs that change the bag (remove, add, buy) while `on`: a job started meanwhile waits (up to
// kHoldMaxWaitMs) and reads the bag only once the hold ends. Counts are not held. The mod turns this on during
// loading screens and for a moment after: the game crashed (2026-12-06) when a bite's removal ran 2.5 s after a
// fast travel, while the game was still tearing down the old area.
void HoldGameCalls(bool on);
bool GameCallsHeld();

// A watched item: every bag read (count, eat, add, buy...) also counts it, so it is known without jobs of its own.
void SetWatched(unsigned long long id);
// Forgets the last count (after a loading screen, a menu...): WatchedCount says -1 until the next bag read.
void ForgetWatched();
// The watched item's count at the last bag read (-1 = not read since SetWatched/ForgetWatched), and when (GetTickCount64).
int WatchedCount(unsigned long long* when = nullptr);

// Starts a background job: removes `amount` of the first id in `wanted` that the player
// carries, from one stack. `tag` is handed back in the result.
bool StartRemove(const std::vector<unsigned long long>& wanted, int amount, int tag);
inline bool StartConsumeOne(const std::vector<unsigned long long>& wanted, int tag) { return StartRemove(wanted, 1, tag); }
// Like StartRemove, but takes as many as one stack holds, at most `most` (the result's `amount` says how many).
bool StartRemoveUpTo(const std::vector<unsigned long long>& wanted, int most, int tag);

// Starts a background add: gives `amount` of `itemId` with the game's "get item" routine and checks it
// arrived. Result kind Added = in the bag (itemCount = how many are carried now).
bool StartAdd(unsigned long long itemId, int amount, bool popup, int tag);

// Starts a background purchase: if the player has `price` of `payId` in one stack, adds `amount` of
// `itemId` to the bag with the game's own "get item" routine (with its "+1" pop-up if `popup`), checks
// it arrived, and only then removes the price. Result kind Removed = bought.
bool StartBuy(unsigned long long payId, int price, unsigned long long itemId, int amount, bool popup, int tag);

// Starts a background count: Result kind Counted, itemCount = how many of `itemId` the bag holds (0 = none).
// `alsoLocate`: also count this item (Result.itemCount2) and find its biggest stack (Result.slotAddr2).
bool StartCount(unsigned long long itemId, int tag, unsigned long long alsoLocate = 0);

struct Result {
    enum Kind { Removed, NoneCarried, NotEnough, Failed, Added, Counted } kind;
    int tag;
    unsigned long long id;  // the item removed (Removed only)
    int left;               // how many of that item are still carried in all stacks (-1 = not seen yet)
    std::string error;      // Failed only: short reason for the log
    int amount = 0;         // how many were to be removed (StartRemoveUpTo: how many were)
    int stackBefore = 0;    // the chosen stack's count before (NotEnough: the most in one stack)
    int stackAfter = -1;    // the same stack's count after (0 = gone, -1 = not seen yet)
    int itemCount = -1;     // StartBuy: how many of the bought item are carried now (-1 = not seen)
    uintptr_t slotAddr = 0; // Counted: the item's biggest stack in the game's bag (0 = none / stand-in)
    uintptr_t slotAddr2 = 0;// Counted: the same for StartCount's `alsoLocate`
    int itemCount2 = -1;    // Counted: how many of `alsoLocate` the bag holds (-1 = not asked)
};
// Non-blocking: returns the finished job's result once.
bool PollResult(Result& out);

}  // namespace inventory
