#include "saves.h"

#include <windows.h>

#include <MinHook.h>

#include <cstdint>
#include <map>
#include <mutex>

#include "log.h"

namespace saves {
namespace {

// Uplay R1 SDK signatures (all arguments passed through untouched):
//   int UPLAY_SAVE_Open(unsigned slotId, unsigned mode, unsigned* outHandle, void* overlapped)
//   int UPLAY_SAVE_Read(unsigned handle, unsigned bytes, unsigned offset, char** outBuf, unsigned* outRead, void* overlapped)
//   int UPLAY_SAVE_Write(unsigned handle, unsigned bytes, char** buf, void* overlapped)
//   int UPLAY_SAVE_Close(unsigned handle)
//   int UPLAY_SAVE_SetName(unsigned handle, const char* utf8Name)
using u = uintptr_t;
using OpenFn = int(__cdecl*)(u, u, u, u);
using ReadFn = int(__cdecl*)(u, u, u, u, u, u);
using WriteFn = int(__cdecl*)(u, u, u, u);
using CloseFn = int(__cdecl*)(u);
using SetNameFn = int(__cdecl*)(u, u);

OpenFn g_open = nullptr;
ReadFn g_read = nullptr;
WriteFn g_write = nullptr;
CloseFn g_close = nullptr;
SetNameFn g_setName = nullptr;

unsigned g_minBytes = 65536;
unsigned g_quietMs = 1500;

// Full reads waiting to be classified as a real load (one save) or a menu scan (many at once).
unsigned g_candidateSlot = 0;
unsigned g_candidateCount = 0;  // full reads in the current group
ULONGLONG g_lastReadTick = 0;

struct Handle {
    unsigned slot = 0;
    unsigned mode = 0;
    unsigned long long read = 0;
    unsigned long long written = 0;
};
struct Pending {  // Open may complete later (async); keep where the handle will appear
    const unsigned* out;
    unsigned slot;
    unsigned mode;
};

std::mutex g_mutex;
std::map<unsigned, Handle> g_handles;
std::vector<Pending> g_pending;
std::vector<Event> g_events;

bool SafeRead(const unsigned* p, unsigned* v) {
    __try {
        *v = *p;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Resolves async opens whose handle has been filled in meanwhile. Caller holds g_mutex.
void ResolvePending() {
    for (auto it = g_pending.begin(); it != g_pending.end();) {
        unsigned h = 0;
        if (SafeRead(it->out, &h) && h != 0 && !g_handles.count(h)) {
            g_handles[h] = Handle{it->slot, it->mode};
            it = g_pending.erase(it);
        } else {
            ++it;
        }
    }
}

Handle* Find(unsigned h) {
    ResolvePending();
    auto it = g_handles.find(h);
    return it == g_handles.end() ? nullptr : &it->second;
}

int __cdecl HookOpen(u slot, u mode, u outHandle, u overlapped) {
    int r = g_open(slot, mode, outHandle, overlapped);
    std::lock_guard<std::mutex> lock(g_mutex);
    unsigned h = 0;
    const auto* out = reinterpret_cast<const unsigned*>(outHandle);
    if (out && SafeRead(out, &h) && h != 0) g_handles[h] = Handle{static_cast<unsigned>(slot), static_cast<unsigned>(mode)};
    else if (out) g_pending.push_back({out, static_cast<unsigned>(slot), static_cast<unsigned>(mode)});
    LOG("save: open slot %u mode %u -> result %d, handle %u", static_cast<unsigned>(slot), static_cast<unsigned>(mode), r, h);
    return r;
}

int __cdecl HookRead(u h, u bytes, u offset, u outBuf, u outRead, u overlapped) {
    int r = g_read(h, bytes, offset, outBuf, outRead, overlapped);
    std::lock_guard<std::mutex> lock(g_mutex);
    if (Handle* info = Find(static_cast<unsigned>(h))) info->read += static_cast<unsigned>(bytes);
    return r;
}

int __cdecl HookWrite(u h, u bytes, u buf, u overlapped) {
    int r = g_write(h, bytes, buf, overlapped);
    std::lock_guard<std::mutex> lock(g_mutex);
    if (Handle* info = Find(static_cast<unsigned>(h))) info->written += static_cast<unsigned>(bytes);
    return r;
}

void SafeCopyName(uintptr_t name, char* out, size_t cap) {
    out[0] = '?';
    out[1] = 0;
    if (!name) return;
    __try {
        const char* s = reinterpret_cast<const char*>(name);
        size_t i = 0;
        for (; i < cap - 1 && s[i]; ++i) out[i] = s[i];
        out[i] = 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

int __cdecl HookSetName(u h, u name) {
    int r = g_setName(h, name);
    char shown[128];
    SafeCopyName(name, shown, sizeof shown);
    std::lock_guard<std::mutex> lock(g_mutex);
    const Handle* info = Find(static_cast<unsigned>(h));
    LOG("save: slot %u named \"%s\"", info ? info->slot : 0u, shown);
    return r;
}

int __cdecl HookClose(u h) {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (Handle* info = Find(static_cast<unsigned>(h))) {
            LOG("save: close slot %u (read %llu bytes, wrote %llu bytes)", info->slot, info->read, info->written);
            // Classified by what was actually done with the handle, not by the mode number.
            if (info->written >= g_minBytes) {
                g_events.push_back({Event::Saved, info->slot});
            } else if (info->read >= g_minBytes) {
                const ULONGLONG now = GetTickCount64();
                if (g_candidateCount && now - g_lastReadTick > g_quietMs) g_candidateCount = 0;  // old group already settled
                g_candidateSlot = info->slot;
                ++g_candidateCount;
                g_lastReadTick = now;
            }
            g_handles.erase(static_cast<unsigned>(h));
        }
    }
    return g_close(h);
}

template <typename T>
bool Hook(HMODULE mod, const char* name, void* detour, T* original) {
    void* target = reinterpret_cast<void*>(GetProcAddress(mod, name));
    if (!target) {
        LOG("save: %s not exported", name);
        return false;
    }
    if (MH_CreateHook(target, detour, reinterpret_cast<void**>(original)) != MH_OK || MH_EnableHook(target) != MH_OK) {
        LOG("save: could not hook %s", name);
        return false;
    }
    return true;
}

}  // namespace

bool Install(unsigned minBytes, unsigned quietMs) {
    g_minBytes = minBytes;
    g_quietMs = quietMs;
    HMODULE mod = GetModuleHandleW(L"uplay_r1_loader64.dll");
    if (!mod) {
        LOG("save: uplay_r1_loader64.dll is not loaded; per-save meters unavailable");
        return false;
    }
    MH_STATUS st = MH_Initialize();
    if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) return false;
    bool ok = Hook(mod, "UPLAY_SAVE_Open", reinterpret_cast<void*>(&HookOpen), &g_open) &&
              Hook(mod, "UPLAY_SAVE_Read", reinterpret_cast<void*>(&HookRead), &g_read) &&
              Hook(mod, "UPLAY_SAVE_Write", reinterpret_cast<void*>(&HookWrite), &g_write) &&
              Hook(mod, "UPLAY_SAVE_Close", reinterpret_cast<void*>(&HookClose), &g_close);
    Hook(mod, "UPLAY_SAVE_SetName", reinterpret_cast<void*>(&HookSetName), &g_setName);  // optional, for the log
    LOG(ok ? "save: watching Ubisoft save calls" : "save: hooks incomplete; per-save meters unavailable");
    return ok;
}

std::vector<Event> Poll() {
    std::lock_guard<std::mutex> lock(g_mutex);
    // Settle the read group once it has been quiet long enough.
    if (g_candidateCount && GetTickCount64() - g_lastReadTick > g_quietMs) {
        if (g_candidateCount == 1) g_events.push_back({Event::Loaded, g_candidateSlot});
        else LOG("save: ignored a scan of %u saves (menu save list), not a load", g_candidateCount);
        g_candidateCount = 0;
    }
    std::vector<Event> out;
    out.swap(g_events);
    return out;
}

}  // namespace saves
