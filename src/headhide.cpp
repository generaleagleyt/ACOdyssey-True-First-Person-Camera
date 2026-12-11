#include "headhide.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common.h"
#include "headassets.h"
#include "log.h"

namespace headhide {
namespace {

// ---- Tuning (Steam 1.5.6; read from the game's code 2026-12-11, see headhide.h) ----
constexpr uintptr_t kCharMeshes = 0x158;          // character -> its mesh holder
constexpr uintptr_t kHolderVtable = 0x40A3048;    // the mesh holder
constexpr uintptr_t kPieceVtable = 0x40A3CF8;     // LODSelectorInstance: one worn piece
constexpr uintptr_t kMeshVtable = 0x40A21A8;      // MeshInstanceData: one level of detail of a piece
constexpr uintptr_t kProxyVtable = 0x40CBF68;     // the renderer's object for one MeshInstanceData (its "render proxy")
constexpr uintptr_t kScanFrom = 0x08, kScanTo = 0x400;  // where in the holder the pieces are looked for (seen: +0x1B8..+0x268)
constexpr uintptr_t kPieceAsset = 0x90;           // piece -> its asset (LODSelector)
constexpr uintptr_t kPieceMeshes = 0x98;          // piece -> 5 x MeshInstanceData*
constexpr int kLods = 5;
constexpr uintptr_t kMeshProxy = 0x68;            // MeshInstanceData -> its render proxy (bit 0 is a tag)
constexpr uintptr_t kProxyLists[] = {0x30, 0x38}; // proxy -> its two lists of draw records (each: pointer, count << 17 at +8)
constexpr uintptr_t kRecordSize = 0x90;
constexpr uint32_t kMaxRecords = 256;             // more in one list = not a list of draw records (safety)
constexpr uintptr_t kRecordPasses = 0x88;         // draw record: the passes it is drawn in (bits 0-16)
constexpr uintptr_t kRecordFlags = 0x8C;          // draw record: flags (16 bits); 0x40 = not in pass 4, 0x80 = not in pass 0
constexpr uint32_t kPassBits = 0x1FFFF;
// A record's passes as the game works them out (exe+0xD6E8E0): record +0 -> +0x30 -> +0 -> +0xBC = the material's
// passes, then the flags: 0x40 takes pass 4 away (else 0x80 takes pass 0 away), 0x2000 adds pass 2. Used to check a
// record before giving bits back to it (the bits must be ones the game itself would set).
constexpr uintptr_t kRecordMaterial = 0x30, kMaterialPasses = 0xBC;
// The shadow pass (game test 2026-12-11): a piece left only in it is gone from view and keeps its shadow. The game
// puts records in it by their flag 0x2000 ("casts a shadow").
constexpr uint32_t kShadowPasses = 1u << 2;
// The proxy's "drop what you have prepared" (vtable slot 4: with bit 0 it clears its +0x138, as the game's own
// recount of the passes does), called after its records' passes change.
constexpr int kProxyResetSlot = 4;
constexpr uintptr_t kProxyResetTarget = 0xD44C10;  // ...which is this thunk (checked before each call)
constexpr uintptr_t kAssetLodStride = 0x50;       // the asset's entry per level of detail
constexpr uintptr_t kAssetLodHandle = 0x28;       // the asset's handle to its mesh per level of detail
constexpr uintptr_t kHandleScan = 0x20;           // a handle: +0 the object, +8 flags; its 64-bit file id is looked for this far
constexpr uintptr_t kPieceHandleScan = 0x300;     // a piece's own handle to its asset is looked for this far into it
constexpr ULONGLONG kTickMs = 250;                // the worker looks at the pieces this often (sooner when one is gone)
// The camera thread silent this long (menus without a camera of their own, loading): the worker gives the passes back.
// One frame is 7-50 ms; the worker looks every ~15 ms. 0.3.1 test: 500 ms (looked at every 250 ms) = the head missing
// for half a second in the inventory.
constexpr ULONGLONG kCameraQuietMs = 120;
// After giving back: for this long the worker also tells every head proxy it finds to drop what it prepared (a proxy
// the game made while the passes were away, and which the list of pieces did not have yet, would keep the head away).
constexpr ULONGLONG kCleanMs = 1500;
constexpr int kMaxPieces = 64;

struct Piece {
    uintptr_t off = 0, lsi = 0, asset = 0;
    uint64_t id = 0;
    int index = -1;  // in headassets::kAssets (-1 = not a known character asset)
    bool head = false;
};

// A draw record whose passes we took away, and which ones (to give back exactly those). Keyed by the record's address:
// records belong to the mesh, not to the character (0.3.1 game test: the head's records kept their address through
// gear changes, the inventory and a rebuilt character, while the proxies pointing at them were new each time; only
// the eyes get records of their own each time). So they must be given back by address, whatever became of the proxy
// or the piece: 0.3.1's first test build matched them by proxy too, lost them when the inventory rebuilt the
// proxies, and the head stayed away even in third person until the game was restarted.
struct Taken {
    uintptr_t first = 0;  // the record's first field and flags: still the same record when we give back
    uint16_t flags = 0;
    uint32_t bits = 0;
};

std::atomic<bool> g_enabled{true};
std::atomic<uint32_t> g_passes{kPassBits & ~kShadowPasses};  // HideHead: the passes the head is taken out of: all but the shadow
std::atomic_flag g_busy = ATOMIC_FLAG_INIT;  // guards g_pieces, g_taken, g_applied, g_cleaned
std::vector<Piece> g_pieces;                 // the character's head pieces (worker writes, camera thread reads)
uintptr_t g_piecesChar = 0;
std::unordered_map<uintptr_t, Taken> g_taken;  // draw record -> what we took from it
uint32_t g_applied = 0;                      // the passes taken from the head now (0 = none)
std::unordered_set<uintptr_t> g_cleaned;     // proxies told to drop what they prepared since the last give-back
std::atomic<ULONGLONG> g_cleanUntil{0};
std::atomic<bool> g_rescan{false};          // a head piece is gone: the worker looks for the pieces at once
std::atomic<unsigned> g_lost{0};            // records we could not give back to (no longer the same record)
std::atomic<int> g_backWhy{0};              // why the last give-back happened (log): 1 first person off, 2 camera silent
std::atomic<ULONGLONG> g_backMs{0};         // when
std::atomic<int> g_idWay{-1};               // how the pieces' file ids were found (for the log): 0 mesh handle, 1 piece handle
std::atomic<ULONGLONG> g_lastFrame{0};
std::atomic<unsigned> g_writes{0}, g_frames{0}, g_skipped{0}, g_records{0};
std::atomic<bool> g_logRecords{false};      // the camera thread logs the head's draw records once (worker asks)
std::unordered_map<uint64_t, int> g_byId, g_byMesh;

uintptr_t Exe() {
    static const uintptr_t base = hc::ExeBase();
    return base;
}
bool Is(uintptr_t obj, uintptr_t vt) { return obj && hc::ReadPtr(obj) == Exe() + vt; }

int Lookup(uint64_t id) {
    if (g_byId.empty())
        for (int i = 0; i < headassets::kCount; ++i) g_byId.emplace(headassets::kAssets[i].id, i);
    const auto it = g_byId.find(id);
    return it == g_byId.end() ? -1 : it->second;
}
int LookupMesh(uint64_t id) {
    if (g_byMesh.empty())
        for (int i = 0; i < headassets::kMeshCount; ++i) g_byMesh.emplace(headassets::kMeshes[i].id, headassets::kMeshes[i].asset);
    const auto it = g_byMesh.find(id);
    return it == g_byMesh.end() ? -1 : it->second;
}

// A record's pass bits, changed atomically (the game writes the same dword only when it rebuilds the record's passes).
bool AndPasses(uintptr_t rec, uint32_t keep) {
    __try {
        InterlockedAnd(reinterpret_cast<volatile LONG*>(rec + kRecordPasses), static_cast<LONG>(keep));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
bool OrPasses(uintptr_t rec, uint32_t bits) {
    __try {
        InterlockedOr(reinterpret_cast<volatile LONG*>(rec + kRecordPasses), static_cast<LONG>(bits));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The game's own "drop what you have prepared" on a proxy whose passes we changed.
std::atomic<unsigned> g_resets{0};
// What one proxy's +0x138 does around a reset (once per new set of pieces, for the log): is it filled in again when
// the proxy prepares? (If so, a later version could give the bits back as soon as the player's proxies have
// prepared: the records are the mesh's, shared by everyone wearing it.)
uintptr_t g_watchProxy = 0;
int g_watchN = -1;
uint64_t g_watch[8] = {};
void Reset(uintptr_t proxy) {
    const uintptr_t vt = hc::ReadPtr(proxy);
    const uintptr_t fn = vt ? hc::ReadPtr(vt + 8 * kProxyResetSlot) : 0;
    if (fn != Exe() + kProxyResetTarget) return;
    __try {
        reinterpret_cast<void(__fastcall*)(uintptr_t, uint32_t)>(fn)(proxy, 1);
        g_resets.fetch_add(1, std::memory_order_relaxed);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// Calls fn(proxy, record) for every draw record of every level of detail of a piece. False = the piece looks rebuilt.
template <class Fn>
bool ForEachRecord(const Piece& p, Fn&& fn) {
    for (int i = 0; i < kLods; ++i) {
        const uintptr_t mesh = hc::ReadPtr(p.lsi + kPieceMeshes + 8 * i);
        if (!Is(mesh, kMeshVtable)) continue;
        const uintptr_t proxy = hc::ReadPtr(mesh + kMeshProxy) & ~uintptr_t{1};
        if (!Is(proxy, kProxyVtable)) continue;
        for (uintptr_t lo : kProxyLists) {
            const uintptr_t list = hc::ReadPtr(proxy + lo);
            if (!list) continue;
            const uintptr_t base = hc::ReadPtr(list);
            uint32_t n = 0;
            if (!base || !hc::Read(list + 8, &n, sizeof n)) continue;
            n >>= 17;
            if (n > kMaxRecords) continue;
            for (uint32_t r = 0; r < n; ++r) fn(i, lo, r, proxy, base + r * kRecordSize);
        }
    }
    return true;
}

bool Valid(uintptr_t holder, const Piece& p) {
    return hc::ReadPtr(holder + p.off) == p.lsi && hc::ReadPtr(p.lsi + kPieceAsset) == p.asset && Is(p.lsi, kPieceVtable);
}

// The passes the game itself gives a record (see kRecordMaterial); false = not readable (not a record any more).
bool GamePasses(uintptr_t rec, uint32_t* out) {
    const uintptr_t a = hc::ReadPtr(rec), b = a ? hc::ReadPtr(a + kRecordMaterial) : 0, c = b ? hc::ReadPtr(b) : 0;
    uint32_t mat = 0;
    uint16_t flags = 0;
    if (!c || !hc::Read(c + kMaterialPasses, &mat, sizeof mat) || !hc::Read(rec + kRecordFlags, &flags, sizeof flags)) return false;
    uint32_t p = mat & kPassBits;
    if (flags & 0x40) p &= ~0x10u;
    else if (flags & 0x80) p &= ~0x1u;
    if (flags & 0x2000) p |= 0x4u;
    *out = p;
    return true;
}

// Tells every head proxy found now to drop what it prepared (once each until the next give-back).
void CleanLocked(uintptr_t holder) {
    for (const Piece& p : g_pieces) {
        if (!Valid(holder, p)) continue;
        uintptr_t last = 0;
        ForEachRecord(p, [&](int, uintptr_t, uint32_t, uintptr_t proxy, uintptr_t) {
            if (proxy == last) return;
            last = proxy;
            if (g_cleaned.insert(proxy).second) Reset(proxy);
        });
    }
}

// Gives back what we took, to every record that is still the same record (by address: wherever its piece went), then
// tells the head's proxies to drop what they prepared.
void GiveBackLocked(uintptr_t holder) {
    for (const auto& [rec, t] : g_taken) {
        uint32_t game = 0;
        uint16_t flags = 0;
        if (hc::ReadPtr(rec) != t.first || !hc::Read(rec + kRecordFlags, &flags, sizeof flags) || flags != t.flags ||
            !GamePasses(rec, &game) || (t.bits & ~game) || !OrPasses(rec, t.bits)) {
            g_lost.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        g_writes.fetch_add(1, std::memory_order_relaxed);
    }
    g_taken.clear();
    g_cleaned.clear();
    g_cleanUntil.store(GetTickCount64() + kCleanMs, std::memory_order_relaxed);
    if (holder) CleanLocked(holder);
}

// passes != 0: takes those passes from every draw record of every head piece (again each frame: the game may rebuild
// a record); 0: gives back what was taken. Under g_busy.
void ApplyLocked(uintptr_t ch, uint32_t passes) {
    uintptr_t holder = hc::ReadPtr(ch + kCharMeshes);
    if (!Is(holder, kHolderVtable)) holder = 0;
    if (passes != g_applied && g_applied) GiveBackLocked(holder);
    g_applied = passes;
    if (!passes || !holder) return;
    const bool logIt = g_logRecords.exchange(false);
    unsigned records = 0;
    std::vector<uintptr_t> changed;
    for (const Piece& p : g_pieces) {
        if (!Valid(holder, p)) {
            g_skipped.fetch_add(1, std::memory_order_relaxed);  // rebuilt meanwhile: the worker finds it again
            g_rescan.store(true, std::memory_order_relaxed);
            continue;
        }
        ForEachRecord(p, [&](int lod, uintptr_t lo, uint32_t r, uintptr_t proxy, uintptr_t rec) {
            ++records;
            uint32_t now = 0;
            uint16_t flags = 0;
            if (!hc::Read(rec + kRecordPasses, &now, sizeof now)) return;
            hc::Read(rec + kRecordFlags, &flags, sizeof flags);
            if (logIt)
                LOG("head:   %s LOD%d list +0x%llX record %u: passes 0x%05X, flags 0x%04X (proxy %p, list %p, record %p)",
                    headassets::kAssets[p.index].name, lod, static_cast<unsigned long long>(lo), r, now & kPassBits, flags,
                    reinterpret_cast<void*>(proxy), reinterpret_cast<void*>(hc::ReadPtr(proxy + lo)), reinterpret_cast<void*>(rec));
            const uint32_t take = now & passes;
            if (!take) return;
            if (!AndPasses(rec, ~take)) return;
            g_writes.fetch_add(1, std::memory_order_relaxed);
            if (changed.empty() || changed.back() != proxy) changed.push_back(proxy);
            Taken& t = g_taken[rec];
            const uintptr_t first = hc::ReadPtr(rec);
            if (t.first != first || t.flags != flags) t = Taken{first, flags, 0};  // (a new record at an old address)
            t.bits |= take;
        });
    }
    if (logIt && !changed.empty()) {  // watch the first one's +0x138 for a few frames (the log)
        g_watchProxy = changed.front(), g_watchN = 0;
        hc::Read(g_watchProxy + 0x138, &g_watch[0], 8);
    }
    for (uintptr_t proxy : changed) Reset(proxy);
    if (g_watchN >= 0 && g_watchN < 7) {
        ++g_watchN;
        hc::Read(g_watchProxy + 0x138, &g_watch[g_watchN], 8);
    }
    g_records.store(records, std::memory_order_relaxed);
}

uint32_t Wanted(bool firstPerson) {
    return g_enabled.load(std::memory_order_relaxed) && firstPerson ? g_passes.load(std::memory_order_relaxed) : 0;
}

// Which character asset a piece is (index in headassets::kAssets, -1 = unknown) and its file id. Ways, in order:
// (0) the asset's handle to its first mesh: that handle's file id is a mesh "<piece>_LOD<n>"; (1) a handle in the
// piece itself whose object is the asset: its file id is the piece's.
uint64_t AssetId(uintptr_t lsi, uintptr_t asset, int* index) {
    *index = -1;
    for (int i = 0; i < kLods; ++i) {
        const uintptr_t h = hc::ReadPtr(asset + i * kAssetLodStride + kAssetLodHandle);
        if (!h || (h >= Exe() && h < Exe() + 0x20000000)) continue;  // (empty handles point into the exe)
        uint64_t q[kHandleScan / 8] = {};
        if (!hc::Read(h, q, sizeof q)) continue;
        for (int j = 1; j < static_cast<int>(kHandleScan / 8); ++j) {
            if (const int k = LookupMesh(q[j]); k >= 0) {
                if (g_idWay.exchange(0) != 0) LOG("head: pieces recognised by their meshes' handles (asset +0x28 -> +0x%X)", j * 8);
                *index = k;
                return headassets::kAssets[k].id;
            }
        }
    }
    for (uintptr_t off = 0; off < kPieceHandleScan; off += 8) {
        const uintptr_t h = hc::ReadPtr(lsi + off);
        if (!h || hc::ReadPtr(h) != asset) continue;
        uint64_t q[kHandleScan / 8] = {};
        if (!hc::Read(h, q, sizeof q)) continue;
        for (int j = 1; j < static_cast<int>(kHandleScan / 8); ++j) {
            if (const int k = Lookup(q[j]); k >= 0) {
                if (g_idWay.exchange(1) != 1)
                    LOG("head: pieces recognised by their own handle to the asset (piece +0x%llX -> +0x%X)",
                        static_cast<unsigned long long>(off), j * 8);
                *index = k;
                return q[j];
            }
        }
    }
    return 0;
}

// Everything the character wears, for the log (called when it changes).
void LogPieces(uintptr_t holder, const std::vector<Piece>& all) {
    LOG("head: the character wears %zu pieces (mesh holder %p):", all.size(), reinterpret_cast<void*>(holder));
    for (const Piece& p : all) {
        int meshes = 0, proxies = 0;
        for (int i = 0; i < kLods; ++i) {
            const uintptr_t mesh = hc::ReadPtr(p.lsi + kPieceMeshes + 8 * i);
            if (!Is(mesh, kMeshVtable)) continue;
            ++meshes;
            proxies += Is(hc::ReadPtr(mesh + kMeshProxy) & ~uintptr_t{1}, kProxyVtable);
        }
        char ids[96] = {};
        if (p.index < 0) {  // not in the table: its first mesh's file id (and the ids next to it), to look it up by hand
            const uintptr_t h = hc::ReadPtr(p.asset + kAssetLodHandle);
            uint64_t q[kHandleScan / 8] = {};
            if (h && hc::Read(h, q, sizeof q))
                std::snprintf(ids, sizeof ids, "; first mesh handle: %016llX %016llX %016llX", static_cast<unsigned long long>(q[1]),
                              static_cast<unsigned long long>(q[2]), static_cast<unsigned long long>(q[3]));
        }
        LOG("head:   +0x%03llX %s %016llX %s  (%d meshes, %d drawn%s)", static_cast<unsigned long long>(p.off),
            p.head ? "HEAD" : p.index >= 0 ? "body" : "????", static_cast<unsigned long long>(p.id),
            p.index >= 0 ? headassets::kAssets[p.index].name : "(not a known character asset)", meshes, proxies, ids);
    }
}

}  // namespace

void SetEnabled(bool on, uint32_t passes) {
    g_enabled.store(on);
    g_passes.store(passes ? passes & kPassBits : kPassBits & ~kShadowPasses);
}

void Frame(uintptr_t ch, bool firstPerson) {
    if (!ch) return;
    g_lastFrame.store(GetTickCount64(), std::memory_order_relaxed);
    if (g_busy.test_and_set(std::memory_order_acquire)) return;  // the worker is updating the list: next frame
    if (g_piecesChar == ch) {
        const uint32_t want = Wanted(firstPerson);
        if (!want && g_applied) g_backWhy.store(1, std::memory_order_relaxed), g_backMs.store(GetTickCount64(), std::memory_order_relaxed);
        if (want || g_applied) ApplyLocked(ch, want);
        if (want) g_frames.fetch_add(1, std::memory_order_relaxed);
    }
    g_busy.clear(std::memory_order_release);
}

void Tick(uintptr_t ch) {
    static ULONGLONG last = 0;
    static std::vector<Piece> loggedAll;
    static uint32_t loggedPasses = 0;
    const ULONGLONG now = GetTickCount64();
    const uintptr_t holderNow = ch ? hc::ReadPtr(ch + kCharMeshes) : 0;
    const uintptr_t holder = holderNow && Is(holderNow, kHolderVtable) ? holderNow : 0;

    // Every call (~15 ms): the camera thread silent (a menu without a camera of its own, loading): give back now;
    // after a give-back, proxies the game made meanwhile are told to drop what they prepared.
    const bool quiet = now - g_lastFrame.load() > kCameraQuietMs;
    const bool cleaning = now < g_cleanUntil.load(std::memory_order_relaxed);
    if (quiet || cleaning) {
        while (g_busy.test_and_set(std::memory_order_acquire)) {
        }
        if (quiet && g_applied) {
            g_backWhy.store(2, std::memory_order_relaxed), g_backMs.store(now, std::memory_order_relaxed);
            GiveBackLocked(g_piecesChar == ch ? holder : 0);
            g_applied = 0;
        } else if (cleaning && !g_applied && holder && g_piecesChar == ch) {
            CleanLocked(holder);
        }
        g_busy.clear(std::memory_order_release);
    }

    if (now - last < kTickMs && !g_rescan.exchange(false)) return;
    last = now;

    std::vector<Piece> all, heads;
    if (holder) {
        for (uintptr_t off = kScanFrom; off < kScanTo && static_cast<int>(all.size()) < kMaxPieces; off += 8) {
            const uintptr_t lsi = hc::ReadPtr(holder + off);
            if (!Is(lsi, kPieceVtable)) continue;
            Piece p;
            p.off = off, p.lsi = lsi, p.asset = hc::ReadPtr(lsi + kPieceAsset);
            if (!p.asset) continue;
            p.id = AssetId(lsi, p.asset, &p.index);
            p.head = p.index >= 0 && headassets::kAssets[p.index].head;
            all.push_back(p);
            if (p.head) heads.push_back(p);
        }
    }
    bool changed = all.size() != loggedAll.size();
    for (size_t i = 0; !changed && i < all.size(); ++i)
        changed = all[i].off != loggedAll[i].off || all[i].lsi != loggedAll[i].lsi || all[i].asset != loggedAll[i].asset;
    if (changed) {
        if (all.empty()) LOG("head: no worn pieces found%s", holderNow ? "" : " (no mesh holder: loading?)");
        else LogPieces(holder, all);
        loggedAll = all;
        g_logRecords.store(true);  // the head's draw records go in the log the next time they are hidden
    }

    // Swap in the new list. What was taken stays in g_taken (by record) until it is given back, whatever the pieces did.
    while (g_busy.test_and_set(std::memory_order_acquire)) {
    }
    if (g_piecesChar != ch && g_applied) {  // another character (a load): give back what the last one's meshes lent
        g_backWhy.store(2, std::memory_order_relaxed), g_backMs.store(now, std::memory_order_relaxed);
        GiveBackLocked(0);
        g_applied = 0;
    }
    g_pieces = std::move(heads);
    g_piecesChar = ch;
    const uint32_t passes = g_applied;
    const int watchN = g_watchN;
    uint64_t watch[8];
    std::memcpy(watch, g_watch, sizeof watch);
    if (watchN >= 7) g_watchN = -1;
    g_busy.clear(std::memory_order_release);

    if (watchN >= 7)
        LOG("head: a head proxy's +0x138 before it was told to drop its drawing %llX, then frame by frame %llX %llX %llX %llX "
            "%llX %llX %llX", watch[0], watch[1], watch[2], watch[3], watch[4], watch[5], watch[6], watch[7]);
    if (passes != loggedPasses) {
        if (passes)
            LOG("head: passes 0x%05X taken from %zu head piece(s) (%u draw records)", passes, g_pieces.size(), g_records.load());
        else
            LOG("head: the head's passes given back %llu ms ago (%s; %u record writes so far, %u proxies told, %u frames, %u "
                "pieces skipped, %u records no longer there)", now - g_backMs.load(),
                g_backWhy.load() == 1 ? "first person not drawn" : "the camera silent", g_writes.load(), g_resets.load(),
                g_frames.load(), g_skipped.load(), g_lost.load());
        loggedPasses = passes;
    }
}

}  // namespace headhide
