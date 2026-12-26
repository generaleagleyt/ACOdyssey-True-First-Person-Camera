#pragma once
// Switching fast travel off. The game has its own "is fast travel locked?" check, which story missions use to forbid
// travel for a while; the map, the travel prompt and the travel itself all ask it. While fast travel is not allowed,
// the mod answers "locked", so the game refuses travel the same way it does in those missions.
//
// Two of our plugins may both use this (Survival Mode's switch and No Fast Travel): the second one finds the check
// already hooked and hooks it again after the first, so the game hears "locked" if either of them says so.

namespace fasttravel {

// Finds and hooks the game's check. False = not found (fast travel can't be switched off; logged).
// Call it once, under startup::HookSetupLock.
bool Install();
// false = the game sees fast travel as locked. Cheap; call whenever the setting may have changed.
void SetAllowed(bool allowed);
bool Allowed();
// How often the game asked while travel was switched off, since the last call (for the log).
int TakeRefusals();

}  // namespace fasttravel
