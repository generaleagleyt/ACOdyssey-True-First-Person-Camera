#pragma once
// Drawing on top of the game: hooks DirectX 11 Present / ResizeBuffers and runs one Dear ImGui frame per game frame,
// in which the mod draws (bars, tiles, a settings window...).
#include <windows.h>

#include <cstdint>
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

// A picture for ImGui to draw (ImDrawList::AddImage): `rgba` = w*h pixels, row by row, each 0xAABBGGRR (red in the
// lowest byte). Returns its ImTextureID, 0 if it can't be made (no device yet). Call from the draw function; give it
// back with ReleaseTexture when done (or when making a new one in its place).
uint64_t CreateTexture(const uint32_t* rgba, int w, int h);
void ReleaseTexture(uint64_t id);

// The game's DirectX 11 device (ID3D11Device*, the one its swapchain draws with; not AddRef'd), once the overlay is
// set up on the game's first real frame; nullptr before that. Any thread. For a mod that hooks the game's own device
// context (True First Person Camera's near-camera fade).
void* Device();

}  // namespace overlay
