#pragma once
// Drawing on top of the game: hooks DirectX 11 Present / ResizeBuffers and runs one Dear ImGui frame per game frame,
// in which the mod draws (bars, tiles, a settings window...).
#include <windows.h>

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace overlay {

// Hooks the swapchain and calls `drawFn(dt, window)` once per frame inside an ImGui frame (dt = seconds since the
// last frame). `targetWindow` = the game window to draw on (nullptr = any real window of this process).
// `fontPath` = a .ttf file (empty or missing = ImGui's built-in font).
bool Install(HWND targetWindow, std::function<void(float dt, HWND hwnd)> drawFn, const std::wstring& fontPath);
void Uninstall();

// Reading the game's own picture at a few points (fractions of the screen), before the mod draws on it.
// The colours arrive a frame or two later (no waiting on the GPU). At most 4 points; empty = off.
void SetSamplePoints(const std::vector<std::pair<float, float>>& points);
// The latest colours read (0xRRGGBB, one per point). False = none yet, or the picture format isn't supported.
bool SampledColors(std::vector<unsigned>& out);

// While a mod's window takes input (a settings menu): the game window's keyboard messages go to ImGui (not the
// game), mouse clicks and the wheel are kept from the game, and ImGui reads the mouse. drawCursor = ImGui draws
// its own pointer. Releases always reach the game, so nothing stays held. Call from the draw function.
void SetMenuInput(bool on, bool drawCursor);

// The mod places ImGui's pointer itself (window pixels), instead of ImGui following the Windows pointer: for a menu
// open during play, where the game holds the real pointer in the middle of the screen. own = false: back to
// following the Windows pointer. Applied at the start of the next frame. Call from the draw function.
void SetPointer(bool own, float x = 0.0f, float y = 0.0f);

// How many key-press (WM_KEYDOWN/WM_SYSKEYDOWN) and typed-character (WM_CHAR) messages the game window got while a
// mod's window took input (SetMenuInput on), since the game started. A mod compares two readings to learn whether
// typed keys reach it as Windows messages at all (a game reading only raw input may get none).
unsigned KeyMessages();
unsigned CharMessages();

}  // namespace overlay
