#include "bones.h"

#include <algorithm>
#include <cstdio>
#include <deque>
#include <unordered_map>
#include <unordered_set>

#include "log.h"

namespace bones {
namespace {

// ---- Tuning ----
constexpr int kMaxDepth = 4;              // pointer steps from the character
constexpr int kMaxNodes = 30000;          // memory blocks visited at most
constexpr size_t kBlockBytes = 0x4000;    // bytes read behind each pointer (searched for transforms)
constexpr size_t kPtrBytes = 0x1000;      // ...of which this many are searched for further pointers
constexpr int kMaxPtrsPerNode = 256;
constexpr int kMinBones = 12;             // a run shorter than this is not a skeleton
constexpr float kNear = 2.6f;             // metres from the character's feet (world) or from 0,0,0 (model)
constexpr float kMinSpread = 0.6f;        // a skeleton is at least this tall
constexpr float kQuatMin = 0.98f, kQuatMax = 1.02f;
constexpr float kUnitMin = 0.9f, kUnitMax = 1.1f, kOrtho = 0.05f;
constexpr int kRunsLogged = 15;

const int kStride[kKinds] = {0x40, 0x20, 0x30, 0x30, 0x30};
const char* kKindName[kKinds] = {"4x4", "quat+pos", "quat+pos+scale", "3x4", "4x3"};

uintptr_t g_imageLo = 0, g_imageHi = 0;

void ImageRange() {
    if (g_imageLo) return;
    auto base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    g_imageLo = reinterpret_cast<uintptr_t>(base);
    g_imageHi = g_imageLo + nt->OptionalHeader.SizeOfImage;
}
bool InImage(uintptr_t p) { return p >= g_imageLo && p < g_imageHi; }

bool Finite(float f) { return std::isfinite(f) && std::fabs(f) < 100000.0f; }
bool Unit(float a, float b, float c) {
    const float l = a * a + b * b + c * c;
    return l >= kUnitMin && l <= kUnitMax;
}
bool Ortho(const float* a, const float* b) { return std::fabs(a[0] * b[0] + a[1] * b[1] + a[2] * b[2]) < kOrtho; }

// Is there a transform of this kind at f (16 floats readable)? Writes its position.
bool Entry(const float* f, int kind, hc::V3& t) {
    switch (kind) {
    case Mat44:
        if (!hc::IsRigid(f)) return false;
        t = {f[12], f[13], f[14]};
        return true;
    case QuatPos:
    case QuatPosScale: {
        const float q = f[0] * f[0] + f[1] * f[1] + f[2] * f[2] + f[3] * f[3];
        if (!(q >= kQuatMin && q <= kQuatMax)) return false;
        if (!Finite(f[4]) || !Finite(f[5]) || !Finite(f[6])) return false;
        if (kind == QuatPosScale && !(f[8] > 0.5f && f[8] < 2.0f)) return false;  // a scale near 1
        t = {f[4], f[5], f[6]};
        return true;
    }
    case Mat34T: {
        const float r0[3] = {f[0], f[1], f[2]}, r1[3] = {f[4], f[5], f[6]}, r2[3] = {f[8], f[9], f[10]};
        if (!Unit(r0[0], r0[1], r0[2]) || !Unit(r1[0], r1[1], r1[2]) || !Unit(r2[0], r2[1], r2[2])) return false;
        if (!Ortho(r0, r1) || !Ortho(r1, r2) || !Ortho(r0, r2)) return false;
        if (!Finite(f[3]) || !Finite(f[7]) || !Finite(f[11])) return false;
        t = {f[3], f[7], f[11]};
        return true;
    }
    case Mat43: {
        if (!Unit(f[0], f[1], f[2]) || !Unit(f[3], f[4], f[5]) || !Unit(f[6], f[7], f[8])) return false;
        if (!Ortho(f + 0, f + 3) || !Ortho(f + 3, f + 6) || !Ortho(f + 0, f + 6)) return false;
        if (!Finite(f[9]) || !Finite(f[10]) || !Finite(f[11])) return false;
        t = {f[9], f[10], f[11]};
        return true;
    }
    }
    return false;
}

struct Node {
    uintptr_t addr;
    int parent;
    uint32_t off;  // offset in the parent where the pointer to this block was
    uintptr_t vt;  // first qword, if it points into the exe (likely the class's vtable)
    int depth;
};

std::string PathOf(const std::vector<Node>& nodes, int i) {
    std::vector<int> chain;
    for (int k = i; k >= 0; k = nodes[k].parent) chain.push_back(k);
    std::string s = "character";
    char buf[96];
    for (int j = static_cast<int>(chain.size()) - 1; j >= 0; --j) {
        const Node& n = nodes[chain[j]];
        if (n.parent < 0) {
            if (n.vt) {
                std::snprintf(buf, sizeof buf, "[vt exe+0x%llX]", static_cast<unsigned long long>(n.vt - g_imageLo));
                s += buf;
            }
            continue;
        }
        std::snprintf(buf, sizeof buf, " +0x%X -> ", n.off);
        s += buf;
        if (n.vt) std::snprintf(buf, sizeof buf, "[vt exe+0x%llX]", static_cast<unsigned long long>(n.vt - g_imageLo));
        else std::snprintf(buf, sizeof buf, "[%p]", reinterpret_cast<void*>(n.addr));
        s += buf;
    }
    return s;
}

// Breadth-first walk over the pointers out of the character. visit(nodeIndex, bytes, n) for each block read.
template <class Visit>
void Walk(uintptr_t ch, int maxDepth, int maxNodes, size_t blockBytes, size_t ptrBytes, std::vector<Node>& nodes, Visit visit) {
    ImageRange();
    nodes.clear();
    std::unordered_set<uintptr_t> seen;
    std::vector<uint8_t> buf(blockBytes);
    nodes.push_back({ch, -1, 0, 0, 0});
    seen.insert(ch);
    for (size_t i = 0; i < nodes.size(); ++i) {
        const size_t got = hc::ReadSafe(nodes[i].addr, buf.data(), blockBytes);
        if (got < 16) continue;
        uintptr_t first = 0;
        std::memcpy(&first, buf.data(), 8);
        if (InImage(first)) nodes[i].vt = first;
        visit(static_cast<int>(i), buf.data(), got);
        if (nodes[i].depth >= maxDepth) continue;
        int added = 0;
        const size_t lim = std::min(got, ptrBytes) & ~size_t(7);
        for (size_t o = 0; o < lim && added < kMaxPtrsPerNode; o += 8) {
            uintptr_t p = 0;
            std::memcpy(&p, buf.data() + o, 8);
            if (!hc::Valid(p) || (p & 7) || InImage(p) || seen.count(p)) continue;
            if (static_cast<int>(nodes.size()) >= maxNodes) break;
            seen.insert(p);
            nodes.push_back({p, static_cast<int>(i), static_cast<uint32_t>(o), 0, nodes[i].depth + 1});
            ++added;
        }
    }
}

}  // namespace

const char* KindName(int k) { return k >= 0 && k < kKinds ? kKindName[k] : "?"; }
int Stride(int k) { return k >= 0 && k < kKinds ? kStride[k] : 0; }

bool Position(uintptr_t entry, int kind, hc::V3& out) {
    alignas(16) float f[16];
    if (!hc::Read(entry, f, sizeof f)) return false;
    return Entry(f, kind, out);
}

bool Search(uintptr_t ch, std::vector<Run>& all) {
    all.clear();
    alignas(16) float cm[16];
    if (!hc::CharacterMatrix(ch, cm)) {
        LOG("bones: the character's world matrix isn't readable; no search");
        return false;
    }
    const hc::V3 root{cm[12], cm[13], cm[14]};
    const ULONGLONG t0 = GetTickCount64();
    std::vector<Node> nodes;
    std::vector<Run> runs;
    std::vector<uint8_t> okW, okM;
    std::vector<hc::V3> pos;
    Walk(ch, kMaxDepth, kMaxNodes, kBlockBytes, kPtrBytes, nodes, [&](int ni, const uint8_t* b, size_t n) {
        if (n < 64) return;
        const size_t slots = (n - 64) / 16 + 1;  // 16-byte aligned starts (relative to the block)
        okW.assign(slots, 0), okM.assign(slots, 0), pos.resize(slots);
        for (int kind = 0; kind < kKinds; ++kind) {
            const size_t step = kStride[kind] / 16;
            for (size_t s = 0; s < slots; ++s) {
                okW[s] = okM[s] = 0;
                hc::V3 t;
                if (!Entry(reinterpret_cast<const float*>(b + s * 16), kind, t)) continue;
                pos[s] = t;
                okW[s] = hc::Len(t - root) < kNear;
                okM[s] = hc::Len(t) < kNear && (std::fabs(t.x) + std::fabs(t.y) + std::fabs(t.z)) > 1e-4f;
            }
            for (int space = 0; space < 2; ++space) {
                const std::vector<uint8_t>& ok = space ? okM : okW;
                for (size_t s = 0; s < slots; ++s) {
                    if (!ok[s] || (s >= step && ok[s - step])) continue;  // only run starts
                    int count = 0;
                    float zMin = 1e9f, zMax = -1e9f;
                    int distinct = 0;
                    hc::V3 prev{1e9f, 1e9f, 1e9f};
                    for (size_t k = s; k < slots && ok[k]; k += step) {
                        const float z = space ? pos[k].z : pos[k].z - root.z;
                        zMin = std::min(zMin, z), zMax = std::max(zMax, z);
                        if (hc::Len(pos[k] - prev) > 1e-3f) ++distinct;
                        prev = pos[k];
                        ++count;
                    }
                    if (count < kMinBones || zMax - zMin < kMinSpread || distinct < count / 2) continue;
                    Run r;
                    r.addr = nodes[ni].addr + s * 16;
                    r.kind = kind, r.count = count, r.model = space == 1, r.zMin = zMin, r.zMax = zMax;
                    r.depth = nodes[ni].depth;
                    bool dup = false;
                    for (const Run& o : runs)
                        if (o.kind == r.kind && o.model == r.model && r.addr >= o.addr &&
                            r.addr < o.addr + static_cast<uintptr_t>(o.count) * kStride[kind]) dup = true;
                    if (dup) continue;
                    r.path = PathOf(nodes, ni);
                    char buf[48];
                    std::snprintf(buf, sizeof buf, " +0x%llX", static_cast<unsigned long long>(s * 16));
                    r.path += buf;
                    runs.push_back(r);
                }
            }
        }
    });
    // Best first: world positions before model ones, 4x4 before the others, then the longest, then the nearest.
    std::stable_sort(runs.begin(), runs.end(), [](const Run& a, const Run& b) {
        if (a.model != b.model) return !a.model;
        if ((a.kind == Mat44) != (b.kind == Mat44)) return a.kind == Mat44;
        if (a.count != b.count) return a.count > b.count;
        return a.depth < b.depth;
    });
    LOG("bones: searched %zu memory blocks from the character in %llu ms; %zu transform runs on the body",
        nodes.size(), GetTickCount64() - t0, runs.size());
    for (size_t i = 0; i < runs.size() && i < static_cast<size_t>(kRunsLogged); ++i) {
        const Run& r = runs[i];
        LOG("  run %zu: %d x %s, %s space, heights %.2f..%.2f m, at %p, depth %d: %s", i, r.count, KindName(r.kind),
            r.model ? "model" : "world", r.zMin, r.zMax, reinterpret_cast<void*>(r.addr), r.depth, r.path.c_str());
    }
    all = std::move(runs);
    return !all.empty();
}

}  // namespace bones
