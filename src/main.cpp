// True First Person Camera (Assassin's Creed Odyssey, Steam 1.5.6): the camera on the player's head, following it
// through every animation, while the view direction stays the player's (mouse / stick). Bows aim where you look (the
// game's own camera is put on your line of view while aiming), the field of view is your own (FovScale), steps are
// smoothed and the predator arrow keeps the game's own view.
//   F3            first-person camera on / off (off at start; StartOn=1 in the ini starts it on)
//   PageUp/Down   pick another bone by hand: next / previous bone at head height of the full-body skeleton (saved in
//                 the ini by the game's bone ID). Normally not needed: the head bone is found by the game's own bone list.
// Settings live in TrueFirstPersonCamera.ini and are re-read when the file changes (the ACO Mod Menu edits it live).
// What it finds goes to plugins\TrueFirstPersonCamera.log. Delete TrueFirstPersonCamera.asi (+ .ini/.log and
// plugins\ModMenu\True First Person Camera.ini) to remove it.
#include <windows.h>
#include <shlobj.h>
#pragma comment(lib, "shell32.lib")

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "imgui.h"

#include "bones.h"
#include "camhook.h"
#include "camtarget.h"
#include "common.h"
#include "gamesettings.h"
#include "dialoguelight.h"
#include "gamestates.h"
#include "headhide.h"
#include "log.h"
#include "input.h"
#include "nearfade.h"
#include "overlay.h"
#include "startup.h"

#define HEADCAM_VERSION "0.3.2"

namespace {

using hc::V3;

// ---- Tuning ----
// Following the head in high falls (FollowHeadInFalls, experimental, off by default). The take-off (state 0x31) is
// never followed: the head wobbles +-15 degrees there (sail test 3, 2026-12-13). From 0x32 on, the view joins in only
// once the head has turned kFallFromDeg (the flip starts ~0.3 s into 0x32 and goes all the way round), fully from
// kFallFullDeg; small nods before it are left out. It ends on landing: the roll after it is not followed (sail test
// 4: "didn't feel that good").
constexpr float kFallFromDeg = 25.0f;
constexpr float kFallFullDeg = 60.0f;
constexpr float kFlipOutS = 0.30f;  // afterwards: what is left of the head's turn goes back to the game's view
// Fast sailing (FastSailFirstPerson): only if the game's own camera setup can't be watched, a camera this far out
// while on the ship (the game's state) is taken for it (vanilla ~65 m, Ascension ~27 m; the normal sailing camera ~5 m)
constexpr float kFastSailGuessDist = 15.0f;
// Fast sailing narrows the game's lens for its far view (0.87 of the usual 0.97: 0.3.2 sail test 4 took it for
// aiming) and widens it again over ~1 s after. Meanwhile: not aiming, "the usual" lens stays and is drawn, and the
// "views meet" turn fades out as the game's camera leaves its spot, gone kSailMeetSpan further out (the game's line
// from far behind is not ours to meet: met 20 m along, it swung the view right as the camera went out, and from 20 m
// out the meeting point is behind the head). Until the game's lens is back to this part of the usual one, or this long
// after the setup's last read.
constexpr float kSailLensBack = 0.99f;
constexpr float kSailMeetSpan = 2.0f;  // m
constexpr double kSailLensHoldS = 2.0;
constexpr float kMaxCamDist = 15.0f;        // a camera further than this from the player is not the gameplay camera
constexpr float kMaxBoneDist = 3.0f;        // a "bone" further than this from the player's feet is lost
constexpr float kLookHeight = 1.4f;         // the third-person camera looks at about this height (the log's check)
// Which way the game's camera looks: +Y of its rotation, stored x, y, z, w (Axis() number 2). The engine's own
// convention (Z up, Y forward, as the character's matrix, whose +Y row is the body's front). Before 0.3.2 it was learnt
// from 300 frames of the camera looking at the character; after loading a save crouched (the camera close and low, and
// still) that picked a wrong axis twice ("-Y (wxyz)", "+X (wxyz)"), whose direction does not turn with the view: the
// camera then sat beside or behind the body depending on which way you walked. The learning stays as a check for the log.
constexpr int kViewAxis = 2;
constexpr int kCalibSamples = 300;          // camera frames for that check
constexpr float kHeadMinTop = 1.25f, kHeadMaxTop = 2.1f;  // a skeleton's highest bone must be at head height
constexpr int kHeadSamples = 240;           // frames of running used to learn which way the head bone faces
constexpr float kHeadMinSpeed = 2.0f;       // m/s: only while running is "where it goes" = "where the head faces"
constexpr float kHeadMinScore = 0.7f, kHeadUpMinScore = 0.6f;
constexpr float kMaxFrameMove = 1.0f;       // a jump of the feet bigger than this in one frame is a teleport
constexpr ULONGLONG kSearchDelayMs = 4000;  // after a new character appears
constexpr ULONGLONG kLostSearchMs = 300;    // after the bone is lost (new equipment builds a new skeleton)
constexpr ULONGLONG kResearchMinMs = 1500;  // at most one new bone search this often
constexpr ULONGLONG kNoHeadRetryMs = 2000;  // no skeleton at head height yet: search again after this
constexpr int kPreferTries = 4;             // searches that must find the preferred skeleton before another is used
constexpr ULONGLONG kUpgradeMs = 10000;     // using a fallback skeleton: look for the preferred one this often...
constexpr int kUpgradeTries = 6;            // ...this many times
constexpr float kSlowSpeed = 1.5f, kFastSpeed = 3.5f;  // m/s (feet, sideways): ForwardSlow below, Forward above
// Riding fast (2026-12-05 game test, ~65 fps: running 7-10 cm/frame = 4.5-6.5 m/s, a galloping horse 18.6 cm/frame =
// 12 m/s, and the head clipped into the view): ForwardRide from kRideFullSpeed on, blended in from kRideSpeed.
constexpr float kRideSpeed = 7.0f, kRideFullSpeed = 9.0f;
constexpr float kForwardTau = 0.3f;         // s: how fast the forward distance follows the speed
constexpr float kAimFovDrop = 0.10f;        // aiming = the game's field of view 10 % below its usual value
constexpr float kFovUpTau = 30.0f;          // s: "the usual field of view" rises this slowly (sprint, horse: 0.95)...
constexpr float kFovDownTau = 30.0f;        // ...and comes back down as slowly (0.4.1: a long 0.785 non-aiming spell
                                            // dragged it down to where real aiming stopped counting); frozen while aiming
constexpr uintptr_t kGameCamVtable = 0x412ADE8;  // the gameplay camera object (only this one's +0x60 is written)
// The full-body skeleton (all of the character's bones merged: body, head, hair, weapon and gear; 520-660 of them):
// character +0x158 -> [vt exe+0x40A3048] +0x158 -> B +0x158 -> the pose array: per bone 0x20 bytes, its position
// (x, y, z, w) then its rotation (x, y, z, w), model space. (Up to 0.1.1 this was read from +0x10, rotation first:
// each "bone" was one bone's rotation with the next one's position. 2026-12-07 research, the game's own code.)
constexpr uintptr_t kBodyVtable = 0x40A3048;
constexpr int kBodyMaxBones = 700;
constexpr float kBodyMaxZ = 3.0f;  // a head spot this high above the feet is not one
// The game's own bone list (the game's code, 2026-12-07): the character's skeleton component = slot byte
// [character +0x1C2] (0xFF = none) of the component list at [character +0x98]; its bone list = [component +0x2B0]
// (also at [B +0x140]): entries {u32 bone ID, u16 bone number, u16} sorted by ID, at [list +0x38], dword
// [list +0x40] >> 17 of them. A bone ID is the CRC32 of the bone's name. Gear and weapon changes renumber the bones;
// the list always has the numbers in use (F8 test: Head 142 through a weapon change and a helmet change).
constexpr uintptr_t kCompSlot = 0x1C2, kCompList = 0x98, kCompBoneList = 0x2B0, kBodyBoneList = 0x140;
constexpr uintptr_t kListEntries = 0x38, kListCount = 0x40;
constexpr int kListCountShift = 17;
constexpr uint32_t kHeadId = 0x07C159A2;  // CRC32("Head")
// The camera's spot on the head: this far from the head joint, in the head bone's own frame (+X = up through the
// head). The spot every release was tuned on: 0.1.x read a head-top bone fixed there (Kassandra, 4 poses, to the mm).
constexpr float kHeadTopX = 0.139f, kHeadTopY = 0.0f, kHeadTopZ = 0.0f;
// SteadyTurns (0.3.1, the user's report: sneaking, the camera "orbits around a point" when changing direction): the
// game turns the whole body around the hips to face where you walk, and crouched the head is ~35 cm in front of the
// hips, so a change of direction swung the camera along that arc while the view stayed. With SteadyTurns the head's
// offset from the feet (level part) is turned by the angle between the body's front and the view, so the camera stays
// in front of the body along the view; with the body facing the view (running, aiming) nothing changes. The view's
// level part must be at least this long to give its direction (looking straight up / down: the last one is kept).
constexpr float kSteadyMinView = 0.2f;
// ...but not while hanging from a ledge or climbing, as the game itself says (its states 0x0A and 0x2A,
// gamestates::kClimbing / kLedgeMove): hanging (test 13) the head is far from the hips toward the wall, and turning the
// view swung the camera around the hips into the ledge. Then the camera follows the head; the change is blended over
// kSteadyBlendS (no jump on a grab). Off foot otherwise (the game's state 0x04 off: a jump, a step down, a fall) it
// stays on for kSteadyOffFootS: 0.3.1 let go at once, and every short drop while sneaking snapped the camera to the
// real head and back (2026-12-12 test: "rotating away from the body, then jumping back" after loading a save crouched:
// a 0.5 s drop, the game's states 0x03 0x0F "in the air"). A longer time off foot (a long fall) lets go too.
constexpr float kSteadyBlendS = 0.25f;
constexpr double kSteadyOffFootS = 1.5;
// 0.3.2 test 2: steady turns moved the camera up to 1.4 m in takedowns, landings and fights (the head far from the
// hips in those moves, the body turned from the view). So it works only while the game says you move about freely
// (its state 0x05, gamestates::kFreeMove: standing, walking, running, sneaking), and keeps going through a short
// moment in the air or landing (0x0F / 0x3F, under kSteadyOffFootS since 0x05 went off: a step down). Any other
// action lets go (blended over kSteadyBlendS).
// Looking down at your body (the user, test 2: "sneaking, looking down and moving in circles, I could see the camera
// next to the body"): it fades out from kSteadyDownFrom to kSteadyDownTo (the view's height part: -sin of the pitch),
// so the body is under the camera when you look at it; looking ahead it keeps the camera steady.
constexpr float kSteadyDownFrom = -0.26f;  // ~15 degrees down: full
constexpr float kSteadyDownTo = -0.71f;    // ~45 degrees down: none (the camera on the head)
// Swimming and diving (2026-12-05 game test of 0.1.0): swimming, the head lies 0.30 m above the feet, diving lower,
// and the 0.3 m minimum sent the camera to a stand-in skeleton's highest bone (above the swimmer, or under water). A
// head (found by the game's bone list) may be as low as kBodyLowZ. In the water (0.3.2: the game's own states 0x11 in
// water / 0x12 under water; before, and still where the game can't be asked: the head under kSwimZ, which every hard
// landing also did): diving narrows the game's field of view as aiming does, and its camera sits 4-5 m away as the
// predator arrow's does (the view was handed to the game), so neither is looked for until the player has been out of
// the water for kSwimHold s. (A dodge-roll's head is at 0.85 m; crouching higher.)
constexpr float kBodyLowZ = -2.0f, kSwimZ = 0.6f;
constexpr double kSwimHold = 1.5, kSwimFresh = 0.5;
// Swimming along (0.1.0 game test 2: still in the water the camera sat nicely above it, swimming it dipped under, and
// swimming up fast the top of the head showed - the step smoothing let the camera trail the rising head by 10 cm):
// ForwardSwim / UpSwim blend in with the feet's speed in any direction from kSwimMoveFrom to kSwimMoveFull m/s, and
// there is no step smoothing in the water.
constexpr float kSwimMoveFrom = 0.3f, kSwimMoveFull = 1.0f;
// UpSwim by where you look (game test 3: 0.25 m kept the camera above the water, but looking down while swimming
// showed the top of the head): in full down to kSwimLookFrom (view z, ~15 degrees down), gone from kSwimLookNone
// (~37 degrees down) - looking down you see under the water from the head.
constexpr float kSwimLookFrom = -0.25f, kSwimLookNone = -0.60f;
// Dialogues (2026-12-06 test, 4 conversations): every shot is a cut - the game's camera jumps 1.6-5 m in one frame,
// the feet still - to a narrow cinematic lens (0.24..0.66 against the usual 0.88). The bow zooms to 0.70-0.74 and the
// predator arrow to 0.32, but smoothly, never in a jump. A cut to under kTalkFovIn x the usual field of view starts a
// dialogue; it ends when the game's camera is back behind the head (kTalkBehind*) at over kTalkFovOut x the usual
// (on a cut, or after kTalkEndHold s of it). Before the fix the narrow lens counted as aiming.
constexpr float kTalkFovIn = 0.77f, kTalkFovOut = 0.92f;
constexpr double kTalkEndHold = 0.5;
constexpr float kTalkBehindMin = 0.8f, kTalkBehindMax = 4.0f, kTalkBehindSide = 1.2f;  // m: along / across its view
constexpr float kTalkTau = 0.30f;       // s: the view follows the head's front this smoothly in a dialogue
constexpr float kTalkBlend = 0.40f;     // s: back to the game's view after it
constexpr int kTalkLearnN = 300;        // frames to learn the head bone's front before it is used
constexpr float kTalkLearnMin = 0.7f;   // ... and how steady it must be (1 = the head never turned against the body)
constexpr float kTalkMaxYaw = 70.0f;    // degrees: the view at most this far left / right of the body's front
// Looking around in a dialogue (DialogueLookKey held): degrees per mouse count, and how far from the body's front
constexpr float kTalkLookDeg = 0.05f, kTalkLookMaxYaw = 120.0f, kTalkLookMaxPitch = 70.0f;
constexpr double kTalkLookFresh = 0.25;  // s: a dialogue drawn in first person this recently can be looked around in
float g_swimUpNow = 0;                   // UpSwim as blended in now (camera thread, under g_camBusy)
std::atomic<float> g_swimSpeedMax{0.0f};  // s; a head height older than kSwimFresh s is not used
constexpr float kPickMinZ = 1.3f, kPickMaxZ = 2.0f;  // m above the feet: the body bones PageUp/PageDown step through
constexpr float kBodyJump = 0.03f;          // m: the head spot moving more than this between frames (stats)
constexpr float kAimSmoothWindow = 0.6f;    // s after aiming starts / stops: the camera's spot is smoothed (AimSmooth)...
constexpr float kAimSmoothFade = 0.3f;      // ...then the smoothing fades out over this
constexpr float kAimCamUpZ = 0.3f;          // looking up more than ~17 degrees: the game's aiming camera goes in front
// The game fades the player out when ITS camera (+0x60) comes near the body (0.7.6 test: crouched with the bow raised
// the bow and body vanished: AimBack behind the eyes along a downward view is just above the bent back). While aiming
// its camera goes back along the line of view until it is this far from every bone of the body (at most kAimCamMax).
constexpr float kAimCamClear = 0.8f, kAimCamMax = 2.5f, kAimCamStep = 0.25f;
// While the camera holds / glides after a bow change it never sits behind the head (along where the player looks,
// level) nor more than this above it (0.7.6 test: running off after aiming, or letting go crouched, showed the head).
constexpr float kHoldMaxAbove = 0.03f;
// The player's fade amount: character +0xAC, 1 = drawn, 0 = faded out (0.7.7 fade test: 1 with the game's camera 3 m
// away, 0 with it at the head, in all 6 snapshots; render "drawn" flags of the character's parts went 1 -> 0 with
// it). The game fades the player when ITS camera comes near (walls, crouched aiming); fully faded, it also stops
// updating the skeleton copies (0.7.7 recordings: after a dodge-roll beside a wall both copies stopped changing for
// 1+ s while the feet moved - the "stuck at 40 %, shaking" camera). NoFade puts it back to 1 every frame.
constexpr uintptr_t kCharVtable = 0x417AB98, kCharFade = 0xAC;
// A skeleton copy the game stopped updating (not one bone changed since this copy was read, at least 4 ms earlier,
// this many reads in a row): the camera keeps the last head spot from a copy that was still updated.
constexpr int kStaleReads = 2;
constexpr float kMaxDrawnFov = 2.6f;          // radians (149 degrees): FovScale never draws more than this
// Steps and stairs (0.7.9 recordings: the head bone itself bobs several cm per frame on steps; the game's third-person
// camera smooths it): the smoothed height stays at most this far above / below the head's own, and starts afresh
// after a jump of more than kStepSnap m, a pause longer than kStepGap s or another camera object.
constexpr float kStepAbove = 0.04f, kStepBelow = 0.10f, kStepSnap = 1.0f;
constexpr double kStepGap = 0.25;
// The predator arrow (0.7.9 recording: while aiming, the gameplay camera object itself flies off with the arrow at
// ~12 m/s, 10-13 m away): further than kHandBackDist from the feet while aiming = left to the game; ours again when
// it is back within kRetakeDist (or aiming has ended and it is within kHandBackDist). The game's own aiming camera
// never came further than 3 m in any recording.
constexpr float kHandBackDist = 4.0f, kRetakeDist = 3.0f;
constexpr double kHandBackMax = 15.0;  // s: a flight never lasts longer (a cut / menu meanwhile must not keep it)
// Not every far camera with a narrowed view is the predator arrow (0.1.0 user report + game test 2026-12-07: an air
// assassination narrows the field of view to ~0.79 of 0.88 and swings the camera 6.5 m out: taken for the arrow, the
// view was the game's third person for ~2 s). The predator arrow's own aim view (the game's "focus" lens, the crosshair
// a dot) zooms to ~0.32 of the usual (0.8.1 recordings, 3 of 3 shots); a bow ~0.80, the air assassination ~0.79. So the
// view is handed to the game only after a zoom under kArrowZoom x the usual within kArrowZoomRecent s; any other far
// camera with a narrowed view (air assassinations, finishers) stays first person until it is back near or the narrow
// view ends. (A direct "predator aim" flag of the game would be firmer: not found yet.)
constexpr float kArrowZoom = 0.55f;
constexpr double kArrowZoomRecent = 3.0;
// The head bone not moving while at least this many other bones moved (since this copy was last read) = frozen: the
// game stopped updating it (0.7.5 test: after a dodge-roll the camera stayed at chest height, shaking, until the
// player looked behind; the bone number was right). Then the camera follows the nearest bone that still moves (within
// 30 cm), keeping the head bone's last spot relative to it.
constexpr int kFrozenMinMoved = 30;
constexpr float kAnchorMax = 0.30f;
// Aiming: the aim button (right mouse button / left trigger) down without the game zooming in: let go after this long
constexpr double kHoldWait = 0.7;
// Each change (aim button pressed / let go, the zoom starting / ending): the camera's spot holds this long relative to
// the feet, then glides to the head over AimSmooth s (0.7.3 test: held for the whole aim, walking while looking down
// showed the back of the head). And for kTurnWindow s the drawn view follows the game's own turn smoothly.
constexpr double kHoldTime = 0.35, kTurnWindow = 0.8, kTurnFade = 0.3;
constexpr float kEarlyOn = 0.97f, kEarlyOff = 0.985f;  // the zoom has started: 3 % below the usual field of view
constexpr ULONGLONG kListLogMs = 250;       // the worker looks at the bone list this often (log lines on changes)
constexpr float kConvTau = 0.3f;            // s: the "views meet" turn fades in / out this fast (no jolt on aiming)
constexpr float kAimTau = 0.35f;            // s: how fast the camera slides onto / off the aim line
constexpr float kCutJump = 1.5f;            // m: the game camera jumping this far in a frame (feet still) = a cut
constexpr ULONGLONG kValidateMs = 1000;
constexpr ULONGLONG kIniPollMs = 500;
constexpr ULONGLONG kStatsMs = 30000;
constexpr float kInfoX = 12.0f, kInfoY = 12.0f, kInfoSize = 16.0f;  // info box (pixels at 1080 lines)
constexpr ImU32 kInfoBack = IM_COL32(0, 0, 0, 160), kInfoText = IM_COL32(235, 225, 200, 255);
constexpr int kIniVersion = 15;

struct Settings {
    int toggleKey = VK_F3, nextKey = VK_PRIOR, prevKey = VK_NEXT;
    float forwardSwim = 0.10f, upSwim = 0.25f;  // swimming / diving along
    float forward = 0.10f, forwardSlow = 0.08f, forwardRide = 0.29f, up = 0.0f, side = 0.0f, lead = 0.0f, aim = 20.0f, aimShift = 0.07f;
    int preferBones = 12;
    bool followHead = false, showInfo = false, startOn = false, aimGame = true, useBody = true;
    uint32_t boneId = 0;  // a bone picked by hand (PageUp / PageDown), by its bone ID; 0 = the head
    float aimBack = 1.0f, aimSmooth = 0.7f, aimZoom = 0.0f, zoomSmooth = 0.0f;
    bool aimHold = true, noFade = true, dialogueFirst = false;
    bool noSceneryFade = true;  // scenery near the camera stays solid (nearfade.cpp)
    bool hideHead = true;       // head, hair and headgear not drawn in first person, shadow kept (headhide.cpp)
    bool followFalls = false;   // FollowHeadInFalls (experimental): the view turns with the head in a high fall's flip
    bool fastSail = true;       // FastSailFirstPerson: first person in the big ship's fast sailing
    bool steadyTurns = true;    // changing direction (sneaking) doesn't swing the camera around the hips (kSteadyMinView)
    int steadyKey = 0;          // [Test] SteadyTurnsKey: switches SteadyTurns on / off (game test only)
    int headPasses = 0;         // [Test] HeadPasses: the pass bits taken from the head pieces (0 = all but the shadow)
    float fovScale = 1.45f, stepSmooth = 0.10f, arrowSide = 0.0f, arrowUp = 0.0f;
    float aimTurn = 0.0f;
    bool dialogueLook = true;
    int lookKey = VK_RBUTTON;
};

const wchar_t kDefaultIni[] =
    L"; True First Person Camera for Assassin's Creed Odyssey. To remove it, delete TrueFirstPersonCamera.asi\r\n"
    L"; (and this file, TrueFirstPersonCamera.log and ModMenu\\True First Person Camera.ini).\r\n"
    L"; Changes here work at once while the game runs (or use the ACO Mod Menu: End).\r\n"
    L"[HeadCam]\r\n"
    L"IniVersion=15\r\n"
    L"; Key that switches the first-person camera on and off.\r\n"
    L"ToggleKey=F3\r\n"
    L"; 1 = the first-person camera is on from the start.\r\n"
    L"StartOn=0\r\n"
    L"; Field of view while the camera is on, as the game's own slider (1.45 = 145 %). It replaces the game's\r\n"
    L"; setting (FOVScale in Documents\\Assassin's Creed Odyssey\\ACOdyssey.ini, whose slider stops at 115 %).\r\n"
    L"FovScale=1.45\r\n"
    L"; Metres the camera sits in front of the head (along the view): Forward when running, ForwardSlow when\r\n"
    L"; standing, walking or climbing, ForwardRide when moving faster than anyone runs (a galloping horse), blended\r\n"
    L"; in between. With HideHead on your head isn't drawn, so 0 is right at the head.\r\n"
    L"Forward=0.00\r\n"
    L"ForwardSlow=0.00\r\n"
    L"ForwardRide=0.05\r\n"
    L"; Metres above the head, and to the right of it (negative = left).\r\n"
    L"Up=0.00\r\n"
    L"Side=0.00\r\n"
    L"; Swimming or diving along (the head under 0.6 m above the feet, moving): ForwardSwim instead of Forward, and\r\n"
    L"; UpSwim metres higher (the camera dipped under the water while swimming, and the top of the head showed\r\n"
    L"; swimming up). Treading water uses ForwardSlow and no UpSwim; looking down, UpSwim goes (to see under water\r\n"
    L"; without the top of the head in view).\r\n"
    L"ForwardSwim=0.05\r\n"
    L"UpSwim=0.25\r\n"
    L"; Seconds over which the camera's height follows the head on steps and stairs (the head bobs a few cm at every\r\n"
    L"; step; the game's own camera smooths that out too). 0 = off.\r\n"
    L"StepSmooth=0.10\r\n"
    L"; 1 = the game never fades the player out when its own camera comes close (walls, crouched aiming): the body\r\n"
    L"; stays drawn and its skeleton keeps moving (a faded-out player's skeleton stops: the camera got stuck).\r\n"
    L"NoFade=1\r\n"
    L"; 1 = scenery close to the camera (statues, columns, stall roofs, tent cloth...) stays solid in first person.\r\n"
    L"; 0 = the game's own fade: anything within about 2 m of the camera turns see-through (dithered).\r\n"
    L"NoSceneryFade=1\r\n"
    L"; 1 = your head, hair, eyes, beard and headgear are not drawn in first person (so they never clip into the\r\n"
    L"; view), but they still cast their shadow. 0 = they are drawn, as without the mod.\r\n"
    L"HideHead=1\r\n"
    L"; 1 = changing direction (most of all sneaking, where your head is far in front of your hips) doesn't swing the\r\n"
    L"; camera around: it stays in front of your body along where you look. 0 = it follows the head exactly.\r\n"
    L"SteadyTurns=1\r\n"
    L"; 1 = when you sail your ship at full speed (Space), the camera stays at your head. 0 = the game moves its\r\n"
    L"; camera far behind the ship, as without the mod.\r\n"
    L"FastSailFirstPerson=1\r\n"
    L"; Experimental. 1 = when you jump from a tall place, the view turns with your head through the mid-air flip and\r\n"
    L"; goes back to your own view as you land (the take-off and the landing roll are not followed). 0 = your view\r\n"
    L"; stays your own.\r\n"
    L"FollowHeadInFalls=0\r\n"
    L"; Experimental. 1 = dialogues stay in first person: you look where your character looks, level (the game itself\r\n"
    L"; says when you are in a dialogue).\r\n"
    L"; 0 = the game's own dialogue camera, as without the mod.\r\n"
    L"DialogueFirstPerson=0\r\n"
    L"; 1 = in a dialogue in first person, hold DialogueLookKey to look around with the mouse (the game's cursor for\r\n"
    L"; the answers stays put meanwhile); the view stays where you turned it until the dialogue is over.\r\n"
    L"DialogueMouseLook=1\r\n"
    L"; The key or mouse button to hold for that: RButton (right mouse button), MButton, Mouse4, Mouse5, or a key.\r\n"
    L"DialogueLookKey=RButton\r\n"
    L"; --- Aiming with the bow ---\r\n"
    L"; 1 = while aiming, the game's own camera is put on your line of view, so arrows fly where you look.\r\n"
    L"AimGameCamera=1\r\n"
    L"; While aiming, the game's camera sits this many metres behind your eyes on your line of view (so arrows fly\r\n"
    L"; along it). Right at the eyes (0) the game fades your body and bow out; more = safer from that fade.\r\n"
    L"AimBack=1.0\r\n"
    L"; While aiming: how far the camera slides towards the game's own aim line, 0..1 (1 = all the way to the game's\r\n"
    L"; shoulder camera). 0.07 held the bow best in the tests.\r\n"
    L"AimShift=0.07\r\n"
    L"; 1 = when you start or stop aiming the camera holds still a moment, then glides back to the head over\r\n"
    L"; AimSmooth seconds (the aiming stance moves the head quickly). 0 = it follows the head.\r\n"
    L"AimHold=1\r\n"
    L"AimSmooth=0.7\r\n"
    L"; How much of the game's zoom while aiming is kept (1 = all, 0 = none), and the seconds it takes (0 = the game's).\r\n"
    L"AimZoom=0\r\n"
    L"ZoomSmooth=0\r\n"
    L"; Not aiming: metres ahead where your view meets the game's aim, so the crosshair is right there (0 = off).\r\n"
    L"AimDistance=20\r\n"
    L"; The predator arrow's view (the game's own) moved this many metres to the right (negative = left) and up, so\r\n"
    L"; the arrow sits in the middle (the arrow starts from your eyes, the game's view from over your shoulder).\r\n"
    L"ArrowSide=0\r\n"
    L"ArrowUp=0\r\n"
    L"; --- Head tracking ---\r\n"
    L"; Frames the camera looks ahead of the body's movement (0 = none). Try 1 if the face or hood shows while running.\r\n"
    L"Lead=0\r\n"
    L"; 1 = the camera's spot also tips with the head's nods. Where you look always stays yours. 0 = steadier.\r\n"
    L"FollowHead=0\r\n"
    L"; 1 = the camera sits on the head bone of the full-body skeleton, found by the game's own bone list (through\r\n"
    L"; gear and weapon changes). 0 = an older way of finding the head (a skeleton search). Leave at 1.\r\n"
    L"UseBodyHead=1\r\n"
    L"; Only used while no head bone is found: the skeleton the search looks for first, by its number of bones.\r\n"
    L"PreferBones=12\r\n"
    L"; Keys that pick another bone by hand (next / previous bone at head height); the pick is saved below.\r\n"
    L"NextBoneKey=PageUp\r\n"
    L"PrevBoneKey=PageDown\r\n"
    L"; The bone picked by hand, by the game's bone ID (written by the keys above). Empty = the head.\r\n"
    L"BoneId=\r\n"
    L"; 1 = show the info box at the top left (the camera's state; for finding problems).\r\n"
    L"ShowInfo=0\r\n";

struct KeyName {
    const wchar_t* name;
    int vk;
};
const KeyName kKeys[] = {
    {L"F1", VK_F1}, {L"F2", VK_F2}, {L"F3", VK_F3}, {L"F4", VK_F4}, {L"F5", VK_F5}, {L"F6", VK_F6}, {L"F7", VK_F7},
    {L"F8", VK_F8}, {L"F9", VK_F9}, {L"F10", VK_F10}, {L"F11", VK_F11}, {L"F12", VK_F12}, {L"PageUp", VK_PRIOR},
    {L"PageDown", VK_NEXT}, {L"Home", VK_HOME}, {L"End", VK_END}, {L"Insert", VK_INSERT}, {L"Delete", VK_DELETE},
    {L"Num0", VK_NUMPAD0}, {L"Num1", VK_NUMPAD1}, {L"Num2", VK_NUMPAD2}, {L"Num3", VK_NUMPAD3},
    {L"Num4", VK_NUMPAD4}, {L"Num5", VK_NUMPAD5}, {L"Num6", VK_NUMPAD6}, {L"Num7", VK_NUMPAD7},
    {L"Num8", VK_NUMPAD8}, {L"Num9", VK_NUMPAD9},
    {L"Numpad0", VK_NUMPAD0}, {L"Numpad1", VK_NUMPAD1}, {L"Numpad2", VK_NUMPAD2}, {L"Numpad3", VK_NUMPAD3},
    {L"Numpad4", VK_NUMPAD4}, {L"Numpad5", VK_NUMPAD5}, {L"Numpad6", VK_NUMPAD6}, {L"Numpad7", VK_NUMPAD7},
    {L"Numpad8", VK_NUMPAD8}, {L"Numpad9", VK_NUMPAD9},
    // (the ACO Mod Menu's names for mouse buttons and the rest)
    {L"RButton", VK_RBUTTON}, {L"RightMouse", VK_RBUTTON}, {L"MButton", VK_MBUTTON}, {L"MiddleMouse", VK_MBUTTON},
    {L"Mouse4", VK_XBUTTON1}, {L"Mouse5", VK_XBUTTON2}, {L"LButton", VK_LBUTTON}, {L"LeftMouse", VK_LBUTTON},
    {L"Shift", VK_SHIFT}, {L"Ctrl", VK_CONTROL}, {L"Alt", VK_MENU}, {L"Space", VK_SPACE}, {L"Tab", VK_TAB},
    {L"Up", VK_UP}, {L"Down", VK_DOWN}, {L"Left", VK_LEFT}, {L"Right", VK_RIGHT},
};

int ParseKey(const std::wstring& s, int def) {
    for (const KeyName& k : kKeys)
        if (_wcsicmp(k.name, s.c_str()) == 0) return k.vk;
    if (s.size() == 1 && iswalnum(s[0])) return towupper(s[0]);
    if (s.size() > 2 && s[0] == L'0' && (s[1] == L'x' || s[1] == L'X')) return static_cast<int>(wcstol(s.c_str() + 2, nullptr, 16));
    return def;
}
std::string KeyText(int vk) {
    for (const KeyName& k : kKeys)
        if (k.vk == vk) {
            std::string s;
            for (const wchar_t* p = k.name; *p; ++p) s += static_cast<char>(*p);
            return s;
        }
    return std::string(1, static_cast<char>(vk));
}

std::wstring g_ini;
Settings g_cfg;
HWND g_window = nullptr;
std::atomic<bool> g_iniTold{false};  // the Mod Menu just wrote the ini

std::wstring IniStr(const wchar_t* key, const wchar_t* def) {
    wchar_t buf[1024];  // BodyHeadPrint: 48 numbers
    GetPrivateProfileStringW(L"HeadCam", key, def, buf, 1024, g_ini.c_str());
    return buf;
}
float IniFloat(const wchar_t* key, float def, float lo, float hi) {
    wchar_t d[32];
    swprintf(d, 32, L"%g", def);
    const float v = static_cast<float>(_wtof(IniStr(key, d).c_str()));
    return std::isfinite(v) ? std::clamp(v, lo, hi) : def;
}

void WriteDefaultIni() {
    HANDLE f = CreateFileW(g_ini.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD w = 0;
    const wchar_t bom = 0xFEFF;
    WriteFile(f, &bom, 2, &w, nullptr);
    WriteFile(f, kDefaultIni, static_cast<DWORD>(wcslen(kDefaultIni) * 2), &w, nullptr);
    CloseHandle(f);
}

// An older ini: written fresh with the new comments and settings, keeping the player's values. From 0.1.0 (version
// 1) not: NextSkeletonKey (Home = ReShade's key), Bone= (broke later skeletons), Forward 0.10. From 0.1.1 (version 9)
// not: BodyHeadBone / BodyHeadLayout / BodyHeadOffset / BodyHeadPrint (the learnt head bone: the game's bone list finds
// it now, and those numbers were read half a bone off). The old file is copied to .bak-<version> first.
int s_newDefaults = 0;  // MigrateIni: values that were the old defaults, moved to the new ones (the log)
void MigrateIni(int from) {
    static const wchar_t* const kKeep[] = {L"ToggleKey", L"NextBoneKey", L"PrevBoneKey",
                                           L"Forward", L"ForwardSlow", L"ForwardRide", L"ForwardSwim", L"UpSwim", L"Up", L"Side", L"FollowHead", L"Lead",
                                           L"AimShift", L"AimDistance", L"PreferBones", L"ShowInfo", L"StartOn",
                                           L"AimGameCamera", L"UseBodyHead", L"AimBack", L"AimSmooth", L"AimZoom",
                                           L"ZoomSmooth", L"AimHold", L"NoFade", L"NoSceneryFade", L"HideHead", L"SteadyTurns", L"FastSailFirstPerson", L"FollowHeadInFalls", L"FovScale", L"StepSmooth", L"ArrowSide", L"ArrowUp",
                                           L"AimTurnSmooth", L"DialogueFirstPerson", L"DialogueMouseLook", L"DialogueLookKey",
                                           L"BoneId"};
    std::vector<std::pair<std::wstring, std::wstring>> vals;
    for (const wchar_t* k : kKeep) {
        if (from < 2 && !wcscmp(k, L"Forward")) continue;
        if (from < 6 && !wcscmp(k, L"ShowInfo")) continue;  // the info box is a debug option now: off
        if (from < 4 && !wcscmp(k, L"AimShift")) continue;  // 0.3.0's slide (1) moved the camera off the head: now 0
        const std::wstring v = IniStr(k, L"\x01");
        if (from < 12 && v != L"\x01") {  // 0.3.1: the head is hidden, so the forward offsets came down (still the old
            static const struct {             // default = take the new one)
                const wchar_t* key;
                float was;
            } kOld[] = {{L"Forward", 0.10f}, {L"ForwardSlow", 0.08f}, {L"ForwardRide", 0.29f}, {L"ForwardSwim", 0.10f}};
            bool old = false;
            for (const auto& o : kOld)
                old = old || (!wcscmp(k, o.key) && std::fabs(static_cast<float>(_wtof(v.c_str())) - o.was) < 0.0005f);
            if (old) {
                ++s_newDefaults;
                continue;
            }
        }
        if (v != L"\x01") vals.emplace_back(k, v);
    }
    const wchar_t* bak = from < 2 ? L".bak-0.1.0" : from < 3 ? L".bak-0.2.0" : from < 4 ? L".bak-0.3.0" : from < 5 ? L".bak-0.8.0"
                                                                                                         : from < 6 ? L".bak-0.8.3"
                                                                                                                    : from < 7 ? L".bak-0.1.0"
                                                                                                                    : from < 8 ? L".bak-0.1.0-v7"
                                                                                                                    : from < 9 ? L".bak-0.1.0-v8"
                                                                                                                    : from < 10 ? L".bak-0.1.1"
                                                                                                                    : from < 11 ? L".bak-0.2.0"
                                                                                                                    : from < 12 ? L".bak-0.3.0"
                                                                                                                    : from < 14 ? L".bak-0.3.1-test" : L".bak-0.3.1";
    CopyFileW(g_ini.c_str(), (g_ini + bak).c_str(), FALSE);
    std::vector<wchar_t> test(32768, 0);
    const DWORD testLen = GetPrivateProfileSectionW(L"Test", test.data(), static_cast<DWORD>(test.size()), g_ini.c_str());
    WriteDefaultIni();
    for (const auto& kv : vals) WritePrivateProfileStringW(L"HeadCam", kv.first.c_str(), kv.second.c_str(), g_ini.c_str());
    if (testLen > 0) WritePrivateProfileSectionW(L"Test", test.data(), g_ini.c_str());
    LOG("settings: updated the ini from version %d (copy kept as TrueFirstPersonCamera.ini%ls); your values kept%s%s%s%s%s",
        from, bak, s_newDefaults ? "; the forward offsets still at their old defaults moved to the new ones (0.3.1: the head is hidden)" : "",
        from < 2 ? " except Forward" : "", from < 4 ? "; AimShift back to its default" : "",
        from < 6 ? "; the info box (ShowInfo) off: a debug option now" : "",
        from < 10 ? "; the learnt head bone dropped (BodyHeadBone, BodyHeadPrint...): the game's bone list finds the head now" : "");
}

FILETIME IniTime() {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(g_ini.c_str(), GetFileExInfoStandard, &a)) return FILETIME{};
    return a.ftLastWriteTime;
}

void LoadSettings(bool startup) {
    if (startup) {
        if (GetFileAttributesW(g_ini.c_str()) == INVALID_FILE_ATTRIBUTES) {
            WriteDefaultIni();
            LOG("settings: wrote the default TrueFirstPersonCamera.ini");
        } else if (const int v = _wtoi(IniStr(L"IniVersion", L"1").c_str()); v < kIniVersion) {
            MigrateIni(v);
        }
    }
    Settings s;
    s.toggleKey = ParseKey(IniStr(L"ToggleKey", L"F3"), VK_F3);
    s.nextKey = ParseKey(IniStr(L"NextBoneKey", L"PageUp"), VK_PRIOR);
    s.prevKey = ParseKey(IniStr(L"PrevBoneKey", L"PageDown"), VK_NEXT);
    s.forward = IniFloat(L"Forward", 0.0f, -1.0f, 1.0f);
    s.forwardSlow = IniFloat(L"ForwardSlow", 0.0f, -1.0f, 1.0f);
    s.forwardRide = IniFloat(L"ForwardRide", 0.05f, -1.0f, 1.0f);
    s.forwardSwim = IniFloat(L"ForwardSwim", 0.05f, -1.0f, 1.0f);
    s.upSwim = IniFloat(L"UpSwim", 0.25f, -1.0f, 1.0f);
    s.up = IniFloat(L"Up", 0.0f, -1.0f, 1.0f);
    s.side = IniFloat(L"Side", 0.0f, -1.0f, 1.0f);
    s.aimShift = IniFloat(L"AimShift", 0.07f, 0.0f, 1.0f);
    s.aimGame = _wtoi(IniStr(L"AimGameCamera", L"1").c_str()) != 0;
    s.aimBack = IniFloat(L"AimBack", 1.0f, 0.0f, 3.0f);
    s.aimSmooth = IniFloat(L"AimSmooth", 0.7f, 0.0f, 2.0f);
    s.aimZoom = IniFloat(L"AimZoom", 0.0f, 0.0f, 1.0f);
    s.zoomSmooth = IniFloat(L"ZoomSmooth", 0.0f, 0.0f, 1.0f);
    s.aimHold = _wtoi(IniStr(L"AimHold", L"1").c_str()) != 0;
    s.noFade = _wtoi(IniStr(L"NoFade", L"1").c_str()) != 0;
    s.noSceneryFade = _wtoi(IniStr(L"NoSceneryFade", L"1").c_str()) != 0;
    s.hideHead = _wtoi(IniStr(L"HideHead", L"1").c_str()) != 0;
    s.steadyTurns = _wtoi(IniStr(L"SteadyTurns", L"1").c_str()) != 0;
    s.followFalls = _wtoi(IniStr(L"FollowHeadInFalls", L"0").c_str()) != 0;
    s.fastSail = _wtoi(IniStr(L"FastSailFirstPerson", L"1").c_str()) != 0;
    {
        wchar_t k[32] = {};
        GetPrivateProfileStringW(L"Test", L"SteadyTurnsKey", L"", k, 32, g_ini.c_str());  // (test only: never written)
        s.steadyKey = k[0] ? ParseKey(k, 0) : 0;
    }
    s.headPasses = static_cast<int>(GetPrivateProfileIntW(L"Test", L"HeadPasses", 0, g_ini.c_str()));  // (test only: never written)
    s.dialogueFirst = _wtoi(IniStr(L"DialogueFirstPerson", L"0").c_str()) != 0;
    s.dialogueLook = _wtoi(IniStr(L"DialogueMouseLook", L"1").c_str()) != 0;
    s.lookKey = ParseKey(IniStr(L"DialogueLookKey", L"RButton"), VK_RBUTTON);
    s.fovScale = IniFloat(L"FovScale", 1.45f, 0.5f, 2.5f);
    s.stepSmooth = IniFloat(L"StepSmooth", 0.10f, 0.0f, 0.5f);
    s.arrowSide = IniFloat(L"ArrowSide", 0.0f, -2.0f, 2.0f);
    s.arrowUp = IniFloat(L"ArrowUp", 0.0f, -2.0f, 2.0f);
    s.aimTurn = IniFloat(L"AimTurnSmooth", 0.0f, 0.0f, 1.0f);  // (not in the default ini: 0.7.3 test, off)
    s.useBody = _wtoi(IniStr(L"UseBodyHead", L"1").c_str()) != 0;
    s.boneId = static_cast<uint32_t>(wcstoul(IniStr(L"BoneId", L"").c_str(), nullptr, 16));
    if (s.boneId == kHeadId) s.boneId = 0;
    s.preferBones = _wtoi(IniStr(L"PreferBones", L"12").c_str());
    s.lead = IniFloat(L"Lead", 0.0f, 0.0f, 5.0f);
    s.aim = IniFloat(L"AimDistance", 20.0f, 0.0f, 500.0f);
    s.followHead = _wtoi(IniStr(L"FollowHead", L"0").c_str()) != 0;
    s.showInfo = _wtoi(IniStr(L"ShowInfo", L"0").c_str()) != 0;
    s.startOn = _wtoi(IniStr(L"StartOn", L"0").c_str()) != 0;
    g_cfg = s;
    LOG("settings%s: toggle %s, bones %s/%s, forward %.3f m (slow %.3f, riding %.3f), up %.3f m, side %.3f m, lead %.2f frames, aim "
        "shift %.2f, aim meets at %.1f m, prefer %d bones, follow head %s, info box %s",
        startup ? "" : " (re-read)", KeyText(s.toggleKey).c_str(), KeyText(s.nextKey).c_str(), KeyText(s.prevKey).c_str(),
        s.forward, s.forwardSlow, s.forwardRide, s.up, s.side, s.lead, s.aimShift, s.aim, s.preferBones, s.followHead ? "on" : "off",
        s.showInfo ? "on" : "off");
    LOG("settings: swimming / diving along: forward %.3f m, up %+.3f m", s.forwardSwim, s.upSwim);
    char bone[48];
    std::snprintf(bone, sizeof bone, s.boneId ? "bone ID %08X (picked by hand)" : "the head", s.boneId);
    LOG("settings: aim with the game camera at the head %s; body head spot %s, on %s", s.aimGame ? "on" : "off",
        s.useBody ? "on" : "off", bone);
    LOG("settings: field of view %.0f %%, steps smoothed over %.2f s, never fade the player %s, scenery near the camera "
        "stays solid %s, dialogues %s, looking around in them %s (hold %s)", s.fovScale * 100, s.stepSmooth,
        s.noFade ? "on" : "off", s.noSceneryFade ? "on" : "off",
        s.dialogueFirst ? "in first person" : "with the game's own camera", s.dialogueLook ? "on" : "off",
        KeyText(s.lookKey).c_str());
    LOG("settings: steady turns %s%s%s", s.steadyTurns ? "on" : "off", s.steadyKey ? "; test key " : "",
        s.steadyKey ? KeyText(s.steadyKey).c_str() : "");
    LOG("settings: head, hair and headgear hidden in first person (shadow kept) %s (passes 0x%X taken; 0 = all but the shadow)",
        s.hideHead ? "on" : "off", s.headPasses);
}

// ---- shared with the camera thread ----
std::atomic<bool> g_headOn{false};
std::atomic<uintptr_t> g_char{0};
std::atomic<uintptr_t> g_boneEntry{0};
std::atomic<int> g_boneKind{0};
std::atomic<bool> g_boneModel{false};
std::atomic<float> g_forward{0.15f}, g_forwardSlow{0.08f}, g_forwardRide{0.29f}, g_forwardSwim{0.10f}, g_upSwim{0.25f}, g_up{0.0f}, g_side{0.0f}, g_lead{0.0f}, g_aim{20.0f},
    g_aimShift{1.0f};
std::atomic<bool> g_aiming{false};       // the game's field of view is narrowed (bow drawn)
std::atomic<bool> g_aimGame{true}, g_useBody{true};
std::atomic<float> g_aimBack{1.0f}, g_convW{1.0f}, g_aimSmooth{0.25f}, g_aimZoom{1.0f}, g_zoomSmooth{0.3f};
// Smoothing state (aim transitions, zoom): ONE copy for all threads. The game runs this camera copy on a different
// worker thread from frame to frame; 0.7.0 kept it per thread, so each frame took another, stale copy: the view
// shook left and right while aiming started (worse the longer the smoothing).
std::atomic_flag g_smoothBusy = ATOMIC_FLAG_INIT;
struct SmoothState {
    bool aiming = false, haveFov = false, button = false, early = false, aimingSeen = false, active = false;
    bool haveShown = false, haveQ = false;
    double changeT = -100.0, lastFovT = 0, eventT = -100.0, holdT = 0, lastQT = 0;
    V3 diag0{}, hv{}, shownHv{};
    int diagStep = -1;
    uintptr_t cam = 0, fovCam = 0, qCam = 0;
    float fov = 0, q[4] = {0, 0, 0, 1}, yaw0 = 0, pitch0 = 0;
    bool haveStep = false;  // step smoothing: the camera's smoothed height (world z), when and for which camera
    double stepT = 0;
    float stepZ = 0;
    uintptr_t stepCam = 0;
    double talkT = 0;  // dialogues: how much of the view is ours (1 in a dialogue, back to 0 after), and where it looks
    float talkW = 0;
    V3 talkDir{}, talkOut{};  // where the head looks (smoothed); and with the mouse's turn (drawn)
    float lookYaw = 0, lookPitch = 0;  // radians the mouse turned the view in this dialogue (left, up)
    bool haveTalkDir = false, havePlayQ = false;
    float playQ[4] = {0, 0, 0, 1};  // the game's rotation in the last frame before the dialogue
};
SmoothState g_ss;
// How the head spot moves when aiming starts / stops (camera thread writes, the worker logs): right, up, forward
// (metres, the view's frame) and the field of view, at 0, 0.1, 0.2 and 0.4 s
std::atomic<float> g_aimDiag[4][6];  // + the game's view: yaw, pitch (degrees)
std::atomic<int> g_aimDiagReady{0};  // 1 = after aiming started, 2 = after it stopped
std::atomic<unsigned> g_aimCamFront{0}, g_aimCamBack{0};
// Following the head bone through skeleton rebuilds (camera thread, under g_trackBusy)
std::atomic_flag g_trackBusy = ATOMIC_FLAG_INIT;
std::atomic<unsigned> g_trackSerial{0};   // bumped when the bone is picked / set from outside: start tracking afresh
unsigned g_trackSeen = ~0u;
struct KnownCopy {
    uintptr_t arr = 0;
    int bone = -1;
};
KnownCopy g_known[2];
// The table of each known copy as read last time (camera thread, under g_trackBusy): to see which bones moved.
struct PrevTab {
    bool have = false;
    V3 p[kBodyMaxBones];
    float q[kBodyMaxBones][4];
    bool ok[kBodyMaxBones];
    int frozenRun = 0, anchor = -1, anchorFor = -1;
    V3 anchorOff{};
    double lastT = 0;
    int staleRun = 0;
};
PrevTab g_prevTab[2];
V3 g_liveOut{};          // the last head spot from a copy the game was still updating (under g_trackBusy)
bool g_haveLive = false;
struct TrackInfo {
    bool got = false, fallback = false, anchored = false, stale = false;
    uintptr_t arr = 0;
    int bone = -1, nOk = 0, top = -1, moved = -1, score = -1, otherBone = -1;
    float hz = 0, topZ = 0, otherZ = -1;
    uintptr_t otherArr = 0;
    float q[4] = {0, 0, 0, 1};  // the head bone's rotation (model space), when live this frame
    bool haveQ = false;
};
std::atomic<unsigned> g_aimCamFar{0}, g_aimCamN{0}, g_holdClamped{0};
std::atomic<float> g_aimCamDistSum{0};
std::atomic<unsigned> g_frozenFrames{0}, g_frozenEvents{0}, g_frozenNoAnchor{0};
std::atomic<int> g_frozenBone{-1}, g_frozenAnchor{-1}, g_frozenMoved{0};
std::atomic<float> g_frozenDist{0}, g_frozenZ{0};                    // the two copies of the skeleton seen lately, with the head bone's index in each
int g_knownNext = 0;
int g_tabN = kBodyMaxBones;               // bones in the table read last (the bone list's count; under g_trackBusy)
// Swimming: the head spot's height above the feet as last read (and when), and the state worked out from it
std::atomic<float> g_headZ{1.7f};
std::atomic<double> g_headZT{0.0};
std::atomic<bool> g_swimming{false};
std::atomic<unsigned> g_swimFrames{0}, g_swimStarts{0};
// Dialogues: on (camera thread), the setting, counts and the first / last shot (for the log)
std::atomic<bool> g_talking{false}, g_talkFirst{true};
std::atomic<unsigned> g_talkStarts{0}, g_talkEnds{0}, g_talkCuts{0}, g_talkFrames{0};
std::atomic<float> g_talkStartFov{0}, g_talkStartDist{0}, g_talkEndFov{0};
std::atomic<double> g_talkStartT{0}, g_talkLen{0};
double g_talkWideT = -1;  // (under g_camBusy) since when the game's camera has been back behind the head
// Dialogues by the game's own state (gamestates; 0.3.1 test 10): true while the game's answer decides, false while
// the camera-cut guess does (the routine not found in this game version, or it failed).
std::atomic<bool> g_talkNative{false};
// The player's game states (gamestates::Read every kStateEveryS on the camera thread; the worker logs changes)
constexpr double kStateEveryS = 0.25;
constexpr unsigned kStateLinesMax = 400;  // change lines a session (then counted only)
std::atomic<uint64_t> g_states0{0}, g_states1{0};
std::atomic<bool> g_statesOk{false};
double g_statesT = -1;  // (under g_camBusy)
// The head bone's front, in its own frame: the body's front (model +Y) seen from the head bone, averaged over play.
// (The first game test took the best of its 6 axes: it matched only 0.67, and the view looked up and to the right.)
std::atomic<bool> g_talkFrontOk{false};
std::atomic<float> g_talkFrontX{0}, g_talkFrontY{0}, g_talkFrontZ{0}, g_talkFrontSteady{0};
double g_talkAcc[3] = {};  // (under g_smoothBusy)
unsigned g_talkAccN = 0;
// Where the view looked in a dialogue against the body's front (degrees, left / up positive; logged at its end)
double g_talkYawSum = 0, g_talkPitchSum = 0, g_talkYawMin = 0, g_talkYawMax = 0;
unsigned g_talkViewN = 0;
std::atomic<float> g_talkYawAvg{0}, g_talkPitchAvg{0}, g_talkYawLo{0}, g_talkYawHi{0};
// Looking around in a dialogue with the mouse (DialogueMouseLook): while DialogueLookKey is held in a dialogue drawn in
// first person, the worker keeps the mouse's movement (and presses) from the game; the camera thread turns the view by it
std::atomic<bool> g_talkLook{true}, g_lookOn{false}, g_inputOk{false}, g_lookMoveSeen{false};
std::atomic<int> g_lookKey{VK_RBUTTON};
std::atomic<double> g_talkDrawnT{-1.0};  // when a dialogue was last drawn in first person
std::atomic<unsigned> g_lookHolds{0};
std::atomic<long> g_lookCounts{0};
std::atomic<float> g_lookYawNow{0}, g_lookPitchNow{0};  // degrees the mouse turned the view from the head's (left, up)
std::atomic<float> g_swimLow{9.0f}, g_swimHigh{-9.0f}, g_swimStartZ{0.0f};
std::atomic<bool> g_swimNative{false};      // swimming told by the game's own states (else by the head's height)
std::atomic<bool> g_swimStartUnder{false};  // the last swim started under water (the game's state 0x12)
double g_swimT = 0;                      // the last time the player was in the water (camera thread, under g_camBusy)
double QpcNow();
std::atomic<double> g_fpDrawnT{-1.0};    // when first person was last drawn (QpcNow)
// The head's pieces (headhide) are hidden on every camera call that draws first person and given back on the first
// one that clearly doesn't (first person off, a dialogue on the game's own camera, the predator arrow's view). A call
// that is neither (a far camera: menus, the map) keeps them hidden this much longer after the last first-person frame,
// in case another camera's call comes between two of ours. (0.3.1 test: a 0.25 s grace on every call = the head missing
// for ~0.3 s at the start of a dialogue.)
constexpr double kFpGrace = 0.05;
std::atomic<bool> g_aimHold{true}, g_aimEarly{false}, g_noFade{true};
std::atomic<unsigned> g_fadeSeen{0}, g_fadeZero{0}, g_fadeFrames{0}, g_staleFrames{0}, g_staleEvents{0};
std::atomic<float> g_fadeMin{1.0f};
// The drawn field of view x FovScale / the game's own FOVScale (read from ACOdyssey.ini by the worker; 0 = unknown)
std::atomic<float> g_fovScale{1.45f}, g_gameFovScale{0.0f};
// Steps and stairs: the camera's height follows the head over StepSmooth s (state in g_ss); the most it lagged (stats)
std::atomic<float> g_stepSmooth{0.10f}, g_stepLagMax{0.0f};
// Riding fast: frames with ForwardRide (partly) in use, and the fastest speed seen (stats)
std::atomic<unsigned> g_rideFrames{0};
std::atomic<float> g_speedMax{0.0f};
// The predator arrow (any game camera flying off while aiming): left to the game until it comes back near the player
std::atomic<bool> g_handedBack{false};
std::atomic<bool> g_handNative{false};  // the last hand-back was the game's own answer (camtarget), not the guess
std::atomic<unsigned> g_handBacks{0};
std::atomic<float> g_handBackDist{0.0f};
// The game's aiming camera as we moved it (+0x60) minus where the game had it, in the view's frame (right, up), from
// the last aiming frame: the predator arrow starts from the moved camera, but the game flies its view from where it
// had it (0.8.1 recordings), so the view is moved by the same amount.
std::atomic<float> g_aimMovedR{0.0f}, g_aimMovedU{0.0f}, g_arrowSide{0.0f}, g_arrowUp{0.0f};
std::atomic<double> g_aimMovedT{0.0};
std::atomic<float> g_arrowR{0.0f}, g_arrowU{0.0f};  // the aiming camera's move when the camera was handed back (log)
std::atomic<double> g_handBackT{0.0};                 // when it was handed back (never longer than kHandBackMax)
// Telling the predator arrow from other far cameras (kArrowZoom): the last deep zoom, and a far narrow-view camera that
// was not the arrow (kept in first person until it comes back); for the log: its distance, lens, the deep zoom's age
std::atomic<double> g_arrowZoomT{-100.0};
std::atomic<float> g_notArrowDist{0.0f}, g_notArrowFov{0.0f};
std::atomic<bool> g_notArrow{false};
std::atomic<unsigned> g_notArrows{0};
std::atomic<double> g_handZoomAgo{0.0};
std::atomic<unsigned> g_arrowShifted{0};
std::atomic<float> g_aimTurn{0.0f};
std::atomic<unsigned> g_turnSmoothed{0};
std::atomic<int> g_bodyBone{-1};         // the bone number in use on the full-body skeleton (-1 = none; for the log)
std::atomic<uint32_t> g_boneId{0};       // the bone picked by hand (its bone ID), 0 = the head
std::atomic<unsigned> g_bodyFrames{0}, g_bodyMiss{0}, g_gameCamWrites{0};
std::atomic<bool> g_gameCamMismatch{false}, g_wroteGameCam{false};
bool g_standIn = false;                  // running in the stand-in test host (no vtable checks)
// The head spot the camera last used, model space (for PageUp's first pick: the body bone nearest to it)
std::atomic<float> g_headLX{0}, g_headLY{0}, g_headLZ{0};
std::atomic<bool> g_haveHeadL{false};
// How often the body head spot jumps between frames (the body skeleton exists twice; camera thread, g_statBusy)
V3 g_lastBodyHm{};
bool g_haveLastBodyHm = false;
int g_bodyJumps = 0, g_bodyJumpN = 0;
double g_bodyJumpMax = 0;
// Body head spot vs the skeleton's head bone while both exist (camera thread; under g_statBusy)
double g_cmpSum = 0, g_cmpMax = 0;
int g_cmpN = 0;
std::atomic<float> g_fov{0}, g_fovBase{0};
std::atomic<unsigned> g_cuts{0}, g_aimFrames{0};
// for the stats line: where the game's camera sits relative to the head camera (right, up, back; metres), summed
int g_offN = 0, g_offAimN = 0;  // these sums: under g_statBusy
std::atomic_flag g_statBusy = ATOMIC_FLAG_INIT;
double g_offSum[3] = {}, g_offAimSum[3] = {};
// Is the head late? Its distance ahead of the feet along their movement, by speed (feet cm/frame)
double g_lagSum[3] = {}, g_lagStep[3] = {};
int g_lagN[3] = {};
std::atomic<bool> g_follow{false};
std::atomic<bool> g_followFalls{false};        // FollowHeadInFalls
std::atomic<unsigned> g_fallsFollowed{0}, g_fallFrames{0};
std::atomic<float> g_fallMaxDeg{0};             // the largest head turn followed (degrees, since the last stats)
std::atomic<bool> g_fastSailFp{true};          // FastSailFirstPerson
std::atomic<unsigned> g_fastSailFrames{0}, g_fastSailGuessed{0};
std::atomic<int> g_fastSailSeen{0};             // 1 told by the game's camera setup, 2 guessed (log once each)
std::atomic<bool> g_sailLens{false};            // fast sailing's lens (kSailLensBack): not aiming, the usual lens drawn
std::atomic<float> g_sailD0{0.0f};              // the game's camera's distance as fast sailing started (kSailMeetSpan)
double g_sailLensT = 0, g_sailLensStartT = 0;   // (under g_camBusy) the last frame fast sailing was told; its start
float g_sailPitchLo = 0, g_sailPitchHi = 0, g_sailPitchBefore = 0, g_lastPitch = 0;  // the game's view pitch (log)
std::atomic<bool> g_steady{true};              // SteadyTurns (the test key flips it without touching the ini)
std::atomic<float> g_steadyShiftMax{0.0f};     // m: the largest correction SteadyTurns made (stats, every 30 s)
std::atomic<unsigned> g_steadyFrames{0};       // frames it moved the camera more than 1 cm (stats)
float g_steadyViewYaw = 0.0f;                  // the view's last level direction (camera thread)
bool g_steadyHaveYaw = false;
float g_steadyW = 1.0f;                        // SteadyTurns' weight now (0 off foot; camera thread)
double g_steadyT = -1.0;                       // when it was last updated
std::atomic<unsigned> g_steadyOffFoot{0};      // frames it did nothing: the game said "not moving freely" (stats)
std::atomic<unsigned> g_steadyClimb{0};        // ...of them: hanging / climbing (the game's states 0x0A / 0x2A)
std::atomic<unsigned> g_steadyTakedown{0};     // ...of them: a takedown (0x15)
std::atomic<unsigned> g_steadyKeptAir{0};      // frames it kept turning in the air / landing under kSteadyOffFootS
std::atomic<unsigned> g_steadyLookDown{0};     // frames looking down faded it (partly or fully)
double g_steadyOffSince = -1.0;                // when the game last said "not moving freely" (camera thread)
std::atomic<int> g_axis{kViewAxis};      // which way the camera looks: layout * 6 + axis (kViewAxis)
std::atomic<float> g_axisScore{0};       // the check: how well kViewAxis pointed at the character (1 = exactly)
std::atomic<int> g_axisFit{-1};          // the check: the axis that pointed at it best (-1 = not done yet)
std::atomic<float> g_axisFitScore{0};
std::atomic<bool> g_calibReset{false};
std::atomic<int> g_headFwd{-1}, g_headUp{-1};  // which axes of the head bone's rotation are its front / its top
std::atomic<float> g_headFwdScore{0}, g_headUpScore{0};
std::atomic<bool> g_headReset{false};
std::atomic<unsigned> g_calls{0}, g_overrides{0}, g_held{0}, g_lostCount{0}, g_aimed{0};
std::atomic<bool> g_lost{false};
std::atomic<uintptr_t> g_gameCam{0};
std::atomic<float> g_camDist{0};
std::atomic<uintptr_t> g_newCam{0};
std::atomic<bool> g_haveLocal{false};    // a last good camera spot relative to the character (held while searching)
std::atomic<float> g_localX{0}, g_localY{0}, g_localZ{0};
std::atomic_flag g_camBusy = ATOMIC_FLAG_INIT;

// camera thread only (under g_camBusy)
uintptr_t g_knownCams[8] = {};
double g_acc[12] = {};
int g_accN = 0;
bool g_axisChecked = false;
double g_accF[12] = {}, g_accU[12] = {};
int g_accFN = 0, g_accUN = 0;
V3 g_lastRoot{};
LARGE_INTEGER g_lastRootT{};
bool g_haveRoot = false;
V3 g_rootStep{};  // how far the feet moved in the last frame
V3 g_lastGamePos{};
bool g_haveGamePos = false;
float g_fwdNow = -1.0f;        // forward distance in use (follows the speed)
float g_aimW = 0.0f;           // 0..1: how far onto the aim line now
double g_lastFrameT = 0;

struct Q {
    float x = 0, y = 0, z = 0, w = 1;
};
Q ReadQ(const float* q, int layout) { return layout == 0 ? Q{q[0], q[1], q[2], q[3]} : Q{q[1], q[2], q[3], q[0]}; }
void WriteQ(float* q, int layout, Q v) {
    if (layout == 0) q[0] = v.x, q[1] = v.y, q[2] = v.z, q[3] = v.w;
    else q[0] = v.w, q[1] = v.x, q[2] = v.y, q[3] = v.z;
}
Q Mul(Q a, Q b) {  // a after b
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
// The smallest turn that takes unit vector a onto unit vector b.
bool Arc(V3 a, V3 b, Q& out) {
    const V3 c = hc::Cross(a, b);
    const float w = 1.0f + hc::Dot(a, b);
    if (w < 1e-3f) return false;
    const float l = std::sqrt(c.x * c.x + c.y * c.y + c.z * c.z + w * w);
    out = {c.x / l, c.y / l, c.z / l, w / l};
    return true;
}

Q Conj(Q a) { return {-a.x, -a.y, -a.z, a.w}; }
Q Norm(Q a) {
    const float l = std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z + a.w * a.w);
    return l > 1e-6f ? Q{a.x / l, a.y / l, a.z / l, a.w / l} : Q{};
}
// The turn by angle(a) x k about the same axis (k 0..1: none .. all of it)
Q Part(Q a, float k) {
    if (a.w < 0) a = {-a.x, -a.y, -a.z, -a.w};
    const float s = std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z);
    if (s < 1e-6f) return {};
    const float half = std::atan2(s, a.w) * k;
    const float f = std::sin(half) / s;
    return {a.x * f, a.y * f, a.z * f, std::cos(half)};
}
float AngleDeg(Q a) { return 2.0f * std::atan2(std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z), std::fabs(a.w)) * 57.29578f; }
// The character matrix's rotation (its rows are the model's axes in the world) as a quaternion
Q MatQ(const float* m) {
    V3 a{m[0], m[1], m[2]}, b{m[4], m[5], m[6]}, c{m[8], m[9], m[10]};
    const float la = hc::Len(a), lb = hc::Len(b), lc = hc::Len(c);
    if (la < 1e-4f || lb < 1e-4f || lc < 1e-4f) return {};
    a = a * (1.0f / la), b = b * (1.0f / lb), c = c * (1.0f / lc);
    // R's columns are a, b, c (a world direction = a x + b y + c z)
    const float r00 = a.x, r10 = a.y, r20 = a.z, r01 = b.x, r11 = b.y, r21 = b.z, r02 = c.x, r12 = c.y, r22 = c.z;
    const float tr = r00 + r11 + r22;
    Q q;
    if (tr > 0) {
        const float s = std::sqrt(tr + 1.0f) * 2.0f;
        q = {(r21 - r12) / s, (r02 - r20) / s, (r10 - r01) / s, 0.25f * s};
    } else if (r00 > r11 && r00 > r22) {
        const float s = std::sqrt(1.0f + r00 - r11 - r22) * 2.0f;
        q = {0.25f * s, (r01 + r10) / s, (r02 + r20) / s, (r21 - r12) / s};
    } else if (r11 > r22) {
        const float s = std::sqrt(1.0f + r11 - r00 - r22) * 2.0f;
        q = {(r01 + r10) / s, 0.25f * s, (r12 + r21) / s, (r02 - r20) / s};
    } else {
        const float s = std::sqrt(1.0f + r22 - r00 - r11) * 2.0f;
        q = {(r02 + r20) / s, (r12 + r21) / s, 0.25f * s, (r10 - r01) / s};
    }
    return Norm(q);
}

// High falls (camera thread): while the game's later high-fall state is on (0x32, until landing), the head's turn since
// 0x32 began.
struct FallFollow {
    bool on = false;
    double startT = 0, endT = -1;
    Q ref{};          // the head's rotation (world) when 0x32 began
    Q delta{};        // its turn since then (world), the last one known
    float w = 0;      // how much of the turn is shown now (0..1)
    float endW = 0;   // the weight when the fall ended (blending out from there, the turn kept as it was)
    float maxDeg = 0;
};
FallFollow g_fall;

// Rotates unit axis a (0..5 = +X -X +Y -Y +Z -Z) by quaternion q, read as x,y,z,w (layout 0) or w,x,y,z (layout 1).
V3 Axis(const float* q, int which) {
    const int layout = which / 6, a = which % 6;
    V3 v{};
    const float sgn = (a & 1) ? -1.0f : 1.0f;
    if (a / 2 == 0) v.x = sgn;
    else if (a / 2 == 1) v.y = sgn;
    else v.z = sgn;
    const V3 u = layout == 0 ? V3{q[0], q[1], q[2]} : V3{q[1], q[2], q[3]};
    const float w = layout == 0 ? q[3] : q[0];
    const V3 t = hc::Cross(u, v) * 2.0f;
    return v + t * w + hc::Cross(u, t);
}
const char* AxisName(int which) {
    static const char* n[12] = {"+X (xyzw)", "-X (xyzw)", "+Y (xyzw)", "-Y (xyzw)", "+Z (xyzw)", "-Z (xyzw)",
                                "+X (wxyz)", "-X (wxyz)", "+Y (wxyz)", "-Y (wxyz)", "+Z (wxyz)", "-Z (wxyz)"};
    return which >= 0 && which < 12 ? n[which] : "not learnt";
}

V3 ToWorld(const float* m, V3 t) {
    return V3{m[0], m[1], m[2]} * t.x + V3{m[4], m[5], m[6]} * t.y + V3{m[8], m[9], m[10]} * t.z + V3{m[12], m[13], m[14]};
}
V3 DirToWorld(const float* m, V3 t) { return V3{m[0], m[1], m[2]} * t.x + V3{m[4], m[5], m[6]} * t.y + V3{m[8], m[9], m[10]} * t.z; }
V3 DirToLocal(const float* m, V3 d) {
    return {hc::Dot(d, V3{m[0], m[1], m[2]}), hc::Dot(d, V3{m[4], m[5], m[6]}), hc::Dot(d, V3{m[8], m[9], m[10]})};
}
bool QuatKind(int kind) { return kind == bones::QuatPos || kind == bones::QuatPosScale; }
bool ReadHeadQuat(uintptr_t entry, float* q) {
    if (!hc::Read(entry, q, 16)) return false;
    const float l = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
    return l > 0.96f && l < 1.04f;
}

// Rotates v by quaternion q (layout 0 = x,y,z,w; 1 = w,x,y,z), or by its inverse.
V3 Rot(const float* q, int layout, V3 v, bool inverse) {
    V3 u = layout == 0 ? V3{q[0], q[1], q[2]} : V3{q[1], q[2], q[3]};
    const float w = layout == 0 ? q[3] : q[0];
    if (inverse) u = u * -1.0f;
    const V3 t = hc::Cross(u, v) * 2.0f;
    return v + t * w + hc::Cross(u, t);
}

// The full-body skeleton's pose array (0 = not reachable now). Followed every frame: gear changes rebuild the objects
// at the end of the path.
uintptr_t BodyArray(uintptr_t ch) {
    const uintptr_t a = hc::ReadPtr(ch + 0x158);
    if (!a || (!g_standIn && hc::ReadPtr(a) != hc::ExeBase() + kBodyVtable)) return 0;
    const uintptr_t b = hc::ReadPtr(a + 0x158);
    if (!b) return 0;
    return hc::ReadPtr(b + 0x158);
}
// One bone: position (+0x00) and rotation (+0x10), model space, checked.
bool BodyEntry(uintptr_t arr, int i, float* q, V3& pos) {
    float e[8];
    if (!hc::Read(arr + static_cast<uintptr_t>(i) * 0x20, e, sizeof e)) return false;
    const float l = e[4] * e[4] + e[5] * e[5] + e[6] * e[6] + e[7] * e[7];
    if (!(l > 0.96f && l < 1.04f)) return false;
    pos = {e[0], e[1], e[2]};
    if (!(hc::Len(pos) < 3.0f)) return false;
    for (int k = 0; k < 4; ++k) q[k] = e[4 + k];
    return true;
}

// ---- The game's own bone list (kCompBoneList): bone ID -> bone number ----
struct BoneList {
    uintptr_t entries = 0;
    int count = 0;
    int way = 0;  // 1 = through the character's skeleton component (the game's way), 2 = through B +0x140
};
const char* WayName(int way) {
    return way == 1 ? "the character's skeleton component" : way == 2 ? "the body skeleton's object" : "none";
}
bool ListAt(uintptr_t list, int way, BoneList& out) {
    if (!list) return false;
    const uintptr_t e = hc::ReadPtr(list + kListEntries);
    uint32_t packed = 0;
    if (!e || !hc::Read(list + kListCount, &packed, 4)) return false;
    const int n = static_cast<int>(packed >> kListCountShift);
    if (n < 2 || n > kBodyMaxBones) return false;
    out = {e, n, way};
    return true;
}
// The bone number of a bone ID, as the game finds it (binary search; the list is sorted by ID). -1 = not in it.
int ListIndex(const BoneList& l, uint32_t id) {
    int lo = 0, hi = l.count;
    while (lo < hi) {
        const int mid = (lo + hi) / 2;
        uint32_t v = 0;
        if (!hc::Read(l.entries + static_cast<uintptr_t>(mid) * 8, &v, 4)) return -1;
        if (v < id) lo = mid + 1;
        else hi = mid;
    }
    if (lo >= l.count) return -1;
    uint32_t v = 0;
    uint16_t ix = 0;
    if (!hc::Read(l.entries + static_cast<uintptr_t>(lo) * 8, &v, 4) || !hc::Read(l.entries + static_cast<uintptr_t>(lo) * 8 + 4, &ix, 2))
        return -1;
    return v == id && ix < l.count ? ix : -1;
}
// The bone ID of bone number i (a pick is saved by it). 0 = not found.
uint32_t ListId(const BoneList& l, int index) {
    std::vector<uint32_t> e(static_cast<size_t>(l.count) * 2);
    if (!hc::Read(l.entries, e.data(), e.size() * 4)) return 0;
    for (int k = 0; k < l.count; ++k)
        if (static_cast<int>(e[k * 2 + 1] & 0xFFFF) == index) return e[k * 2];
    return 0;
}
// The character's bone list one way: 1 = the game's (its skeleton component), 2 = through the body skeleton B.
bool ListByWay(uintptr_t ch, int way, BoneList& l) {
    if (way == 1) {
        uint8_t slot = 0xFF;
        if (!hc::Read(ch + kCompSlot, &slot, 1) || slot == 0xFF) return false;
        const uintptr_t comps = hc::ReadPtr(ch + kCompList);
        const uintptr_t comp = comps ? hc::ReadPtr(comps + slot * 8ull) : 0;
        return comp && ListAt(hc::ReadPtr(comp + kCompBoneList), 1, l);
    }
    const uintptr_t a = hc::ReadPtr(ch + 0x158);
    const uintptr_t b = a ? hc::ReadPtr(a + 0x158) : 0;
    return b && ListAt(hc::ReadPtr(b + kBodyBoneList), 2, l);
}
// Bone `id`'s number for this character: through B first (the list that goes with the pose array read here, as seen
// in the F8 dumps), then the game's own way. -1 = no list has it.
int BoneNumber(uintptr_t ch, uint32_t id, BoneList* used = nullptr) {
    for (const int way : {2, 1}) {
        BoneList l;
        if (!ListByWay(ch, way, l)) continue;
        if (const int i = ListIndex(l, id); i >= 0) {
            if (used) *used = l;
            return i;
        }
    }
    return -1;
}
// The bone the camera sits on: the one picked by hand (if this skeleton has it), else the head. -1 = not found.
int WantedBone(uintptr_t ch, bool* isHead, BoneList* used = nullptr) {
    if (const uint32_t id = g_boneId.load(std::memory_order_relaxed)) {
        if (const int i = BoneNumber(ch, id, used); i >= 0) {
            *isHead = false;
            return i;
        }
    }
    *isHead = true;
    return BoneNumber(ch, kHeadId, used);
}
// The camera's spot from a bone: the head's spot (kHeadTop) or the picked bone itself.
V3 SpotFrom(const float* q, V3 pos, bool isHead) {
    return isHead ? pos + Rot(q, 0, V3{kHeadTopX, kHeadTopY, kHeadTopZ}, false) : pos;
}
bool SpotOk(V3 out) { return out.z > kBodyLowZ && out.z < kBodyMaxZ && hc::Len(out) < kMaxBoneDist; }

// The head spot, model space (relative to the character), read plainly. False = switched off or not found.
bool BodyHeadModel(uintptr_t ch, V3& out, int* boneOut = nullptr) {
    if (!g_useBody.load(std::memory_order_relaxed)) return false;
    const uintptr_t arr = BodyArray(ch);
    if (!arr) return false;
    bool isHead = true;
    const int bone = WantedBone(ch, &isHead);
    float q[4];
    V3 pos;
    if (boneOut) *boneOut = bone;
    if (bone < 0 || !BodyEntry(arr, bone, q, pos)) return false;
    out = SpotFrom(q, pos, isHead);
    return SpotOk(out);
}

float QDot(const float* a, const float* b) { return std::fabs(a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3]); }

// The whole skeleton as read this frame (to see which bones moved; the aiming camera keeps clear of them). One table,
// used under g_trackBusy only.
struct BoneTab {
    V3 p[kBodyMaxBones];
    float q[kBodyMaxBones][4];
    bool ok[kBodyMaxBones];
};
BoneTab g_tab;
void ReadBones(uintptr_t arr, int n) {
    g_tabN = std::clamp(n, 0, kBodyMaxBones);
    for (int i = 0; i < kBodyMaxBones; ++i) g_tab.ok[i] = i < g_tabN && BodyEntry(arr, i, g_tab.q[i], g_tab.p[i]);
}

// The head spot from the full-body skeleton (camera thread). The bone comes from the game's bone list every frame, so
// gear and weapon changes (which renumber the bones) and loads need nothing more. Each copy of the skeleton (there are
// two at a time, swapped every frame or two) keeps its last table, to see whether the game still updates it.
bool BodyHeadTrack(uintptr_t ch, V3& out, TrackInfo* info = nullptr) {
    if (!g_useBody.load(std::memory_order_relaxed)) return false;
    const uintptr_t arr = BodyArray(ch);
    if (!arr) return false;
    if (g_trackBusy.test_and_set(std::memory_order_acquire)) {  // another camera: plain
        if (info) info->fallback = true;
        return BodyHeadModel(ch, out);
    }
    const unsigned serial = g_trackSerial.load(std::memory_order_acquire);
    if (serial != g_trackSeen) {  // another bone picked / a new character: start afresh
        g_trackSeen = serial;
        g_known[0] = g_known[1] = KnownCopy{};
        g_prevTab[0].have = g_prevTab[1].have = false;
        g_prevTab[0].staleRun = g_prevTab[1].staleRun = 0;
        g_haveLive = false;
    }
    bool isHead = true;
    BoneList list;
    const int bone = WantedBone(ch, &isHead, &list);
    if (bone < 0) {
        g_trackBusy.clear(std::memory_order_release);
        return false;  // no bone list (yet): the camera holds its spot meanwhile
    }
    g_bodyBone.store(bone, std::memory_order_relaxed);
    int slot = -1;
    for (int i = 0; i < 2; ++i)
        if (g_known[i].arr == arr) slot = i;
    if (slot < 0) {  // a copy not seen yet
        slot = g_knownNext;
        g_known[slot] = {arr, bone};
        g_prevTab[slot].have = false, g_prevTab[slot].staleRun = 0;
        g_knownNext ^= 1;
    } else if (g_known[slot].bone != bone) {  // renumbered in place: its last table is another numbering
        g_known[slot].bone = bone;
        g_prevTab[slot].have = false, g_prevTab[slot].staleRun = 0;
    }
    ReadBones(arr, list.count);
    int movedCount = -1;
    // Frozen? (the bone still while the body moves): follow the nearest bone that still moves.
    bool anchored = false;
    V3 anchorPos{};
    {
        PrevTab& pv = g_prevTab[slot];
        if (pv.have && g_tab.ok[bone] && pv.ok[bone]) {
            auto movedAt = [&](int i) {
                return std::memcmp(&g_tab.p[i], &pv.p[i], sizeof(V3)) != 0 || std::memcmp(g_tab.q[i], pv.q[i], sizeof pv.q[i]) != 0;
            };
            int moved = 0;
            for (int i = 0; i < kBodyMaxBones; ++i)
                if (i != bone && g_tab.ok[i] && pv.ok[i] && movedAt(i)) ++moved;
            movedCount = moved;
            {  // the whole copy unchanged since its last read (not a second read in the same frame): not updated
                const double tq = QpcNow();
                if (moved == 0 && !movedAt(bone)) {
                    if (tq - pv.lastT > 0.004 && ++pv.staleRun == kStaleReads) g_staleEvents.fetch_add(1, std::memory_order_relaxed);
                } else {
                    pv.staleRun = 0;
                }
                pv.lastT = tq;
            }
            if (pv.anchorFor != bone) pv.frozenRun = 0, pv.anchor = -1;
            if (movedAt(bone)) {
                pv.frozenRun = 0, pv.anchor = -1;
            } else if (moved >= kFrozenMinMoved) {
                if (pv.frozenRun++ == 0 || pv.anchor < 0) {  // just froze: the nearest bone that moved, as it was
                    int best = -1;
                    float bestD = kAnchorMax;
                    for (int i = 0; i < kBodyMaxBones; ++i) {
                        if (i == bone || !g_tab.ok[i] || !pv.ok[i] || !movedAt(i)) continue;
                        const float d = hc::Len(pv.p[i] - pv.p[bone]);
                        if (d < bestD) bestD = d, best = i;
                    }
                    pv.anchor = best, pv.anchorFor = bone;
                    if (best >= 0) pv.anchorOff = Rot(pv.q[best], 0, pv.p[bone] - pv.p[best], true);
                    if (pv.frozenRun == 1) {
                        g_frozenBone.store(bone), g_frozenAnchor.store(best), g_frozenMoved.store(moved);
                        g_frozenDist.store(best >= 0 ? bestD : 0.0f), g_frozenZ.store(pv.p[bone].z);
                        (best >= 0 ? g_frozenEvents : g_frozenNoAnchor).fetch_add(1, std::memory_order_relaxed);
                    }
                }
                g_frozenFrames.fetch_add(1, std::memory_order_relaxed);
            }
            // (nothing moved: read twice in one frame - no news; a freeze carries on as it was)
            if (pv.frozenRun > 0 && pv.anchor >= 0 && g_tab.ok[pv.anchor]) {
                anchored = true;
                anchorPos = g_tab.p[pv.anchor] + Rot(g_tab.q[pv.anchor], 0, pv.anchorOff, false);
            }
        }
        std::memcpy(pv.p, g_tab.p, sizeof pv.p);
        std::memcpy(pv.q, g_tab.q, sizeof pv.q);
        std::memcpy(pv.ok, g_tab.ok, sizeof pv.ok);
        pv.have = true;
    }
    float q[4];
    V3 pos;
    bool ok = BodyEntry(arr, bone, q, pos);
    if (ok && anchored) pos = anchorPos;
    if (ok) {
        out = SpotFrom(q, pos, isHead);
        ok = SpotOk(out);  // (low allowed: swimming, diving)
        if (ok) g_headZ.store(out.z, std::memory_order_relaxed), g_headZT.store(QpcNow(), std::memory_order_relaxed);
    }
    bool stale = false;
    if (ok) {
        if (g_prevTab[slot].staleRun >= kStaleReads && g_haveLive) {
            out = g_liveOut, stale = true;  // this copy is no longer updated: the last spot from one that was
            g_staleFrames.fetch_add(1, std::memory_order_relaxed);
        } else {
            g_liveOut = out, g_haveLive = true;
        }
    }
    if (info) {
        info->stale = stale;
        if (ok && !anchored) {  // (a copy no longer updated still points the way it did: fine for the view)
            for (int k = 0; k < 4; ++k) info->q[k] = q[k];
            info->haveQ = true;
        }
        info->got = true, info->anchored = anchored, info->arr = arr, info->bone = bone;
        info->moved = movedCount, info->hz = ok ? out.z : 0.0f;
        for (int i = 0; i < kBodyMaxBones; ++i)
            if (g_tab.ok[i]) {
                ++info->nOk;
                if (info->top < 0 || g_tab.p[i].z > info->topZ) info->top = i, info->topZ = g_tab.p[i].z;
            }
        for (const KnownCopy& k : g_known)  // the other copy's bone, read now
            if (k.arr && k.arr != arr && k.bone >= 0) {
                float oq[4];
                V3 op;
                info->otherArr = k.arr, info->otherBone = k.bone;
                if (BodyEntry(k.arr, k.bone, oq, op)) info->otherZ = op.z;
            }
    }
    g_trackBusy.clear(std::memory_order_release);
    return ok;
}

// Learning which axes of the head bone's rotation are its front and its top (camera thread, under g_camBusy).
void LearnHead(const float* hq, V3 vel) {
    if (g_headReset.exchange(false)) {
        for (int c = 0; c < 12; ++c) g_accF[c] = g_accU[c] = 0;
        g_accFN = g_accUN = 0;
    }
    if (g_headFwd.load(std::memory_order_relaxed) < 0) {
        const V3 h{vel.x, vel.y, 0};
        const float sp = hc::Len(h);
        if (sp > kHeadMinSpeed) {
            const V3 dir = h * (1.0f / sp);
            for (int c = 0; c < 12; ++c) g_accF[c] += hc::Dot(Axis(hq, c), dir);
            if (++g_accFN >= kHeadSamples) {
                int best = 0;
                for (int c = 1; c < 12; ++c)
                    if (g_accF[c] > g_accF[best]) best = c;
                const float score = static_cast<float>(g_accF[best] / g_accFN);
                g_headFwdScore.store(score);
                if (score >= kHeadMinScore) g_headFwd.store(best);
                for (double& a : g_accF) a = 0;
                g_accFN = 0;
            }
        }
    }
    for (int c = 0; c < 12; ++c) g_accU[c] += Axis(hq, c).z;
    ++g_accUN;
    const int f = g_headFwd.load(std::memory_order_relaxed);
    if (f >= 0 && g_headUp.load(std::memory_order_relaxed) < 0 && g_accUN >= kHeadSamples) {
        int best = -1;
        for (int c = (f / 6) * 6; c < (f / 6) * 6 + 6; ++c)  // same layout, not the front axis
            if ((c % 6) / 2 != (f % 6) / 2 && (best < 0 || g_accU[c] > g_accU[best])) best = c;
        const float score = static_cast<float>(g_accU[best] / g_accUN);
        g_headUpScore.store(score);
        if (score >= kHeadUpMinScore) g_headUp.store(best);
        for (double& a : g_accU) a = 0;
        g_accUN = 0;
    }
}

double QpcNow() {
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c);
    QueryPerformanceFrequency(&f);
    return static_cast<double>(c.QuadPart) / f.QuadPart;
}

// The predator arrow's view (the game's own, handed back): moved ArrowSide m right and ArrowUp m up in its own frame
void ArrowView(float* pos, const V3& p, const float* quat) {
    const int ax = g_axis.load(std::memory_order_relaxed);
    if (ax < 0) return;
    const V3 gv = Axis(quat, ax);
    V3 r = hc::Cross(gv, V3{0, 0, 1});
    const float rl = hc::Len(r);
    if (rl < 0.1f) return;
    r = r * (1.0f / rl);
    const V3 u = hc::Cross(r, gv);
    const V3 q = p + r * g_arrowSide.load(std::memory_order_relaxed) + u * g_arrowUp.load(std::memory_order_relaxed);
    pos[0] = q.x, pos[1] = q.y, pos[2] = q.z;
    g_arrowShifted.fetch_add(1, std::memory_order_relaxed);
}

// The game's camera thread, once per camera per frame, just before the final position is stored.
void OnCamera(uintptr_t cam, float* pos, float* quat, float* fovOut) {
    g_calls.fetch_add(1, std::memory_order_relaxed);
    const uintptr_t ch = g_char.load(std::memory_order_relaxed);
    if (!ch) return;
    // Head pieces (shadow kept): hidden if this call draws first person, given back if it clearly doesn't (decided on
    // the way out of this function: kFpGrace)
    struct HeadFrame {
        uintptr_t ch;
        int state = 0;  // 1 = first person drawn, -1 = the game's own view, 0 = neither
        ~HeadFrame() {
            headhide::Frame(ch, state > 0 || (state == 0 && QpcNow() - g_fpDrawnT.load(std::memory_order_relaxed) < kFpGrace));
        }
    } headFrame{ch};
    alignas(16) float m[16];
    if (!hc::CharacterMatrix(ch, m)) return;
    const V3 root{m[12], m[13], m[14]};
    const V3 p{pos[0], pos[1], pos[2]};
    const float d = hc::Len(p - root);
    // The big ship's fast sailing: the game's camera goes far behind the ship. With FastSailFirstPerson the head camera
    // stays (the game's own camera setup tells; only if it can't be watched, a far camera while on the ship)
    bool fastSail = false;
    // (its lens and the "views meet" turn: kSailLensBack - with the setting off too, for the moment before the game's
    // camera is far)
    const int told = camtarget::FastSailing();
    if (g_fastSailFp.load(std::memory_order_relaxed) && !(d < kMaxCamDist)) {
        if (told == 1) {
            fastSail = true;
            if (g_fastSailSeen.exchange(1) != 1)
                LOG("fast sailing: the game's camera is on its fast-sailing setup (Trireme Travel), %.1f m out: first "
                    "person kept", d);
        } else if (told < 0 && gamestates::Has(ch, gamestates::kOnShip) > 0 && d >= kFastSailGuessDist) {
            fastSail = true;
            g_fastSailGuessed.fetch_add(1, std::memory_order_relaxed);
            if (g_fastSailSeen.exchange(2) != 2)
                LOG("fast sailing (guessed: the game's camera setup can't be watched): on the ship with the game's camera "
                    "%.1f m out: first person kept", d);
        } else if (told == 0 && gamestates::Has(ch, gamestates::kOnShip) > 0 && g_fastSailSeen.exchange(3) == 0) {
            LOG("fast sailing? on the ship with the game's camera %.1f m out, but its fast-sailing setup was not read: left to "
                "the game", d);
        }
        if (fastSail) g_fastSailFrames.fetch_add(1, std::memory_order_relaxed);
    }
    const bool sailNow = told == 1 || fastSail;  // (the setup is read from its first frame: the camera still close)
    if (!(d < kMaxCamDist) && !fastSail) {  // menus, the map, far cameras: left alone - except the predator arrow's view
        if (g_handedBack.load(std::memory_order_relaxed) && g_headOn.load(std::memory_order_relaxed)) {
            if (QpcNow() - g_handBackT.load(std::memory_order_relaxed) < kHandBackMax) ArrowView(pos, p, quat);
            else g_handedBack.store(false, std::memory_order_relaxed);
        }
        return;
    }
    g_gameCam.store(cam, std::memory_order_relaxed);
    g_camDist.store(d, std::memory_order_relaxed);
    if (g_noFade.load(std::memory_order_relaxed) && g_headOn.load(std::memory_order_relaxed) &&
        (g_standIn || hc::ReadPtr(ch) == hc::ExeBase() + kCharVtable)) {
        float* fade = reinterpret_cast<float*>(ch + kCharFade);
        float v = 1.0f;
        if (hc::Read(ch + kCharFade, &v, sizeof v) && std::isfinite(v) && v >= 0.0f && v <= 1.0f) {
            g_fadeFrames.fetch_add(1, std::memory_order_relaxed);
            if (v < 0.999f) {
                g_fadeSeen.fetch_add(1, std::memory_order_relaxed);
                if (v < 0.001f) g_fadeZero.fetch_add(1, std::memory_order_relaxed);
                if (v < g_fadeMin.load(std::memory_order_relaxed)) g_fadeMin.store(v, std::memory_order_relaxed);
                *fade = 1.0f;
            }
        }
    }

    const uintptr_t entry = g_boneEntry.load(std::memory_order_acquire);
    const int kind = g_boneKind.load(std::memory_order_relaxed);
    float hq[4];
    const bool haveHq = entry && QuatKind(kind) && ReadHeadQuat(entry, hq);
    V3 step{};
    float fwdNow = g_forward.load(std::memory_order_relaxed), aimW = 0.0f, swimUpNow = 0.0f;
    if (!g_camBusy.test_and_set(std::memory_order_acquire)) {
        for (uintptr_t& k : g_knownCams) {
            if (k == cam) break;
            if (!k) { k = cam; g_newCam.store(cam); break; }
        }
        if (g_calibReset.exchange(false)) {
            for (double& a : g_acc) a = 0;
            g_accN = 0;
            g_axisChecked = false;
            g_haveRoot = false;
            g_haveGamePos = false;
            g_fwdNow = -1.0f, g_aimW = 0.0f, g_lastFrameT = 0;
            g_talking.store(false, std::memory_order_relaxed), g_talkWideT = -1;
        }
        // How the feet move (for Lead and for learning the head's front).
        LARGE_INTEGER now, freq;
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&freq);
        V3 vel{};
        if (!g_haveRoot) {
            g_haveRoot = true, g_lastRoot = root, g_lastRootT = now, g_rootStep = {};
        } else if (hc::Len(root - g_lastRoot) > 1e-5f) {
            const double dt = static_cast<double>(now.QuadPart - g_lastRootT.QuadPart) / freq.QuadPart;
            g_rootStep = root - g_lastRoot;
            if (hc::Len(g_rootStep) > kMaxFrameMove) g_rootStep = {};
            else if (dt > 0.002) vel = g_rootStep * static_cast<float>(1.0 / dt);
            g_lastRoot = root, g_lastRootT = now;
        } else if (static_cast<double>(now.QuadPart - g_lastRootT.QuadPart) / freq.QuadPart > 0.05) {
            g_rootStep = {};  // standing still
        }
        step = g_rootStep;
        const double tNow = static_cast<double>(now.QuadPart) / freq.QuadPart;
        const float dt = g_lastFrameT > 0 ? static_cast<float>(std::min(0.1, tNow - g_lastFrameT)) : 0.0f;
        g_lastFrameT = tNow;
        // Speed (sideways only: climbing is slow, so the camera comes closer to the wall)
        float speed = 0, speed3 = 0;
        if (hc::Len(g_rootStep) > 0 && dt > 0) {
            const V3 h{g_rootStep.x, g_rootStep.y, 0};
            speed = hc::Len(h) / std::max(dt, 0.004f);
            speed3 = hc::Len(g_rootStep) / std::max(dt, 0.004f);  // (up and down too: diving)
        }
        const bool inWater = g_swimming.load(std::memory_order_relaxed);
        const float swimW =
            inWater ? std::clamp((speed3 - kSwimMoveFrom) / (kSwimMoveFull - kSwimMoveFrom), 0.0f, 1.0f) : 0.0f;
        if (inWater && speed3 > g_swimSpeedMax.load(std::memory_order_relaxed) && speed3 < 30.0f)
            g_swimSpeedMax.store(speed3, std::memory_order_relaxed);
        const float fs = g_forwardSlow.load(std::memory_order_relaxed), ff = g_forward.load(std::memory_order_relaxed);
        const float fr = g_forwardRide.load(std::memory_order_relaxed);
        const float rideW = std::clamp((speed - kRideSpeed) / (kRideFullSpeed - kRideSpeed), 0.0f, 1.0f);
        const float tgt =
            inWater ? fs + (g_forwardSwim.load(std::memory_order_relaxed) - fs) * swimW
                    : fs + (ff - fs) * std::clamp((speed - kSlowSpeed) / (kFastSpeed - kSlowSpeed), 0.0f, 1.0f) +
                          (fr - ff) * rideW;
        const float upTgt = g_upSwim.load(std::memory_order_relaxed) * swimW;
        if (dt <= 0) g_swimUpNow = upTgt;
        else g_swimUpNow += (upTgt - g_swimUpNow) * std::min(1.0f, dt / kForwardTau);
        swimUpNow = g_swimUpNow;
        if (rideW > 0) g_rideFrames.fetch_add(1, std::memory_order_relaxed);
        if (speed > g_speedMax.load(std::memory_order_relaxed) && speed < 60.0f) g_speedMax.store(speed, std::memory_order_relaxed);
        if (g_fwdNow < -0.5f || dt <= 0) g_fwdNow = tgt;
        else g_fwdNow += (tgt - g_fwdNow) * std::min(1.0f, dt / kForwardTau);
        fwdNow = g_fwdNow;
        // Aiming: the game narrows its field of view (camera +0x80) when a bow is drawn
        float fov = 0;
        const bool cutNow = g_haveGamePos && hc::Len(p - g_lastGamePos) > kCutJump && hc::Len(g_rootStep) < 0.3f &&
                            !g_wroteGameCam.load(std::memory_order_relaxed);
        if (hc::Read(cam + 0x80, &fov, 4) && fov > 0.05f && fov < 3.5f) {
            // "Usual" = the normal field of view (0.87 walking): it rises only slowly (sprinting and riding widen
            // it to 0.95, which made 0.3.0 take walking for aiming) and stays put while aiming (0.70..0.74).
            float base = g_fovBase.load(std::memory_order_relaxed);
            if (base <= 0) base = fov;
            // In the water: no aiming (diving narrows the field of view), and "the usual" stays as it was on land
            bool swimming = g_swimming.load(std::memory_order_relaxed);
            {
                const double tq = QpcNow();
                // read here, every frame: the head spot itself isn't worked out while the view is the game's
                // (the first test: a dive's first frame looked like the predator arrow, and the view stayed handed)
                if (V3 hm; BodyHeadModel(ch, hm))
                    g_headZ.store(hm.z, std::memory_order_relaxed), g_headZT.store(tq, std::memory_order_relaxed);
                const float hz = g_headZ.load(std::memory_order_relaxed);
                // The game's own answer (its states 0x11 in water, 0x12 under water); the head's height only where the
                // game can't be asked (the head under 0.6 m also on every hard landing: 0.3.1 test logs).
                const int onSurface = gamestates::Has(ch, gamestates::kInWater), under = gamestates::Has(ch, gamestates::kUnderwater);
                const bool native = onSurface >= 0 && under >= 0;
                g_swimNative.store(native, std::memory_order_relaxed);
                const bool wet = native ? (onSurface > 0 || under > 0)
                                        : tq - g_headZT.load(std::memory_order_relaxed) < kSwimFresh && hz < kSwimZ;
                if (wet) {
                    if (!swimming) {
                        g_swimStarts.fetch_add(1, std::memory_order_relaxed), g_swimStartZ.store(hz, std::memory_order_relaxed);
                        g_swimStartUnder.store(under > 0, std::memory_order_relaxed);
                        swimming = true;
                    }
                    g_swimT = tq;
                    if (hz < g_swimLow.load(std::memory_order_relaxed)) g_swimLow.store(hz, std::memory_order_relaxed);
                    if (hz > g_swimHigh.load(std::memory_order_relaxed)) g_swimHigh.store(hz, std::memory_order_relaxed);
                }
                if (swimming && tq - g_swimT > kSwimHold) swimming = false;
                g_swimming.store(swimming, std::memory_order_relaxed);
                if (swimming) g_swimFrames.fetch_add(1, std::memory_order_relaxed);
            }
            // Dialogues: a cut to a narrow lens starts one (not the predator arrow's camera coming back, not while
            // aiming: those zoom without a jump); it ends with the camera back behind the head at the usual lens.
            bool talking = g_talking.load(std::memory_order_relaxed);
            // The game's own answer (its AI's "is the player in a dialogue?", state 0x4C): it starts and ends the
            // dialogue, whatever the camera does. The camera-cut guess below only where the game cannot be asked.
            const int said = gamestates::InDialogue(ch);
            g_talkNative.store(said >= 0, std::memory_order_relaxed);
            if (said >= 0) {
                const double tq = QpcNow();
                if (said && !talking) {
                    g_talkWideT = -1;
                    g_talkStartFov.store(base > 0 ? fov / base : 0.0f, std::memory_order_relaxed);
                    g_talkStartDist.store(d, std::memory_order_relaxed);
                    g_talkStartT.store(tq, std::memory_order_relaxed);
                    g_talkCuts.store(0, std::memory_order_relaxed);
                    g_talkStarts.fetch_add(1, std::memory_order_relaxed);
                } else if (!said && talking) {
                    g_talkEndFov.store(base > 0 ? fov / base : 0.0f, std::memory_order_relaxed);
                    g_talkLen.store(tq - g_talkStartT.load(std::memory_order_relaxed), std::memory_order_relaxed);
                    g_talkEnds.fetch_add(1, std::memory_order_relaxed);
                } else if (said && cutNow) {
                    g_talkCuts.fetch_add(1, std::memory_order_relaxed);
                }
                talking = said != 0;
                g_talking.store(talking, std::memory_order_relaxed);
            } else {
                const double tq = QpcNow();
                if (!talking) {
                    if (cutNow && !swimming && base > 0 && fov < base * kTalkFovIn &&
                        !g_handedBack.load(std::memory_order_relaxed) && !g_aiming.load(std::memory_order_relaxed) &&
                        !g_aimEarly.load(std::memory_order_relaxed)) {
                        talking = true;
                        g_talkWideT = -1;
                        g_talkStartFov.store(fov / base, std::memory_order_relaxed);
                        g_talkStartDist.store(d, std::memory_order_relaxed);
                        g_talkStartT.store(tq, std::memory_order_relaxed);
                        g_talkCuts.store(0, std::memory_order_relaxed);
                        g_talkStarts.fetch_add(1, std::memory_order_relaxed);
                    }
                } else {
                    if (cutNow) g_talkCuts.fetch_add(1, std::memory_order_relaxed);
                    bool back = false;
                    if (base > 0 && fov > base * kTalkFovOut) {
                        const int ax = g_axis.load(std::memory_order_relaxed);
                        V3 hmT;
                        const V3 headW = BodyHeadModel(ch, hmT) ? ToWorld(m, hmT) : root + V3{0, 0, kLookHeight};
                        if (ax < 0) {
                            back = true;
                        } else {
                            const V3 toHead = headW - p, vw = Axis(quat, ax);
                            const float along = hc::Dot(toHead, vw);
                            back = along > kTalkBehindMin && along < kTalkBehindMax &&
                                   hc::Len(toHead - vw * along) < kTalkBehindSide;
                        }
                    }
                    if (!back) g_talkWideT = -1;
                    else if (g_talkWideT < 0) g_talkWideT = tq;
                    if (swimming || (back && (cutNow || tq - g_talkWideT >= kTalkEndHold))) {
                        talking = false;
                        g_talkEndFov.store(base > 0 ? fov / base : 0.0f, std::memory_order_relaxed);
                        g_talkLen.store(tq - g_talkStartT.load(std::memory_order_relaxed), std::memory_order_relaxed);
                        g_talkEnds.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                g_talking.store(talking, std::memory_order_relaxed);
            }
            // Fast sailing's lens (kSailLensBack)
            bool sailLens = g_sailLens.load(std::memory_order_relaxed);
            {
                const double tq = QpcNow();
                const int ax = g_axis.load(std::memory_order_relaxed);
                const float pitch = ax >= 0 ? std::asin(std::clamp(Axis(quat, ax).z, -1.0f, 1.0f)) * 57.29578f : 0.0f;
                if (sailNow) {
                    if (!sailLens) {
                        g_sailLensStartT = tq, g_sailPitchBefore = g_lastPitch, g_sailPitchLo = g_sailPitchHi = pitch;
                        g_sailD0.store(d, std::memory_order_relaxed);
                        LOG("fast sailing started (the game's camera setup, %.1f m out): not aiming, the usual lens kept "
                            "(the game's %.3f, usual %.3f); the game's view pitch %.0f degrees just before",
                            d, fov, base, g_lastPitch);
                    }
                    sailLens = true, g_sailLensT = tq;
                    g_sailPitchLo = std::min(g_sailPitchLo, pitch), g_sailPitchHi = std::max(g_sailPitchHi, pitch);
                } else if (sailLens && (tq - g_sailLensT >= kSailLensHoldS || fov >= base * kSailLensBack)) {
                    sailLens = false;
                    LOG("fast sailing over after %.1f s (the game's lens %.3f, usual %.3f, %.1f s after the setup's last "
                        "read): the game's view pitch %.0f to %.0f degrees meanwhile (%.0f before, %.0f now)",
                        g_sailLensT - g_sailLensStartT, fov, base, tq - g_sailLensT, g_sailPitchLo, g_sailPitchHi,
                        g_sailPitchBefore, pitch);
                }
                if (!sailLens) g_lastPitch = pitch;
                g_sailLens.store(sailLens, std::memory_order_relaxed);
            }
            const bool aiming = !swimming && !talking && !sailLens && fov < base * (1.0f - kAimFovDrop);
            if (aiming && fov < base * kArrowZoom) g_arrowZoomT.store(QpcNow(), std::memory_order_relaxed);
            if (!aiming && !swimming && !talking && !sailLens && dt > 0)
                base += (fov - base) * std::min(1.0f, dt / (fov > base ? kFovUpTau : kFovDownTau));
            g_fovBase.store(base, std::memory_order_relaxed);
            g_fov.store(fov, std::memory_order_relaxed);
            if (dt > 0) {
                const float cw = g_convW.load(std::memory_order_relaxed);
                const float target = aiming && g_aimGame.load(std::memory_order_relaxed) ? 0.0f : 1.0f;
                g_convW.store(cw + (target - cw) * std::min(1.0f, dt / kConvTau), std::memory_order_relaxed);
            }
            g_aiming.store(aiming, std::memory_order_relaxed);
            // (0.7.5 started this slide and the "views meet" fade on the right mouse button: a jump just before full
            // draw, and the head seen on letting go - back to the aiming mark, the user's choice for now.)
            const float wt = aiming ? g_aimShift.load(std::memory_order_relaxed) : 0.0f;
            if (dt > 0) g_aimW += (wt - g_aimW) * std::min(1.0f, dt / kAimTau);
            aimW = g_aimW;
        }
        // A cut (dialogue, cutscene): the game's camera jumps while the feet stay put
        if (g_haveGamePos && hc::Len(p - g_lastGamePos) > kCutJump && hc::Len(g_rootStep) < 0.3f &&
            !g_wroteGameCam.load(std::memory_order_relaxed)) {
            g_cuts.fetch_add(1, std::memory_order_relaxed);
            LOG("camera: cut (the game's camera jumped %.1f m): field of view %.3f (usual %.3f), %.1f m from the feet",
                hc::Len(p - g_lastGamePos), fov, g_fovBase.load(), d);
        }
        g_lastGamePos = p, g_haveGamePos = true;
        {
            const float camAt[3] = {p.x, p.y, p.z}, feet[3] = {root.x, root.y, root.z};
            dialoguelight::SetRefs(camAt, feet);
        }
        // The player's game states, for the log (the game's lookup needs this thread)
        if (const double tq = QpcNow(); g_statesT < 0 || tq - g_statesT >= kStateEveryS) {
            g_statesT = tq;
            uint64_t sm[2];
            const bool ok = gamestates::Read(ch, sm);
            g_states0.store(sm[0], std::memory_order_relaxed), g_states1.store(sm[1], std::memory_order_relaxed);
            g_statesOk.store(ok, std::memory_order_release);
        }
        // The check for the log (once per character): the third-person camera looks at about the character; how well
        // does kViewAxis point there, and which axis points there best? (Only logged: a still, close, low camera after
        // a crouched load fits a wrong axis better.)
        if (!g_axisChecked && d > 1.0f && d < 10.0f) {
            V3 dir = (root + V3{0, 0, kLookHeight}) - p;
            const float l = hc::Len(dir);
            if (l > 0.5f) {
                dir = dir * (1.0f / l);
                for (int c = 0; c < 12; ++c) g_acc[c] += hc::Dot(Axis(quat, c), dir);
                if (++g_accN >= kCalibSamples) {
                    int best = 0;
                    for (int c = 1; c < 12; ++c)
                        if (g_acc[c] > g_acc[best]) best = c;
                    g_axisScore.store(static_cast<float>(g_acc[kViewAxis] / g_accN));
                    g_axisFitScore.store(static_cast<float>(g_acc[best] / g_accN));
                    g_axisFit.store(best);
                    g_axisChecked = true;
                    for (double& a : g_acc) a = 0;
                    g_accN = 0;
                }
            }
        }
        if (haveHq) LearnHead(hq, vel);
        g_camBusy.clear(std::memory_order_release);
    }

    if (!g_headOn.load(std::memory_order_relaxed)) {
        headFrame.state = -1;
        return;
    }
    {
        const bool swim = g_swimming.load(std::memory_order_relaxed);  // (the diving camera sits 4-5 m away)
        const bool aimingAny =
            !swim && (g_aiming.load(std::memory_order_relaxed) || g_aimEarly.load(std::memory_order_relaxed));
        bool handed = g_handedBack.load(std::memory_order_relaxed);
        // 0.3.2: the game's own answer (camtarget.h): its camera follows the predator arrow. Handed to the game exactly
        // while it does; no distance, zoom or aiming test. The guess below only when the game's reader was not found.
        const int arrowNative = camtarget::ArrowFlying();
        // A far narrow-view camera that was not the arrow stays ours until it is back near or the narrow view ends
        bool notArrow = arrowNative < 0 && g_notArrow.load(std::memory_order_relaxed);
        if (notArrow && (!aimingAny || d < kRetakeDist)) notArrow = false;
        if (arrowNative < 0 && !handed && !notArrow && aimingAny && d > kHandBackDist) {
            // a takedown (the game's state 0x15) is never the arrow
            if (gamestates::Has(ch, gamestates::kTakedown) > 0 ||
                QpcNow() - g_arrowZoomT.load(std::memory_order_relaxed) >= kArrowZoomRecent) {
                notArrow = true;  // no predator aim view before it (an air assassination, a finisher): first person
                g_notArrows.fetch_add(1, std::memory_order_relaxed);
                g_notArrowDist.store(d, std::memory_order_relaxed);
                const float base = g_fovBase.load(std::memory_order_relaxed);
                g_notArrowFov.store(base > 0 ? g_fov.load(std::memory_order_relaxed) / base : 0.0f,
                                    std::memory_order_relaxed);
            }
        }
        if (notArrow && d > g_notArrowDist.load(std::memory_order_relaxed))
            g_notArrowDist.store(d, std::memory_order_relaxed);
        g_notArrow.store(notArrow, std::memory_order_relaxed);
        if (arrowNative >= 0 ? !handed && arrowNative == 1 : !handed && !notArrow && aimingAny && d > kHandBackDist) {
            handed = true;
            g_handNative.store(arrowNative >= 0, std::memory_order_relaxed);
            g_handBacks.fetch_add(1, std::memory_order_relaxed);
            g_handBackT.store(QpcNow(), std::memory_order_relaxed);
            g_handZoomAgo.store(QpcNow() - g_arrowZoomT.load(std::memory_order_relaxed), std::memory_order_relaxed);
            g_arrowR.store(g_aimMovedR.load(std::memory_order_relaxed), std::memory_order_relaxed);
            g_arrowU.store(g_aimMovedU.load(std::memory_order_relaxed), std::memory_order_relaxed);
        } else if (handed && (arrowNative >= 0 ? arrowNative == 0
                                               : swim || d < kRetakeDist || (!aimingAny && d < kHandBackDist) ||
                                                     QpcNow() - g_handBackT.load(std::memory_order_relaxed) > kHandBackMax)) {
            handed = false;
        }
        g_handedBack.store(handed, std::memory_order_relaxed);
        if (handed) {
            if (d > g_handBackDist.load(std::memory_order_relaxed)) g_handBackDist.store(d, std::memory_order_relaxed);
            g_wroteGameCam.store(false, std::memory_order_relaxed);
            ArrowView(pos, p, quat);  // the game's own view and field of view, moved ArrowSide / ArrowUp
            headFrame.state = -1;
            return;
        }
    }
    const bool talking = g_talking.load(std::memory_order_relaxed);
    if (talking) {
        g_talkFrames.fetch_add(1, std::memory_order_relaxed);
        if (!g_talkFirst.load(std::memory_order_relaxed)) {  // DialogueFirstPerson=0: the game's own shots
            headFrame.state = -1;
            return;
        }
    }
    const int axis = g_axis.load(std::memory_order_relaxed);
    V3 view;
    if (axis >= 0) {
        view = Axis(quat, axis);
    } else {  // not learnt yet: towards where the game's camera looks
        view = (root + V3{0, 0, kLookHeight}) - p;
        const float l = hc::Len(view);
        view = l > 0.3f ? view * (1.0f / l) : V3{m[4], m[5], m[6]};
    }

    V3 out, t;
    bool fromBone = false;
    // The head on the full-body skeleton first (found by the game's bone list), else the skeleton in use.
    V3 hm;
    TrackInfo ti;
    const bool fromBody = BodyHeadTrack(ch, hm, &ti);
    if (fromBody) {
        t = ToWorld(m, hm);
        fromBone = true;
        g_bodyFrames.fetch_add(1, std::memory_order_relaxed);
        if (!g_statBusy.test_and_set(std::memory_order_acquire)) {
            if (g_haveLastBodyHm) {
                const double j = hc::Len(hm - g_lastBodyHm);
                if (j > kBodyJump) ++g_bodyJumps;
                g_bodyJumpMax = std::max(g_bodyJumpMax, j);
                ++g_bodyJumpN;
            }
            g_lastBodyHm = hm, g_haveLastBodyHm = true;
            g_statBusy.clear(std::memory_order_release);
        }
    } else if (g_useBody.load(std::memory_order_relaxed)) {
        g_bodyMiss.fetch_add(1, std::memory_order_relaxed);
    }
    if (!fromBody && entry) {
        if (!bones::Position(entry, kind, t)) {
            g_lost.store(true);
        } else {
            if (g_boneModel.load(std::memory_order_relaxed)) t = ToWorld(m, t);
            if (!(hc::Len(t - root) < kMaxBoneDist)) {
                g_lost.store(true);
                g_lostCount.fetch_add(1, std::memory_order_relaxed);
            } else {
                fromBone = true;
            }
        }
    }
    if (fromBone) {
        const V3 l = DirToLocal(m, t - root);
        g_headLX.store(l.x, std::memory_order_relaxed), g_headLY.store(l.y, std::memory_order_relaxed);
        g_headLZ.store(l.z, std::memory_order_relaxed), g_haveHeadL.store(true, std::memory_order_release);
    }
    // The skeleton's head bone, when there is one: how far it is from the body head spot (stats)
    if (entry && fromBody) {
        V3 sk;
        if (bones::Position(entry, kind, sk)) {
            if (g_boneModel.load(std::memory_order_relaxed)) sk = ToWorld(m, sk);
            if (hc::Len(sk - root) < kMaxBoneDist && !g_statBusy.test_and_set(std::memory_order_acquire)) {
                const double dd = hc::Len(t - sk);
                g_cmpSum += dd, g_cmpMax = std::max(g_cmpMax, dd), ++g_cmpN;
                g_statBusy.clear(std::memory_order_release);
            }
        }
    }
    // High falls (FollowHeadInFalls, experimental): the view turns with the head, on top of the game's view: the
    // head's turn since 0x32 began (world), once it is a real turn (kFallFromDeg). The flip ends about where it began,
    // so letting go on landing (kFlipOutS) only takes back what is left of it.
    Q fallD{};
    float fallW = 0.0f;
    if (g_followFalls.load(std::memory_order_relaxed)) {
        const double tf = QpcNow();
        const bool fall = gamestates::Has(ch, gamestates::kHighFallLate) > 0;
        const bool canFollow = fromBody && ti.haveQ && !g_talking.load(std::memory_order_relaxed) &&
                               !g_aiming.load(std::memory_order_relaxed);
        const Q headW = canFollow ? Mul(MatQ(m), Norm(Q{ti.q[0], ti.q[1], ti.q[2], ti.q[3]})) : Q{};
        float w = 0.0f;
        if (fall && !g_fall.on && canFollow) {
            g_fall = FallFollow{};
            g_fall.on = true, g_fall.startT = tf, g_fall.ref = headW;
            g_fallsFollowed.fetch_add(1, std::memory_order_relaxed);
            LOG("high fall: the view follows the head's turns from here (the game's state 0x32)");
        } else if (g_fall.on && !fall) {
            g_fall.on = false, g_fall.endT = tf, g_fall.endW = g_fall.w;
            LOG("high fall over after %.2f s (%s): the head turned up to %.0f degrees, %.0f shown now (given back over %.2f s)",
                tf - g_fall.startT, gamestates::Has(ch, gamestates::kLanding) > 0 ? "landed" : "no longer falling", g_fall.maxDeg,
                AngleDeg(g_fall.delta) * g_fall.w, kFlipOutS);
        }
        if (g_fall.on) {
            if (canFollow) {
                g_fall.delta = Norm(Mul(headW, Conj(g_fall.ref)));
                g_fall.maxDeg = std::max(g_fall.maxDeg, AngleDeg(g_fall.delta));
                if (g_fall.maxDeg > g_fallMaxDeg.load(std::memory_order_relaxed)) g_fallMaxDeg.store(g_fall.maxDeg, std::memory_order_relaxed);
            }
            w = std::clamp((g_fall.maxDeg - kFallFromDeg) / (kFallFullDeg - kFallFromDeg), 0.0f, 1.0f);
            g_fall.w = w;
        } else if (g_fall.endT >= 0) {  // (the turn as it was when the fall ended: the landing roll is not followed)
            w = g_fall.endW * std::max(0.0f, 1.0f - static_cast<float>((tf - g_fall.endT) / kFlipOutS));
            if (w <= 0.0f) g_fall.endT = -1;
        }
        if (w > 0.0f) {
            fallW = w * w * (3.0f - 2.0f * w);
            fallD = Part(g_fall.delta, fallW);
            g_fallFrames.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // Dialogues in first person: the view looks where the head looks (its front, learnt while playing), smoothed;
    // afterwards it goes back to the game's view over kTalkBlend s. Not learnt yet: the body's front.
    float talkW = 0.0f, playQ[4] = {0, 0, 0, 1};
    bool havePlayQ = false;
    {
        constexpr int layout = 0;  // the game's bones are x,y,z,w
        const double tn = QpcNow();
        while (g_smoothBusy.test_and_set(std::memory_order_acquire)) {
        }
        SmoothState& st = g_ss;
        // Learning, all the time on land (not aiming, swimming or talking): the body's front seen from the head bone.
        // (Only its left / right is used: learnt standing still it came out the same as learnt running, 3rd game test.)
        if (fromBody && ti.haveQ && !talking && st.talkW <= 0 && !g_aiming.load(std::memory_order_relaxed) &&
            !g_swimming.load(std::memory_order_relaxed)) {
            const V3 f = Rot(ti.q, layout, V3{0, 1, 0}, true);
            g_talkAcc[0] += f.x, g_talkAcc[1] += f.y, g_talkAcc[2] += f.z;
            if (++g_talkAccN % kTalkLearnN == 0) {
                const double ax = g_talkAcc[0] / g_talkAccN, ay = g_talkAcc[1] / g_talkAccN, az = g_talkAcc[2] / g_talkAccN;
                const double l = std::sqrt(ax * ax + ay * ay + az * az);
                g_talkFrontSteady.store(static_cast<float>(l), std::memory_order_relaxed);
                if (l >= kTalkLearnMin) {
                    g_talkFrontX.store(static_cast<float>(ax / l), std::memory_order_relaxed);
                    g_talkFrontY.store(static_cast<float>(ay / l), std::memory_order_relaxed);
                    g_talkFrontZ.store(static_cast<float>(az / l), std::memory_order_relaxed);
                    g_talkFrontOk.store(true, std::memory_order_release);
                }
            }
        }
        const float dt = st.talkT > 0 ? static_cast<float>(std::min(0.1, tn - st.talkT)) : 0.0f;
        st.talkT = tn;
        if (talking) {
            const bool learnt = g_talkFrontOk.load(std::memory_order_acquire);
            const V3 front{g_talkFrontX.load(std::memory_order_relaxed), g_talkFrontY.load(std::memory_order_relaxed),
                           g_talkFrontZ.load(std::memory_order_relaxed)};
            V3 body{m[4], m[5], 0};  // the body's front, level
            const float bl = hc::Len(body);
            body = bl > 0.1f ? body * (1.0f / bl) : V3{0, 1, 0};
            V3 want = fromBody && ti.haveQ && learnt ? DirToWorld(m, Rot(ti.q, layout, front, false)) : body;
            const float wl = hc::Len(want);
            want = wl > 0.1f ? want * (1.0f / wl) : body;
            // at most kTalkMaxYaw left / right of the body's front, and level: the game's dialogue poses tilt the head
            // up (game tests 2 and 3: +22 and +18 degrees, learnt running or standing still; the player turned 29 down
            // with the mouse). Its tilt is only logged.
            const float headUp = std::asin(std::clamp(want.z, -1.0f, 1.0f));
            const float pz = 0.0f;
            float yaw = std::atan2(body.x * want.y - body.y * want.x, body.x * want.x + body.y * want.y);
            if (std::sqrt(want.x * want.x + want.y * want.y) < 0.1f) yaw = 0;
            yaw = std::clamp(yaw, -kTalkMaxYaw / 57.29578f, kTalkMaxYaw / 57.29578f);
            const float cy = std::cos(yaw), sy = std::sin(yaw), hz = std::sqrt(1.0f - pz * pz);
            want = V3{(body.x * cy - body.y * sy) * hz, (body.x * sy + body.y * cy) * hz, pz};
            if (st.talkW <= 0) {
                g_talkYawSum = g_talkPitchSum = 0, g_talkYawMin = 1e9, g_talkYawMax = -1e9, g_talkViewN = 0;
                st.lookYaw = st.lookPitch = 0;
            }
            g_talkDrawnT.store(tn, std::memory_order_relaxed);
            const double yd = yaw * 57.29578, pd = headUp * 57.29578;
            g_talkYawSum += yd, g_talkPitchSum += pd, ++g_talkViewN;
            g_talkYawMin = std::min(g_talkYawMin, yd), g_talkYawMax = std::max(g_talkYawMax, yd);
            g_talkYawAvg.store(static_cast<float>(g_talkYawSum / g_talkViewN), std::memory_order_relaxed);
            g_talkPitchAvg.store(static_cast<float>(g_talkPitchSum / g_talkViewN), std::memory_order_relaxed);
            g_talkYawLo.store(static_cast<float>(g_talkYawMin), std::memory_order_relaxed);
            g_talkYawHi.store(static_cast<float>(g_talkYawMax), std::memory_order_relaxed);
            if (!st.haveTalkDir) st.talkDir = st.talkOut = view, st.haveTalkDir = true;
            V3 nd = st.talkDir + (want - st.talkDir) * (dt > 0 ? std::min(1.0f, dt / kTalkTau) : 0.0f);
            const float nl = hc::Len(nd);
            st.talkDir = nl > 0.1f ? nd * (1.0f / nl) : want;
            // The mouse's turn (DialogueLookKey held), on top of the head's (not smoothed: it follows the hand)
            if (g_lookOn.load(std::memory_order_relaxed)) {
                long mx = 0, my = 0;
                if (input::TakeMovement(mx, my)) g_lookMoveSeen.store(true, std::memory_order_relaxed);
                g_lookCounts.fetch_add(std::labs(mx) + std::labs(my), std::memory_order_relaxed);
                st.lookYaw -= static_cast<float>(mx) * kTalkLookDeg / 57.29578f;
                st.lookPitch -= static_cast<float>(my) * kTalkLookDeg / 57.29578f;
            }
            {
                const float y0 = std::atan2(st.talkDir.y, st.talkDir.x);
                const float p0 = std::asin(std::clamp(st.talkDir.z, -1.0f, 1.0f));
                const float rel = std::remainder(y0 - std::atan2(body.y, body.x), 6.2831853f);
                const float my = kTalkLookMaxYaw / 57.29578f, mp = kTalkLookMaxPitch / 57.29578f;
                st.lookYaw = std::clamp(st.lookYaw, -my - rel, my - rel);
                st.lookPitch = std::clamp(st.lookPitch, -mp - p0, mp - p0);
                const float yy = y0 + st.lookYaw, pp = p0 + st.lookPitch;
                st.talkOut = V3{std::cos(pp) * std::cos(yy), std::cos(pp) * std::sin(yy), std::sin(pp)};
                g_lookYawNow.store(st.lookYaw * 57.29578f, std::memory_order_relaxed);
                g_lookPitchNow.store(st.lookPitch * 57.29578f, std::memory_order_relaxed);
            }
            st.talkW = 1.0f;
        } else if (st.talkW > 0) {
            st.talkW = dt > 0 ? std::max(0.0f, st.talkW - dt / kTalkBlend) : 0.0f;
        } else {
            st.talkDir = st.talkOut = view, st.haveTalkDir = true;
            for (int k = 0; k < 4; ++k) st.playQ[k] = quat[k];
            st.havePlayQ = true;
        }
        talkW = st.talkW;
        havePlayQ = st.havePlayQ;
        for (int k = 0; k < 4; ++k) playQ[k] = st.playQ[k];
        if (talkW > 0) {
            const float w = talkW * talkW * (3.0f - 2.0f * talkW);
            const V3 mix = view * (1.0f - w) + st.talkOut * w;
            const float ml = hc::Len(mix);
            if (ml > 0.1f) view = mix * (1.0f / ml);
        }
        g_smoothBusy.clear(std::memory_order_release);
    }
    {
        if (fromBone) {
            const float lookW = std::clamp((view.z - kSwimLookNone) / (kSwimLookFrom - kSwimLookNone), 0.0f, 1.0f);
            const float fw = fwdNow, upm = g_up.load(std::memory_order_relaxed) + swimUpNow * lookW;
            V3 head = t + step * g_lead.load(std::memory_order_relaxed);
            // SteadyTurns: the head's level offset from the feet, turned from the body's front to the view's
            if (const V3 lv{view.x, view.y, 0}; hc::Len(lv) > kSteadyMinView)
                g_steadyViewYaw = std::atan2(lv.y, lv.x), g_steadyHaveYaw = true;
            const V3 bodyFront{m[4], m[5], 0};
            {
                // -1 = can't ask: as before 0.3.1 test 13 (always on)
                const int free = gamestates::Has(ch, gamestates::kFreeMove);
                const bool climbing = gamestates::Has(ch, gamestates::kClimbing) > 0 || gamestates::Has(ch, gamestates::kLedgeMove) > 0;
                const bool takedown = free == 0 && gamestates::Has(ch, gamestates::kTakedown) > 0;
                const bool airborne = free == 0 && (gamestates::Has(ch, gamestates::kInAir) > 0 ||
                                                    gamestates::Has(ch, gamestates::kLanding) > 0);
                const double tq = QpcNow();
                const float sdt = g_steadyT > 0 ? static_cast<float>(std::min(0.1, tq - g_steadyT)) : 0.0f;
                g_steadyT = tq;
                if (free != 0) g_steadyOffSince = -1.0;
                else if (g_steadyOffSince < 0) g_steadyOffSince = tq;
                const bool shortHop = airborne && !climbing && tq - g_steadyOffSince < kSteadyOffFootS;
                const float want = !climbing && (free != 0 || shortHop) ? 1.0f : 0.0f;
                g_steadyW += std::clamp(want - g_steadyW, -sdt / kSteadyBlendS, sdt / kSteadyBlendS);
                if (want == 0.0f) g_steadyOffFoot.fetch_add(1, std::memory_order_relaxed);
                if (climbing) g_steadyClimb.fetch_add(1, std::memory_order_relaxed);
                else if (takedown) g_steadyTakedown.fetch_add(1, std::memory_order_relaxed);
                else if (shortHop) g_steadyKeptAir.fetch_add(1, std::memory_order_relaxed);
            }
            if (g_steady.load(std::memory_order_relaxed) && g_steadyHaveYaw && talkW <= 0 && g_steadyW > 0.0f &&
                !g_swimming.load(std::memory_order_relaxed) && hc::Len(bodyFront) > 0.1f) {
                float a = g_steadyViewYaw - std::atan2(bodyFront.y, bodyFront.x);
                // looking down at the body: less of it (kSteadyDownFrom / kSteadyDownTo)
                float downW = std::clamp((view.z - kSteadyDownTo) / (kSteadyDownFrom - kSteadyDownTo), 0.0f, 1.0f);
                downW = downW * downW * (3.0f - 2.0f * downW);
                if (downW < 1.0f) g_steadyLookDown.fetch_add(1, std::memory_order_relaxed);
                a = std::remainder(a, 6.2831853f) * g_steadyW * downW;  // (the short way round, then the weights)
                const float c = std::cos(a), sn = std::sin(a);
                const V3 off = head - root;
                const V3 turned{off.x * c - off.y * sn, off.x * sn + off.y * c, off.z};
                const float shift = hc::Len(turned - off);
                if (shift > g_steadyShiftMax.load(std::memory_order_relaxed)) g_steadyShiftMax.store(shift, std::memory_order_relaxed);
                if (shift > 0.01f) g_steadyFrames.fetch_add(1, std::memory_order_relaxed);
                head = root + turned;
            }
            const float sl = hc::Len(V3{step.x, step.y, 0});
            if (sl > 0.01f && !g_statBusy.test_and_set(std::memory_order_acquire)) {
                // is the head late? its lead over the feet along their movement, by speed
                const int b = sl < 0.06f ? 0 : sl < 0.12f ? 1 : 2;
                g_lagSum[b] += hc::Dot(t - root, V3{step.x, step.y, 0} * (1.0f / sl));
                g_lagStep[b] += sl;
                ++g_lagN[b];
                g_statBusy.clear(std::memory_order_release);
            }
            const int hf = g_headFwd.load(std::memory_order_relaxed), hu = g_headUp.load(std::memory_order_relaxed);
            if (!fromBody && g_follow.load(std::memory_order_relaxed) && haveHq && hf >= 0 && hu >= 0)
                out = head + Axis(hq, hf) * fw + Axis(hq, hu) * upm;
            else out = head + view * fw + V3{0, 0, upm};
            const V3 local = DirToLocal(m, out - root);
            g_localX.store(local.x, std::memory_order_relaxed);
            g_localY.store(local.y, std::memory_order_relaxed);
            g_localZ.store(local.z, std::memory_order_relaxed);
            g_haveLocal.store(true, std::memory_order_release);
        }
    }
    if (!fromBone) {  // searching for the new skeleton (new equipment): hold the last spot on the body
        if (!g_haveLocal.load(std::memory_order_acquire)) return;
        out = root + DirToWorld(m, V3{g_localX.load(), g_localY.load(), g_localZ.load()});
        g_held.fetch_add(1, std::memory_order_relaxed);
    }
    // Aiming: the camera holds still relative to the feet (0.7.1 test: "it still does a sudden small jump": the aiming
    // stance moves the head 3-7 cm, and the game's zoom - how aiming is noticed - is half done before it is noticed).
    // The hold starts the moment the aim button goes down (right mouse button; a gamepad from when aiming is noticed),
    // stays while aiming and lets go smoothly over AimSmooth seconds. Arrows still start from it (the game's camera is
    // put on it). The forward offset keeps following the view.
    const V3 liveRel = out - root;
    {
        const bool button = (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
        const bool aimingNow = g_aiming.load(std::memory_order_relaxed);
        const float fovNow = g_fov.load(std::memory_order_relaxed), usual = g_fovBase.load(std::memory_order_relaxed);
        const V3 hvNow = liveRel - view * fwdNow;
        LARGE_INTEGER qc, qf;
        QueryPerformanceCounter(&qc);
        QueryPerformanceFrequency(&qf);
        const double tn = static_cast<double>(qc.QuadPart) / qf.QuadPart;
        const bool holdOn = g_aimHold.load(std::memory_order_relaxed);
        while (g_smoothBusy.test_and_set(std::memory_order_acquire)) {
        }
        SmoothState& st = g_ss;
        bool early = st.early;
        if (g_swimming.load(std::memory_order_relaxed) || talking || g_sailLens.load(std::memory_order_relaxed))
            early = false;  // (diving, dialogue lenses, fast sailing's lens)
        else if (usual > 0 && fovNow > 0) early = early ? fovNow < usual * kEarlyOff : fovNow < usual * kEarlyOn;
        const bool event = button != st.button || early != st.early || aimingNow != st.aimingSeen;
        st.button = button, st.early = early, st.aimingSeen = aimingNow;
        g_aimEarly.store(early, std::memory_order_relaxed);
        if (cam != st.cam) st.cam = cam, st.active = false, st.haveShown = false;  // another camera object: afresh
        if (event) st.eventT = tn;
        if (event && holdOn) {  // from where the camera is shown now: no jump, also in the middle of a glide
            st.hv = st.haveShown ? st.shownHv : hvNow;
            st.holdT = tn, st.active = true;
        }
        if (!holdOn) st.active = false;
        V3 hv = hvNow;
        if (st.active) {
            const double since = tn - st.holdT;
            float held = 1.0f;
            if (since >= kHoldTime) {
                const float tt = g_aimSmooth.load(std::memory_order_relaxed);
                const float x = tt > 0.001f ? static_cast<float>((since - kHoldTime) / tt) : 1.0f;
                held = x >= 1.0f ? 0.0f : 1.0f - x * x * (3.0f - 2.0f * x);
            }
            if (held <= 0) st.active = false;
            else hv = st.hv + (hvNow - st.hv) * (1.0f - held);
            // Never behind the head (level, along the view) nor above it: from there the head and body are seen
            V3 lv{view.x, view.y, 0};
            const float ll = hc::Len(lv);
            V3 off = hv - hvNow;
            bool clamped = false;
            if (ll > 0.2f) {
                lv = lv * (1.0f / ll);
                if (const float a = hc::Dot(off, lv); a < 0) off = off - lv * a, clamped = true;
            }
            if (off.z > kHoldMaxAbove) off.z = kHoldMaxAbove, clamped = true;
            if (clamped) hv = hvNow + off, g_holdClamped.fetch_add(1, std::memory_order_relaxed);
        }
        st.shownHv = hv, st.haveShown = true;
        g_smoothBusy.clear(std::memory_order_release);
        out = root + hv + view * fwdNow;
    }
    // Steps and stairs: the height follows the head over StepSmooth s, never more than 4 cm above / 10 cm below it
    if (const float tau = g_stepSmooth.load(std::memory_order_relaxed);
        tau > 0.001f && !g_swimming.load(std::memory_order_relaxed)) {  // (no steps in the water)
        LARGE_INTEGER qc, qf;
        QueryPerformanceCounter(&qc);
        QueryPerformanceFrequency(&qf);
        const double tn = static_cast<double>(qc.QuadPart) / qf.QuadPart;
        while (g_smoothBusy.test_and_set(std::memory_order_acquire)) {
        }
        SmoothState& st = g_ss;
        const double gap = tn - st.stepT;
        if (!st.haveStep || cam != st.stepCam || gap > kStepGap || gap < 0 || std::fabs(out.z - st.stepZ) > kStepSnap) {
            st.stepZ = out.z;
        } else {
            st.stepZ += (out.z - st.stepZ) * (1.0f - std::exp(-static_cast<float>(gap) / tau));
            st.stepZ = std::clamp(st.stepZ, out.z - kStepBelow, out.z + kStepAbove);
        }
        st.haveStep = true, st.stepCam = cam, st.stepT = tn;
        const float z = st.stepZ;
        g_smoothBusy.clear(std::memory_order_release);
        if (const float lag = std::fabs(z - out.z); lag > g_stepLagMax.load(std::memory_order_relaxed))
            g_stepLagMax.store(lag, std::memory_order_relaxed);
        out.z = z;
    }
    // Side: to the right of the view (right = view x up)
    V3 right = hc::Cross(view, V3{0, 0, 1});
    const float rl = hc::Len(right);
    right = rl > 0.1f ? right * (1.0f / rl) : V3{m[0], m[1], m[2]};
    out = out + right * g_side.load(std::memory_order_relaxed);
    // Where the game's camera sits relative to the head camera (stats), and the slide onto its aim line while aiming
    const V3 rel = p - out;
    const V3 upv = hc::Cross(right, view);
    if (!g_statBusy.test_and_set(std::memory_order_acquire)) {
        const bool aiming = g_aiming.load(std::memory_order_relaxed);
        double* sum = aiming ? g_offAimSum : g_offSum;
        sum[0] += hc::Dot(rel, right), sum[1] += hc::Dot(rel, upv), sum[2] += -hc::Dot(rel, view);
        ++(aiming ? g_offAimN : g_offN);
        g_statBusy.clear(std::memory_order_release);
    }
    if (aimW > 0.001f) {
        const V3 onLine = p + view * hc::Dot(out - p, view);  // the nearest point of the game's aim line
        out = out + (onLine - out) * aimW;
    }
    // The first 0.4 s after aiming starts / stops: how the head itself moved (logged)
    {
        LARGE_INTEGER qc, qf;
        QueryPerformanceCounter(&qc);
        QueryPerformanceFrequency(&qf);
        const double tn = static_cast<double>(qc.QuadPart) / qf.QuadPart;
        const bool aimingNow = g_aimEarly.load(std::memory_order_relaxed);  // from the zoom's start
        while (g_smoothBusy.test_and_set(std::memory_order_acquire)) {
        }
        SmoothState& st = g_ss;
        if (aimingNow != st.aiming) st.aiming = aimingNow, st.changeT = tn, st.diagStep = 0;
        if (st.diagStep >= 0) {
            static const double kAt[4] = {0.0, 0.1, 0.2, 0.4};
            if (tn - st.changeT >= kAt[st.diagStep]) {
                if (st.diagStep == 0) st.diag0 = liveRel;
                const V3 dv = liveRel - st.diag0;
                g_aimDiag[st.diagStep][0].store(hc::Dot(dv, right)), g_aimDiag[st.diagStep][1].store(hc::Dot(dv, upv));
                g_aimDiag[st.diagStep][2].store(hc::Dot(dv, view)), g_aimDiag[st.diagStep][3].store(g_fov.load());
                g_aimDiag[st.diagStep][4].store(std::atan2(view.y, view.x) * 57.29578f);
                g_aimDiag[st.diagStep][5].store(std::asin(std::clamp(view.z, -1.0f, 1.0f)) * 57.29578f);
                if (++st.diagStep == 4) st.diagStep = -1, g_aimDiagReady.store(aimingNow ? 1 : 2);
            }
        }
        g_smoothBusy.clear(std::memory_order_release);
    }
    if (g_aiming.load(std::memory_order_relaxed)) g_aimFrames.fetch_add(1, std::memory_order_relaxed);
    // Aiming: the game shoots along its own camera's line. Put its camera (the source position at +0x60 of this
    // object, which this copy is drawing) on the head camera's spot, so that line starts where the player looks from.
    // Only the gameplay camera object, and only if +0x60 really is what is being copied.
    bool wroteGame = false;
    if (g_aiming.load(std::memory_order_relaxed) && g_aimGame.load(std::memory_order_relaxed)) {
        float src[3];
        if ((g_standIn || hc::ReadPtr(cam) == hc::ExeBase() + kGameCamVtable) && hc::Read(cam + 0x60, src, sizeof src) &&
            std::fabs(src[0] - p.x) < 1e-3f && std::fabs(src[1] - p.y) < 1e-3f && std::fabs(src[2] - p.z) < 1e-3f) {
            float* dst = reinterpret_cast<float*>(cam + 0x60);
            // On the line of view, AimBack behind the eyes - or in front when clearly looking up: then "behind" goes
            // down towards the back and the game faded the bow out (0.6.0 test). Level, "in front" would sit by the bow.
            float back = g_aimBack.load(std::memory_order_relaxed);
            const bool useAhead = view.z > kAimCamUpZ;
            const float dir = useAhead ? 1.0f : -1.0f;
            if (!g_trackBusy.test_and_set(std::memory_order_acquire)) {
                // Further along the line until clear of every bone of the body (the table read this frame)
                for (;;) {
                    const V3 gl = DirToLocal(m, out + view * (dir * back) - root);
                    float near2 = 1e9f;
                    for (int i = 0; i < kBodyMaxBones; ++i)
                        if (g_tab.ok[i]) {
                            const V3 dv = g_tab.p[i] - gl;
                            near2 = std::min(near2, hc::Dot(dv, dv));
                        }
                    if (near2 >= kAimCamClear * kAimCamClear || back + kAimCamStep > kAimCamMax + 1e-4f) break;
                    back += kAimCamStep;
                }
                g_trackBusy.clear(std::memory_order_release);
                if (back > g_aimBack.load(std::memory_order_relaxed) + 1e-3f) g_aimCamFar.fetch_add(1, std::memory_order_relaxed);
                g_aimCamDistSum.store(g_aimCamDistSum.load(std::memory_order_relaxed) + back, std::memory_order_relaxed);
                g_aimCamN.fetch_add(1, std::memory_order_relaxed);
            }
            const V3 g = out + view * (dir * back);
            (useAhead ? g_aimCamFront : g_aimCamBack).fetch_add(1, std::memory_order_relaxed);
            dst[0] = g.x, dst[1] = g.y, dst[2] = g.z;
            wroteGame = true;
            {
                const V3 moved = g - p;
                g_aimMovedR.store(hc::Dot(moved, right), std::memory_order_relaxed);
                g_aimMovedU.store(hc::Dot(moved, upv), std::memory_order_relaxed);
                g_aimMovedT.store(QpcNow(), std::memory_order_relaxed);
            }
            g_gameCamWrites.fetch_add(1, std::memory_order_relaxed);
        } else {
            g_gameCamMismatch.store(true, std::memory_order_relaxed);
        }
    }
    g_wroteGameCam.store(wroteGame, std::memory_order_relaxed);

    // Aim: the game shoots along its own (third-person) view. Turn the head camera's view so the two meet AimDistance
    // metres ahead, so the crosshair is right at that distance (and close to right around it).
    // Dialogues: the rotation drawn turns the last gameplay rotation onto our view (the dialogue camera's own can be
    // tilted); blending back, the game's own rotation
    if (talkW > 0.001f && axis >= 0) {
        const int layout = axis / 6;
        float from[4];
        for (int k = 0; k < 4; ++k) from[k] = talking && havePlayQ ? playQ[k] : quat[k];
        Q r;
        if (Arc(Axis(from, axis), view, r)) {
            Q q = Mul(r, ReadQ(from, layout));
            const float ql = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
            if (ql > 0.5f) WriteQ(quat, layout, Q{q.x / ql, q.y / ql, q.z / ql, q.w / ql});
        }
    }
    const float aim = g_aim.load(std::memory_order_relaxed);
    // (fast sailing: faded out as the game's camera goes out, kSailMeetSpan; none at all while it is far)
    float convW = fastSail ? 0.0f : g_convW.load(std::memory_order_relaxed) * (1.0f - talkW);
    if (g_sailLens.load(std::memory_order_relaxed))
        convW *= std::clamp((g_sailD0.load(std::memory_order_relaxed) + kSailMeetSpan - d) / kSailMeetSpan, 0.0f, 1.0f);
    // (0.7.1 test: it was dropped the first aiming frame - a sudden ~0.8 degree turn - now it fades out with convW)
    if (aim > 0.5f && axis >= 0 && convW > 0.001f) {
        V3 want = (p + view * aim) - out;
        const float l = hc::Len(want);
        Q r;
        if (l > 0.5f && Arc(view, want * (1.0f / l), r)) {
            if (convW < 0.999f) {  // only part of the turn (fading in / out around aiming)
                r = {r.x * convW, r.y * convW, r.z * convW, 1.0f - convW + r.w * convW};
                const float nl = std::sqrt(r.x * r.x + r.y * r.y + r.z * r.z + r.w * r.w);
                r = {r.x / nl, r.y / nl, r.z / nl, r.w / nl};
            }
            const int layout = axis / 6;
            Q q = Mul(r, ReadQ(quat, layout));
            const float ql = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
            if (ql > 0.5f) {
                q = {q.x / ql, q.y / ql, q.z / ql, q.w / ql};
                WriteQ(quat, layout, q);
                g_aimed.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    // Aiming starts / stops: the game turns its own camera (0.7.3 test: still a jump with the zoom held fixed; FovTest
    // 2, which upset the game's aiming camera, made it smooth but moved where arrows went). For a moment after each
    // change the drawn view follows that turn smoothly (AimTurnSmooth s); the rest of the time, exactly.
    if (axis >= 0) {
        const int layout = axis / 6;
        const Q target = ReadQ(quat, layout);
        const float tau = g_aimTurn.load(std::memory_order_relaxed);
        LARGE_INTEGER qc, qf;
        QueryPerformanceCounter(&qc);
        QueryPerformanceFrequency(&qf);
        const double tn = static_cast<double>(qc.QuadPart) / qf.QuadPart;
        while (g_smoothBusy.test_and_set(std::memory_order_acquire)) {
        }
        SmoothState& st = g_ss;
        const double since = tn - st.eventT;
        float te = 0;
        if (tau > 0.001f && since < kTurnWindow) te = tau;
        else if (tau > 0.001f && since < kTurnWindow + kTurnFade)
            te = tau * static_cast<float>(1.0 - (since - kTurnWindow) / kTurnFade);
        const float dt = st.lastQT > 0 ? static_cast<float>(std::min(0.1, tn - st.lastQT)) : 0.0f;
        st.lastQT = tn;
        Q shown = target;
        if (st.haveQ && st.qCam == cam && te > 0.001f && dt > 0) {
            Q a{st.q[0], st.q[1], st.q[2], st.q[3]};
            if (a.x * target.x + a.y * target.y + a.z * target.z + a.w * target.w < 0) a = {-a.x, -a.y, -a.z, -a.w};
            const float k = std::min(1.0f, dt / te);
            const Q mix{a.x + (target.x - a.x) * k, a.y + (target.y - a.y) * k, a.z + (target.z - a.z) * k,
                        a.w + (target.w - a.w) * k};
            const float ml = std::sqrt(mix.x * mix.x + mix.y * mix.y + mix.z * mix.z + mix.w * mix.w);
            if (ml > 0.5f) shown = {mix.x / ml, mix.y / ml, mix.z / ml, mix.w / ml};
            g_turnSmoothed.fetch_add(1, std::memory_order_relaxed);
        }
        st.q[0] = shown.x, st.q[1] = shown.y, st.q[2] = shown.z, st.q[3] = shown.w;
        st.haveQ = true, st.qCam = cam;
        g_smoothBusy.clear(std::memory_order_release);
        // a high fall: the head's turn on top (world), never in a dialogue's view
        WriteQ(quat, layout, fallW > 0.001f && talkW <= 0.001f ? Norm(Mul(fallD, shown)) : shown);
    }
    pos[0] = out.x, pos[1] = out.y, pos[2] = out.z;
    g_overrides.fetch_add(1, std::memory_order_relaxed);
    nearfade::SetEye(out.x, out.y, out.z);  // (the scenery's fade is changed only around this spot, while it is fresh)
    g_fpDrawnT.store(QpcNow(), std::memory_order_relaxed);
    headFrame.state = 1;
    // The field of view drawn: AimZoom of the game's aiming zoom (below the usual value), eased over ZoomSmooth s.
    if (fovOut && *fovOut > 0.05f && *fovOut < 3.5f) {
        const float usual = g_fovBase.load(std::memory_order_relaxed), keep = g_aimZoom.load(std::memory_order_relaxed);
        float want = *fovOut;
        if (talking && usual > 0) want = usual;  // dialogues: the usual view, not the dialogue camera's lens
        else if (g_sailLens.load(std::memory_order_relaxed) && usual > 0)  // fast sailing: not its far view's narrower lens
            want = std::max(want, usual);
        else if (usual > 0 && want < usual && !g_swimming.load(std::memory_order_relaxed))  // (diving: the game's own)
            want = usual + (want - usual) * keep;
        // Our field of view instead of the game's: the game's value already carries its own FOVScale
        if (const float gs = g_gameFovScale.load(std::memory_order_relaxed); gs > 0.1f)
            want = std::min(want * g_fovScale.load(std::memory_order_relaxed) / gs, kMaxDrawnFov);
        const float tau = g_zoomSmooth.load(std::memory_order_relaxed);
        while (g_smoothBusy.test_and_set(std::memory_order_acquire)) {
        }
        LARGE_INTEGER qc, qf;
        QueryPerformanceCounter(&qc);
        QueryPerformanceFrequency(&qf);
        const double tn = static_cast<double>(qc.QuadPart) / qf.QuadPart;
        const float fdt = g_ss.lastFovT > 0 ? static_cast<float>(std::min(0.1, tn - g_ss.lastFovT)) : 0.0f;
        g_ss.lastFovT = tn;
        if (cam != g_ss.fovCam) g_ss.fovCam = cam, g_ss.haveFov = false;  // another camera: start from its own value
        if (!g_ss.haveFov || tau <= 0.001f || fdt <= 0) g_ss.fov = want;
        else g_ss.fov += (want - g_ss.fov) * std::min(1.0f, fdt / tau);
        g_ss.haveFov = true;
        *fovOut = g_ss.fov;
        g_smoothBusy.clear(std::memory_order_release);
    }
}

// ---- worker thread state ----
std::vector<bones::Run> g_runs;
int g_run = -1, g_bone = -1;
// The skeleton the camera prefers (PreferBones= in the ini). 0 bones = none.
int g_prefCount = 12, g_prefKind = bones::QuatPos;
bool g_prefModel = false, g_prefFromKey = false;
bool g_usingPreferred = false;
int g_headRunKind = -1, g_headRunCount = -1;  // the skeleton the head axes were learnt on
std::mutex g_infoLock;
std::vector<std::string> g_info;
ULONGLONG g_testPickAt = 0;  // [Test] PickAfter=<s>: PageUp on the full-body skeleton (stand-in)
int g_testPickLeft = 0;       // [Test] PickPresses=<n> (default 1), 0.5 s apart

std::string g_note;          // a short message in the middle of the screen (test key), until g_noteUntil
ULONGLONG g_noteUntil = 0;
constexpr ULONGLONG kNoteMs = 2500;
void ShowNote(const char* text) {
    std::lock_guard<std::mutex> l(g_infoLock);
    g_note = text;
    g_noteUntil = GetTickCount64() + kNoteMs;
}
void SetInfo(std::vector<std::string> lines) {
    std::lock_guard<std::mutex> l(g_infoLock);
    g_info = std::move(lines);
}

bool BoneWorld(V3& out) {
    const uintptr_t ch = g_char.load(), entry = g_boneEntry.load();
    alignas(16) float m[16];
    if (!ch || !entry || !hc::CharacterMatrix(ch, m) || !bones::Position(entry, g_boneKind.load(), out)) return false;
    if (g_boneModel.load()) out = ToWorld(m, out);
    return true;
}
float BoneHeight() {
    const uintptr_t ch = g_char.load();
    alignas(16) float m[16];
    V3 b;
    if (!ch || !hc::CharacterMatrix(ch, m) || !BoneWorld(b)) return -99.0f;
    return b.z - m[14];
}

// Height above the feet of bone i of a run, now.
bool RunBoneHeight(const bones::Run& r, int i, float& z) {
    V3 t;
    if (!bones::Position(r.addr + static_cast<uintptr_t>(i) * bones::Stride(r.kind), r.kind, t)) return false;
    alignas(16) float m[16];
    if (!hc::CharacterMatrix(g_char.load(), m)) return false;
    if (r.model) t = ToWorld(m, t);
    z = t.z - m[14];
    return true;
}
int HighestBone(const bones::Run& r, float* topOut = nullptr) {
    int best = 0;
    float top = -1e9f;
    for (int i = 0; i < r.count; ++i) {
        float z;
        if (RunBoneHeight(r, i, z) && z > top) top = z, best = i;
    }
    if (topOut) *topOut = top;
    return best;
}

void UseBone(int index, const char* why) {
    if (g_run < 0 || g_run >= static_cast<int>(g_runs.size())) return;
    const bones::Run& r = g_runs[g_run];
    index = std::clamp(index, 0, r.count - 1);
    g_bone = index;
    g_boneEntry.store(0);
    if (r.kind != g_headRunKind || r.count != g_headRunCount) {  // another kind of skeleton: learn the head again
        g_headRunKind = r.kind, g_headRunCount = r.count;
        g_headFwd.store(-1), g_headUp.store(-1);
        g_headReset.store(true);
    }
    g_boneKind.store(r.kind);
    g_boneModel.store(r.model);
    g_boneEntry.store(r.addr + static_cast<uintptr_t>(index) * bones::Stride(r.kind), std::memory_order_release);
    LOG("bone %d of %d (%s, %s): height %.2f m above the feet (%s)", index, r.count, bones::KindName(r.kind),
        r.model ? "model" : "world", BoneHeight(), why);
}

bool IsPreferred(const bones::Run& r) {
    return g_prefCount > 0 && r.count == g_prefCount && r.kind == g_prefKind && r.model == g_prefModel;
}
bool AtHeadHeight(const bones::Run& r) {
    float top;
    HighestBone(r, &top);
    return top >= kHeadMinTop && top <= kHeadMaxTop;
}

// The skeleton the camera uses. Its highest bone must be at head height (1.25..2.1 m above the feet). The preferred
// one first (the 12 x quaternion+position world-space array, highest bone 1.70 m, was the right one in the 2026-12-05
// tests; the 20-bone ones beside it gave a worse view). Otherwise (fallback): world space before model space,
// quaternion+position before matrices, then the search's order. -1 = none.
int PickHeadRun(const std::vector<bones::Run>& runs, bool fallback) {
    int best = -1, bestScore = -1;
    for (size_t i = 0; i < runs.size(); ++i) {
        if (!fallback && !IsPreferred(runs[i])) continue;
        if (!AtHeadHeight(runs[i])) continue;
        const int score = (IsPreferred(runs[i]) ? 4 : 0) + (runs[i].model ? 0 : 2) + (QuatKind(runs[i].kind) ? 1 : 0);
        if (score > bestScore) best = static_cast<int>(i), bestScore = score;
    }
    return best;
}

void UseRun(int i, const char* why) {
    g_run = i;
    const bones::Run& r = g_runs[i];
    g_usingPreferred = g_prefCount <= 0 || IsPreferred(r);  // no preference: whatever is found is right
    LOG("bones: using candidate %d (%d x %s, %s space, %s): %s", i, r.count, bones::KindName(r.kind),
        r.model ? "model" : "world", g_usingPreferred ? "the preferred skeleton" : "a stand-in", why);
    UseBone(HighestBone(r), "the highest bone");
}

// 2 = the preferred skeleton found and in use, 1 = another one in use (fallback allowed), 0 = none in use.
int SearchBones(uintptr_t ch, bool fallback) {
    g_boneEntry.store(0);
    g_runs.clear();
    g_run = -1;
    g_usingPreferred = false;
    if (!bones::Search(ch, g_runs)) {
        LOG("bones: no skeleton found (nothing that looks like one within 4 pointer steps of the character)");
        return 0;
    }
    const int pick = PickHeadRun(g_runs, fallback);
    if (pick < 0) {
        if (!fallback) LOG("bones: the preferred skeleton (%d x %s, %s) isn't there (yet); the camera holds its spot", g_prefCount,
                           bones::KindName(g_prefKind), g_prefModel ? "model" : "world");
        else LOG("bones: none of the %zu candidates reaches head height (%.2f..%.2f m) yet", g_runs.size(), kHeadMinTop, kHeadMaxTop);
        return 0;
    }
    UseRun(pick, g_prefCount > 0 && !IsPreferred(g_runs[pick]) ? "the preferred one wasn't found" : "found");
    return g_usingPreferred ? 2 : 1;
}

// Using a stand-in: search again and switch only if the preferred skeleton turns up (the camera stays meanwhile).
bool UpgradeSearch(uintptr_t ch) {
    std::vector<bones::Run> runs;
    if (!bones::Search(ch, runs)) return false;
    const int pick = PickHeadRun(runs, false);
    if (pick < 0) return false;
    g_runs = std::move(runs);
    UseRun(pick, "found it while using a stand-in");
    return true;
}

bool ModMenuOpen() {
    static FARPROC fn = nullptr;
    static int looked = 0;
    if (!fn && looked < 600) {
        if (HMODULE mm = GetModuleHandleW(L"ModMenu.asi")) fn = GetProcAddress(mm, "ModMenu_IsOpen");
        ++looked;
    }
    return fn && reinterpret_cast<int (*)()>(fn)() != 0;
}

bool Pressed(int vk, bool focused) {
    static bool was[256] = {};
    if (vk <= 0 || vk > 255) return false;
    const bool down = focused && (GetAsyncKeyState(vk) & 0x8000) != 0;
    const bool edge = down && !was[vk];
    was[vk] = down;
    return edge;
}

void ApplySettings() {
    g_forward.store(g_cfg.forward);
    g_forwardSlow.store(g_cfg.forwardSlow);
    g_forwardRide.store(g_cfg.forwardRide);
    g_forwardSwim.store(g_cfg.forwardSwim);
    g_upSwim.store(g_cfg.upSwim);
    g_side.store(g_cfg.side);
    g_aimShift.store(g_cfg.aimShift);
    g_up.store(g_cfg.up);
    g_lead.store(g_cfg.lead);
    g_aim.store(g_cfg.aim);
    g_follow.store(g_cfg.followHead);
    g_steady.store(g_cfg.steadyTurns);
    g_followFalls.store(g_cfg.followFalls);
    g_fastSailFp.store(g_cfg.fastSail);
    g_aimGame.store(g_cfg.aimGame);
    g_aimBack.store(g_cfg.aimBack);
    g_aimSmooth.store(g_cfg.aimSmooth);
    g_aimZoom.store(g_cfg.aimZoom);
    g_zoomSmooth.store(g_cfg.zoomSmooth);
    g_aimHold.store(g_cfg.aimHold);
    g_noFade.store(g_cfg.noFade);
    nearfade::SetEnabled(g_cfg.noSceneryFade);
    headhide::SetEnabled(g_cfg.hideHead, static_cast<uint32_t>(g_cfg.headPasses));
    g_talkFirst.store(g_cfg.dialogueFirst);
    g_talkLook.store(g_cfg.dialogueLook);
    g_lookKey.store(g_cfg.lookKey);
    g_fovScale.store(g_cfg.fovScale);
    g_stepSmooth.store(g_cfg.stepSmooth);
    g_arrowSide.store(g_cfg.arrowSide);
    g_arrowUp.store(g_cfg.arrowUp);
    g_aimTurn.store(g_cfg.aimTurn);
    g_useBody.store(g_cfg.useBody);
    if (g_cfg.boneId != g_boneId.load()) {  // another bone picked (or back to the head): start tracking afresh
        g_boneId.store(g_cfg.boneId);
        g_trackSerial.fetch_add(1, std::memory_order_release);
    }
    if (!g_prefFromKey) g_prefCount = g_cfg.preferBones, g_prefKind = bones::QuatPos, g_prefModel = false;
}

// (0.7.2 read the gamepad's left trigger here from the worker; removed in 0.7.3: XInput calls from our thread go through
// the Survival mod's XInput hook and would take its "new press" edges from the game. A crash on load followed 0.7.2,
// cause unproven; this was the only new code running with the head camera off.)

// PageUp / PageDown on the full-body skeleton: the bones at head height (1.3..2.0 m above the feet now), in number
// order, from the one in use (or the one nearest to the camera's spot). The pick is saved by its bone ID, so it is the
// same bone after gear changes and loads; picking the head again empties BoneId. False = no bone list (the old bone
// keys then).
bool PickBodyBone(uintptr_t ch, int dir) {
    const uintptr_t arr = BodyArray(ch);
    alignas(16) float m[16];
    if (!arr || !hc::CharacterMatrix(ch, m)) return false;
    bool isHead = true;
    BoneList l;
    const int cur = WantedBone(ch, &isHead, &l);
    if (cur < 0) return false;
    std::vector<int> list;
    std::vector<V3> where;
    for (int i = 0; i < l.count; ++i) {
        float q[4];
        V3 pos;
        if (!BodyEntry(arr, i, q, pos)) continue;
        const float z = ToWorld(m, pos).z - m[14];
        if (z >= kPickMinZ && z <= kPickMaxZ) list.push_back(i), where.push_back(pos);
    }
    if (list.empty()) {
        LOG("head bone: no full-body bone at head height (%.1f..%.1f m) right now", kPickMinZ, kPickMaxZ);
        return true;
    }
    int k = -1;
    for (size_t j = 0; j < list.size(); ++j)
        if (list[j] == cur) k = static_cast<int>(j);
    if (k >= 0) {
        k = (k + dir + static_cast<int>(list.size())) % static_cast<int>(list.size());
    } else {  // the bone in use is not at head height now (crouching?): the one nearest to the camera's spot
        const V3 h{g_headLX.load(), g_headLY.load(), g_headLZ.load()};
        float best = 1e9f;
        k = 0;
        for (size_t j = 0; j < list.size(); ++j)
            if (const float d = hc::Len(where[j] - h); d < best) best = d, k = static_cast<int>(j);
    }
    const uint32_t id = ListId(l, list[k]);
    if (!id) {
        LOG("head bone: bone %d has no ID in the game's bone list; not picked", list[k]);
        return true;
    }
    const bool head = id == kHeadId;
    wchar_t v[16];
    swprintf(v, 16, L"%08X", id);
    WritePrivateProfileStringW(L"HeadCam", L"BoneId", head ? L"" : v, g_ini.c_str());
    g_cfg.boneId = head ? 0 : id;
    ApplySettings();
    LOG("head bone: %s bone %d (ID %08X; %d of %zu at head height), %.2f m above the feet; saved", head ? "the head," : "picked",
        list[k], id, k + 1, list.size(), ToWorld(m, where[k]).z - m[14]);
    return true;
}

// The game's own field-of-view setting: FOVScale= in Documents\Assassin's Creed Odyssey\ACOdyssey.ini (0 = not found)
constexpr ULONGLONG kGameFovCheckMs = 250;   // how often the game's FOVScale is read (memory: cheap)
constexpr ULONGLONG kGameFovFileMs = 3000;   // how often ACOdyssey.ini is read when memory cannot be
constexpr float kMinGameFov = 0.3f, kMaxGameFov = 3.0f;  // a FOVScale outside this is not one
float ReadGameFovScale(FILETIME* stamp) {
    wchar_t docs[MAX_PATH] = {};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_PERSONAL, nullptr, SHGFP_TYPE_CURRENT, docs))) return 0;
    const std::wstring path = std::wstring(docs) + L"\\Assassin's Creed Odyssey\\ACOdyssey.ini";
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) return 0;
    if (stamp) *stamp = fa.ftLastWriteTime;
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return 0;
    std::string text(64 * 1024, '\0');
    text.resize(std::fread(text.data(), 1, text.size(), f));
    std::fclose(f);
    for (size_t at = 0; (at = text.find("FOVScale=", at)) != std::string::npos; at += 9)
        if (at == 0 || text[at - 1] == '\n' || text[at - 1] == '\r') {
            const float v = static_cast<float>(std::atof(text.c_str() + at + 9));
            return v > 0.3f && v < 3.0f ? v : 0.0f;
        }
    return 0;
}

DWORD WINAPI Worker(LPVOID) {
    uintptr_t lastChar = 0;
    ULONGLONG searchAt = 0, lastSearch = 0, lastValidate = 0, lastIniPoll = 0, lastStats = GetTickCount64();
    unsigned lastCalls = 0, lastOver = 0, lastHeld = 0, lastAimed = 0;
    int loggedAxis = -1, loggedHeadFwd = -1, loggedHeadUp = -1, noHeadTries = 0, preferTries = 0, upgradeTries = 0;
    ULONGLONG upgradeAt = 0;
    unsigned lastCuts = 0, lastAimFrames = 0, lastBodyFrames = 0, lastBodyMiss = 0, lastGameWrites = 0;
    bool loggedAiming = false, loggedMismatch = false, bodyWorks = false, loggedBodyMode = false;
    int bodyFails = 0, bodyChanges = 0;
    uintptr_t lastBodyArr = 0;
    ULONGLONG lastBodyLog = 0;
    unsigned lastFrozenEv = 0, lastFrozenNo = 0, lastSwimStarts = 0;
    ULONGLONG lastListPoll = 0, noListSince = 0;
    int loggedListBone = -2, loggedListCount = -1, loggedListWay = -1;
    uint32_t loggedMissingId = 0;
    bool loggedWaysDiffer = false, loggedNoList = false;
    ULONGLONG lastFrozenLog = 0, lastStaleLog = 0, lastGameFovCheck = 0;
    unsigned lastStale = 0, statStale = 0, lastHandBack = 0, lastNotArrow = 0;
    unsigned lastTalkStarts = 0, lastTalkEnds = 0, lastTalkFrames = 0;
    uint64_t loggedStates[2] = {0, 0};
    bool loggedStatesOk = false;
    unsigned stateLines = 0, stateChangesUnlogged = 0;
    int loggedTalkAxis = -1;
    POINT lookCursor{};
    bool haveLookCursor = false;
    unsigned lookCursorBack = 0;
    ULONGLONG lastGameFovFile = 0;
    float loggedGameFov = -1, loggedFovScale = -1;
    FILETIME iniTime = IniTime();
    int fadeHook = 0;  // nearfade::TryInstall: 0 waiting for the game's device, 1 hooked, -1 not possible
    for (;;) {
        Sleep(15);
        const ULONGLONG now = GetTickCount64();
        if (fadeHook == 0) fadeHook = nearfade::TryInstall();
        const uintptr_t ch = hc::Character();
        if (ch != lastChar) {
            LOG("character: %p%s", reinterpret_cast<void*>(ch), ch ? "" : " (none: loading or title screen)");
            lastChar = ch;
            g_char.store(ch);
            g_boneEntry.store(0);
            g_haveLocal.store(false);
            g_runs.clear();
            g_run = -1;
            g_axisFit.store(-1);
            g_calibReset.store(true);
            g_headFwd.store(-1), g_headUp.store(-1);
            g_headReset.store(true);
            g_headRunKind = g_headRunCount = -1;
            loggedAxis = loggedHeadFwd = loggedHeadUp = -1;
            searchAt = ch ? now + kSearchDelayMs : 0;
            noHeadTries = preferTries = upgradeTries = 0, upgradeAt = 0;
            g_fovBase.store(0);
            g_trackSerial.fetch_add(1, std::memory_order_release);  // a new character: find the head bone afresh
            bodyWorks = loggedBodyMode = false, bodyFails = 0, lastBodyArr = 0;
            loggedListBone = -2, loggedListCount = loggedListWay = -1, loggedMissingId = 0;
            loggedWaysDiffer = loggedNoList = false, noListSince = 0;
        }
        if (const uintptr_t c = g_newCam.exchange(0))
            LOG("camera: a camera object near the player: %p (vtable exe+0x%llX), %.2f m from the feet", reinterpret_cast<void*>(c),
                static_cast<unsigned long long>(hc::ReadPtr(c) - hc::ExeBase()), g_camDist.load());
        if (const int fit = g_axisFit.load(); fit != loggedAxis && fit >= 0) {
            LOG("camera: it looks along %s of its rotation (the game's convention); check over %d frames: it pointed at the "
                "character %.2f of 1%s%s%s", AxisName(kViewAxis), kCalibSamples, g_axisScore.load(),
                fit == kViewAxis ? " (the best fit)" : " - the best fit was ", fit == kViewAxis ? "" : AxisName(fit),
                fit == kViewAxis ? "" : " (a still or very close camera; not used)");
            loggedAxis = fit;
        }
        const int hf = g_headFwd.load(), hu = g_headUp.load();
        if (hf != loggedHeadFwd && hf >= 0) LOG("head: the bone's front is %s (score %.2f of 1)", AxisName(hf), g_headFwdScore.load());
        if (hu != loggedHeadUp && hu >= 0) LOG("head: the bone's top is %s (score %.2f of 1)", AxisName(hu), g_headUpScore.load());
        loggedHeadFwd = hf, loggedHeadUp = hu;

        if (const int r = g_aimDiagReady.exchange(0); r) {
            float d[4][6];
            for (int i = 0; i < 4; ++i)
                for (int k = 0; k < 6; ++k) d[i][k] = g_aimDiag[i][k].load();
            float turn[4][2];
            for (int i = 0; i < 4; ++i) {
                float y = d[i][4] - d[0][4];
                while (y > 180) y -= 360;
                while (y < -180) y += 360;
                turn[i][0] = y, turn[i][1] = d[i][5] - d[0][5];
            }
            LOG("camera: aiming %s: the head spot moved (right, up, forward cm) 0.1 s %+.1f %+.1f %+.1f, 0.2 s %+.1f %+.1f "
                "%+.1f, 0.4 s %+.1f %+.1f %+.1f; field of view %.3f -> %.3f -> %.3f -> %.3f",
                r == 1 ? "started" : "stopped", d[1][0] * 100, d[1][1] * 100, d[1][2] * 100, d[2][0] * 100, d[2][1] * 100,
                d[2][2] * 100, d[3][0] * 100, d[3][1] * 100, d[3][2] * 100, d[0][3], d[1][3], d[2][3], d[3][3]);
            LOG("camera:   the game's view turned (left, up degrees; the mouse included) 0.1 s %+.2f %+.2f, 0.2 s %+.2f "
                "%+.2f, 0.4 s %+.2f %+.2f", turn[1][0], turn[1][1], turn[2][0], turn[2][1], turn[3][0], turn[3][1]);
        }
        if (const unsigned fe = g_frozenEvents.load(), fn = g_frozenNoAnchor.load();
            (fe != lastFrozenEv || fn != lastFrozenNo) && now - lastFrozenLog > 3000) {
            LOG("head bone: number %d stopped moving at %.2f m while %d other bones moved (%u time(s)): %s", g_frozenBone.load(),
                g_frozenZ.load(), g_frozenMoved.load(), (fe - lastFrozenEv) + (fn - lastFrozenNo),
                fn != lastFrozenNo && fe == lastFrozenEv
                    ? "no moving bone within 30 cm - the camera stays on it"
                    : ("following bone " + std::to_string(g_frozenAnchor.load()) + " (" +
                       std::to_string(static_cast<int>(g_frozenDist.load() * 100 + 0.5f)) + " cm away) meanwhile").c_str());
            lastFrozenEv = fe, lastFrozenNo = fn, lastFrozenLog = now;
        }
        if (const unsigned sw = g_swimStarts.load(); sw != lastSwimStarts) {
            if (g_swimNative.load())
                LOG("swimming: the game says the player is %s (its state 0x%02X; the head %.2f m above the feet): the field "
                    "of view is not taken for aiming, nor a far camera for the predator arrow, until %.1f s out of the water "
                    "(%u time(s))", g_swimStartUnder.load() ? "under water" : "in water",
                    g_swimStartUnder.load() ? gamestates::kUnderwater : gamestates::kInWater, g_swimStartZ.load(), kSwimHold,
                    sw - lastSwimStarts);
            else
                LOG("swimming: the head is %.2f m above the feet (under %.1f m; the game's own water states can't be asked): "
                    "the field of view is not taken for aiming, nor a far camera for the predator arrow, until it has been "
                    "higher for %.1f s (%u time(s))", g_swimStartZ.load(), kSwimZ, kSwimHold, sw - lastSwimStarts);
            lastSwimStarts = sw;
        }
        // The player's game states (the game's own: dialogue 0x4C and the ones not named yet), when they change
        if (g_statesOk.load(std::memory_order_acquire)) {
            const uint64_t st[2] = {g_states0.load(), g_states1.load()};
            if (!loggedStatesOk || st[0] != loggedStates[0] || st[1] != loggedStates[1]) {
                if (stateLines < kStateLinesMax) {
                    const uint64_t on[2] = {st[0] & ~loggedStates[0], st[1] & ~loggedStates[1]};
                    const uint64_t off[2] = {loggedStates[0] & ~st[0], loggedStates[1] & ~st[1]};
                    char a[400], b[400], c[600];
                    gamestates::Describe(on, a, sizeof a), gamestates::Describe(off, b, sizeof b);
                    gamestates::Describe(st, c, sizeof c);
                    if (!loggedStatesOk)
                        LOG("game states: the player's now: %s", c);
                    else
                        LOG("game states: on %s; off %s (now: %s)%s", a, b, c,
                            ++stateLines == kStateLinesMax ? " - further changes are only counted" : "");
                } else {
                    ++stateChangesUnlogged;
                }
                loggedStates[0] = st[0], loggedStates[1] = st[1], loggedStatesOk = true;
            }
        }
        if (const unsigned ts = g_talkStarts.load(); ts != lastTalkStarts) {
            if (g_talkNative.load())
                LOG("dialogue: the game says the player is in a dialogue (its state 0x%X; the game's camera at %.0f %% "
                    "field of view, %.1f m from the feet; %u so far) - %s", gamestates::kInDialogue,
                    g_talkStartFov.load() * 100, g_talkStartDist.load(), ts,
                    !g_talkFirst.load()        ? "the game's own camera (DialogueFirstPerson=0)"
                    : g_talkFrontOk.load() ? "first person, looking where the head looks"
                                           : "first person, looking where the body faces (the head's front not learnt yet)");
            else
            LOG("dialogue: the game's camera cut to a %.0f %% field of view, %.1f m from the feet: a dialogue (%u so far) - %s",
                g_talkStartFov.load() * 100, g_talkStartDist.load(), ts,
                !g_talkFirst.load()        ? "the game's own camera (DialogueFirstPerson=0)"
                : g_talkFrontOk.load() ? "first person, looking where the head looks"
                                           : "first person, looking where the body faces (the head's front not learnt yet)");
            lastTalkStarts = ts;
        }
        if (const unsigned te = g_talkEnds.load(); te != lastTalkEnds) {
            if (g_talkNative.load())
                LOG("dialogue: over after %.1f s (the game's state 0x%X off), %u camera cut(s) meanwhile, the game's camera "
                    "at %.0f %% field of view", g_talkLen.load(), gamestates::kInDialogue, g_talkCuts.load(),
                    g_talkEndFov.load() * 100);
            else
                LOG("dialogue: over after %.1f s, %u shot(s) (the game's camera back behind the head at %.0f %% field of view)",
                    g_talkLen.load(), g_talkCuts.load() + 1, g_talkEndFov.load() * 100);
            if (g_talkFirst.load())
                LOG("dialogue: the view against the body's front: on average %+.0f degrees left (from %+.0f to %+.0f); the "
                    "head looked %+.0f up (not used: the view stays level)", g_talkYawAvg.load(), g_talkYawLo.load(), g_talkYawHi.load(), g_talkPitchAvg.load());
            if (const unsigned lh = g_lookHolds.exchange(0); lh > 0) {
                LOG("dialogue: looked around with the mouse %u time(s) (%ld mouse counts), the view left at %+.0f degrees "
                    "left, %+.0f up of the head's%s%s", lh, g_lookCounts.exchange(0), g_lookYawNow.load(), g_lookPitchNow.load(),
                    g_lookMoveSeen.exchange(false) ? "" : "; NO mouse movement came through while held (the game reads the "
                                                          "mouse another way here)",
                    lookCursorBack ? "; the Windows cursor moved meanwhile and was put back" : "");
                lookCursorBack = 0;
            }
            lastTalkEnds = te;
        }
        // The game's speaker light: every rig stays lit while a dialogue is drawn in first person
        dialoguelight::SetKeep(g_talkFirst.load() && g_headOn.load() && g_talking.load() &&
                               QpcNow() - g_talkDrawnT.load() < kTalkLookFresh);
        // Looking around in a dialogue: DialogueLookKey held while a dialogue is drawn in first person. Meanwhile the
        // mouse's movement and all presses are kept from the game (its cursor for the answers stays put).
        {
            const int lk = g_lookKey.load();
            const bool fg = (GetForegroundWindow() == g_window || g_standIn) && !ModMenuOpen();
            const bool held = fg && lk > 0 && ((GetAsyncKeyState(lk) & 0x8000) != 0 || input::RawDown(lk));
            const bool want = g_inputOk.load() && g_talkLook.load() && g_headOn.load() && held &&
                              QpcNow() - g_talkDrawnT.load() < kTalkLookFresh;
            if (want != g_lookOn.load()) {
                input::SetCapture(want, want);
                g_lookOn.store(want);
                POINT c{};
                if (want) {
                    g_lookHolds.fetch_add(1);
                    haveLookCursor = GetCursorPos(&lookCursor) != FALSE;
                } else if (haveLookCursor && GetCursorPos(&c) && (c.x != lookCursor.x || c.y != lookCursor.y)) {
                    SetCursorPos(lookCursor.x, lookCursor.y);  // (a game cursor that is the Windows one)
                    ++lookCursorBack;
                }
            }
        }
        if (g_talkFrontOk.load() && loggedTalkAxis < 0) {
            LOG("head: its front, in the head bone's frame, is %.2f %.2f %.2f (for dialogues; steady %.2f of 1)",
                g_talkFrontX.load(), g_talkFrontY.load(), g_talkFrontZ.load(), g_talkFrontSteady.load());
            loggedTalkAxis = 1;
        }
        // The game's FOVScale, the factor already in the field of view it draws. Read from the game's settings in
        // memory (kit gamesettings): what the game really uses, which the in-game slider and Third Person Camera Editor's own Field of
        // view setting change while playing. ACOdyssey.ini only when that cannot be read.
        if (now - lastGameFovCheck > kGameFovCheckMs) {
            lastGameFovCheck = now;
            float gs = 0, mem = 0;
            bool autoFov = false;
            const char* from = "the game's settings in memory";
            if (gamesettings::ReadFov(mem, autoFov) && mem > kMinGameFov && mem < kMaxGameFov)
                gs = autoFov ? 1.0f : mem;  // AutoFOV on: the game does not multiply by FOVScale
            if (gs <= 0) {
                if (g_standIn) {
                    gs = static_cast<float>(GetPrivateProfileIntW(L"Test", L"GameFovScale100", 0, g_ini.c_str())) / 100.0f;
                    if (gs <= 0) gs = g_fovScale.load();  // the stand-in tests expect the game's own field of view
                    from = "the stand-in's [Test] GameFovScale100";
                } else if (now - lastGameFovFile > kGameFovFileMs || loggedGameFov < 0) {
                    lastGameFovFile = now;
                    FILETIME st{};
                    gs = ReadGameFovScale(&st);
                    if (gs <= 0) gs = 1.0f;  // not found: assume the game's default (100 %)
                    from = "ACOdyssey.ini";
                } else {
                    gs = g_gameFovScale.load();  // keep the last file value until the next file read
                    from = nullptr;
                }
            }
            g_gameFovScale.store(gs);
            if (from && (gs != loggedGameFov || g_fovScale.load() != loggedFovScale)) {
                LOG("field of view: the game's setting %.0f %% (%s), ours (FovScale) %.0f %%: the drawn field of view x %.3f",
                    gs * 100, from, g_fovScale.load() * 100, g_fovScale.load() / gs);
                loggedGameFov = gs, loggedFovScale = g_fovScale.load();
            }
        }
        if (const unsigned hb = g_handBacks.load(); hb != lastHandBack && !g_handedBack.load() && g_handNative.load()) {
            LOG("camera: the predator arrow (the game's camera followed a projectile, up to %.1f m out) - left to the "
                "game until the arrow ended (%u time(s) so far); its view moved %+.2f m right, %+.2f m up (ArrowSide / "
                "ArrowUp) in %u frames; the aiming camera had been moved %+.2f m right, %+.2f m up",
                g_handBackDist.exchange(0), hb, g_arrowSide.load(), g_arrowUp.load(), g_arrowShifted.exchange(0),
                g_arrowR.load(), g_arrowU.load());
            lastHandBack = hb;
        } else if (hb != lastHandBack && !g_handedBack.load()) {
            LOG("camera: the game's camera flew off while aiming (up to %.1f m: the predator arrow?) - left to the game "
                "until it came back (%u time(s) so far); its view moved %+.2f m right, %+.2f m up (ArrowSide / ArrowUp) "
                "in %u frames; the aiming camera had been moved %+.2f m right, %+.2f m up", g_handBackDist.exchange(0), hb,
                g_arrowSide.load(), g_arrowUp.load(), g_arrowShifted.exchange(0), g_arrowR.load(), g_arrowU.load());
            LOG("camera:   taken for the arrow: the predator aim view (under %.2f x the usual field of view) %.1f s before",
                kArrowZoom, std::min(99.9, g_handZoomAgo.load()));
            lastHandBack = hb;
        }
        if (const unsigned na = g_notArrows.load(); na != lastNotArrow && !g_notArrow.load()) {
            LOG("camera: the game's camera went far (up to %.1f m) with the view narrowed (%.2f x the usual), but without "
                "the predator arrow's aim view before it (an air assassination, a finisher?) - kept in first person (%u "
                "time(s) so far)", g_notArrowDist.exchange(0), g_notArrowFov.load(), na);
            lastNotArrow = na;
        }
        if (const unsigned se = g_staleEvents.load(); se != lastStale && now - lastStaleLog > 3000) {
            LOG("skeleton: the game stopped updating a copy of the body skeleton (%u time(s) since the last line); the "
                "camera keeps the last live head spot meanwhile", se - lastStale);
            lastStale = se, lastStaleLog = now;
        }
        // The game's bone list: the camera bone's number and the way the list was found (logged when they change)
        if (ch && g_useBody.load() && now - lastListPoll >= kListLogMs) {
            lastListPoll = now;
            bool isHead = true;
            BoneList l;
            const int bone = WantedBone(ch, &isHead, &l);
            if (bone >= 0) {
                if (loggedNoList) LOG("head bone: the game's bone list is back");
                noListSince = 0, loggedNoList = false;
                if (bone != loggedListBone || l.count != loggedListCount || l.way != loggedListWay) {
                    LOG("head bone: %s is number %d of %d bones (the game's bone list, through %s)",
                        isHead ? "the head" : "the picked bone", bone, l.count, WayName(l.way));
                    loggedListBone = bone, loggedListCount = l.count, loggedListWay = l.way;
                }
                if (const uint32_t want = g_boneId.load(); want && isHead && want != loggedMissingId) {
                    LOG("head bone: the picked bone (ID %08X) is not on this skeleton; the head meanwhile", want);
                    loggedMissingId = want;
                } else if (!isHead) {
                    loggedMissingId = 0;
                }
                if (!loggedWaysDiffer) {  // once per character: both ways, side by side
                    loggedWaysDiffer = true;
                    BoneList a, b;
                    const bool haveA = ListByWay(ch, 1, a), haveB = ListByWay(ch, 2, b);
                    const int ha = haveA ? ListIndex(a, kHeadId) : -1, hb = haveB ? ListIndex(b, kHeadId) : -1;
                    LOG("head bone: the bone list through the skeleton component: %s (head %d of %d); through the body "
                        "skeleton: %s (head %d of %d)%s", haveA ? "found" : "NOT found", ha, haveA ? a.count : 0,
                        haveB ? "found" : "NOT found", hb, haveB ? b.count : 0,
                        haveA && haveB ? (a.entries == b.entries ? "; the same list" : "; two lists") : "");
                }
            } else if (!noListSince) {
                noListSince = now;
            } else if (!loggedNoList && now - noListSince > 1000) {
                loggedNoList = true;
                LOG("head bone: no bone list for 1 s (neither way); the skeleton search takes over meanwhile");
            }
        }

        // Settings changed (by hand or by the Mod Menu)?
        if (g_iniTold.exchange(false) || now - lastIniPoll > kIniPollMs) {
            lastIniPoll = now;
            const FILETIME t = IniTime();
            if (CompareFileTime(&t, &iniTime) != 0) {
                iniTime = t;
                LoadSettings(false);
                ApplySettings();
            }
        }

        if (const bool aiming = g_aiming.load(); aiming != loggedAiming) {
            loggedAiming = aiming;
            LOG("camera: %s (field of view %.3f, usual %.3f)",
                aiming ? (g_aimGame.load() ? "aiming: the game's camera is put on the head camera's spot" : "aiming")
                       : "not aiming", g_fov.load(), g_fovBase.load());
        }
        const bool focused = GetForegroundWindow() == g_window && !ModMenuOpen();
        if (Pressed(g_cfg.steadyKey, focused)) {  // [Test] SteadyTurnsKey (game test only): SteadyTurns on / off
            g_steady.store(!g_steady.load());
            const char* note = g_steady.load() ? "Steady turns: ON (test)" : "Steady turns: OFF (test)";
            LOG("test key: %s", note);
            ShowNote(note);
        }
        headhide::Tick(ch);
        if (Pressed(g_cfg.toggleKey, focused)) {
            g_headOn.store(!g_headOn.load());
            LOG("head camera %s", g_headOn.load() ? "ON" : "OFF");
            if (g_headOn.load() && !g_boneEntry.load() && ch && now - lastSearch > 1000) searchAt = now;
        }
        const bool nextBone = Pressed(g_cfg.nextKey, focused), prevBone = Pressed(g_cfg.prevKey, focused);
        if ((nextBone || prevBone) && ch && g_useBody.load() && PickBodyBone(ch, nextBone ? 1 : -1)) {
            searchAt = 0, upgradeAt = 0;  // the full-body skeleton's head bone from now on: no searches
        } else if (g_run >= 0) {
            const bones::Run& r = g_runs[g_run];
            int to = -1;
            if (nextBone) to = g_bone + 1 < r.count ? g_bone + 1 : 0;
            if (prevBone) to = g_bone > 0 ? g_bone - 1 : r.count - 1;
            if (to >= 0) UseBone(to, "bone key (this skeleton only: a new skeleton starts at its highest bone)");
        }
        if (g_testPickAt && now >= g_testPickAt && ch) {  // stand-in test only
            g_testPickAt = --g_testPickLeft > 0 ? now + 500 : 0;
            if (PickBodyBone(ch, 1)) searchAt = 0, upgradeAt = 0;
        }
        // The head bone on the full-body skeleton: when it works, no skeleton search is needed.
        if (ch && g_useBody.load()) {
            V3 hm;
            int hb = -1;
            const bool ok = BodyHeadModel(ch, hm, &hb);
            if (ok) {
                bodyFails = 0;
                if (!bodyWorks) LOG("body head: using the full-body skeleton (bone %d by the game's bone list, %.2f m "
                                    "above the feet); no skeleton search needed", hb, hm.z);
                bodyWorks = true;
            } else if (bodyWorks && ++bodyFails >= 60) {  // ~1 s
                LOG("body head: the head spot is not readable for 1 s; the skeleton search takes over meanwhile");
                bodyWorks = false;
                if (!g_boneEntry.load() && !searchAt) searchAt = now;
            }
            // the body skeleton's objects: how often they change (armour), how many bones, the head's height
            const uintptr_t arr = BodyArray(ch);
            if (arr != lastBodyArr) {
                ++bodyChanges;
                lastBodyArr = arr;
                if (arr && now - lastBodyLog > 2000) {
                    int n = 0, first = -1;
                    for (int i = 0; i < kBodyMaxBones; ++i) {
                        float q[4];
                        V3 pos;
                        if (BodyEntry(arr, i, q, pos)) {
                            ++n;
                            if (first < 0) first = i;
                        }
                    }
                    LOG("body head: the body skeleton is now at %p (%d readable bones, the first at %d; changed %d times "
                        "since the last line); head spot %s, %.2f m",
                        reinterpret_cast<void*>(arr), n, first, bodyChanges, ok ? "readable" : "NOT readable", ok ? hm.z : 0.0f);
                    lastBodyLog = now, bodyChanges = 0;
                }
            }
        } else {
            bodyWorks = false;
        }
        if (bodyWorks && !loggedBodyMode) loggedBodyMode = true;
        if (bodyWorks && searchAt) {
            searchAt = 0;
            LOG("bones: search skipped: the full-body skeleton's head works");
        }
        if (bodyWorks) upgradeAt = 0;
        if (g_gameCamMismatch.exchange(false) && !loggedMismatch) {
            loggedMismatch = true;
            LOG("camera: aiming: NOT moving the game's camera: this camera object's +0x60 isn't what is being drawn (vtable "
                "exe+0x%llX); arrows keep the game's line",
                static_cast<unsigned long long>(hc::ReadPtr(g_gameCam.load()) - hc::ExeBase()));
        }

        if (searchAt && now >= searchAt && ch) {
            searchAt = 0;
            lastSearch = now;
            const bool fallback = g_prefCount <= 0 || preferTries >= kPreferTries - 1;
            const int got = SearchBones(ch, fallback);
            if (got == 2) {
                noHeadTries = preferTries = upgradeTries = 0, upgradeAt = 0;
            } else if (got == 1) {
                noHeadTries = preferTries = upgradeTries = 0, upgradeAt = now + kUpgradeMs;
                LOG("bones: looking for the preferred skeleton again every %llu s (%d times)",
                    static_cast<unsigned long long>(kUpgradeMs / 1000), kUpgradeTries);
            } else if (!fallback) {
                ++preferTries;
                searchAt = now + kNoHeadRetryMs;
            } else if (++noHeadTries < 30) {
                searchAt = now + kNoHeadRetryMs;
            } else {
                LOG("bones: gave up after 30 searches; press %s (head camera) to try again", KeyText(g_cfg.toggleKey).c_str());
            }
        }
        if (upgradeAt && now >= upgradeAt && !searchAt && ch && g_boneEntry.load()) {
            if (UpgradeSearch(ch)) upgradeAt = 0, upgradeTries = 0;
            else if (++upgradeTries < kUpgradeTries) upgradeAt = GetTickCount64() + kUpgradeMs;
            else upgradeAt = 0, LOG("bones: the preferred skeleton didn't turn up; staying on the stand-in");
        }
        if (now - lastValidate > kValidateMs) {
            lastValidate = now;
            V3 b;
            alignas(16) float m[16];
            const bool bad = g_boneEntry.load() &&
                             (!BoneWorld(b) || !hc::CharacterMatrix(ch, m) || hc::Len(b - V3{m[12], m[13], m[14]}) > kMaxBoneDist);
            const bool gone = bad || g_lost.exchange(false);
            if (gone && bodyWorks && g_boneEntry.load()) {
                LOG("bones: the skeleton's bone stopped being on the body (new equipment?); the body head spot carries on");
                g_boneEntry.store(0);
            } else if (gone && ch && !searchAt && g_boneEntry.load()) {
                LOG("bones: the bone stopped being on the body (new equipment?); searching again, the camera holds its spot");
                searchAt = std::max(now + kLostSearchMs, lastSearch + kResearchMinMs);
                noHeadTries = preferTries = 0, upgradeAt = 0;
                g_boneEntry.store(0);
            }
        }
        if (now - lastStats > kStatsMs) {
            const unsigned c = g_calls.load(), o = g_overrides.load(), h = g_held.load(), a = g_aimed.load();
            const double s = (now - lastStats) / 1000.0;
            LOG("stats: camera copies %.0f/s, head camera moved %.0f/s (held %.0f/s, aim turned %.0f/s), gameplay camera %p at "
                "%.2f m, bone lost %u times",
                (c - lastCalls) / s, (o - lastOver) / s, (h - lastHeld) / s, (a - lastAimed) / s,
                reinterpret_cast<void*>(g_gameCam.load()), g_camDist.load(), g_lostCount.load());
            const bool drewFirst = o != lastOver;  // first person was drawn in this period
            if (const unsigned ff = g_fallFrames.exchange(0); ff)
                LOG("stats: high falls: the view followed the head in %u frames (%u falls so far; the head turned up to %.0f degrees)",
                    ff, g_fallsFollowed.load(), g_fallMaxDeg.exchange(0.0f));
            if (const unsigned fs = g_fastSailFrames.exchange(0); fs)
                LOG("stats: fast sailing in first person %u frames (%u of them guessed; the game's fast-sailing setup read %u "
                    "times so far)", fs, g_fastSailGuessed.exchange(0), camtarget::FastSailReads());
            if (const unsigned sf = g_steadyFrames.exchange(0); sf)
                LOG("stats: steady turns moved the camera in %u frames (most %.1f cm)", sf, g_steadyShiftMax.exchange(0.0f) * 100.0f);
            if (const unsigned so = g_steadyOffFoot.exchange(0); so)
                LOG("stats: steady turns left the camera on the head in %u frames: the game said you were not moving "
                    "freely (its state 0x05 off): hanging or climbing (0x0A / 0x2A) in %u, a takedown (0x15) in %u, other "
                    "actions (aiming, fighting, landing, a fall) in the rest", so, g_steadyClimb.exchange(0),
                    g_steadyTakedown.exchange(0));
            if (const unsigned sk = g_steadyKeptAir.exchange(0); sk)
                LOG("stats: steady turns kept on in %u frames in the air or landing within %.1f s of moving freely (a "
                    "step down, a hop)", sk, kSteadyOffFootS);
            if (const unsigned sd = g_steadyLookDown.exchange(0); sd)
                LOG("stats: steady turns eased off in %u frames: you looked down (fully on the head below %.0f degrees)", sd,
                    std::asin(-kSteadyDownTo) * 57.29578f);
            lastCalls = c, lastOver = o, lastHeld = h, lastAimed = a, lastStats = now;
            double off[3] = {}, offA[3] = {}, lag[3] = {}, lagStep[3] = {};
            int offN = 0, offAN = 0, lagN[3] = {};
            while (g_statBusy.test_and_set(std::memory_order_acquire)) {
            }
            for (int i = 0; i < 3; ++i) {
                off[i] = g_offSum[i], offA[i] = g_offAimSum[i], lag[i] = g_lagSum[i], lagStep[i] = g_lagStep[i], lagN[i] = g_lagN[i];
                g_offSum[i] = g_offAimSum[i] = g_lagSum[i] = g_lagStep[i] = 0, g_lagN[i] = 0;
            }
            offN = g_offN, offAN = g_offAimN, g_offN = g_offAimN = 0;
            const double cmpSum = g_cmpSum, cmpMax = g_cmpMax;
            const int cmpN = g_cmpN;
            g_cmpSum = g_cmpMax = 0, g_cmpN = 0;
            const int jumps = g_bodyJumps, jumpN = g_bodyJumpN;
            const double jumpMax = g_bodyJumpMax;
            g_bodyJumps = g_bodyJumpN = 0, g_bodyJumpMax = 0;
            g_statBusy.clear(std::memory_order_release);
            const unsigned cu = g_cuts.load(), af = g_aimFrames.load();
            const unsigned tf = g_talkFrames.load();
            LOG("stats: field of view %.3f (usual %.3f), aiming frames %u, camera cuts %u, dialogue frames %u (%s)", g_fov.load(),
                g_fovBase.load(), af - lastAimFrames, cu - lastCuts, tf - lastTalkFrames,
                g_talkNative.load() ? "dialogues: the game's own state" : "dialogues: by the camera cut");
            if (unsigned lc = 0, lk = 0, rc = 0, rk = 0; dialoguelight::TakeCounts(lc, lk, rc, rk), lc || rc)
                LOG("stats: dialogue light: the game synced its light rigs %u time(s), %u rig(s) kept lit meanwhile; "
                    "updated a rig %u time(s), %u time(s) put back on where it was lit", lc, lk, rc, rk);
            if (stateChangesUnlogged) {
                LOG("stats: game states changed %u more time(s) (not logged: over %u lines)", stateChangesUnlogged, kStateLinesMax);
                stateChangesUnlogged = 0;
            }
            lastTalkFrames = tf;
            lastCuts = cu, lastAimFrames = af;
            const unsigned bf = g_bodyFrames.load(), bm = g_bodyMiss.load(), gw = g_gameCamWrites.load();
            if (const unsigned fr = g_aimCamFront.exchange(0), bk = g_aimCamBack.exchange(0); fr + bk)
                LOG("stats: aiming: the game's camera behind the eyes %u frames, in front %u frames", bk, fr);
            LOG("stats: body head spot used %.0f/s (not readable %.0f/s), game camera put on the head %.0f/s",
                (bf - lastBodyFrames) / s, (bm - lastBodyMiss) / s, (gw - lastGameWrites) / s);
            lastBodyFrames = bf, lastBodyMiss = bm, lastGameWrites = gw;
            if (const float vmax = g_speedMax.exchange(0); vmax > 0.5f)
                LOG("stats: fastest movement %.1f m/s; riding fast (ForwardRide %.2f m, from %.0f m/s) %u frames", vmax,
                    g_cfg.forwardRide, kRideSpeed, g_rideFrames.exchange(0));
            if (const unsigned sf = g_swimFrames.exchange(0); sf) {
                LOG("stats: swimming / diving %u frames (the head %.2f..%.2f m above the feet; no aiming looked for; "
                    "fastest %.1f m/s, ForwardSwim / UpSwim in full from %.1f m/s)", sf, g_swimLow.load(), g_swimHigh.load(),
                    g_swimSpeedMax.exchange(0), kSwimMoveFull);
                g_swimLow.store(9.0f), g_swimHigh.store(-9.0f);
            }
            if (const unsigned farN = g_aimCamFar.exchange(0), camN = g_aimCamN.exchange(0); camN)
                LOG("stats: aiming: the game's camera %.2f m from the eyes on average, further than AimBack in %u of %u frames "
                    "(to stay %.1f m clear of the body)", g_aimCamDistSum.exchange(0) / camN, farN, camN, kAimCamClear);
            if (const unsigned hc2 = g_holdClamped.exchange(0); hc2)
                LOG("stats: after a bow change the camera was kept from behind / above the head in %u frames", hc2);
            if (const unsigned fs = g_fadeSeen.exchange(0), fz = g_fadeZero.exchange(0), fn = g_fadeFrames.exchange(0); fn)
                LOG("stats: the game faded the player out in %u of %u frames (fully in %u, lowest %.2f)%s", fs, fn, fz,
                    g_fadeMin.exchange(1.0f), fs ? " - set back to 1 (NoFade)" : "");
            if (const nearfade::Stats nf = nearfade::TakeStats(); !(nf.maps + nf.updates)) {
                if (fadeHook == 1 && drewFirst && g_cfg.noSceneryFade)
                    LOG("stats: scenery fade: no buffer of PassParams' size was written through the hooked context while first "
                        "person was drawn - the game's near-camera fade is still on");
            } else {
                LOG("stats: scenery fade: %u PassParams-sized buffers written (%u by Map, %u by UpdateSubresource): "
                    "fade distance set to 0 in %u (the game's was %.2f m; %u bytes), seen from elsewhere %u (nearest %.1f m "
                    "from the camera), already 0 in %u, not PassParams %u", nf.maps + nf.updates, nf.maps, nf.updates,
                    nf.changed, nf.gameDist, nf.bytes, nf.otherEye, nf.otherEye ? nf.eyeOff : 0.0f, nf.alreadyOff, nf.notShape);
                if (!nf.changed && g_cfg.noSceneryFade)
                    LOG("stats: scenery fade: no buffer was changed - the game's near-camera fade is still on");
            }
            if (const unsigned sf = g_staleFrames.exchange(0), se = g_staleEvents.load() - statStale; sf || se)
                LOG("stats: a skeleton copy stopped being updated %u time(s); the camera kept the last live head spot in %u "
                    "frames", se, sf);
            statStale = g_staleEvents.load();
            if (const float stepLag = g_stepLagMax.exchange(0); stepLag > 0.005f)
                LOG("stats: steps / stairs smoothed: the camera's height trailed the head by up to %.1f cm", stepLag * 100);
            if (const unsigned ff = g_frozenFrames.exchange(0); ff)
                LOG("stats: head bone frozen (not moving while the body moves) %u frames", ff);
            if (jumpN) LOG("stats: body head spot moved more than %.0f cm between frames %d times in %d frames (most %.1f cm)",
                           kBodyJump * 100, jumps, jumpN, jumpMax * 100);
            if (cmpN) LOG("stats: body head spot vs the skeleton's head bone: %.1f cm on average, %.1f cm at most (%d moments)",
                          cmpSum / cmpN * 100, cmpMax * 100, cmpN);
            if (offN) LOG("stats: the game's camera vs the head camera, not aiming: right %+.2f, up %+.2f, back %+.2f m (%d frames)",
                          off[0] / offN, off[1] / offN, off[2] / offN, offN);
            if (offAN) LOG("stats: the game's camera vs the head camera, aiming: right %+.2f, up %+.2f, back %+.2f m (%d frames)",
                           offA[0] / offAN, offA[1] / offAN, offA[2] / offAN, offAN);
            static const char* kLagName[3] = {"walking (<6 cm/frame)", "running (6-12)", "fast (>12: sprint, horse)"};
            for (int i = 0; i < 3; ++i)
                if (lagN[i] >= 30)
                    LOG("stats: head ahead of the feet along their movement, %s: %+.1f cm at %.1f cm/frame (%d frames)", kLagName[i],
                        lag[i] / lagN[i] * 100, lagStep[i] / lagN[i] * 100, lagN[i]);
        }

        // The info box
        std::vector<std::string> info;
        char buf[220];
        std::snprintf(buf, sizeof buf, "TRUE FIRST PERSON CAMERA %s   [%s] %s", HEADCAM_VERSION, KeyText(g_cfg.toggleKey).c_str(),
                      g_headOn.load() ? "ON" : "off");
        info.push_back(buf);
        info.push_back(camhook::Installed() ? "camera hook: in place" : "camera hook: NOT FOUND (nothing will move)");
        info.push_back(!g_talkNative.load() ? "dialogues: by the camera cut (the game's state not found)"
                       : g_talking.load()  ? "dialogues: the game's own state - IN A DIALOGUE"
                                           : "dialogues: the game's own state - not in one");
        if (!ch) info.push_back("no character (loading?)");
        else if (bodyWorks) {
            const uint32_t id = g_boneId.load();
            char what[64];
            if (!id) std::snprintf(what, sizeof what, "the head, by the game's bone list");
            else if (id == loggedMissingId) std::snprintf(what, sizeof what, "the head: the picked bone isn't here");
            else std::snprintf(what, sizeof what, "picked by hand, ID %08X", id);
            std::snprintf(buf, sizeof buf, "head: full-body skeleton, bone %d (%s)   [%s]/[%s] other bones at head height",
                          g_bodyBone.load(), what, KeyText(g_cfg.nextKey).c_str(), KeyText(g_cfg.prevKey).c_str());
            info.push_back(buf);
        } else if (searchAt || !g_boneEntry.load()) info.push_back(g_haveLocal.load() ? "finding the skeleton... (camera holds its spot)"
                                                                                    : "finding the skeleton...");
        else if (g_run < 0) info.push_back("skeleton: not found");
        else {
            const bones::Run& r = g_runs[g_run];
            std::snprintf(buf, sizeof buf, "bone %d of %d (%s, %s)  height %.2f m   [%s]/[%s]", g_bone, r.count,
                          bones::KindName(r.kind), r.model ? "model" : "world", BoneHeight(), KeyText(g_cfg.nextKey).c_str(),
                          KeyText(g_cfg.prevKey).c_str());
            info.push_back(buf);
            std::snprintf(buf, sizeof buf, "skeleton candidate %d of %zu (%s)", g_run + 1, g_runs.size(),
                          g_usingPreferred ? "preferred" : upgradeAt ? "stand-in, still looking" : "stand-in");
            info.push_back(buf);
            if (!g_cfg.followHead) {
                // FollowHead=0 (default): nothing to show; the axes are still learnt quietly for the log
            } else if (!QuatKind(r.kind)) info.push_back("head nods: not readable on this skeleton (spot along the view)");
            else if (hf >= 0 && hu >= 0) info.push_back("head nods: followed");
            else info.push_back("head nods: learning (run straight ahead for a few seconds)");
        }
        if (!bodyWorks && ch && g_useBody.load())
            info.push_back("head bone: not found yet (looking for it; PageUp/PageDown pick one by hand)");
        std::snprintf(buf, sizeof buf, "view direction: %s of the game camera's rotation", AxisName(g_axis.load()));
        info.push_back(buf);
        std::snprintf(buf, sizeof buf, "forward %.2f/%.2f/%.2f/%.2f m, up %.2f (+%.2f swimming), side %.2f, lead %.1f, %s%s   "
                      "(ini or Mod Menu)", g_cfg.forwardSlow, g_cfg.forward, g_cfg.forwardRide, g_cfg.forwardSwim, g_cfg.up,
                      g_cfg.upSwim, g_cfg.side, g_cfg.lead, g_swimming.load() ? "SWIMMING, " : g_talking.load() ? "DIALOGUE, " : "",
                      !g_aiming.load() ? "not aiming" : g_aimGame.load() ? "AIMING (game camera at the head)" : "AIMING");
        info.push_back(buf);
        SetInfo(std::move(info));
    }
}

void Frame(float, HWND hwnd) {
    std::vector<std::string> lines;
    std::string note;
    {
        std::lock_guard<std::mutex> l(g_infoLock);
        if (g_cfg.showInfo) lines = g_info;
        if (GetTickCount64() < g_noteUntil) note = g_note;
    }
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const float scale = rc.bottom > 0 ? rc.bottom / 1080.0f : 1.0f;
    const float size = kInfoSize * scale;
    ImFont* font = ImGui::GetFont();
    if (!note.empty()) {  // the test key's message, in the middle of the screen, a third of the way down
        const float ns = size * 1.4f, pad = 8 * scale;
        const ImVec2 t = font->CalcTextSizeA(ns, FLT_MAX, 0.0f, note.c_str());
        const float nx = (rc.right - t.x) * 0.5f, ny = rc.bottom * 0.33f;
        ImDrawList* fg = ImGui::GetForegroundDrawList();
        fg->AddRectFilled(ImVec2(nx - pad, ny - pad), ImVec2(nx + t.x + pad, ny + t.y + pad), kInfoBack, 4 * scale);
        fg->AddText(font, ns, ImVec2(nx, ny), kInfoText, note.c_str());
    }
    if (lines.empty()) return;
    float w = 0, h = 0;
    for (const std::string& s : lines) {
        const ImVec2 t = font->CalcTextSizeA(size, FLT_MAX, 0.0f, s.c_str());
        w = std::max(w, t.x), h += t.y + 2;
    }
    const float x = kInfoX * scale, y = kInfoY * scale, pad = 6 * scale;
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    dl->AddRectFilled(ImVec2(x, y), ImVec2(x + w + 2 * pad, y + h + 2 * pad), kInfoBack, 4 * scale);
    float ty = y + pad;
    for (const std::string& s : lines) {
        dl->AddText(font, size, ImVec2(x + pad, ty), kInfoText, s.c_str());
        ty += font->CalcTextSizeA(size, FLT_MAX, 0.0f, s.c_str()).y + 2;
    }
}

DWORD WINAPI InitThread(LPVOID) {
    const std::wstring dir = startup::PluginDir();
    LOG("True First Person Camera " HEADCAM_VERSION " starting");
    g_window = startup::WaitForGameWindow();
    if (!g_window) return 0;
    logx::Commit(dir + L"TrueFirstPersonCamera.log");
    LOG("game window found (%p)", g_window);
    g_ini = dir + L"TrueFirstPersonCamera.ini";
    LoadSettings(true);
    ApplySettings();
    g_headOn.store(g_cfg.startOn);
    g_standIn = GetProcAddress(GetModuleHandleW(nullptr), "HeadCamTest_Character") != nullptr;
    if (const UINT after = GetPrivateProfileIntW(L"Test", L"PickAfter", 0, g_ini.c_str())) {
        g_testPickAt = GetTickCount64() + after * 1000ull;
        g_testPickLeft = static_cast<int>(GetPrivateProfileIntW(L"Test", L"PickPresses", 1, g_ini.c_str()));
    }
    if (!hc::InitCharacter()) return 0;
    gamestates::Init();
    dialoguelight::Init();
    Sleep(2000);
    startup::HookSetupLock hookLock;
    const bool camOk = camhook::Install(&OnCamera);
    const bool overlayOk = overlay::Install(nullptr, Frame, L"");
    g_inputOk.store(input::Install());  // (looking around in dialogues: the mouse's movement kept from the game)
    camtarget::Install();               // (the predator arrow: the game's own camera target; MinHook is set up by now)
    hookLock.Release();
    if (!overlayOk) LOG("overlay could not be installed: no info box (keys still work)");
    if (!camOk) LOG("no camera hook: the camera can't be moved (another game version?)");
    if (HANDLE t = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr)) CloseHandle(t);
    LOG("startup complete");
    return 0;
}

}  // namespace

// ACO Mod Menu (optional): it calls this after writing a value to our ini; the worker re-reads the file.
extern "C" __declspec(dllexport) void ModMenu_SettingChanged(const char*, const char*) { g_iniTold.store(true); }
extern "C" __declspec(dllexport) const char* ModMenu_ModVersion() { return HEADCAM_VERSION; }
// For other camera mods (Third Person Camera Editor): 1 while the first-person camera is on (F3), so they can leave the camera to us.
extern "C" __declspec(dllexport) int TFPC_FirstPersonOn() { return g_headOn.load() ? 1 : 0; }

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        if (HANDLE t = CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr)) CloseHandle(t);
    }
    return TRUE;
}
