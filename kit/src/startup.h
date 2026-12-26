#pragma once
// What every ACO plugin does before it starts: find its own folder, wait for the real game window, and set its
// hooks up while no other plugin is doing the same.
#include <windows.h>

#include <string>

namespace startup {

// This plugin's folder (the game's plugins folder), ending in a backslash.
std::wstring PluginDir();

// Waits for the real game window: this process, visible, top-level, at least 640x360. The game starts twice (the
// launcher copy never gets a window): nullptr after `maxSeconds` means "launcher copy, do nothing".
HWND WaitForGameWindow(int maxSeconds = 600);

// Plugins that hook the same game functions (Survival Mode and the ACO Mod Menu, for example) set their hooks up one
// at a time: one plugin copying a function's first bytes while another writes its jump there could copy half of
// each. Hold one of these while installing hooks.
class HookSetupLock {
public:
    HookSetupLock();
    ~HookSetupLock();
    HookSetupLock(const HookSetupLock&) = delete;
    HookSetupLock& operator=(const HookSetupLock&) = delete;
    void Release();  // before the end of the scope

private:
    HANDLE m_ = nullptr;
};

}  // namespace startup
