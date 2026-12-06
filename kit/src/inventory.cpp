#include "inventory.h"

#include <windows.h>
#include <intrin.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>

#include "log.h"
#include "sigscan.h"

namespace inventory {
namespace {

// ---- Tuning (behaviour, not UI) -------------------------------------------------
constexpr int kVerifyTries = 12;          // checks that the item really left the bag...
constexpr DWORD kVerifyStepMs = 50;       // ...this far apart (the Hash Item Remover uses the same)
constexpr DWORD kRemoveTimeoutMs = 15000; // give up waiting for the game's remove routine
constexpr int kMaxSlots = 32768;          // the bag header can describe at most 2^15 slots
constexpr DWORD kHoldStepMs = 50;         // a held job checks this often whether the hold is over...
constexpr DWORD kHoldMaxWaitMs = 120000;  // ...and gives up after this long (a loading screen can last 40 s and more)

// ---- Game fingerprints (Steam 1.5.6). Each must match exactly once. ---------------
// "inventory list": loads the inventory-manager pointer, then calls two lookups.
const char* kSigInventoryList =
    "48 8B 0D ?? ?? ?? ?? 41 B0 01 49 8B D6 E8 ?? ?? ?? ?? 48 85 C0 74 ?? 48 8B C8 E8 ?? ?? ?? ?? 4C 8B C6 48 89 44 24 "
    "?? 48 8B D5 48 8D 4C 24 ?? E8 ?? ?? ?? ?? 85 C0 74 ??";
// "inventory manager": the object whose byte at +0x49 picks the player's bag.
const char* kSigInventoryManager =
    "48 8B 1D ?? ?? ?? ?? 48 8B 01 FF 90 A0 00 00 00 0F B6 4B 49 48 8B 5C 24 ?? 48 8B 00 48 8B 0C C8 48 85 C9 74 ?? 48 "
    "8B 01 4C 8B C7 48 8B D6 48 8B 74 24 ?? 48 83 C4 ?? 5F 48 FF 60 60";
// "item lookup" = the game's "get item" routine (exe+0x2BDDE80 on 1.5.6): GetItem(id, amount, level,
// popup, source). The cheat table's "Inventory: Get Item" calls it; also the Hash Item Remover's build check.
const char* kSigItemLookup =
    "48 89 6C 24 ?? 48 89 74 24 ?? 57 48 83 EC ?? 8B EA 41 0F B6 F1 48 8B D1 41 8B F8 48 8D 0D ?? ?? ?? ?? 41 B9 AB 75 "
    "90 C6 45 33 C0";
// "tls index": reads the exe's thread-local-storage index.
const char* kSigTlsIndex = "8B 05 ?? ?? ?? ?? 48 81 C2 10 14 00 00";
// "thread init": sets up the engine's per-thread state for a thread the engine didn't create.
const char* kSigThreadInit = "48 89 5C 24 ?? 48 89 74 24 ?? 57 48 83 EC ?? 0F AE 5C 24 ?? 8B 44 24 ?? 89 D7 0F BA E8 0F";
// "remove item": the game's exact-instance remove routine (exe+0x2899B20 on 1.5.6).
const char* kSigRemoveItem =
    "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 54 41 56 41 57 48 83 EC 50 4C 8B F9 45 8B F0 48 8B "
    "0D ?? ?? ?? ?? 33 ED 4D 8B E1 48 8B F2 8B FD 48 8D 99 4C 04 00 00 4C 8B C3 E8 ?? ?? ?? ?? 8B 4B 08 C1 E9 11 C1 E1 "
    "03 48 03 0B 48 3B C1 74 ?? 48 8B 38 40 38 AF 5D 05 00 00 0F 85 ?? ?? ?? ?? 48 8B 0D ?? ?? ?? ?? 41 B0 01 48 8B D6";

// Offsets inside game objects (from the Hash Item Remover, Steam 1.5.6).
constexpr uintptr_t kOwnerOffset = 0xB0;       // manager + 0xB0 is passed to both lookup and remove
constexpr uintptr_t kInnerOffset = 0x10;       // object holding the bag table
constexpr uintptr_t kVfuncBagTable = 0xA0;     // its virtual function returning the table
constexpr uintptr_t kBagIndexOffset = 0x49;    // byte in the "inventory manager" object
constexpr uintptr_t kBagStartAdjust = 0x24;    // table entry - 0x24 = bag header
constexpr uintptr_t kSlotSize = 32;            // per slot: +0 count, +8 instance, +16 item settings
constexpr unsigned kSlotCountShift = 17;       // header +8 holds (slot count << 17)
constexpr uintptr_t kTlsScratchSlot = 0x2498;  // engine per-thread pointer the remove routine needs
constexpr uintptr_t kTlsScratchMarker = 0xB40; // set to -1 in that scratch block

struct Native {
    uintptr_t managerGlobal = 0;  // address of the inventory-manager pointer
    uintptr_t fnOwner = 0;        // lookup 1
    uintptr_t fnInventory = 0;    // lookup 2
    uintptr_t bagIndexGlobal = 0; // address of the "inventory manager" object pointer
    uintptr_t tlsIndex = 0;       // address of the exe's _tls_index
    uintptr_t fnThreadInit = 0;
    uintptr_t fnRemove = 0;
    uintptr_t fnGetItem = 0;
} g_n;

struct Slot {
    uintptr_t addr;
    uintptr_t settings;  // identifies the stack across snapshots
    unsigned long long id;
    int count;
};

// Test backend: TestHost.exe exports these; the game never does.
using TestSnapshotFn = int (*)(unsigned long long* ids, int* counts, int max);
using TestRemoveFn = int (*)(unsigned long long id, int amount);
TestSnapshotFn g_testSnapshot = nullptr;
TestRemoveFn g_testRemove = nullptr;
TestRemoveFn g_testAdd = nullptr;  // same shape: (id, amount)

bool g_available = false;
std::atomic<bool> g_busy{false};
std::atomic<bool> g_hold{false};  // HoldGameCalls
std::mutex g_mutex;
std::deque<Result> g_results;

bool Valid(uintptr_t p) { return p > 0x10000 && p < 0x7FFFFFFFFFFFull; }

uintptr_t Base() { return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)); }

uintptr_t FindOnce(const char* name, const char* pattern) {
    int count = 0;
    uintptr_t at = sigscan::Find(pattern, &count);
    if (count == 1) {
        LOG("inventory: '%s' found at exe+0x%llX", name, static_cast<unsigned long long>(at - Base()));
        return at;
    }
    LOG("inventory: '%s' has %d matches (need exactly 1)", name, count);
    return 0;
}

uintptr_t RipTarget(uintptr_t insn, int dispOffset, int insnLen) {
    return insn + insnLen + *reinterpret_cast<const int32_t*>(insn + dispOffset);
}

uintptr_t CallTarget(uintptr_t insn) {
    if (*reinterpret_cast<const uint8_t*>(insn) != 0xE8) return 0;
    return RipTarget(insn, 1, 5);
}

// ---- Raw game calls. Plain data only, so structured exception handling can guard them. ----

// Returns the bag header (pointer to slot array, then slot count << 17), or 0.
uintptr_t LookupBagRaw() {
    __try {
        uintptr_t mgr = *reinterpret_cast<uintptr_t*>(g_n.managerGlobal);
        uintptr_t bagIndexObj = *reinterpret_cast<uintptr_t*>(g_n.bagIndexGlobal);
        if (!Valid(mgr) || !Valid(bagIndexObj)) return 0;
        auto owner = reinterpret_cast<uintptr_t (*)(uintptr_t, uintptr_t, uint8_t)>(g_n.fnOwner);
        uintptr_t r = owner(mgr, mgr + kOwnerOffset, 1);
        if (!Valid(r)) return 0;
        auto inv = reinterpret_cast<uintptr_t (*)(uintptr_t)>(g_n.fnInventory);
        uintptr_t o = inv(r);
        if (!Valid(o)) return 0;
        uintptr_t inner = *reinterpret_cast<uintptr_t*>(o + kInnerOffset);
        if (!Valid(inner)) return 0;
        uintptr_t vtable = *reinterpret_cast<uintptr_t*>(inner);
        if (!Valid(vtable)) return 0;
        auto tableFn = reinterpret_cast<uintptr_t (*)(uintptr_t)>(*reinterpret_cast<uintptr_t*>(vtable + kVfuncBagTable));
        uintptr_t table = tableFn(inner);
        if (!Valid(table)) return 0;
        uintptr_t entries = *reinterpret_cast<uintptr_t*>(table);
        if (!Valid(entries)) return 0;
        uint8_t idx = *reinterpret_cast<uint8_t*>(bagIndexObj + kBagIndexOffset);
        uintptr_t entry = *reinterpret_cast<uintptr_t*>(entries + idx * 8ull);
        if (!Valid(entry)) return 0;
        return entry - kBagStartAdjust;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

// Fills `out` with live slots; returns the number, or -1 if the bag isn't readable.
int SnapshotRaw(uintptr_t bag, Slot* out, int max) {
    __try {
        uintptr_t first = *reinterpret_cast<uintptr_t*>(bag);
        uint32_t n = *reinterpret_cast<uint32_t*>(bag + 8) >> kSlotCountShift;
        if (!Valid(first) || n == 0) return -1;
        int k = 0;
        for (uint32_t i = 0; i < n && k < max; ++i) {
            uintptr_t s = first + i * kSlotSize;
            int count = *reinterpret_cast<int*>(s);
            if (count <= 0) continue;
            uintptr_t settings = *reinterpret_cast<uintptr_t*>(s + 16);
            if (!Valid(settings)) continue;
            uintptr_t p1 = *reinterpret_cast<uintptr_t*>(settings + 32);
            if (!Valid(p1)) continue;
            uintptr_t p2 = *reinterpret_cast<uintptr_t*>(p1 + 8);
            if (!Valid(p2)) continue;
            unsigned long long id = *reinterpret_cast<unsigned long long*>(p2 + 16);
            if (!id) continue;
            out[k++] = {s, settings, id, count};
        }
        return k;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

struct RemoveJob {
    uintptr_t slot;  // remove: the slot; add: unused
    int amount;
    int result;      // 1 done, 0 refused, -1 crashed
    unsigned long long addId = 0;  // non-zero = add this item instead of removing
    bool popup = true;
};
constexpr unsigned kGetItemLevelAuto = 0;  // level 0 = scale to the player (cheat table: "Autoscale")
constexpr unsigned kGetItemSourceLoot = 2; // where the item "came from"; 2 = loot (cheat table)

// Gives this thread the engine state the game's inventory routines expect (as the Hash Item Remover and
// the cheat table do for their injected threads). Only the one game-call worker thread runs this: the engine
// is told about it once, and each call gets the scratch block set up as on a fresh thread.
uint8_t* g_scratch = nullptr;   // the worker's scratch block (never freed: the engine may point at it)
bool g_workerPrepared = false;  // the engine knows the worker thread
int PrepareEngineThread() {
    __try {
        uint32_t tlsIndex = *reinterpret_cast<uint32_t*>(g_n.tlsIndex);
        auto* tlsArray = reinterpret_cast<uintptr_t*>(__readgsqword(0x58));
        uintptr_t block = tlsArray[tlsIndex];
        if (!Valid(block)) return 0;
        if (!g_scratch) g_scratch = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!g_scratch) return 0;
        *reinterpret_cast<uintptr_t*>(block + kTlsScratchSlot) = reinterpret_cast<uintptr_t>(g_scratch);
        *reinterpret_cast<int32_t*>(g_scratch + kTlsScratchMarker) = -1;
        if (!g_workerPrepared) {
            reinterpret_cast<void (*)(unsigned, unsigned, unsigned)>(g_n.fnThreadInit)(0x4000, 0xFFFFFFFFu, 0xFFFFFFFFu);
            g_workerPrepared = true;
        }
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

int AddRaw(unsigned long long id, int amount, bool popup) {
    __try {
        using GetItemFn = uintptr_t (*)(unsigned long long, unsigned, unsigned, uintptr_t, unsigned);
        reinterpret_cast<GetItemFn>(g_n.fnGetItem)(id, static_cast<unsigned>(amount), kGetItemLevelAuto, popup ? 1 : 0, kGetItemSourceLoot);
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

// Runs on the game-call worker thread (prepared by PrepareEngineThread first).
int RemoveRaw(uintptr_t slot, int amount) {
    __try {
        uintptr_t mgr = *reinterpret_cast<uintptr_t*>(g_n.managerGlobal);
        if (!Valid(mgr)) return -1;
        auto remove = reinterpret_cast<bool (*)(uintptr_t, uintptr_t, int, uintptr_t, int, int, int, int, int)>(g_n.fnRemove);
        return remove(slot + 8, mgr + kOwnerOffset, amount, 0, 0, 1, 0, 0, 0) ? 1 : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

// Every add/remove runs on ONE long-lived worker thread. Until 0.3.0 each call had its own short-lived thread,
// told to the engine every time; eating 4 times in 1.5 s (2026-12-04) crashed the game in an unrelated game
// thread (READ at -1), likely the engine still pointing into a finished thread's state. Calls are also spaced out.
constexpr DWORD kMinGapMs = 500;      // at least this long between two game calls
HANDLE g_workReady = nullptr;         // auto-reset: g_work holds a job
HANDLE g_workDone = nullptr;          // manual-reset: g_work is finished
RemoveJob* volatile g_work = nullptr;
std::atomic<bool> g_workerBusy{false};

DWORD WINAPI GameCallWorker(LPVOID) {
    ULONGLONG last = 0;
    for (;;) {
        WaitForSingleObject(g_workReady, INFINITE);
        RemoveJob* job = g_work;
        const ULONGLONG since = GetTickCount64() - last;
        if (last && since < kMinGapMs) Sleep(static_cast<DWORD>(kMinGapMs - since));
        if (!PrepareEngineThread()) job->result = -1;
        else job->result = job->addId ? AddRaw(job->addId, job->amount, job->popup) : RemoveRaw(job->slot, job->amount);
        last = GetTickCount64();
        g_workerBusy = false;
        SetEvent(g_workDone);
    }
}

// ---- Backends -----------------------------------------------------------------------

Slot g_slots[kMaxSlots];  // used only by the one job thread at a time

// Returns the number of live slots in g_slots, or -1 with `err` set.
int CountOf(unsigned long long id, int n);
std::atomic<unsigned long long> g_watchId{0};
std::atomic<int> g_watchCount{-1};
std::atomic<ULONGLONG> g_watchTick{0};

// After every successful bag read: remember how many of the watched item it held.
int Watched(int n) {
    if (n >= 0 && g_watchId) {
        g_watchCount = CountOf(g_watchId, n);
        g_watchTick = GetTickCount64();
    }
    return n;
}

int SnapshotUnwatched(std::string& err);
int Snapshot(std::string& err) { return Watched(SnapshotUnwatched(err)); }
int SnapshotUnwatched(std::string& err) {
    if (g_testSnapshot) {
        unsigned long long ids[256];
        int counts[256];
        int n = g_testSnapshot(ids, counts, 256);
        for (int i = 0; i < n; ++i) g_slots[i] = {static_cast<uintptr_t>(i), static_cast<uintptr_t>(ids[i]), ids[i], counts[i]};
        return n;
    }
    uintptr_t bag = LookupBagRaw();
    if (!bag) {
        err = "bag not ready (open the Inventory once after loading)";
        return -1;
    }
    int n = SnapshotRaw(bag, g_slots, kMaxSlots);
    if (n < 0) err = "bag not readable yet (open the Inventory once after loading)";
    return n;
}

// Runs one native add/remove on its own short-lived thread; returns false with `err` set.
bool RunNative(RemoveJob* job, std::string& err);

// Removes `amount` from the stack `s`; returns false with `err` set.
bool RemoveAmount(const Slot& s, int amount, std::string& err) {
    if (g_testRemove) {
        if (g_testRemove(s.id, amount)) return true;
        err = "test backend refused";
        return false;
    }
    return RunNative(new RemoveJob{s.addr, amount, -1}, err);
}

// Adds `amount` of `id`; returns false with `err` set.
bool AddAmount(unsigned long long id, int amount, bool popup, std::string& err) {
    if (g_testAdd) {
        if (g_testAdd(id, amount)) return true;
        err = "test backend refused";
        return false;
    }
    auto* job = new RemoveJob{0, amount, -1};
    job->addId = id;
    job->popup = popup;
    return RunNative(job, err);
}

bool RunNative(RemoveJob* job, std::string& err) {
    // A hold that began after this job read the bag: its slot address may be stale by the time the hold ends.
    if (g_hold) {
        delete job;
        err = "the game is loading (try again in a moment)";
        return false;
    }
    // Called from one job thread at a time (g_busy), so starting the worker here needs no lock.
    static bool started = false;
    if (!started) {
        g_workReady = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        g_workDone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE t = g_workReady && g_workDone ? CreateThread(nullptr, 0, GameCallWorker, nullptr, 0, nullptr) : nullptr;
        if (!t) {
            delete job;
            err = "could not start the game-call thread";
            return false;
        }
        CloseHandle(t);
        started = true;
        LOG("inventory: game calls run on one helper thread, at least %lu ms apart", kMinGapMs);
    }
    if (g_workerBusy) {  // a call that timed out earlier is still running
        delete job;
        err = "the game's inventory routine is still busy";
        return false;
    }
    g_workerBusy = true;
    ResetEvent(g_workDone);
    g_work = job;
    SetEvent(g_workReady);
    DWORD w = WaitForSingleObject(g_workDone, kRemoveTimeoutMs);
    if (w != WAIT_OBJECT_0) {
        // The thread may still finish later and write to `job`, so it is deliberately not freed.
        err = "the game's inventory routine did not finish in time";
        return false;
    }
    const int result = job->result;
    const bool adding = job->addId != 0;
    delete job;
    if (result == 1) return true;
    err = result == 0 ? "the game refused" : adding ? "the game's get-item routine failed" : "the game's remove routine failed";
    return false;
}

int CountOf(unsigned long long id, int n) {
    int total = 0;
    for (int i = 0; i < n; ++i)
        if (g_slots[i].id == id) total += g_slots[i].count;
    return total;
}

struct Job {
    std::vector<unsigned long long> wanted;  // remove: candidates; buy: {payId}
    int amount;                              // remove: how many; buy: the price
    int tag;
    unsigned long long buyId = 0;            // non-zero = a purchase of this item
    int buyAmount = 0;
    bool popup = true;
    bool upTo = false;                       // remove: take min(stack, amount) from the first stack found
    unsigned long long addId = 0;            // non-zero = only add this item (amount = how many)
    unsigned long long countId = 0;          // non-zero = only count this item
    unsigned long long locateId = 0;         // count: also find this item's biggest stack
};

// Count of the stack identified by `settings` in the current snapshot (0 = gone).
int StackCount(uintptr_t settings, int n) {
    for (int i = 0; i < n; ++i)
        if (g_slots[i].settings == settings) return g_slots[i].count;
    return 0;
}

void Post(const Result& r) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_results.push_back(r);
}

// The biggest stack of `id` in the current snapshot (nullptr = none).
const Slot* BiggestStack(unsigned long long id, int n) {
    const Slot* best = nullptr;
    for (int i = 0; i < n; ++i)
        if (g_slots[i].id == id && (!best || g_slots[i].count > best->count)) best = &g_slots[i];
    return best;
}

// Purchase: money check, add the item, confirm it arrived, then pay (never pay for nothing).
Result Buy(const Job& job) {
    Result r{Result::Failed, job.tag, job.buyId, -1, {}};
    r.amount = job.amount;
    const unsigned long long payId = job.wanted.front();
    std::string err;
    int n = Snapshot(err);
    if (n < 0) {
        r.error = err;
        return r;
    }
    const Slot* money = BiggestStack(payId, n);
    r.stackBefore = money ? money->count : 0;
    if (!money || money->count < job.amount) {
        r.kind = money ? Result::NotEnough : Result::NoneCarried;
        return r;
    }
    const int itemsBefore = CountOf(job.buyId, n);
    if (!AddAmount(job.buyId, job.buyAmount, job.popup, err)) {
        r.error = err + " (you were not charged)";
        return r;
    }
    int itemsAfter = -1;
    for (int t = 0; t < kVerifyTries && itemsAfter < 0; ++t) {
        Sleep(kVerifyStepMs);
        int m = Snapshot(err);
        if (m >= 0 && CountOf(job.buyId, m) > itemsBefore) itemsAfter = CountOf(job.buyId, m);
    }
    if (itemsAfter < 0) {
        r.error = "the item did not arrive in the bag (you were not charged)";
        LOG("inventory: buying %016llX: get-item ran but the bag shows no new item", job.buyId);
        return r;
    }
    r.itemCount = itemsAfter;
    // Pay from a fresh snapshot: adding an item may have moved the bag in memory.
    n = Snapshot(err);
    money = n >= 0 ? BiggestStack(payId, n) : nullptr;
    if (!money || money->count < job.amount) {
        r.error = "the drachmae could not be found after adding the item (not charged)";
        return r;
    }
    const Slot payFrom = *money;
    r.stackBefore = payFrom.count;
    if (!RemoveAmount(payFrom, job.amount, err)) {
        r.error = err + " (the item was given without payment)";
        LOG("inventory: buying %016llX: payment failed: %s", job.buyId, err.c_str());
        return r;
    }
    r.kind = Result::Removed;
    for (int t = 0; t < kVerifyTries; ++t) {
        Sleep(kVerifyStepMs);
        int m = Snapshot(err);
        if (m < 0) continue;
        const int now = CountOf(payId, m);
        if (now < r.stackBefore || StackCount(payFrom.settings, m) < payFrom.count) {
            r.left = now;
            r.stackAfter = StackCount(payFrom.settings, m);
            break;
        }
    }
    LOG("inventory: bought %d x %016llX for %d x %016llX (items %d -> %d, money stack %d -> %s)", job.buyAmount, job.buyId,
        job.amount, payId, itemsBefore, itemsAfter, payFrom.count, r.stackAfter >= 0 ? std::to_string(r.stackAfter).c_str() : "?");
    return r;
}

// Add only: give the item, then confirm the bag count rose.
Result Add(const Job& job) {
    Result r{Result::Failed, job.tag, job.addId, -1, {}};
    r.amount = job.amount;
    std::string err;
    int n = Snapshot(err);
    if (n < 0) {
        r.error = err;
        return r;
    }
    const int before = CountOf(job.addId, n);
    if (!AddAmount(job.addId, job.amount, job.popup, err)) {
        r.error = err;
        return r;
    }
    for (int t = 0; t < kVerifyTries; ++t) {
        Sleep(kVerifyStepMs);
        int m = Snapshot(err);
        if (m >= 0 && CountOf(job.addId, m) > before) {
            r.kind = Result::Added;
            r.itemCount = CountOf(job.addId, m);
            break;
        }
    }
    if (r.kind != Result::Added) r.error = "the item did not arrive in the bag";
    LOG("inventory: added %d x %016llX (carried %d -> %s)", job.amount, job.addId, before,
        r.itemCount >= 0 ? std::to_string(r.itemCount).c_str() : "not seen");
    return r;
}

// A job that changes the bag waits here while the game calls are held (before it reads the bag, so the slot it
// picks is current). False = the hold lasted too long.
bool WaitForHold() {
    if (!g_hold) return true;
    const ULONGLONG start = GetTickCount64();
    while (g_hold) {
        if (GetTickCount64() - start > kHoldMaxWaitMs) {
            LOG("inventory: a bag change waited %lu s for the game to settle and was dropped", kHoldMaxWaitMs / 1000);
            return false;
        }
        Sleep(kHoldStepMs);
    }
    LOG("inventory: a bag change waited %.1f s for the game to settle", (GetTickCount64() - start) / 1000.0);
    return true;
}

DWORD WINAPI JobThread(LPVOID p) {
    Job* job = static_cast<Job*>(p);
    if (!job->countId && !WaitForHold()) {
        Result r{Result::Failed, job->tag, 0, 0, {}};
        r.amount = job->amount;
        r.error = "the game was still loading";
        delete job;
        Post(r);
        g_busy = false;
        return 0;
    }
    if (job->countId) {
        Result r{Result::Failed, job->tag, job->countId, 0, {}};
        std::string err;
        const int n = Snapshot(err);
        if (n < 0) r.error = err;
        else {
            r.kind = Result::Counted, r.itemCount = CountOf(job->countId, n);
            const Slot* s = g_testSnapshot ? nullptr : BiggestStack(job->countId, n);
            if (s) r.slotAddr = s->addr;
            if (job->locateId) r.itemCount2 = CountOf(job->locateId, n);
            const Slot* s2 = g_testSnapshot || !job->locateId ? nullptr : BiggestStack(job->locateId, n);
            if (s2) r.slotAddr2 = s2->addr;
        }
        delete job;
        Post(r);
        g_busy = false;
        return 0;
    }
    if (job->buyId || job->addId) {
        Result r = job->buyId ? Buy(*job) : Add(*job);
        delete job;
        Post(r);
        g_busy = false;
        return 0;
    }
    Result r{Result::Failed, job->tag, 0, 0, {}};
    r.amount = job->amount;
    std::string err;
    int n = Snapshot(err);
    if (n < 0) {
        r.error = err;
    } else {
        // First wanted id carried, preferring a stack big enough for `amount` (up-to: its biggest stack).
        const Slot* pick = nullptr;
        int biggest = 0;
        for (unsigned long long id : job->wanted) {
            for (int i = 0; i < n; ++i) {
                if (g_slots[i].id != id || g_slots[i].count < 1) continue;
                if (g_slots[i].count > biggest) {
                    biggest = g_slots[i].count;
                    if (job->upTo) pick = &g_slots[i];
                }
                if (g_slots[i].count >= job->amount && !pick) pick = &g_slots[i];
            }
            if (pick || biggest) break;
        }
        if (pick && job->upTo && pick->count < job->amount) job->amount = pick->count;
        r.amount = job->amount;
        if (!pick) {
            r.kind = biggest ? Result::NotEnough : Result::NoneCarried;
            r.stackBefore = biggest;
        } else {
            const Slot chosen = *pick;
            const int before = CountOf(chosen.id, n);
            r.stackBefore = chosen.count;
            if (!RemoveAmount(chosen, job->amount, err)) {
                r.error = err;
                LOG("inventory: removing %016llX failed: %s", chosen.id, err.c_str());
            } else {
                // Confirm the bag really has one fewer (the game may apply it a moment later).
                // The game said yes, so it counts as eaten even if the check can't see it (left = -1).
                r.kind = Result::Removed;
                r.id = chosen.id;
                r.left = -1;
                for (int t = 0; t < kVerifyTries; ++t) {
                    Sleep(kVerifyStepMs);
                    std::string e2;
                    int m = Snapshot(e2);
                    if (m < 0) continue;
                    int now = CountOf(chosen.id, m);
                    if (now < before) {
                        r.left = now;
                        r.stackAfter = StackCount(chosen.settings, m);
                        break;
                    }
                }
                LOG("inventory: removed %d x %016llX (stack %d -> %s, all stacks %d -> %s)", job->amount, chosen.id,
                    chosen.count, r.stackAfter >= 0 ? std::to_string(r.stackAfter).c_str() : "?", before,
                    r.left >= 0 ? std::to_string(r.left).c_str() : "not yet visible in the bag");
            }
        }
    }
    delete job;
    Post(r);
    g_busy = false;
    return 0;
}

}  // namespace

bool Init() {
    HMODULE exe = GetModuleHandleW(nullptr);
    g_testSnapshot = reinterpret_cast<TestSnapshotFn>(GetProcAddress(exe, "SurvivalTest_InventorySnapshot"));
    g_testRemove = reinterpret_cast<TestRemoveFn>(GetProcAddress(exe, "SurvivalTest_InventoryRemove"));
    g_testAdd = reinterpret_cast<TestRemoveFn>(GetProcAddress(exe, "SurvivalTest_InventoryAdd"));
    if (g_testSnapshot && g_testRemove) {
        LOG("inventory: using the TestHost stand-in bag");
        return g_available = true;
    }
    g_testSnapshot = nullptr;
    g_testRemove = nullptr;

    const uintptr_t list = FindOnce("inventory list", kSigInventoryList);
    const uintptr_t mgr = FindOnce("inventory manager", kSigInventoryManager);
    const uintptr_t lookup = FindOnce("item lookup", kSigItemLookup);
    const uintptr_t tls = FindOnce("tls index", kSigTlsIndex);
    const uintptr_t init = FindOnce("thread init", kSigThreadInit);
    const uintptr_t remove = FindOnce("remove item", kSigRemoveItem);
    if (!list || !mgr || !tls || !init || !remove) {
        LOG("inventory: fingerprints missing; eating is OFF (meters still work)");
        return g_available = false;
    }
    if (!lookup || lookup - Base() != 0x2BDDE80)
        LOG("inventory: note: this exe differs from the build the Hash Item Remover was tested on");

    g_n.managerGlobal = RipTarget(list, 3, 7);
    g_n.fnOwner = CallTarget(list + 13);
    g_n.fnInventory = CallTarget(list + 26);
    g_n.bagIndexGlobal = RipTarget(mgr, 3, 7);
    g_n.tlsIndex = RipTarget(tls, 2, 6);
    g_n.fnThreadInit = init;
    g_n.fnRemove = remove;
    g_n.fnGetItem = lookup;  // 0 = buying in shops is off
    if (!g_n.fnOwner || !g_n.fnInventory) {
        LOG("inventory: lookup calls not where expected; eating is OFF");
        return g_available = false;
    }
    LOG("inventory: ready (manager pointer at exe+0x%llX)", static_cast<unsigned long long>(g_n.managerGlobal - Base()));
    return g_available = true;
}

bool Available() { return g_available; }
uintptr_t ManagerGlobal() { return g_n.managerGlobal; }
bool Busy() { return g_busy; }

void HoldGameCalls(bool on) {
    if (g_hold.exchange(on) != on) LOG("inventory: bag changes %s", on ? "held (the game is loading)" : "allowed again");
}
bool GameCallsHeld() { return g_hold; }

void SetWatched(unsigned long long id) {
    if (g_watchId.exchange(id) != id) ForgetWatched();
}
void ForgetWatched() {
    g_watchCount = -1;
    g_watchTick = 0;
}
int WatchedCount(ULONGLONG* when) {
    if (when) *when = g_watchTick;
    return g_watchCount;
}

bool StartRemove(const std::vector<unsigned long long>& wanted, int amount, int tag) {
    if (!g_available || wanted.empty() || amount < 1) return false;
    bool expected = false;
    if (!g_busy.compare_exchange_strong(expected, true)) return false;
    Job* job = new Job{wanted, amount, tag};
    HANDLE t = CreateThread(nullptr, 0, JobThread, job, 0, nullptr);
    if (!t) {
        delete job;
        g_busy = false;
        return false;
    }
    CloseHandle(t);
    return true;
}

bool StartRemoveUpTo(const std::vector<unsigned long long>& wanted, int most, int tag) {
    if (!g_available || wanted.empty() || most < 1) return false;
    bool expected = false;
    if (!g_busy.compare_exchange_strong(expected, true)) return false;
    Job* job = new Job{wanted, most, tag};
    job->upTo = true;
    HANDLE t = CreateThread(nullptr, 0, JobThread, job, 0, nullptr);
    if (!t) {
        delete job;
        g_busy = false;
        return false;
    }
    CloseHandle(t);
    return true;
}

bool StartAdd(unsigned long long itemId, int amount, bool popup, int tag) {
    if (!g_available || !itemId || amount < 1) return false;
    if (!g_testAdd && !g_n.fnGetItem) return false;
    bool expected = false;
    if (!g_busy.compare_exchange_strong(expected, true)) return false;
    Job* job = new Job{{}, amount, tag};
    job->addId = itemId;
    job->popup = popup;
    HANDLE t = CreateThread(nullptr, 0, JobThread, job, 0, nullptr);
    if (!t) {
        delete job;
        g_busy = false;
        return false;
    }
    CloseHandle(t);
    return true;
}

bool StartCount(unsigned long long itemId, int tag, unsigned long long alsoLocate) {
    if (!g_available || !itemId) return false;
    bool expected = false;
    if (!g_busy.compare_exchange_strong(expected, true)) return false;
    Job* job = new Job{{}, 0, tag};
    job->countId = itemId;
    job->locateId = alsoLocate;
    HANDLE t = CreateThread(nullptr, 0, JobThread, job, 0, nullptr);
    if (!t) {
        delete job;
        g_busy = false;
        return false;
    }
    CloseHandle(t);
    return true;
}

bool StartBuy(unsigned long long payId, int price, unsigned long long itemId, int amount, bool popup, int tag) {
    if (!g_available || !itemId || price < 1 || amount < 1) return false;
    if (!g_testAdd && !g_n.fnGetItem) return false;
    bool expected = false;
    if (!g_busy.compare_exchange_strong(expected, true)) return false;
    Job* job = new Job{{payId}, price, tag};
    job->buyId = itemId;
    job->buyAmount = amount;
    job->popup = popup;
    HANDLE t = CreateThread(nullptr, 0, JobThread, job, 0, nullptr);
    if (!t) {
        delete job;
        g_busy = false;
        return false;
    }
    CloseHandle(t);
    return true;
}

bool PollResult(Result& out) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_results.empty()) return false;
    out = g_results.front();
    g_results.pop_front();
    return true;
}

}  // namespace inventory
