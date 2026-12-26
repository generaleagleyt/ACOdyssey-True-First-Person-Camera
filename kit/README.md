# ACO Mod Kit

Shared code for the Assassin's Creed Odyssey (Steam 1.5.6) ASI plugins made by the same author: Survival Mode, the
ACO Mod Menu, True First Person Camera, Third Person Camera Editor, Character Editor and No Fast Travel. Each mod
**compiles the kit into its own .asi**, so players never install the kit and no mod depends on another at run time.

The `kit/` folder in a mod's repository is a copy of the kit, kept so that the repository builds on its own. It is
refreshed from the author's master copy; changes made only in the copy would be lost at the next refresh.

## Using it in a mod

```cmake
# CMakeLists.txt: the master copy next to the project, else the copy in kit/
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../ACO Mod Kit/kit.cmake")
    set(ACO_KIT "${CMAKE_CURRENT_SOURCE_DIR}/../ACO Mod Kit")
else()
    set(ACO_KIT "${CMAKE_CURRENT_SOURCE_DIR}/kit")
endif()
include("${ACO_KIT}/kit.cmake")

add_library(MyMod SHARED src/main.cpp ...)
aco_kit_use(MyMod log sigscan startup overlay)   # the kit modules the mod uses
set_target_properties(MyMod PROPERTIES SUFFIX ".asi")
```

The libraries (Dear ImGui 1.92.5, MinHook) are not included: `scripts/fetch-deps.ps1` downloads them into
`external/` at the exact versions used.

## Modules (`src/`)

| Module | What it does |
|---|---|
| `log` | `LOG(...)` lines, kept in memory until `logx::Commit(path)` (the launcher copy of the game never writes) |
| `startup` | `PluginDir()`, `WaitForGameWindow()`, `HookSetupLock` (plugins set hooks up one at a time) |
| `sigscan` | finds byte patterns in the game's code; `FindFunction` also finds a function another plugin already hooked (its first 5 bytes replaced by a jump); `FindVtable` finds a game class's method table from its name |
| `overlay` | draws with Dear ImGui on top of the game (DirectX 11 Present hook); reads screen colours; menu input; `SetPointer` (the mod places ImGui's pointer, for a menu open during play); `KeyMessages` / `CharMessages` (whether typed keys reach the window as messages); `CreateTexture` / `ReleaseTexture` (a picture for `AddImage`; the backend samples without mipmaps, so resize to the size on screen first); `Device()` (the game's D3D11 device once the overlay is set up) |
| `input` | keeps chosen keys (or all, for a menu) from the game; mouse wheel; during play also mouse movement (`SetCapture(on, movement)`, `TakeMovement`); keys held when capture ends stay hidden until let go; `RawDown` |
| `gameevents` | hooks game classes' constructors/destructors by class name; a mod hands in its own list (`Watch` table) and polls `Event`s |
| `callwatch` | calls a function of the mod whenever a chosen game routine runs, with its registers, without changing it |
| `player` | the player's character, position, health, level, water state; memory snapshots (**call `inventory::Init()` first**: the player data is found through it) |
| `inventory` | reads the player's bag and removes / adds / buys items with the game's own routines, in background jobs; `HoldGameCalls(on)` makes bag changes wait (the mod turns it on during loading screens and a moment after: a change then crashed the game) |
| `herolink` | finds the hero's character the way the game itself does, through the current world, for game starts where the player data's usual link holds other data; reads memory only |
| `gamestates` | the game's own states of the player, as its AI asks them: `InDialogue(player::Character())` (state 0x4C; game-confirmed), `Read` / `Describe` all states for logs; found by the bytes of the game's ready routine. Call from a game thread (camera hook or the render thread), never from the mod's own threads |
| `camdata` | finds the camera position objects (`IdealOffsetData`) by class, reads and writes their 36 numbers safely; skips every thread's stack |
| `camrecords` | which camera situation (record + place) each of those objects is, by lining up the records' array sequences (vanilla, Ascension, First Person Camera Dynamic; `camrecords_data.h`, generated from the game's files) with the objects in address order; the vanilla numbers for each place |
| `camhold` | one mod at a time holds the camera position objects: a mod that puts its own camera in for a while (Character Editor's Look close-up) takes the hold and puts back what it found; one that keeps the camera (Third Person Camera Editor) leaves the objects alone while another holds them |
| `fasttravel` | switches fast travel off with the game's own "is fast travel locked?" check (the map then refuses travel as during some story missions): `Install()`, `SetAllowed(bool)`, `TakeRefusals()` (for the log). Two plugins may both use it: the second hooks after the first and either one can lock |
| `gamesettings` | the game's own settings object in memory (filled from ACOdyssey.ini and the options menu): reads / writes FOVScale and AutoFOV, which the game uses from its next frame; found through the ini loader's code (fingerprint) |
| `saves` | which save slot the game loaded or wrote, from Ubisoft Connect's `UPLAY_SAVE_*` calls (observed, passed through): `Install(minBytes, quietMs)`, `Poll()` events; the main menu's read of every save is not a load. A mod keeps its own file per slot (a "co-save"). Two plugins may both use it |

## The stand-in game ("TestHost")

The mods are tested outside the game in a small stand-in program, `TestHost`, which loads a plugin and imitates the
parts of the game it uses. Its source is in Survival Mode's `test/` folder. The kit's modules recognise it by the
functions it exports (named `SurvivalTest_...`) and then use its fake objects instead of searching the game's code:
that is what the "stand-in" lines in the code and the logs are about. In the real game those exports don't exist and
that code never runs.

## When two plugins hook the same routine

Several of the mods watch some of the same game classes (the Esc menu page, loading screens). That works:
`HookSetupLock` keeps their setup apart, `gameevents` recognises a constructor another plugin already hooked, and an
event's caller is the first *game* address up the call chain (not the other plugin's hook).

## Licence

MIT (`LICENSE`). Dear ImGui (MIT) and MinHook (BSD 2-clause) are downloaded separately and keep their own licences.
