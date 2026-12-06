#include "startup.h"

#include <cwchar>

#include "log.h"

extern "C" IMAGE_DOS_HEADER __ImageBase;  // this plugin's own module

namespace startup {
namespace {

// ---- Tuning ------------------------------------------------------------------
constexpr int kMinWidth = 640, kMinHeight = 360;  // smaller windows are splash screens and helpers
constexpr DWORD kPollMs = 250;
constexpr DWORD kLockWaitMs = 120000;  // another plugin holding the hook lock longer than this is ignored

struct FindCtx {
    DWORD pid;
    HWND found;
};

BOOL CALLBACK FindGameWindow(HWND h, LPARAM lp) {
    auto* ctx = reinterpret_cast<FindCtx*>(lp);
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    RECT rc{};
    if (pid == ctx->pid && IsWindowVisible(h) && !GetWindow(h, GW_OWNER) && GetClientRect(h, &rc) &&
        rc.right - rc.left >= kMinWidth && rc.bottom - rc.top >= kMinHeight) {
        ctx->found = h;
        return FALSE;
    }
    return TRUE;
}

}  // namespace

std::wstring PluginDir() {
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(reinterpret_cast<HMODULE>(&__ImageBase), path, MAX_PATH);
    std::wstring p = path;
    return p.substr(0, p.find_last_of(L"\\/") + 1);
}

HWND WaitForGameWindow(int maxSeconds) {
    FindCtx ctx{GetCurrentProcessId(), nullptr};
    const int tries = maxSeconds * 1000 / static_cast<int>(kPollMs);
    for (int i = 0; i < tries && !ctx.found; ++i) {
        EnumWindows(FindGameWindow, reinterpret_cast<LPARAM>(&ctx));
        if (!ctx.found) Sleep(kPollMs);
    }
    return ctx.found;
}

HookSetupLock::HookSetupLock() {
    wchar_t name[64];
    std::swprintf(name, 64, L"Local\\ACOModHookSetup-%lu", GetCurrentProcessId());  // the same name in every plugin
    m_ = CreateMutexW(nullptr, FALSE, name);
    if (m_ && WaitForSingleObject(m_, kLockWaitMs) == WAIT_TIMEOUT) LOG("hooks: waited 2 minutes for another plugin; going ahead");
}

HookSetupLock::~HookSetupLock() { Release(); }

void HookSetupLock::Release() {
    if (!m_) return;
    ReleaseMutex(m_);
    CloseHandle(m_);
    m_ = nullptr;
}

}  // namespace startup
