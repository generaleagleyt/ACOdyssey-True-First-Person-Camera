#include "camdata.h"

#include <algorithm>
#include <set>
#include <cmath>
#include <cstring>

#include <tlhelp32.h>

#include "log.h"
#include "sigscan.h"

namespace camdata {
namespace {

// ---- Tuning ----
constexpr uintptr_t kVtableOffset = 0x415F050;  // IdealOffsetData's vtable in the Steam 1.5.6 exe (checked before use)
constexpr int kTypeSlot = 8;                     // the vtable slot whose function returns the class's type id
// mov eax, 0xF7ECBE3C (IdealOffsetData's type id) ; ret
constexpr unsigned char kTypeFn[] = {0xB8, 0x3C, 0xBE, 0xEC, 0xF7, 0xC3};
constexpr char kTypeFnPattern[] = "B8 3C BE EC F7 C3";
constexpr uint64_t kHeader = 0x0000000001010001ull;  // the 8 bytes after the vtable in every object seen in the game
constexpr float kMaxCoord = 1000.0f;                  // a "position" beyond this is not camera data
constexpr size_t kChunk = 1 << 20;                    // memory is read in pieces of this size

uintptr_t g_vtable = 0;
bool g_looked = false;

// Addresses of every 8-aligned qword equal to `v` in [p, p + bytes). Returns how many (may exceed cap).
size_t FindQwords(uintptr_t p, size_t bytes, uint64_t v, uintptr_t* out, size_t cap) {
    size_t k = 0;
    __try {
        const uint64_t* q = reinterpret_cast<const uint64_t*>(p);
        const size_t n = bytes / 8;
        for (size_t i = 0; i < n; ++i)
            if (q[i] == v) {
                if (k < cap) out[k] = reinterpret_cast<uintptr_t>(q + i);
                ++k;
            }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return k;
}

uintptr_t ExeBase() { return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)); }

size_t ExeSize() {
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(ExeBase());
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(ExeBase() + dos->e_lfanew);
    return nt->OptionalHeader.SizeOfImage;
}

// Does `vt` look like IdealOffsetData's vtable? Its type-id slot leads (directly or through one jmp) to kTypeFn.
bool IsOurVtable(uintptr_t vt) {
    uintptr_t fn = 0;
    if (!SafeRead(vt + kTypeSlot * 8, &fn, 8) || !fn) return false;
    unsigned char code[sizeof kTypeFn];
    if (!SafeRead(fn, code, sizeof code)) return false;
    if (code[0] == 0xE9) {
        int32_t rel;
        memcpy(&rel, code + 1, 4);
        fn = fn + 5 + rel;
        if (!SafeRead(fn, code, sizeof code)) return false;
    }
    return memcmp(code, kTypeFn, sizeof kTypeFn) == 0;
}

// Another game build: find the type-id routine, the jumps to it, and the one vtable whose type-id slot holds either.
uintptr_t SearchVtable() {
    const std::vector<uintptr_t> fns = sigscan::FindAll(kTypeFnPattern);
    if (fns.empty()) return 0;
    const uintptr_t lo = ExeBase(), hi = lo + ExeSize();
    std::vector<uintptr_t> targets = fns;
    std::vector<unsigned char> buf(kChunk + 8);
    for (uintptr_t a = lo; a < hi; a += kChunk) {  // jmp rel32 thunks to a type-id routine
        const size_t n = (std::min)(kChunk + 5, static_cast<size_t>(hi - a));
        if (!SafeRead(a, buf.data(), n)) continue;
        for (size_t i = 0; i + 5 <= n && i < kChunk; ++i) {
            if (buf[i] != 0xE9) continue;
            int32_t rel;
            memcpy(&rel, &buf[i + 1], 4);
            const uintptr_t to = a + i + 5 + rel;
            for (uintptr_t f : fns)
                if (to == f) targets.push_back(a + i);
        }
    }
    std::vector<uintptr_t> found;
    for (uintptr_t a = lo; a < hi; a += kChunk) {  // vtables pointing at one of them
        const size_t n = (std::min)(kChunk, static_cast<size_t>(hi - a)) & ~size_t(7);
        if (!SafeRead(a, buf.data(), n)) continue;
        for (size_t i = 0; i + 8 <= n; i += 8) {
            uintptr_t v;
            memcpy(&v, &buf[i], 8);
            for (uintptr_t t : targets)
                if (v == t) {
                    const uintptr_t vt = a + i - kTypeSlot * 8;
                    uintptr_t first = 0;
                    if (SafeRead(vt, &first, 8) && first >= lo && first < hi && IsOurVtable(vt)) found.push_back(vt);
                }
        }
    }
    LOG("camdata: search found %zu type-id routine(s), %zu jump(s) to them, %zu vtable(s)", fns.size(),
        targets.size() - fns.size(), found.size());
    return found.size() == 1 ? found[0] : 0;
}

// The allocation bases of every thread's stack in this process. A copy of an object on a stack is not camera data,
// and guarding or writing a stack page can end the process.
std::set<uintptr_t> StackAllocations() {
    std::set<uintptr_t> out;
    using QueryFn = LONG(NTAPI*)(HANDLE, int, PVOID, ULONG, PULONG);
    struct BasicInfo {
        LONG exitStatus;
        PVOID teb;
        PVOID pid, tid;
        ULONG_PTR affinity;
        LONG priority, basePriority;
    };
    static const auto query = reinterpret_cast<QueryFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread"));
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE || !query) return out;
    THREADENTRY32 te{sizeof te};
    const DWORD pid = GetCurrentProcessId();
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid) continue;
        HANDLE t = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
        if (!t) continue;
        BasicInfo bi{};
        if (query(t, 0, &bi, sizeof bi, nullptr) >= 0 && bi.teb) {
            uintptr_t limit = 0;  // NT_TIB.StackLimit at TEB+0x10
            MEMORY_BASIC_INFORMATION mbi{};
            if (SafeRead(reinterpret_cast<uintptr_t>(bi.teb) + 0x10, &limit, 8) &&
                VirtualQuery(reinterpret_cast<void*>(limit), &mbi, sizeof mbi) == sizeof mbi)
                out.insert(reinterpret_cast<uintptr_t>(mbi.AllocationBase));
        }
        CloseHandle(t);
    }
    CloseHandle(snap);
    return out;
}

bool Sane(const float* f) {
    for (int i = 0; i < kFloats; ++i)
        if (!std::isfinite(f[i]) || std::fabs(f[i]) > kMaxCoord) return false;
    return true;
}

}  // namespace

bool SafeRead(uintptr_t from, void* to, size_t n) {
    __try {
        memcpy(to, reinterpret_cast<const void*>(from), n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeWrite(uintptr_t to, const void* from, size_t n) {
    __try {
        memcpy(reinterpret_cast<void*>(to), from, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

uintptr_t Vtable() {
    if (g_looked) return g_vtable;
    g_looked = true;
    using VtableFn = uintptr_t (*)();
    if (auto test = reinterpret_cast<VtableFn>(GetProcAddress(GetModuleHandleW(nullptr), "SurvivalTest_CameraVtable"))) {
        g_vtable = test();
        LOG("camdata: stand-in game, camera data class at %p", reinterpret_cast<void*>(g_vtable));
    } else if (IsOurVtable(ExeBase() + kVtableOffset)) {
        g_vtable = ExeBase() + kVtableOffset;
        LOG("camdata: camera data class at exe+0x%llX", static_cast<unsigned long long>(kVtableOffset));
    } else {
        LOG("camdata: not at exe+0x%llX (another game version?); searching", static_cast<unsigned long long>(kVtableOffset));
        g_vtable = SearchVtable();
        if (g_vtable) LOG("camdata: camera data class at exe+0x%llX", static_cast<unsigned long long>(g_vtable - ExeBase()));
        else LOG("camdata: the camera data class was not found");
    }
    return g_vtable;
}

bool Read(uintptr_t obj, float* out) {
    uint64_t head[2] = {};
    const bool ours = g_vtable && SafeRead(obj, head, sizeof head) && head[0] == g_vtable && head[1] == kHeader;
    SecureZeroMemory(head, sizeof head);  // no vtable + header left on this stack for a search to mistake for an object
    return ours && SafeRead(obj + kArrayAt, out, kFloats * 4) && Sane(out);
}

bool Write(uintptr_t obj, const float* numbers) {
    float now[kFloats];
    return Read(obj, now) && SafeWrite(obj + kArrayAt, numbers, kFloats * 4);
}

std::vector<uintptr_t> FindObjects(ScanStats* stats, size_t maxObjects) {
    ScanStats st;
    std::vector<uintptr_t> out;
    const uintptr_t vt = Vtable();
    if (!vt) {
        if (stats) *stats = st;
        return out;
    }
    const ULONGLONG t0 = GetTickCount64();
    const std::set<uintptr_t> stacks = StackAllocations();
    std::vector<uintptr_t> hits(4096);
    unsigned long long bytes = 0;
    MEMORY_BASIC_INFORMATION mbi{};
    for (uintptr_t a = 0x10000; VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof mbi) == sizeof mbi;
         a = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize) {
        const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        if (mbi.State != MEM_COMMIT || mbi.Type == MEM_IMAGE || mbi.Protect != PAGE_READWRITE) continue;
        if (stacks.count(reinterpret_cast<uintptr_t>(mbi.AllocationBase))) continue;  // threads' stacks
        ++st.regions;
        for (size_t pos = 0; pos < mbi.RegionSize; pos += kChunk) {
            const size_t n = (std::min)(kChunk, mbi.RegionSize - pos);
            const size_t k = FindQwords(base + pos, n, vt, hits.data(), hits.size());
            bytes += n;
            for (size_t i = 0; i < (std::min)(k, hits.size()); ++i) {
                uint64_t header = 0;
                float now[kFloats];
                if (!SafeRead(hits[i] + 8, &header, 8) || header != kHeader) { ++st.badHeader; continue; }
                if (!SafeRead(hits[i] + kArrayAt, now, sizeof now) || !Sane(now)) { ++st.badNumbers; continue; }
                if (out.size() < maxObjects) out.push_back(hits[i]);
            }
        }
    }
    std::sort(out.begin(), out.end());
    st.seconds = (GetTickCount64() - t0) / 1000.0;
    st.gigabytes = bytes / 1e9;
    if (stats) *stats = st;
    return out;
}

}  // namespace camdata
