#include "camrecords.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "camrecords_data.h"

namespace camrecords {
namespace {

using namespace data;

// ---- Tuning ----
constexpr float kGap = 0.6f;       // cost of an object or array skipped inside a run (some arrays are not in memory)
constexpr float kMinScore = 1.5f;  // a run must score at least this (one array whose numbers occur at most twice)
constexpr float kEps = 1e-4f;

constexpr int kPool = static_cast<int>(sizeof kArrays / sizeof kArrays[0]);
constexpr int kRecordCount = static_cast<int>(sizeof kRecords / sizeof kRecords[0]);

int PoolIndex(const float* n) {
    for (int i = 0; i < kPool; ++i)
        if (memcmp(kArrays[i], n, sizeof kArrays[i]) == 0) return i;
    return -1;
}

struct Alignment {
    float score = 0;
    bool tied = false;                    // as good a run ends at another object: can't tell where the record is
    std::vector<std::pair<int, int>> pairs;  // (place in the record, object)
};

// Best local alignment (Smith-Waterman) of a record's array sequence with the objects not yet taken.
Alignment Align(const uint16_t* seq, int n, const std::vector<int>& mem, const std::vector<float>& weight,
                const std::vector<char>& taken) {
    const int m = static_cast<int>(mem.size());
    std::vector<float> H(static_cast<size_t>(n + 1) * (m + 1), 0.0f);
    auto h = [&](int i, int j) -> float& { return H[static_cast<size_t>(i) * (m + 1) + j]; };
    auto match = [&](int i, int j) { return !taken[j - 1] && mem[j - 1] == seq[i - 1] ? weight[j - 1] : -kGap; };
    Alignment al;
    int bi = 0, bj = 0;
    for (int i = 1; i <= n; ++i)
        for (int j = 1; j <= m; ++j) {
            float v = h(i - 1, j - 1) + match(i, j);
            v = (std::max)(v, h(i - 1, j) - kGap);
            v = (std::max)(v, h(i, j - 1) - kGap);
            v = (std::max)(v, 0.0f);
            h(i, j) = v;
            if (v > al.score + kEps) {
                al.score = v;
                al.tied = false;
                bi = i;
                bj = j;
            } else if (v > kEps && std::fabs(v - al.score) <= kEps && j != bj) {
                al.tied = true;
            }
        }
    for (int i = bi, j = bj; i > 0 && j > 0 && h(i, j) > kEps;) {
        const float s = match(i, j);
        if (std::fabs(h(i, j) - (h(i - 1, j - 1) + s)) <= kEps) {
            if (s > 0) al.pairs.emplace_back(i - 1, j - 1);
            --i;
            --j;
        } else if (std::fabs(h(i, j) - (h(i - 1, j) - kGap)) <= kEps) {
            --i;
        } else {
            --j;
        }
    }
    return al;
}

struct Candidate {
    int record, variant;
    Alignment al;
    bool stale = true, dead = false;
};

}  // namespace

std::vector<Label> Identify(const std::vector<const float*>& objects, Summary* summary) {
    const ULONGLONG t0 = GetTickCount64();
    const int m = static_cast<int>(objects.size());
    std::vector<Label> labels(m);
    std::vector<int> mem(m);
    std::vector<int> count(kPool, 0);
    for (int j = 0; j < m; ++j) {
        mem[j] = PoolIndex(objects[j]);
        if (mem[j] >= 0) ++count[mem[j]];
    }
    std::vector<float> weight(m, 0.0f);  // numbers that occur once count more than common ones
    for (int j = 0; j < m; ++j)
        if (mem[j] >= 0) weight[j] = 1.0f + 1.0f / count[mem[j]];
    std::vector<char> taken(m, 0), done(kRecordCount, 0);
    std::vector<Candidate> cands;
    for (int r = 0; r < kRecordCount; ++r)
        for (int v = 0; v < kVariants; ++v)
            if (kRecords[r].part[v].count) cands.push_back({r, v});
    for (;;) {
        Candidate* best = nullptr;
        for (Candidate& c : cands) {
            if (c.dead || done[c.record]) continue;
            if (c.stale) {
                const Part& p = kRecords[c.record].part[c.variant];
                c.al = Align(kSequence + p.first, p.count, mem, weight, taken);
                c.stale = false;
            }
            if (!best || c.al.score > best->al.score + kEps) best = &c;
        }
        if (!best || best->al.score < kMinScore) break;
        // Equally good runs over the same objects that would label them differently: leave all of them out.
        bool conflict = best->al.tied;
        std::vector<Candidate*> group{best};
        for (Candidate& c : cands) {
            if (&c == best || c.dead || done[c.record] || std::fabs(c.al.score - best->al.score) > kEps) continue;
            for (const auto& [a, j] : c.al.pairs)
                for (const auto& [ba, bj] : best->al.pairs)
                    if (j == bj && (c.record != best->record || a != ba)) {
                        conflict = true;
                        group.push_back(&c);
                    }
        }
        if (conflict) {
            for (Candidate* c : group) c->dead = true;
            continue;
        }
        for (const auto& [a, j] : best->al.pairs) {
            labels[j] = {best->record, a, best->variant};
            taken[j] = 1;
        }
        done[best->record] = 1;
        for (Candidate& c : cands)
            for (const auto& pr : c.al.pairs)
                if (taken[pr.second]) {
                    c.stale = true;
                    break;
                }
    }
    if (summary) {
        Summary s;
        s.objects = m;
        s.perVariant.assign(kVariants, 0);
        std::vector<char> seen(kRecordCount, 0);
        for (const Label& l : labels)
            if (l.Known()) {
                ++s.labelled;
                ++s.perVariant[l.variant];
                if (!seen[l.record]) seen[l.record] = 1, ++s.records;
            }
        s.ms = static_cast<double>(GetTickCount64() - t0);
        *summary = s;
    }
    return labels;
}

int Variants() { return kVariants; }

const char* VariantName(int variant) { return variant >= 0 && variant < kVariants ? kVariantNames[variant] : "?"; }

const char* RecordName(int record) { return record >= 0 && record < kRecordCount ? kRecords[record].name : "?"; }

std::string Describe(const Label& label) {
    if (!label.Known()) return "?";
    return std::string(kRecords[label.record].name) + "#" + std::to_string(label.array);
}

const float* VanillaAt(const Label& label, const float* numbers) {
    if (!label.Known() || label.record >= kRecordCount || label.variant >= kVariants) return nullptr;
    const Record& r = kRecords[label.record];
    const Part& p = r.part[label.variant];
    const Part& q = r.part[0];
    if (label.array >= p.count || p.count != q.count) return nullptr;
    if (memcmp(kArrays[kSequence[p.first + label.array]], numbers, sizeof kArrays[0]) != 0) return nullptr;
    return kArrays[kSequence[q.first + label.array]];
}

const float* VanillaByContent(const float* numbers) {
    const int idx = PoolIndex(numbers);
    if (idx < 0) return nullptr;
    const float* agreed = nullptr;
    for (const Record& r : kRecords) {
        const Part& q = r.part[0];
        for (int v = 0; v < kVariants; ++v) {
            const Part& p = r.part[v];
            if (!p.count || p.count != q.count) continue;
            for (int a = 0; a < p.count; ++a) {
                if (kSequence[p.first + a] != idx) continue;
                const float* van = kArrays[kSequence[q.first + a]];
                if (agreed && agreed != van) return nullptr;
                agreed = van;
            }
        }
    }
    return agreed;
}

}  // namespace camrecords
