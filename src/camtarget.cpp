// What the game's camera follows (see camtarget.h).
#include "camtarget.h"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstring>

#include "callwatch.h"
#include "common.h"
#include "log.h"
#include "sigscan.h"

namespace camtarget {
namespace {

// The reader, matched in full (1 match in Steam 1.5.6, exe+0xE884260): "mov rax, [rdx+18h]" takes the record,
// "mov r10, [rax+5B0h]" its offsets.
const char* kSigReader =
    "48 89 5C 24 10 57 48 83 EC 60 48 8B 42 18 48 89 CF F3 0F 10 84 24 B0 00 00 00 48 8D 4C 24 70 F3 0F 10 8C 24 A8 00 "
    "00 00 4C 89 C3 F3 0F 10 9C 24 90 00 00 00 4D 89 C8 4C 8B 90 B0 05 00 00";
constexpr uintptr_t kRecordAt = 0x18;               // the reader's second argument: the record in use
constexpr uintptr_t kTrackerAt = 0x6D0;             // the record: its target tracker
constexpr uintptr_t kOffsetsAt = 0x5B0;             // the record: its offsets object (IdealOffsetData), numbers from +0x10
// "Trireme Travel ACD" (the fast-sailing camera) as the game data has it: vanilla, then Ascension's (kit camrecords_data.h,
// from the forge files; neither set is used by any other record). Seen in the game: TFPC research 2026-12-13.
constexpr float kFastSail[2][36] = {
    {0.0f, -65.0f, 0.0f, 0.0f, -58.41666793823242f, 0.0f, 0.0f, -70.0f, 0.0f, 0.0f, -65.41667175292969f, 0.0f,
     0.0f, -65.0f, 0.0f, 0.0f, -58.41666793823242f, 0.0f, 0.0f, -70.0f, 0.0f, 0.0f, -65.41667175292969f, 0.0f,
     0.0f, -65.0f, 0.0f, 0.0f, -58.41666793823242f, 0.0f, 0.0f, -70.0f, 0.0f, 0.0f, -65.41667175292969f, 0.0f},
    {4.0f, -27.5f, -8.0f, 4.0f, -27.5f, -8.0f, -4.0f, -45.0f, -8.0f, -34.0f, -27.5f, -8.0f,
     4.0f, -27.5f, -8.0f, 4.0f, -27.5f, -8.0f, -4.0f, -45.0f, -8.0f, -34.0f, -27.5f, -8.0f,
     4.0f, -27.5f, -8.0f, 4.0f, -27.5f, -8.0f, -4.0f, -45.0f, -8.0f, -34.0f, -27.5f, -8.0f}};
constexpr uintptr_t kTypeSlot = 0x40;               // a vtable's slot 8: the class's type function ("mov eax, id; ret")
constexpr uint32_t kProjectileTracker = 0x6FD645BC; // ProjectileTargetTracker's type id
// The reader runs every frame the record is in use; "flying" while it was read this recently (a frame at 7 fps)
constexpr double kFreshS = 0.15;

std::atomic<bool> g_watched{false};
uintptr_t g_at = 0;
std::atomic<int64_t> g_arrowAt{0};  // QPC ticks of the last read of the arrow's record
std::atomic<unsigned> g_reads{0}, g_arrowReads{0};
std::atomic<int64_t> g_fastSailAt{0};  // QPC ticks of the last read of the fast-sailing record
std::atomic<unsigned> g_fastSailReads{0};
uintptr_t g_imageLo = 0, g_imageHi = 0;  // the exe's image (vtables and type functions live in it)
int64_t g_qpcFreq = 1;

bool InImage(uintptr_t p) { return p >= g_imageLo && p < g_imageHi; }

// The class's type id of an object (0 = not one of the game's classes)
uint32_t TypeId(uintptr_t obj) {
    uintptr_t vt = 0, fn = 0;
    if (!hc::Read(obj, &vt, 8) || !InImage(vt) || !hc::Read(vt + kTypeSlot, &fn, 8) || !InImage(fn)) return 0;
    uint8_t b[6] = {};
    if (!hc::Read(fn, b, 6)) return 0;
    if (b[0] == 0xE9) {  // a jump to it
        int32_t rel;
        std::memcpy(&rel, b + 1, 4);
        fn = fn + 5 + rel;
        if (!InImage(fn) || !hc::Read(fn, b, 6)) return 0;
    }
    if (b[0] != 0xB8 || b[5] != 0xC3) return 0;
    uint32_t id;
    std::memcpy(&id, b + 1, 4);
    return id;
}

bool IsFastSail(uintptr_t rec) {
    uintptr_t offs = 0;
    float n[36];
    if (!hc::Read(rec + kOffsetsAt, &offs, 8) || !offs || !hc::Read(offs + 0x10, n, sizeof n)) return false;
    for (const auto& want : kFastSail) {
        int i = 0;
        while (i < 36 && std::fabs(n[i] - want[i]) < 1e-3f) ++i;
        if (i == 36) return true;
    }
    return false;
}

// On the game's camera code (before the reader runs): which record is it reading?
void OnRead(int, const uint64_t* regs) {
    g_reads.fetch_add(1, std::memory_order_relaxed);
    uintptr_t rec = 0, tracker = 0;
    if (!hc::Read(static_cast<uintptr_t>(regs[callwatch::RDX]) + kRecordAt, &rec, 8)) return;
    if (IsFastSail(rec)) {
        g_fastSailReads.fetch_add(1, std::memory_order_relaxed);
        LARGE_INTEGER q;
        QueryPerformanceCounter(&q);
        g_fastSailAt.store(q.QuadPart, std::memory_order_relaxed);
        return;
    }
    if (!hc::Read(rec + kTrackerAt, &tracker, 8) || TypeId(tracker) != kProjectileTracker) return;
    g_arrowReads.fetch_add(1, std::memory_order_relaxed);
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    g_arrowAt.store(q.QuadPart, std::memory_order_relaxed);
}

}  // namespace

bool Install() {
    const uintptr_t base = hc::ExeBase();
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    g_imageLo = base, g_imageHi = base + nt->OptionalHeader.SizeOfImage;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_qpcFreq = f.QuadPart;
    // The stand-in's reader (test\testhost.cpp), else the game's
    using ReaderFn = uintptr_t (*)();
    uintptr_t at = 0;
    if (auto standIn = reinterpret_cast<ReaderFn>(GetProcAddress(GetModuleHandleW(nullptr), "HeadCamTest_CameraReader"))) {
        at = standIn();
    } else {
        int count = 0;
        at = sigscan::Find(kSigReader, &count);
        if (count != 1) {
            LOG("camera target: the game's camera-data reader has %d matches (need 1): the predator arrow is told by "
                "its distance instead (another game version?)", count);
            return false;
        }
    }
    if (!callwatch::Watch(at, OnRead, 0)) {
        LOG("camera target: could not watch the game's camera-data reader (exe+0x%llX): the predator arrow is told by "
            "its distance instead", static_cast<unsigned long long>(at - base));
        return false;
    }
    g_at = at;
    g_watched.store(true);
    LOG("camera target: watching the game's camera-data reader (exe+0x%llX): the predator arrow is the game's own "
        "(its camera follows a projectile)", static_cast<unsigned long long>(at - base));
    return true;
}

int ArrowFlying() {
    if (!g_watched.load(std::memory_order_relaxed)) return -1;
    const int64_t at = g_arrowAt.load(std::memory_order_relaxed);
    if (!at) return 0;
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    return static_cast<double>(q.QuadPart - at) / g_qpcFreq < kFreshS ? 1 : 0;
}

int FastSailing() {
    if (!g_watched.load(std::memory_order_relaxed)) return -1;
    const int64_t at = g_fastSailAt.load(std::memory_order_relaxed);
    if (!at) return 0;
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    return static_cast<double>(q.QuadPart - at) / g_qpcFreq < kFreshS ? 1 : 0;
}
unsigned FastSailReads() { return g_fastSailReads.load(std::memory_order_relaxed); }
unsigned Reads() { return g_reads.load(std::memory_order_relaxed); }
unsigned ArrowReads() { return g_arrowReads.load(std::memory_order_relaxed); }

}  // namespace camtarget
