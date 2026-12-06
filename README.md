# True First Person Camera

A first-person camera for Assassin's Creed Odyssey (Steam 1.5.6): the camera sits in the player's head and follows
it through every animation, while the view direction stays the player's (mouse / stick). An `.asi` plugin for the
Ultimate ASI Loader. Settings in `plugins\TrueFirstPersonCamera.ini`, changed live by the
ACO Mod Menu if it is installed.

F3 switches it on and off. PageUp / PageDown pick the head bone by hand (normally not needed).

## How it works

- **The camera hook** (`src/camhook.cpp`): the game's camera code copies each camera object's final position (+0x60),
  rotation (+0x70) and field of view (+0x80) into the copy that is drawn. The plugin finds those 18 bytes by pattern
  and calls `OnCamera()` (`src/main.cpp`) just before the copy, on the game's camera thread, once per camera per
  frame. Cameras further than 15 m from the player (menus, the map) are left alone.
- **The head**: the full-body skeleton (character +0x158 -> [vtable exe+0x40A3048] +0x158 -> +0x158 -> +0x10:
  quaternion + model-space position per bone, ~680 entries). The game keeps two copies, swaps them every frame or
  two, and rebuilds and **renumbers** them after gear changes. The head bone is therefore found by its
  **fingerprint**: where its 16 nearest bones sit in its own frame (10 of 16 within 1.5 cm = a match). A copy not
  seen before is searched for the bone where the head was a frame earlier; after a load, for the fingerprint.
  A new player (no bone saved) is matched against a built-in fingerprint taken on the game's characters
  (`kDefaultPrint`); the player's own is saved after 5 s standing still. A head bone that stops moving while the
  body moves (the game stopped updating it) is followed through the nearest bone that still moves; a whole copy
  that stops updating is replaced by the last live head spot.
- **Without the full-body skeleton** (UseBodyHead=0, or before the head is found): a pointer search from the
  character for arrays of transforms on the body (`src/bones.cpp`); the 12-bone one (spine to head) is preferred.
- **Placing the camera**: the head bone + `Forward` m along the view (`ForwardSlow` below 1.5-3.5 m/s,
  `ForwardRide` above 7-9 m/s: a galloping horse, ~12 m/s; running stays under ~6.5), `Up`, `Side`; the
  view keeps the game's rotation, turned so it meets the game's aim line `AimDistance` m ahead (the crosshair).
  Steps: the height follows the head over `StepSmooth` s (at most 4 cm above / 10 cm below it).
- **Swimming / diving** (the head under 0.6 m above the feet, a head bone confirmed by its neighbours may be down
  to 2 m below them): `ForwardSwim` instead of `Forward` and `UpSwim` m higher, blended in from 0.3 to 1 m/s in any
  direction (treading water keeps `ForwardSlow`); `UpSwim` fades out looking down (full to ~15 degrees down, none
  from ~37); no step smoothing; the game's narrower diving view is not aiming and its far diving camera not the
  predator arrow.
- **Dialogues** (`DialogueFirstPerson=1`, experimental, off by default): a cut of the game's camera (a jump > 1.5 m, the feet still) to a field of
  view under 77 % of the usual one starts a dialogue (the game's dialogue lenses are 0.24-0.66 against 0.88; the bow
  and the predator arrow zoom without a jump); it ends when the camera is back 0.8-4 m behind the head at over 92 %.
  Meanwhile: no aiming, the usual field of view, and the view along the head bone's front (the body's front, model
  +Y, seen from the head bone and averaged while playing on land; used from 300 frames on if steady over 0.7; the
  body's front until then), its left / right only (at most 70 degrees from the body's front), level (the game's
  dialogue poses tilt the head ~20 degrees up), smoothed over 0.3 s, turned from the last gameplay rotation; back to the game's view over
  0.4 s after. `DialogueFirstPerson=0`: the game's own dialogue shots are left alone. Looking around
  (`DialogueMouseLook=1`): while `DialogueLookKey` (RButton) is held in a dialogue drawn in first person, the kit's
  input module (GetRawInputData hook) keeps the mouse's movement and all presses from the game and the view turns
  0.05 degrees per count on top of the head's (not smoothed; up to 120 / 70 degrees from the body's front); kept
  until the dialogue ends. The worker manages the capture (every 15 ms), so it can't stay stuck; a Windows cursor
  that moved meanwhile is put back (the game's answer cursor is one). Not recognised: story scenes that zoom in
  smoothly without a cut (taken for aiming).
- **Aiming** (the game's field of view 10 % below its usual value): the game shoots along its own camera's line,
  so the gameplay camera object's own position (+0x60, vtable exe+0x412ADE8) is put `AimBack` m behind the eyes on
  the line of view (further back until 0.8 m clear of every bone, so the game does not fade the body out). On
  each aim change the camera holds still relative to the feet for 0.35 s, then glides back over `AimSmooth` s.
- **The predator arrow**: the gameplay camera itself flies off with the arrow. Further than 4 m while aiming, it is
  left to the game (moved `ArrowSide` / `ArrowUp` m in its own frame so the arrow sits in the middle), until it is
  back within 3 m (or 4 m after aiming, or 15 s).
- **Field of view**: the drawn value x `FovScale` / the game's own `FOVScale` (read from `ACOdyssey.ini`).
- **NoFade**: the game fades the player out when its own camera comes near (character +0xAC); a faded player's
  skeleton stops updating. The plugin sets it back to 1 every frame while the camera is on.

## Files

| File | What |
|---|---|
| `src/main.cpp` | Settings (`kDefaultIni`, the one place defaults live), the camera (`OnCamera`), head tracking, the worker thread, the info box |
| `src/bones.cpp` | The skeleton search by shape (fallback) |
| `src/camhook.cpp` | Finding and hooking the game's camera copy |
| `src/character.cpp` | The player's character and its matrix |
| `data/ModMenu/True First Person Camera.ini` | The ACO Mod Menu page (goes to `plugins\ModMenu\`) |
| `test/testhost.cpp` | The stand-in: a fake character, skeleton and camera copy that loads the `.asi` |

Kit modules (the ACO Mod Kit, copied into `kit\`): log, sigscan, startup, overlay.

## Building

Visual Studio 2022 (C++), CMake 3.20+.

```powershell
.\scripts\fetch-deps.ps1
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

`build\Release\TrueFirstPersonCamera.asi` is the plugin; `scripts\install.ps1` copies it (and the Mod Menu page)
into the game, keeping the player's ini. `scripts\make-release.ps1` builds the player zip in `dist\`.

## Testing without the game

`build\Release\HeadCamTest.exe <folder> <seconds> <mode>` loads `<folder>\TrueFirstPersonCamera.asi` into a window
with a fake character, skeleton and camera, runs it and prints `OK` / `FAIL` per check (exit code 0 = passed).
The folder holds the test's `TrueFirstPersonCamera.ini`. Modes: `aim`, `aimgame`, `pick`, `zoom`, `hold`, `print`,
`freeze`, `aimclear`, `stale`, `fov`, `step`, `arrow`, `autodef` (the built-in fingerprint finds the head), `ride`
(5 m/s keeps `Forward`, 12 m/s uses `ForwardRide`), `swim` (the head 0.25 m above, then 0.40 m below the feet, with a
narrower field of view and the game's camera 5.5 m away: the camera stays on the head), `talk` / `talkgame` (a
dialogue: cuts to narrow lenses, the head turning, the right mouse button held and the mouse moved through the
stand-in's raw input; first person along the head's front, or the game's shots with `DialogueFirstPerson=0`); what each
one sets up and expects is described at its code. `[Test] PickAfter=<s>` in the ini presses PageUp once (the
`pick` test). The print-type tests start on another bone on purpose, so their first "head camera" check reads FAIL.

## Known issues and ideas

- Crouched with a drawn bow, the bow points above the crosshair (arrows still land on it): the game poses the bow
  for its own camera over the shoulder. A fix would turn the arm / bow bones, which the mod does not touch yet.
- After a dodge roll right next to a wall the camera can sit low for a moment.
- Riding is told by speed alone (7-9 m/s and up), so a slow trot keeps the running distance.
- Some scenery (columns, statues, market-stall cloth) is dithered out where it is close to the camera, e.g. while
  climbing it: the game's own near-camera fade for those objects (buildings don't have it). Not switched off yet.
- Not done: hiding the head / helmet (the game's own "hide helmet" switch); dialogue and cutscene cameras within
  15 m of the player are moved too.

## Licence

MIT (see `LICENSE`). Built with Dear ImGui (MIT) and MinHook (BSD 2-clause).
