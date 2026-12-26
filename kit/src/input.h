#pragma once
// Keeping key and mouse-button presses away from the game. ACO reads keyboard and mouse through Windows raw input
// (GetRawInputData); the plugin edits what that call hands back. Only presses are dropped, never releases, so
// nothing gets stuck held. Two ways, both may be used by one plugin:
//   - SetBlocked: chosen keys only (Survival Mode: too tired to sprint, too exhausted to fight).
//   - SetCapture: every key press and mouse button press, and the wheel is taken (a settings menu is open);
//     with `movement`, mouse movement too (a menu open during play: the camera must not turn).
#include <vector>

namespace input {

// Hooks user32!GetRawInputData. False = nothing can be kept from the game (logged).
bool Install();

// The keys / mouse buttons (Windows virtual-key codes, VK_LBUTTON etc.) whose presses the game must not see.
// An empty list blocks nothing. Cheap; call whenever the wanted list may have changed.
void SetBlocked(const std::vector<int>& vks);

// While on: no key press, mouse button press or wheel turn reaches the game; with `movement`, no mouse movement
// either (it is kept for TakeMovement). When capture ends, keys and buttons still held stay hidden from the game
// until they are let go (the key that closed the menu must not reach the game as a press).
void SetCapture(bool on, bool movement = false);
// While capturing movement: let it reach the game for now (the Mod Menu: the player turns the camera by dragging
// with the right button held on the game). Presses stay captured; TakeMovement gets nothing meanwhile.
void SetMovementPass(bool on);
// Wheel turns since the last call (in notches), while capturing.
float TakeWheel();
// Mouse movement (raw counts) kept from the game since the last call, while capturing movement. False = no mouse
// movement event arrived at all since capture started (then the game doesn't read the mouse this way).
bool TakeMovement(long& dx, long& dy);
// A key or mouse button held according to the raw input the game read (also while capturing). A second source
// beside GetAsyncKeyState, for games that register raw input without the usual window messages.
bool RawDown(int vk);

// Since the last call: raw keyboard and mouse events the game read, and presses dropped by SetBlocked.
struct Stats {
    int keyboard = 0, mouse = 0, blocked = 0;
};
Stats TakeStats();

}  // namespace input
