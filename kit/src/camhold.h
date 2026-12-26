#pragma once
// One mod at a time holds the game's camera position objects (camdata.h), so two mods that write them don't fight.
//
// Why: the Third Person Camera Editor keeps the numbers the game loaded and writes its preset over them; every 2 s
// it takes numbers it didn't write as the game's new ones. A mod that puts its own camera in for a while (Hero
// Switch's close-up while its Look page is shown) would become the Editor's "game camera" and stay. So that mod
// takes the hold first, writes, and later puts back exactly the bytes it found before it gives the hold back; a mod
// that keeps the camera (the Editor) does nothing to the objects (no search, no check, no write) while another
// mod holds it.
//
// Shared between the mods' plugins in the game through a small named block of memory (one per game process).
#include <string>

namespace camhold {

// Takes the hold for this plugin (`who` for logs, e.g. "Character Editor"). True = held by this plugin now (also if it
// already was); false = another plugin holds it.
bool Take(const char* who);
// Gives this plugin's hold back (nothing if it holds none).
void Give();
// True while another plugin holds it; `who` gets its name.
bool HeldByOther(std::string* who = nullptr);
// Counts the holds given back so far (any plugin): a mod that waited can tell a hold came and went.
unsigned Released();

}  // namespace camhold
