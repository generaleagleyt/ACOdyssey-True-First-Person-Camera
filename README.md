# True First Person Camera

A first person camera mod for Odyssey. The player body is visible at all times. The camera is attached to the head of the player character, meaning it follows it through every animation. That includes running, fighting, archery, sneaking, riding a horse, swimming and sailing. The view direction in not affected so you can look around freely. F3 switches it on and off.

For players: released on Nexus: [True First Person Camera](https://www.nexusmods.com/assassinscreedodyssey/mods/519)

## How it works (technical)

- **The camera hook** (`src/camhook.cpp`): the game's camera code copies each camera object's final position (+0x60),
  rotation (+0x70) and field of view (+0x80) into the copy that is drawn. The plugin finds those 18 bytes by pattern
  and calls `OnCamera()` (`src/main.cpp`) just before the copy, on the game's camera thread, once per camera per
  frame. Cameras further than 15 m from the player (menus, the map) are left alone.
- **The head**: the full-body skeleton B (character +0x158 -> [vtable exe+0x40A3048] +0x158 -> B); its pose
  array at [B +0x158], 0x20 bytes per bone: model-space position (x, y, z, 0) then quaternion (x, y, z, w), ~630-650
  bones. The game keeps two copies, swaps them every frame or two, and rebuilds and **renumbers** the bones after
  gear changes, so the head's number is looked up every frame in the game's own **bone list** (bone ID = CRC32 of
  the bone's name; Head = 07C159A2): {u32 ID, u16 number} sorted by ID at [list +0x38], the count in
  dword [list +0x40] >> 17. The list is at [B +0x140] (seen in the game), else the game's own way: the skeleton
  component [[character +0x98] + byte [character +0x1C2] * 8] +0x2B0. The camera's spot is the head joint +
  (0.139, 0, 0) in the head's frame (0.1.x read the bones half an entry off and was tuned on the next bone, which
  sits there). A bone picked by hand (PageUp / PageDown, bones 1.3-2.0 m above the feet) is saved by its ID
  (`BoneId`). A head bone that stops moving while the body moves (the game stopped updating it) is followed through
  the nearest bone that still moves; a whole copy that stops updating is replaced by the last live head spot.
- **Without the full-body skeleton** (UseBodyHead=0, or no bone list found for 1 s): a pointer search from the
  character for arrays of transforms on the body (`src/bones.cpp`); the 12-bone one (spine to head) is preferred.
- **Placing the camera**: the head bone + `Forward` m along the view (`ForwardSlow` below 1.5-3.5 m/s,
  `ForwardRide` above 7-9 m/s: a galloping horse, ~12 m/s; running stays under ~6.5), `Up`, `Side`; the
  view keeps the game's rotation, turned so it meets the game's aim line `AimDistance` m ahead (the crosshair).
  Steps: the height follows the head over `StepSmooth` s (at most 4 cm above / 10 cm below it).
  The view is the game camera rotation's +Y axis (quaternion stored x, y, z, w), the game's own rule in every
  situation.
  `SteadyTurns`: the head's level offset from the feet is turned by the angle between the body's front and the view
  (the camera stays in front of the body along the view while a crouched body turns around its hips); only while
  the game says the player moves freely (its state 0x05, asked every frame through the game's own state test, the
  second call in exe+0x21E3AB0), kept through up to 1.5 s in the air or landing (0x0F / 0x3F) so a step down
  doesn't let go, never while hanging or onto a ledge (0x0A / 0x2A); anything else (takedowns, fights, jumps,
  swimming) the camera follows the head, blended over 0.25 s. It fades out looking down (full above ~15 degrees
  down, none from ~45), so the body is under the camera when you look at it.
- **Swimming / diving** (the game's states 0x11 in water / 0x12 under water; only if they can't be read, the head
  under 0.6 m above the feet; the head may be down to 2 m below them): `ForwardSwim`
  instead of `Forward` and `UpSwim` m higher, blended in from 0.3 to 1 m/s in any
  direction (treading water keeps `ForwardSlow`); `UpSwim` fades out looking down (full to ~15 degrees down, none
  from ~37); no step smoothing; the game's narrower diving view is not aiming and its far diving camera not the
  predator arrow.
- **Dialogues** (both settings): the game's own state says when the player is in one (`src/gamestates.cpp`: the
  routine its AI uses for "is the player in a dialogue?", exe+0x21E3AB0, state 0x4C, found by its bytes and called on
  the camera thread every frame). Only if that routine is not found (another game version) the old guess: a cut of
  the game's camera (a jump > 1.5 m, the feet still) to a field of view under 77 % of the usual one starts a dialogue;
  it ends when the camera is back 0.8-4 m behind the head at over 92 %. The log also lists the player's game states
  when they change ("game states: on ... off ..."). With `DialogueFirstPerson=1` (experimental, off by default):
  every speaker light the game puts up stays lit until the dialogue is over (`src/dialoguelight.cpp`: the light-rig
  sync exe+0x2B719A0 hooked, the lit rigs added to its wanted list while a first-person dialogue is drawn; and the
  per-rig update exe+0x2B7B5E0, which every frame places a rig's lights by the shot's frame and sets their
  brightness, 0 = off: a rig the game puts out is placed again by the frame it had when last lit, at that
  brightness; and the shot's frame itself, whose origin sits on whoever the game's camera shows: a frame on the
  player, its origin within 0.6 m across of the feet, is swapped for the last frame on someone else within 6 m), and meanwhile: no aiming, the usual field of view, and the view along the head bone's front (the body's front, model
  +Y, seen from the head bone and averaged while playing on land; used from 300 frames on if steady over 0.7; the
  body's front until then), its left / right only (at most 70 degrees from the body's front), level (the game's
  dialogue poses tilt the head ~20 degrees up), smoothed over 0.3 s, turned from the last gameplay rotation; back to the game's view over
  0.4 s after. `DialogueFirstPerson=0`: the game's own dialogue shots are left alone. Looking around
  (`DialogueMouseLook=1`): while `DialogueLookKey` (RButton) is held in a dialogue drawn in first person, the kit's
  input module (GetRawInputData hook) keeps the mouse's movement and all presses from the game and the view turns
  0.05 degrees per count on top of the head's (not smoothed; up to 120 / 70 degrees from the body's front); kept
  until the dialogue ends. The worker manages the capture (every 15 ms), so it can't stay stuck; a Windows cursor
  that moved meanwhile is put back (the game's answer cursor is one).
- **Aiming** (the game's field of view 10 % below its usual value): the game shoots along its own camera's line,
  so the gameplay camera object's own position (+0x60, vtable exe+0x412ADE8) is put `AimBack` m behind the eyes on
  the line of view (further back until 0.8 m clear of every bone, so the game does not fade the body out). On
  each aim change the camera holds still relative to the feet for 0.35 s, then glides back over `AimSmooth` s.
- **Known limit**: the bow's auto-aim (Hunter's slow-motion snap) turns the game's camera for the game's own spot,
  so the arrow can land a little off the head's line.
- **The predator arrow** (`src/camtarget.cpp`): the gameplay camera itself flies off with the arrow. The game
  drives its camera by camera data records (one per situation), each with a target tracker at +0x6D0; the arrow's
  flight is the only one whose tracker is a ProjectileTargetTracker (type id 0x6FD645BC, from the tracker vtable's
  slot 8). The plugin watches one of the game's readers of the record in use (exe+0xE884260, in the `.tls` code,
  found by its bytes; the record at [second argument +0x18]) and leaves the view to the game exactly while that
  tracker is read (moved `ArrowSide` / `ArrowUp` m in its own frame so the arrow sits in the middle). Only if the
  reader isn't found: the old guess (the predator aim zoom, then the camera further than 4 m, until back within 3 m),
  never during a takedown (the game's state 0x15).
- **Fast sailing** (`FastSailFirstPerson`): the big ship's full speed puts the game's camera on its "Trireme Travel
  ACD" record, 27-65 m behind the ship. The same reader (`src/camtarget.cpp`) knows that record by its offset
  numbers (the object at +0x5B0, 36 floats from +0x10) as the game data ships them, unmodded and with Ascension:
  each set belongs to that record only. While it is read the head camera stays on although the game's camera is
  past 15 m, and from its first read (with the setting off too) the game's narrower lens for that view (~90 % of
  the usual) is not aiming, the usual lens is drawn, and the turn that meets the game's aim line fades out over the
  game's camera's first 2 m outwards (meeting a line from far behind swings the view); all until the game's lens
  is back. Only if the reader isn't found: on the ship (the game's state 0x53) with the game's camera past 15 m.
- **High falls** (`FollowHeadInFalls`, experimental, off by default): a jump from a tall place is the game's state
  0x31 (the take-off, ~0.75 s), then 0x32 until the landing; the mid-air flip comes in 0x32. From 0x32 on the
  view turns with the head bone's turn since 0x32 began (in the world, on top of the game's view, so the mouse still
  looks around), joining in once the head has turned 25 degrees (fully from 60), so the nods before the flip are
  left out. On landing what is left of the turn goes back over 0.3 s; the take-off and the landing roll are not
  followed.
- **Field of view**: the drawn value x `FovScale` / the game's own `FOVScale` (read from `ACOdyssey.ini`).
- **NoFade**: the game fades the player out when its own camera comes near (character +0xAC); a faded player's
  skeleton stops updating. The plugin sets it back to 1 every frame while the camera is on.
- **NoSceneryFade** (`src/nearfade.cpp`): scenery near the camera is the GPU's job. Every material pixel shader with
  the camera fade compares the pixel's distance from `eyePosition` with `CameraTAAFadeStartDist` (~2 m) in the
  `PassParams` constant buffer and, when closer (and the material is flagged), discards a checkerboard of pixels that
  TAA blends into see-through. The plugin hooks the game's own `ID3D11DeviceContext` (from the overlay's device)
  `Map` / `Unmap` / `UpdateSubresource`; on the Unmap of a constant buffer of PassParams' size (0x670..0x1000 bytes)
  whose layout fits and whose eye is within 3 m of the drawn first-person camera, it writes 0 to +0x08 (only a `ge`
  reads it: 0 = never). Offsets: +0x00 / +0x04 the two dither switches (0 / 1), +0x08 the distance, +0x10 /
  +0x20 the eye this / last frame (the shaders' reflection data).

## Files

| File | What |
|---|---|
| `src/main.cpp` | Settings (`kDefaultIni`, the one place defaults live), the camera (`OnCamera`), head tracking, the worker thread, the info box |
| `src/bones.cpp` | The skeleton search by shape (fallback) |
| `src/camhook.cpp` | Finding and hooking the game's camera copy |
| `src/character.cpp` | The player's character and its matrix (through the game's current world when the usual link to the hero holds other data) |
| `src/nearfade.cpp` | Scenery near the camera stays solid (the game's PassParams constant buffer) |
| `src/gamestates.cpp` | The player's game states (on foot, moving freely, in a dialogue, in water, a high fall, on the ship...), asked the game's own way |
| `src/camtarget.cpp` | Which camera setup the game uses (the predator arrow, fast sailing) |
| `src/headhide.cpp` | The head drawn in the shadow pass only |
| `src/dialoguelight.cpp` | Speaker lights in first-person dialogues |
| `data/ModMenu/True First Person Camera.ini` | The ACO Mod Menu page (goes to `plugins\ModMenu\`) |
| `test/testhost.cpp` | The stand-in: a fake character, skeleton and camera copy that loads the `.asi` |

Kit modules (the ACO Mod Kit, copied into `kit\`): log, sigscan, startup, overlay, gamesettings, input, callwatch, herolink.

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

`python test\run-tests.py [folder] [scene ...]` runs every scene (or the ones named) side by side, each in a folder
of its own with its own ini (written from the table in the script), and prints one OK / FAIL line per scene with
its checks (all 35 take ~30 s). The folder defaults to `%TEMP%\tfpc-tests`; each scene's output and log stay there.

`build\Release\HeadCamTest.exe <folder> <seconds> <mode>` (what the script runs) loads
`<folder>\TrueFirstPersonCamera.asi` into a window with a fake character, skeleton (in the game's layout, with a
bone list) and camera, runs it and prints `OK` / `FAIL` per check (exit code 0 = passed). Modes: `aim`, `aimgame`,
`pick`, `zoom`, `hold`, `print` (the head and another bone swap numbers, the bone list says so), `freeze`,
`aimclear`, `stale`, `fov`, `step`, `arrow` (the predator arrow: its 0.32 aim zoom, then the game's camera
flies off with the arrow's camera data record in use: the game's view), `arrownative` (the aiming camera 4.5 m out
after the shot: first person again when the arrow's record ends), `arrownozoom` (no aim zoom before the arrow),
`airkill` (a narrowed view, the feet falling, the game's camera 6.5 m out, no predator
zoom: stays first person), `nolist` (no bone list: the skeleton search takes over), `ride`
(5 m/s keeps `Forward`, 12 m/s uses `ForwardRide`), `swim` (the head 0.25 m above, then 0.40 m below the feet, with a
narrower field of view and the game's camera 5.5 m away: the camera stays on the head), `talk` / `talkgame` (a
dialogue: the game's state on 0.2 s before cuts to narrow lenses, the head turning, the right mouse button held and
the mouse moved through the stand-in's raw input; first person along the head's front, or the game's shots with
`DialogueFirstPerson=0`, handed over on the state alone), `talkcut` (the game's routine not found: told by the cut),
`sneak` / `sneakoff` (a crouched body turning 90 degrees: `SteadyTurns` on and off), `hang` (hanging from a ledge:
the camera follows the head), `airstep` (a short step down while sneaking: steady turns kept), `takedown` (the
game's takedown state: the camera on the head), `lookdown` (looking 60 degrees down: on the head), `crouchload` (a
still, close camera after a load: the view direction is not fooled), `fastsail` / `fastsailoff` (on the big ship,
the game's camera going out to the fast-sailing record 27 m behind with its narrower lens and back: first person
kept, not aiming, no swing; with the setting off the game's far view), `flip` / `flipoff` / `jumphead` (a high
fall's take-off, flip and landing roll: only the flip is followed, and only with the setting on; a plain jump never),
`head` (head pieces hidden, then given back), `fade`
(a real DirectX 11 device: PassParams-like constant buffers written by Map and UpdateSubresource; the fade distance
must be 0 in the first-person one only, and 2 again after `NoSceneryFade=0`); what each
one sets up and expects is described at its code. `[Test] PickAfter=<s>` (and `PickPresses=<n>`, 0.5 s apart) in
the ini presses PageUp (the `pick` test).

## Licence

MIT (see `LICENSE`). Built with Dear ImGui (MIT) and MinHook (BSD 2-clause).
