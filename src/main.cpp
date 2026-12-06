// True First Person Camera (Assassin's Creed Odyssey, Steam 1.5.6): the camera on the player's head, following it
// through every animation, while the view direction stays the player's (mouse / stick). Bows aim where you look (the
// game's own camera is put on your line of view while aiming), the field of view is your own (FovScale), steps are
// smoothed and the predator arrow keeps the game's own view.
//   F3            first-person camera on / off (off at start; StartOn=1 in the ini starts it on)
//   PageUp/Down   pick the head bone by hand: next / previous bone at head height of the full-body skeleton (saved in
//                 the ini). Normally not needed: the head bone is found by the bones around it.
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
#include "common.h"
#include "gamesettings.h"
#include "log.h"
#include "input.h"
#include "overlay.h"
#include "startup.h"

#define HEADCAM_VERSION "0.1.0"

namespace {

using hc::V3;

// ---- Tuning ----
constexpr float kMaxCamDist = 15.0f;        // a camera further than this from the player is not the gameplay camera
constexpr float kMaxBoneDist = 3.0f;        // a "bone" further than this from the player's feet is lost
constexpr float kLookHeight = 1.4f;         // the third-person camera looks at about this height (for learning)
constexpr int kCalibSamples = 300;          // camera frames used to learn which way the camera looks
constexpr float kCalibMinScore = 0.7f;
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
// The full-body skeleton (510 bones with a hood; it stays when headwear changes, unlike the 12-bone one):
// character +0x158 -> [vt exe+0x40A3048] +0x158 -> [obj] +0x158 -> [obj] +0x10: quaternion+position, model space.
constexpr uintptr_t kBodyVtable = 0x40A3048;
constexpr int kBodyMaxBones = 700;
constexpr float kBodyMinZ = 0.3f, kBodyMaxZ = 3.0f;  // the learnt head spot must be this high above the feet
// Swimming and diving (2026-12-05 game test of 0.1.0): swimming, the head lies 0.30 m above the feet, diving lower,
// and the 0.3 m minimum sent the camera to a stand-in skeleton's highest bone (above the swimmer, or under water). A
// head bone its neighbours confirm (the fingerprint) may be as low as kBodyLowZ. A head under kSwimZ = in the water:
// diving narrows the game's field of view as aiming does, and its camera sits 4-5 m away as the predator arrow's
// does (the view was handed to the game), so neither is looked for until the head has been above kSwimZ for
// kSwimHold s. (A dodge-roll's head is at 0.85 m; crouching higher.)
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
// Gear changes rebuild the full-body skeleton somewhere new in memory AND renumber its bones (0.5.0 test: after a
// torso swap bone 146 was a shoulder bone). In a new copy the head bone is found again as the bone where it was a
// frame earlier, turned the same way:
constexpr float kRefindPos = 0.02f;         // m (grows by kRefindGrow per frame not found, up to kRefindMax): tight,
constexpr float kRefindGrow = 0.015f, kRefindMax = 0.25f;  // so a neighbour bone isn't taken (0.6.0: one re-find 6.5 cm off)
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
constexpr float kRefindDot = 0.95f;         // |quaternion dot|: about 36 degrees
// A head bone's fingerprint: where its 16 nearest bones sit in its own frame. Rigid head parts keep it in any pose and
// any gear, while the numbering changes. A bone matches when 10 of the 16 are within 1.5 cm of where they should be.
constexpr int kPrintN = 16, kPrintNeed = 10;
constexpr float kPrintTol = 0.015f, kPrintMinZ = 0.8f, kPrintMaxDist = 0.3f;
constexpr ULONGLONG kPrintRetryMs = 10000;
constexpr double kInPlaceMatchGap = 0.25;
// The head bone not moving while at least this many other bones moved (since this copy was last read) = frozen: the
// game stopped updating it (0.7.5 test: after a dodge-roll the camera stayed at chest height, shaking, until the
// player looked behind; the bone number was right). Then the camera follows the nearest bone that still moves (within
// 30 cm), keeping the head bone's last spot relative to it.
constexpr int kFrozenMinMoved = 30;
constexpr float kAnchorMax = 0.30f;   // s: a failed check of the head bone searches the copy at most this often
// Aiming: the aim button (right mouse button / left trigger) down without the game zooming in: let go after this long
constexpr double kHoldWait = 0.7;
// Each change (aim button pressed / let go, the zoom starting / ending): the camera's spot holds this long relative to
// the feet, then glides to the head over AimSmooth s (0.7.3 test: held for the whole aim, walking while looking down
// showed the back of the head). And for kTurnWindow s the drawn view follows the game's own turn smoothly.
constexpr double kHoldTime = 0.35, kTurnWindow = 0.8, kTurnFade = 0.3;
constexpr float kEarlyOn = 0.97f, kEarlyOff = 0.985f;  // the zoom has started: 3 % below the usual field of view
constexpr ULONGLONG kPrintStillMs = 5000;   // standing still this long: the bones around the head bone are remembered
constexpr ULONGLONG kAutoFindMs = 2000;     // no head bone saved: look for one by the bones around it this often
constexpr float kConvTau = 0.3f;            // s: the "views meet" turn fades in / out this fast (no jolt on aiming)
constexpr float kAimTau = 0.35f;            // s: how fast the camera slides onto / off the aim line
constexpr float kCutJump = 1.5f;            // m: the game camera jumping this far in a frame (feet still) = a cut
constexpr ULONGLONG kValidateMs = 1000;
constexpr ULONGLONG kIniPollMs = 500;
constexpr ULONGLONG kStatsMs = 30000;
constexpr float kInfoX = 12.0f, kInfoY = 12.0f, kInfoSize = 16.0f;  // info box (pixels at 1080 lines)
constexpr ImU32 kInfoBack = IM_COL32(0, 0, 0, 160), kInfoText = IM_COL32(235, 225, 200, 255);
constexpr int kIniVersion = 9;
// The bones around the head bone as they sit on the game's player characters (taken in the 2026-12-05 tests; found
// again under other numbers after every gear change and load since): a new player's head bone is found by them.
const float kDefaultPrint[kPrintN][3] = {
    {-0.0339f, 0.0053f, -0.0016f}, {-0.0018f, 0.0464f, 0.0000f}, {0.0234f, 0.0456f, -0.0566f}, {0.0234f, 0.0456f, 0.0566f},
    {-0.0127f, 0.0679f, -0.0382f}, {-0.0125f, 0.0683f, 0.0387f}, {0.0570f, -0.0019f, -0.0567f}, {0.0570f, -0.0019f, 0.0567f},
    {0.0624f, 0.0349f, -0.0410f}, {0.0624f, 0.0349f, 0.0410f}, {-0.0319f, 0.0619f, -0.0501f}, {-0.0314f, 0.0623f, 0.0501f},
    {-0.0208f, 0.0840f, -0.0000f}, {-0.0254f, 0.0740f, 0.0375f}, {-0.0253f, 0.0742f, -0.0374f}, {0.0172f, 0.0137f, -0.0847f}};

struct Settings {
    int toggleKey = VK_F3, nextKey = VK_PRIOR, prevKey = VK_NEXT;
    float forwardSwim = 0.10f, upSwim = 0.25f;  // swimming / diving along
    float forward = 0.10f, forwardSlow = 0.08f, forwardRide = 0.29f, up = 0.0f, side = 0.0f, lead = 0.0f, aim = 20.0f, aimShift = 0.07f;
    int preferBones = 12;
    bool followHead = false, showInfo = false, startOn = false, aimGame = true, useBody = true;
    int bodyBone = -1, bodyLayout = 0;
    float bodyOff[3] = {0, 0, 0};
    float aimBack = 1.0f, aimSmooth = 0.7f, aimZoom = 0.0f, zoomSmooth = 0.0f;
    bool havePrint = false, aimHold = true, noFade = true, dialogueFirst = false;
    float fovScale = 1.45f, stepSmooth = 0.10f, arrowSide = 0.0f, arrowUp = 0.0f;
    float aimTurn = 0.0f;
    bool dialogueLook = true;
    int lookKey = VK_RBUTTON;
    float print[kPrintN][3] = {};
};

const wchar_t kDefaultIni[] =
    L"; True First Person Camera for Assassin's Creed Odyssey. To remove it, delete TrueFirstPersonCamera.asi\r\n"
    L"; (and this file, TrueFirstPersonCamera.log and ModMenu\\True First Person Camera.ini).\r\n"
    L"; Changes here work at once while the game runs (or use the ACO Mod Menu: End).\r\n"
    L"[HeadCam]\r\n"
    L"IniVersion=9\r\n"
    L"; Key that switches the first-person camera on and off.\r\n"
    L"ToggleKey=F3\r\n"
    L"; 1 = the first-person camera is on from the start.\r\n"
    L"StartOn=0\r\n"
    L"; Field of view while the camera is on, as the game's own slider (1.45 = 145 %). It replaces the game's\r\n"
    L"; setting (FOVScale in Documents\\Assassin's Creed Odyssey\\ACOdyssey.ini, whose slider stops at 115 %).\r\n"
    L"FovScale=1.45\r\n"
    L"; Metres the camera sits in front of the head (along the view): Forward when running, ForwardSlow when\r\n"
    L"; standing, walking or climbing (closer, so walls in front of the face don't fade), ForwardRide when moving\r\n"
    L"; faster than anyone runs (a galloping horse: the head leans into the view), blended in between.\r\n"
    L"Forward=0.10\r\n"
    L"ForwardSlow=0.08\r\n"
    L"ForwardRide=0.29\r\n"
    L"; Metres above the head, and to the right of it (negative = left).\r\n"
    L"Up=0.00\r\n"
    L"Side=0.00\r\n"
    L"; Swimming or diving along (the head under 0.6 m above the feet, moving): ForwardSwim instead of Forward, and\r\n"
    L"; UpSwim metres higher (the camera dipped under the water while swimming, and the top of the head showed\r\n"
    L"; swimming up). Treading water uses ForwardSlow and no UpSwim; looking down, UpSwim goes (to see under water\r\n"
    L"; without the top of the head in view).\r\n"
    L"ForwardSwim=0.10\r\n"
    L"UpSwim=0.25\r\n"
    L"; Seconds over which the camera's height follows the head on steps and stairs (the head bobs a few cm at every\r\n"
    L"; step; the game's own camera smooths that out too). 0 = off.\r\n"
    L"StepSmooth=0.10\r\n"
    L"; 1 = the game never fades the player out when its own camera comes close (walls, crouched aiming): the body\r\n"
    L"; stays drawn and its skeleton keeps moving (a faded-out player's skeleton stops: the camera got stuck).\r\n"
    L"NoFade=1\r\n"
    L"; Experimental. 1 = dialogues stay in first person: you look where your character looks, level (the game's\r\n"
    L"; dialogue shots are recognised by their cuts to a narrow lens; story scenes that zoom in without a cut are not).\r\n"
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
    L"; 1 = the camera sits on the head bone of the full-body skeleton (found by the bones around it, kept through\r\n"
    L"; gear changes). 0 = an older way of finding the head (a skeleton search). Leave at 1.\r\n"
    L"UseBodyHead=1\r\n"
    L"; Only used while no head bone is found: the skeleton the search looks for first, by its number of bones.\r\n"
    L"PreferBones=12\r\n"
    L"; Keys that pick the head bone by hand (next / previous bone at head height); the pick is saved below.\r\n"
    L"NextBoneKey=PageUp\r\n"
    L"PrevBoneKey=PageDown\r\n"
    L"; The head bone (written by the mod; -1 = none yet: it is looked for by the bones around it). BodyHeadPrint,\r\n"
    L"; once written, is how it is found again after loads and gear changes. Delete these lines to start afresh.\r\n"
    L"BodyHeadBone=-1\r\n"
    L"BodyHeadLayout=0\r\n"
    L"BodyHeadOffset=0 0 0\r\n"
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
// 1) not: NextSkeletonKey (Home = ReShade's key), Bone= (broke later skeletons), Forward 0.10. The old file is copied to
// .bak-<version> first.
void MigrateIni(int from) {
    static const wchar_t* const kKeep[] = {L"ToggleKey", L"NextBoneKey", L"PrevBoneKey",
                                           L"Forward", L"ForwardSlow", L"ForwardRide", L"ForwardSwim", L"UpSwim", L"Up", L"Side", L"FollowHead", L"Lead",
                                           L"AimShift", L"AimDistance", L"PreferBones", L"ShowInfo", L"StartOn",
                                           L"AimGameCamera", L"UseBodyHead", L"BodyHeadBone", L"BodyHeadLayout",
                                           L"BodyHeadOffset", L"AimBack", L"AimSmooth", L"AimZoom",
                                           L"ZoomSmooth", L"AimHold", L"NoFade", L"FovScale", L"StepSmooth", L"ArrowSide", L"ArrowUp", L"BodyHeadPrint",
                                           L"AimTurnSmooth", L"DialogueFirstPerson", L"DialogueMouseLook", L"DialogueLookKey"};
    std::vector<std::pair<std::wstring, std::wstring>> vals;
    for (const wchar_t* k : kKeep) {
        if (from < 2 && !wcscmp(k, L"Forward")) continue;
        if (from < 6 && !wcscmp(k, L"ShowInfo")) continue;  // the info box is a debug option now: off
        if (from < 4 && !wcscmp(k, L"AimShift")) continue;  // 0.3.0's slide (1) moved the camera off the head: now 0
        const std::wstring v = IniStr(k, L"\x01");
        if (v != L"\x01") vals.emplace_back(k, v);
    }
    const wchar_t* bak = from < 2 ? L".bak-0.1.0" : from < 3 ? L".bak-0.2.0" : from < 4 ? L".bak-0.3.0" : from < 5 ? L".bak-0.8.0"
                                                                                                         : from < 6 ? L".bak-0.8.3"
                                                                                                                    : from < 7 ? L".bak-0.1.0"
                                                                                                                    : from < 8 ? L".bak-0.1.0-v7" : L".bak-0.1.0-v8";
    CopyFileW(g_ini.c_str(), (g_ini + bak).c_str(), FALSE);
    std::vector<wchar_t> test(32768, 0);
    const DWORD testLen = GetPrivateProfileSectionW(L"Test", test.data(), static_cast<DWORD>(test.size()), g_ini.c_str());
    WriteDefaultIni();
    for (const auto& kv : vals) WritePrivateProfileStringW(L"HeadCam", kv.first.c_str(), kv.second.c_str(), g_ini.c_str());
    if (testLen > 0) WritePrivateProfileSectionW(L"Test", test.data(), g_ini.c_str());
    LOG("settings: updated the ini from version %d (copy kept as TrueFirstPersonCamera.ini%ls); your values kept%s%s%s",
        from, bak, from < 2 ? " except Forward" : "", from < 4 ? "; AimShift back to its default" : "",
        from < 6 ? "; the info box (ShowInfo) off: a debug option now" : "");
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
    s.forward = IniFloat(L"Forward", 0.10f, -1.0f, 1.0f);
    s.forwardSlow = IniFloat(L"ForwardSlow", 0.08f, -1.0f, 1.0f);
    s.forwardRide = IniFloat(L"ForwardRide", 0.29f, -1.0f, 1.0f);
    s.forwardSwim = IniFloat(L"ForwardSwim", 0.10f, -1.0f, 1.0f);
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
    s.dialogueFirst = _wtoi(IniStr(L"DialogueFirstPerson", L"0").c_str()) != 0;
    s.dialogueLook = _wtoi(IniStr(L"DialogueMouseLook", L"1").c_str()) != 0;
    s.lookKey = ParseKey(IniStr(L"DialogueLookKey", L"RButton"), VK_RBUTTON);
    s.fovScale = IniFloat(L"FovScale", 1.45f, 0.5f, 2.5f);
    s.stepSmooth = IniFloat(L"StepSmooth", 0.10f, 0.0f, 0.5f);
    s.arrowSide = IniFloat(L"ArrowSide", 0.0f, -2.0f, 2.0f);
    s.arrowUp = IniFloat(L"ArrowUp", 0.0f, -2.0f, 2.0f);
    s.aimTurn = IniFloat(L"AimTurnSmooth", 0.0f, 0.0f, 1.0f);  // (not in the default ini: 0.7.3 test, off)
    {
        const std::wstring pr = IniStr(L"BodyHeadPrint", L"");
        const wchar_t* c = pr.c_str();
        int n = 0;
        for (; n < kPrintN * 3; ++n) {
            wchar_t* e = nullptr;
            const float v = wcstof(c, &e);
            if (e == c || !std::isfinite(v) || std::fabs(v) > 1.0f) break;
            (&s.print[0][0])[n] = v;
            c = e;
        }
        s.havePrint = n == kPrintN * 3;
    }
    s.useBody = _wtoi(IniStr(L"UseBodyHead", L"1").c_str()) != 0;
    s.bodyBone = std::clamp(_wtoi(IniStr(L"BodyHeadBone", L"-1").c_str()), -1, kBodyMaxBones - 1);
    s.bodyLayout = _wtoi(IniStr(L"BodyHeadLayout", L"0").c_str()) != 0 ? 1 : 0;
    {
        float o[3] = {0, 0, 0};
        if (swscanf(IniStr(L"BodyHeadOffset", L"0 0 0").c_str(), L"%f %f %f", &o[0], &o[1], &o[2]) == 3)
            for (int i = 0; i < 3; ++i) s.bodyOff[i] = std::isfinite(o[i]) ? std::clamp(o[i], -1.0f, 1.0f) : 0.0f;
    }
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
    LOG("settings: aim with the game camera at the head %s; body head spot %s, bone %d (layout %d, offset %.3f %.3f %.3f m)",
        s.aimGame ? "on" : "off", s.useBody ? "on" : "off", s.bodyBone, s.bodyLayout, s.bodyOff[0], s.bodyOff[1], s.bodyOff[2]);
    LOG("settings: field of view %.0f %%, steps smoothed over %.2f s, never fade the player %s, dialogues %s, looking "
        "around in them %s (hold %s)", s.fovScale * 100, s.stepSmooth, s.noFade ? "on" : "off",
        s.dialogueFirst ? "in first person" : "with the game's own camera", s.dialogueLook ? "on" : "off",
        KeyText(s.lookKey).c_str());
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
    double lastMatchT = -100.0;  // the last full search of this copy after a failed check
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
bool g_haveLastPose = false;
V3 g_lastPos{};
float g_lastRot[4] = {};
int g_missFrames = 0;
std::atomic<unsigned> g_refound{0}, g_refoundLoad{0};
std::atomic<int> g_refFrom{-1}, g_refTo{-1};
std::atomic<float> g_refDist{0};
float g_print[kPrintN][3];               // the head bone's fingerprint (under g_trackBusy)
bool g_havePrint = false;                // (under g_trackBusy)
std::atomic<bool> g_printOn{false};      // g_havePrint, for the threads that don't take g_trackBusy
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
double g_swimT = 0;                      // the last time the head was under kSwimZ (camera thread, under g_camBusy)
double QpcNow();
std::atomic<unsigned> g_printFound{0};
std::atomic<int> g_printFrom{-1}, g_printTo{-1}, g_printScore{0};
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
std::atomic<unsigned> g_handBacks{0};
std::atomic<float> g_handBackDist{0.0f};
// The game's aiming camera as we moved it (+0x60) minus where the game had it, in the view's frame (right, up), from
// the last aiming frame: the predator arrow starts from the moved camera, but the game flies its view from where it
// had it (0.8.1 recordings), so the view is moved by the same amount.
std::atomic<float> g_aimMovedR{0.0f}, g_aimMovedU{0.0f}, g_arrowSide{0.0f}, g_arrowUp{0.0f};
std::atomic<double> g_aimMovedT{0.0};
std::atomic<float> g_arrowR{0.0f}, g_arrowU{0.0f};  // the aiming camera's move when the camera was handed back (log)
std::atomic<double> g_handBackT{0.0};                 // when it was handed back (never longer than kHandBackMax)
std::atomic<unsigned> g_arrowShifted{0};
std::atomic<float> g_aimTurn{0.0f};
std::atomic<unsigned> g_inPlaceChecksFailed{0}, g_inPlaceFound{0};
std::atomic<int> g_inPlaceFrom{-1}, g_inPlaceTo{-1}, g_inPlaceScore{0};
std::atomic<unsigned> g_turnSmoothed{0};
std::atomic<int> g_bodyBone{-1}, g_bodyLayout{0};   // the learnt head spot on the full-body skeleton (-1 = none)
std::atomic<float> g_bodyOffX{0}, g_bodyOffY{0}, g_bodyOffZ{0};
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
std::atomic<int> g_axis{-1};             // which way the camera looks (learnt): layout * 6 + axis
std::atomic<float> g_axisScore{0};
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

// The full-body skeleton's first transform (0 = not reachable now). Followed every frame: armour changes rebuild the
// objects at the end of the path.
uintptr_t BodyArray(uintptr_t ch) {
    const uintptr_t a = hc::ReadPtr(ch + 0x158);
    if (!a || (!g_standIn && hc::ReadPtr(a) != hc::ExeBase() + kBodyVtable)) return 0;
    const uintptr_t b = hc::ReadPtr(a + 0x158);
    if (!b) return 0;
    const uintptr_t c = hc::ReadPtr(b + 0x158);
    return c ? c + 0x10 : 0;
}
// One body transform: quaternion (+0x00) and model-space position (+0x10), checked.
bool BodyEntry(uintptr_t arr, int i, float* q, V3& pos) {
    float e[7];
    if (!hc::Read(arr + static_cast<uintptr_t>(i) * 0x20, e, sizeof e)) return false;
    const float l = e[0] * e[0] + e[1] * e[1] + e[2] * e[2] + e[3] * e[3];
    if (!(l > 0.96f && l < 1.04f)) return false;
    pos = {e[4], e[5], e[6]};
    if (!(hc::Len(pos) < 3.0f)) return false;
    for (int k = 0; k < 4; ++k) q[k] = e[k];
    return true;
}
bool BodyEntryAt(const float* e, float* q, V3& pos) {
    const float l = e[0] * e[0] + e[1] * e[1] + e[2] * e[2] + e[3] * e[3];
    if (!(l > 0.96f && l < 1.04f)) return false;
    pos = {e[4], e[5], e[6]};
    if (!(hc::Len(pos) < 3.0f)) return false;
    for (int k = 0; k < 4; ++k) q[k] = e[k];
    return true;
}

// The learnt head spot, model space (relative to the character). False = not learnt, switched off or not readable.
bool BodyHeadModel(uintptr_t ch, V3& out) {
    const int bone = g_bodyBone.load(std::memory_order_acquire);
    if (bone < 0 || !g_useBody.load(std::memory_order_relaxed)) return false;
    const uintptr_t arr = BodyArray(ch);
    float q[4];
    V3 pos;
    if (!arr || !BodyEntry(arr, bone, q, pos)) return false;
    const V3 off{g_bodyOffX.load(std::memory_order_relaxed), g_bodyOffY.load(std::memory_order_relaxed),
                 g_bodyOffZ.load(std::memory_order_relaxed)};
    out = pos + Rot(q, g_bodyLayout.load(std::memory_order_relaxed), off, false);
    const float minZ = g_printOn.load(std::memory_order_relaxed) ? kBodyLowZ : kBodyMinZ;  // (swimming, diving)
    return out.z > minZ && out.z < kBodyMaxZ && hc::Len(out) < kMaxBoneDist;
}

float QDot(const float* a, const float* b) { return std::fabs(a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3]); }

// The best match in a copy of the skeleton for a pose (position within tolPos, rotation within tolDot), or -1.
int FindBone(uintptr_t arr, V3 pos, const float* rot, float tolPos, float tolDot, float* distOut) {
    int best = -1;
    float bestScore = 1e9f;
    for (int i = 0; i < kBodyMaxBones; ++i) {
        float q[4];
        V3 p;
        if (!BodyEntry(arr, i, q, p)) continue;
        const float d = hc::Len(p - pos), dot = QDot(q, rot);
        if (d > tolPos || dot < tolDot) continue;
        const float score = d + (1.0f - dot) * 0.5f;
        if (score < bestScore) bestScore = score, best = i, *distOut = d;
    }
    return best;
}

// The fingerprint: the head bone's 16 nearest bones, in its own frame (0.7.1 test: matching the pose saved standing
// picked a bone 14 cm off after a load, the player not standing). One table, used under g_trackBusy only.
struct BoneTab {
    V3 p[kBodyMaxBones];
    float q[kBodyMaxBones][4];
    bool ok[kBodyMaxBones];
};
BoneTab g_tab;
void ReadBones(uintptr_t arr) {
    for (int i = 0; i < kBodyMaxBones; ++i) g_tab.ok[i] = BodyEntry(arr, i, g_tab.q[i], g_tab.p[i]);
}
bool MakePrint(uintptr_t arr, int bone, int layout, float out[kPrintN][3]) {
    if (bone < 0 || bone >= kBodyMaxBones) return false;
    ReadBones(arr);
    if (!g_tab.ok[bone]) return false;
    std::vector<std::pair<float, int>> d;
    for (int i = 0; i < kBodyMaxBones; ++i)
        if (i != bone && g_tab.ok[i])
            if (const float l = hc::Len(g_tab.p[i] - g_tab.p[bone]); l > 0.002f) d.emplace_back(l, i);
    if (d.size() < static_cast<size_t>(kPrintN)) return false;
    std::partial_sort(d.begin(), d.begin() + kPrintN, d.end());
    if (d[kPrintN - 1].first > kPrintMaxDist) return false;
    for (int k = 0; k < kPrintN; ++k) {
        const V3 o = Rot(g_tab.q[bone], layout, g_tab.p[d[k].second] - g_tab.p[bone], true);
        out[k][0] = o.x, out[k][1] = o.y, out[k][2] = o.z;
    }
    return true;
}
// How many of the fingerprint's neighbours sit where they should around bone c (on the table read last). Stops early
// once `need` can't be reached any more.
int PrintScoreAt(int c, const float pr[kPrintN][3], int layout, int need) {
    if (c < 0 || c >= kBodyMaxBones || !g_tab.ok[c]) return 0;
    const float tol2 = kPrintTol * kPrintTol;
    int hit = 0, miss = 0;
    for (int k = 0; k < kPrintN; ++k) {
        const V3 w = g_tab.p[c] + Rot(g_tab.q[c], layout, V3{pr[k][0], pr[k][1], pr[k][2]}, false);
        bool f = false;
        for (int j = 0; j < kBodyMaxBones && !f; ++j) {
            if (j == c || !g_tab.ok[j]) continue;
            const V3 dv = g_tab.p[j] - w;
            f = hc::Dot(dv, dv) < tol2;
        }
        f ? ++hit : ++miss;
        if (kPrintN - miss < need) break;
    }
    return hit;
}
// The bone whose neighbours sit as in the fingerprint (ties: prefer), or -1, on the table read last. *score = the best.
int MatchPrintTab(const float pr[kPrintN][3], int layout, int prefer, int* score) {
    int best = -1, bestScore = -1;
    for (int c = 0; c < kBodyMaxBones; ++c) {
        if (!g_tab.ok[c] || g_tab.p[c].z < kPrintMinZ) continue;
        const int hit = PrintScoreAt(c, pr, layout, std::max(bestScore, kPrintNeed));
        if (hit > bestScore || (hit == bestScore && c == prefer)) best = c, bestScore = hit;
    }
    *score = std::max(bestScore, 0);
    return bestScore >= kPrintNeed ? best : -1;
}
int MatchPrint(uintptr_t arr, const float pr[kPrintN][3], int layout, int prefer, int* score) {
    ReadBones(arr);
    return MatchPrintTab(pr, layout, prefer, score);
}

// The head spot from the full-body skeleton, following the head bone when the game rebuilds the skeleton (camera
// thread). Each copy of the skeleton (there are two at a time, swapped every frame or two) gets its own index: a copy
// seen before keeps it; a new copy (gear change, a loaded save) is searched for the bone where the head was a frame
// earlier (or, after a load, where it was when last saved standing).
bool BodyHeadTrack(uintptr_t ch, V3& out, TrackInfo* info = nullptr) {
    const int saved = g_bodyBone.load(std::memory_order_acquire);
    if (saved < 0 || !g_useBody.load(std::memory_order_relaxed)) return false;
    const uintptr_t arr = BodyArray(ch);
    if (!arr) return false;
    if (g_trackBusy.test_and_set(std::memory_order_acquire)) {  // another camera: plain
        if (info) info->fallback = true;
        return BodyHeadModel(ch, out);
    }
    const unsigned serial = g_trackSerial.load(std::memory_order_acquire);
    if (serial != g_trackSeen) {  // picked by hand / changed in the ini / a new character: trust the index once
        g_trackSeen = serial;
        g_known[0] = g_known[1] = KnownCopy{};
        g_prevTab[0].have = g_prevTab[1].have = false;
        g_prevTab[0].staleRun = g_prevTab[1].staleRun = 0;
        g_haveLive = false;
        g_haveLastPose = false, g_missFrames = 0;
    }
    int bone = -1;
    for (const KnownCopy& k : g_known)
        if (k.arr == arr) bone = k.bone;
    if (bone < 0) {  // a copy not seen yet
        float dist = 0;
        int found = -1;
        if (g_haveLastPose) {
            const float tol = std::min(kRefindMax, kRefindPos + kRefindGrow * g_missFrames);
            found = FindBone(arr, g_lastPos, g_lastRot, tol, kRefindDot, &dist);
            if (found >= 0 && found != saved) {
                g_refFrom.store(saved), g_refTo.store(found), g_refDist.store(dist);
                g_refound.fetch_add(1, std::memory_order_relaxed);
            }
        } else if (g_havePrint) {  // after a load (or the first time): the bone with its neighbours as remembered
            int score = 0;
            found = MatchPrint(arr, g_print, g_bodyLayout.load(std::memory_order_relaxed), saved, &score);
            g_printFrom.store(saved), g_printTo.store(found), g_printScore.store(score);
            g_printFound.fetch_add(1, std::memory_order_relaxed);
            if (found < 0) found = saved;  // not recognised: the number as saved
        } else {
            found = saved;  // no fingerprint yet: the saved number as it is
        }
        if (found < 0) {
            ++g_missFrames;
            g_trackBusy.clear(std::memory_order_release);
            return false;  // the camera holds its spot meanwhile
        }
        g_known[g_knownNext] = {arr, found};
        g_prevTab[g_knownNext].have = false, g_prevTab[g_knownNext].staleRun = 0;
        g_knownNext ^= 1;
        bone = found;
        if (found != saved) g_bodyBone.store(found, std::memory_order_release);
    }
    // Every frame: is this still the head bone? The game can rebuild a copy in place - same address, bones renumbered
    // (0.7.4 test: a dodge-roll left the camera on a bone at chest height, shaking, until the player looked behind).
    // Its neighbours tell (the fingerprint); if they don't fit, search this copy for them (at most every 0.25 s).
    const int layout = g_bodyLayout.load(std::memory_order_relaxed);
    ReadBones(arr);
    int printScore = -1, movedCount = -1;
    if (g_havePrint) {
        printScore = PrintScoreAt(bone, g_print, layout, kPrintN);
        if (printScore < kPrintNeed) {
            g_inPlaceChecksFailed.fetch_add(1, std::memory_order_relaxed);
            KnownCopy* me = nullptr;
            for (KnownCopy& k : g_known)
                if (k.arr == arr) me = &k;
            LARGE_INTEGER qc, qf;
            QueryPerformanceCounter(&qc);
            QueryPerformanceFrequency(&qf);
            const double tn = static_cast<double>(qc.QuadPart) / qf.QuadPart;
            if (me && tn - me->lastMatchT > kInPlaceMatchGap) {
                me->lastMatchT = tn;
                int score = 0;
                const int found = MatchPrintTab(g_print, layout, bone, &score);
                if (found >= 0 && found != bone) {  // found elsewhere: follow it (otherwise keep the number: cloth moving?)
                    g_inPlaceFrom.store(bone), g_inPlaceTo.store(found), g_inPlaceScore.store(score);
                    g_inPlaceFound.fetch_add(1, std::memory_order_relaxed);
                    me->bone = bone = found;
                    if (found != saved) g_bodyBone.store(found, std::memory_order_release);
                }
            }
        }
    }
    // Frozen? (the head bone still while the body moves): follow the nearest bone that still moves.
    bool anchored = false;
    V3 anchorPos{};
    int slot = -1;
    for (int i = 0; i < 2; ++i)
        if (g_known[i].arr == arr) slot = i;
    if (slot >= 0 && bone >= 0 && bone < kBodyMaxBones) {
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
                LARGE_INTEGER qc, qf;
                QueryPerformanceCounter(&qc);
                QueryPerformanceFrequency(&qf);
                const double tq = static_cast<double>(qc.QuadPart) / qf.QuadPart;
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
                    if (best >= 0) pv.anchorOff = Rot(pv.q[best], layout, pv.p[bone] - pv.p[best], true);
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
                anchorPos = g_tab.p[pv.anchor] + Rot(g_tab.q[pv.anchor], layout, pv.anchorOff, false);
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
        g_lastPos = pos, g_haveLastPose = true, g_missFrames = 0;
        for (int k = 0; k < 4; ++k) g_lastRot[k] = q[k];
        const V3 off{g_bodyOffX.load(std::memory_order_relaxed), g_bodyOffY.load(std::memory_order_relaxed),
                     g_bodyOffZ.load(std::memory_order_relaxed)};
        out = pos + Rot(q, g_bodyLayout.load(std::memory_order_relaxed), off, false);
        // checked by its neighbours this frame: lower allowed (swimming, diving)
        const float minZ = printScore >= kPrintNeed ? kBodyLowZ : kBodyMinZ;
        ok = out.z > minZ && out.z < kBodyMaxZ && hc::Len(out) < kMaxBoneDist;
        if (ok) g_headZ.store(out.z, std::memory_order_relaxed), g_headZT.store(QpcNow(), std::memory_order_relaxed);
    }
    bool stale = false;
    if (ok) {
        if (slot >= 0 && g_prevTab[slot].staleRun >= kStaleReads && g_haveLive) {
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
        info->got = true, info->anchored = anchored, info->arr = arr, info->bone = bone, info->score = printScore;
        info->moved = movedCount, info->hz = ok ? out.z : 0.0f;
        for (int i = 0; i < kBodyMaxBones; ++i)
            if (g_tab.ok[i]) {
                ++info->nOk;
                if (info->top < 0 || g_tab.p[i].z > info->topZ) info->top = i, info->topZ = g_tab.p[i].z;
            }
        for (const KnownCopy& k : g_known)  // the other copy's head, read now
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
    alignas(16) float m[16];
    if (!hc::CharacterMatrix(ch, m)) return;
    const V3 root{m[12], m[13], m[14]};
    const V3 p{pos[0], pos[1], pos[2]};
    const float d = hc::Len(p - root);
    if (!(d < kMaxCamDist)) {  // menus, the map, far cameras: left alone - except the predator arrow's view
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
                if (tq - g_headZT.load(std::memory_order_relaxed) < kSwimFresh && hz < kSwimZ) {
                    if (!swimming) {
                        g_swimStarts.fetch_add(1, std::memory_order_relaxed), g_swimStartZ.store(hz, std::memory_order_relaxed);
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
            {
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
            const bool aiming = !swimming && !talking && fov < base * (1.0f - kAimFovDrop);
            if (!aiming && !swimming && !talking && dt > 0)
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
        // Learn which axis of the camera's rotation is "forward": the third-person camera looks at the character.
        if (g_axis.load(std::memory_order_relaxed) < 0 && d > 1.0f && d < 10.0f) {
            V3 dir = (root + V3{0, 0, kLookHeight}) - p;
            const float l = hc::Len(dir);
            if (l > 0.5f) {
                dir = dir * (1.0f / l);
                for (int c = 0; c < 12; ++c) g_acc[c] += hc::Dot(Axis(quat, c), dir);
                if (++g_accN >= kCalibSamples) {
                    int best = 0;
                    for (int c = 1; c < 12; ++c)
                        if (g_acc[c] > g_acc[best]) best = c;
                    const float score = static_cast<float>(g_acc[best] / g_accN);
                    g_axisScore.store(score);
                    if (score >= kCalibMinScore) g_axis.store(best);
                    for (double& a : g_acc) a = 0;
                    g_accN = 0;
                }
            }
        }
        if (haveHq) LearnHead(hq, vel);
        g_camBusy.clear(std::memory_order_release);
    }

    if (!g_headOn.load(std::memory_order_relaxed)) return;
    {
        const bool swim = g_swimming.load(std::memory_order_relaxed);  // (the diving camera sits 4-5 m away)
        const bool aimingAny =
            !swim && (g_aiming.load(std::memory_order_relaxed) || g_aimEarly.load(std::memory_order_relaxed));
        bool handed = g_handedBack.load(std::memory_order_relaxed);
        if (!handed && aimingAny && d > kHandBackDist) {
            handed = true;
            g_handBacks.fetch_add(1, std::memory_order_relaxed);
            g_handBackT.store(QpcNow(), std::memory_order_relaxed);
            g_arrowR.store(g_aimMovedR.load(std::memory_order_relaxed), std::memory_order_relaxed);
            g_arrowU.store(g_aimMovedU.load(std::memory_order_relaxed), std::memory_order_relaxed);
        } else if (handed && (swim || d < kRetakeDist || (!aimingAny && d < kHandBackDist) ||
                              QpcNow() - g_handBackT.load(std::memory_order_relaxed) > kHandBackMax)) {
            handed = false;
        }
        g_handedBack.store(handed, std::memory_order_relaxed);
        if (handed) {
            if (d > g_handBackDist.load(std::memory_order_relaxed)) g_handBackDist.store(d, std::memory_order_relaxed);
            g_wroteGameCam.store(false, std::memory_order_relaxed);
            ArrowView(pos, p, quat);  // the game's own view and field of view, moved ArrowSide / ArrowUp
            return;
        }
    }
    const bool talking = g_talking.load(std::memory_order_relaxed);
    if (talking) {
        g_talkFrames.fetch_add(1, std::memory_order_relaxed);
        if (!g_talkFirst.load(std::memory_order_relaxed)) return;  // DialogueFirstPerson=0: the game's own shots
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
    // The learnt head spot on the full-body skeleton first (it survives headwear changes), else the skeleton in use.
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
    } else if (g_bodyBone.load(std::memory_order_relaxed) >= 0 && g_useBody.load(std::memory_order_relaxed)) {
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
    // Dialogues in first person: the view looks where the head looks (its front, learnt while playing), smoothed;
    // afterwards it goes back to the game's view over kTalkBlend s. Not learnt yet: the body's front.
    float talkW = 0.0f, playQ[4] = {0, 0, 0, 1};
    bool havePlayQ = false;
    {
        const int layout = g_bodyLayout.load(std::memory_order_relaxed);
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
            const V3 head = t + step * g_lead.load(std::memory_order_relaxed);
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
        if (g_swimming.load(std::memory_order_relaxed) || talking) early = false;  // (diving, dialogue lenses)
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
    const float convW = g_convW.load(std::memory_order_relaxed) * (1.0f - talkW);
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
        WriteQ(quat, layout, shown);
    }
    pos[0] = out.x, pos[1] = out.y, pos[2] = out.z;
    g_overrides.fetch_add(1, std::memory_order_relaxed);
    // The field of view drawn: AimZoom of the game's aiming zoom (below the usual value), eased over ZoomSmooth s.
    if (fovOut && *fovOut > 0.05f && *fovOut < 3.5f) {
        const float usual = g_fovBase.load(std::memory_order_relaxed), keep = g_aimZoom.load(std::memory_order_relaxed);
        float want = *fovOut;
        if (talking && usual > 0) want = usual;  // dialogues: the usual view, not the dialogue camera's lens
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
ULONGLONG g_testPickAt = 0;  // [Test] PickAfter=<s>: one PageUp on the full-body skeleton (stand-in)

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
    g_aimGame.store(g_cfg.aimGame);
    g_aimBack.store(g_cfg.aimBack);
    g_aimSmooth.store(g_cfg.aimSmooth);
    g_aimZoom.store(g_cfg.aimZoom);
    g_zoomSmooth.store(g_cfg.zoomSmooth);
    g_aimHold.store(g_cfg.aimHold);
    g_noFade.store(g_cfg.noFade);
    g_talkFirst.store(g_cfg.dialogueFirst);
    g_talkLook.store(g_cfg.dialogueLook);
    g_lookKey.store(g_cfg.lookKey);
    g_fovScale.store(g_cfg.fovScale);
    g_stepSmooth.store(g_cfg.stepSmooth);
    g_arrowSide.store(g_cfg.arrowSide);
    g_arrowUp.store(g_cfg.arrowUp);
    g_aimTurn.store(g_cfg.aimTurn);
    while (g_trackBusy.test_and_set(std::memory_order_acquire)) {
    }
    g_havePrint = g_cfg.havePrint;
    if (g_havePrint) std::memcpy(g_print, g_cfg.print, sizeof g_print);
    g_printOn.store(g_havePrint, std::memory_order_relaxed);
    g_trackBusy.clear(std::memory_order_release);
    g_useBody.store(g_cfg.useBody);
    if (g_cfg.bodyBone != g_bodyBone.load() || g_cfg.bodyLayout != g_bodyLayout.load() || g_cfg.bodyOff[0] != g_bodyOffX.load() ||
        g_cfg.bodyOff[1] != g_bodyOffY.load() || g_cfg.bodyOff[2] != g_bodyOffZ.load()) {
        g_bodyBone.store(-1, std::memory_order_release);  // never a half-changed spot
        g_bodyOffX.store(g_cfg.bodyOff[0]), g_bodyOffY.store(g_cfg.bodyOff[1]), g_bodyOffZ.store(g_cfg.bodyOff[2]);
        g_bodyLayout.store(g_cfg.bodyLayout);
        g_bodyBone.store(g_cfg.bodyBone, std::memory_order_release);
        g_trackSerial.fetch_add(1, std::memory_order_release);
    }
    if (!g_prefFromKey) g_prefCount = g_cfg.preferBones, g_prefKind = bones::QuatPos, g_prefModel = false;
}

// The fingerprint into the ini (and the settings in use).
void SavePrint(const float pr[kPrintN][3]) {
    std::wstring v;
    for (int i = 0; i < kPrintN; ++i)
        for (int c = 0; c < 3; ++c) {
            wchar_t b[24];
            swprintf(b, 24, L"%s%.4f", v.empty() ? L"" : L" ", pr[i][c]);
            v += b;
        }
    WritePrivateProfileStringW(L"HeadCam", L"BodyHeadPrint", v.c_str(), g_ini.c_str());
    g_cfg.havePrint = true;
    std::memcpy(g_cfg.print, pr, sizeof g_cfg.print);
}

// Remember the bones around the head bone (worker; standing still). From then on a load or another gear finds it by
// them, whatever its number.
void TakePrint() {
    float pr[kPrintN][3];
    while (g_trackBusy.test_and_set(std::memory_order_acquire)) {
    }
    const KnownCopy k = g_known[g_knownNext ^ 1];  // the copy seen last
    const int layout = g_bodyLayout.load(std::memory_order_relaxed);
    const bool ok = k.arr && k.bone >= 0 && MakePrint(k.arr, k.bone, layout, pr);
    if (ok) std::memcpy(g_print, pr, sizeof pr), g_havePrint = true, g_printOn.store(true, std::memory_order_relaxed);
    g_trackBusy.clear(std::memory_order_release);
    if (!ok) {
        LOG("head bone: couldn't remember the bones around it (bone %d: fewer than %d within %.0f cm); trying again later",
            k.bone, kPrintN, kPrintMaxDist * 100);
        return;
    }
    SavePrint(pr);
    LOG("head bone: the bones around bone %d remembered: after loads and in other gear it is found by them", k.bone);
}

// (0.7.2 read the gamepad's left trigger here from the worker; removed in 0.7.3: XInput calls from our thread go through
// the Survival mod's XInput hook and would take its "new press" edges from the game. A crash on load followed 0.7.2,
// cause unproven; this was the only new code running with the head camera off.)

void SaveBodyHead(int bone, int layout, V3 off) {
    wchar_t v[96];
    swprintf(v, 96, L"%.4f %.4f %.4f", off.x, off.y, off.z);
    WritePrivateProfileStringW(L"HeadCam", L"BodyHeadOffset", v, g_ini.c_str());
    WritePrivateProfileStringW(L"HeadCam", L"BodyHeadLayout", layout ? L"1" : L"0", g_ini.c_str());
    swprintf(v, 96, L"%d", bone);
    WritePrivateProfileStringW(L"HeadCam", L"BodyHeadBone", v, g_ini.c_str());
    g_cfg.bodyBone = bone, g_cfg.bodyLayout = layout, g_cfg.bodyOff[0] = off.x, g_cfg.bodyOff[1] = off.y, g_cfg.bodyOff[2] = off.z;
}

// No head bone saved yet (a new player, or the lines deleted): the bone whose neighbours sit as in the fingerprint -
// the player's own if one is saved, else the one taken on the game's characters (kDefaultPrint). Found = saved, like a
// pick, with this character's own fingerprint. False = not found (the skeleton search and PageUp still work).
bool AutoFindHead(uintptr_t ch, int* scoreOut) {
    const uintptr_t arr = BodyArray(ch);
    if (!arr) return false;
    const bool own = g_cfg.havePrint;
    const int layout = own ? g_cfg.bodyLayout : 0;
    const float(*pr)[3] = kDefaultPrint;
    if (own) pr = g_cfg.print;
    float mine[kPrintN][3];
    int score = 0;
    while (g_trackBusy.test_and_set(std::memory_order_acquire)) {
    }
    ReadBones(arr);
    const int found = MatchPrintTab(pr, layout, -1, &score);
    const float z = found >= 0 ? g_tab.p[found].z : 0.0f;
    const bool made = found >= 0 && MakePrint(arr, found, layout, mine);
    g_trackBusy.clear(std::memory_order_release);
    *scoreOut = score;
    if (found < 0) return false;
    if (made) SavePrint(mine);
    else SavePrint(pr);
    SaveBodyHead(found, layout, V3{});
    ApplySettings();
    g_trackSerial.fetch_add(1, std::memory_order_release);
    LOG("head bone: found by the bones around it (%d of %d in place, %s fingerprint): body bone %d, %.2f m up; saved", score,
        kPrintN, own ? "your saved" : "the built-in", found, z);
    return true;
}

// PageUp / PageDown on the full-body skeleton: the bones at head height (1.3..2.0 m above the feet now), in index
// order. The first press takes the one nearest to the spot the camera is at; each press saves the pick (offset 0:
// Forward / Up / Side place the camera from there). False = no full-body skeleton (the old bone keys then).
bool PickBodyBone(uintptr_t ch, int dir) {
    const uintptr_t arr = BodyArray(ch);
    alignas(16) float m[16];
    if (!arr || !hc::CharacterMatrix(ch, m)) return false;
    std::vector<int> list;
    std::vector<V3> where;
    for (int i = 0; i < kBodyMaxBones; ++i) {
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
    const int cur = g_bodyBone.load();
    int k = -1;
    for (size_t j = 0; j < list.size(); ++j)
        if (list[j] == cur) k = static_cast<int>(j);
    const bool learnt = g_cfg.bodyOff[0] != 0 || g_cfg.bodyOff[1] != 0 || g_cfg.bodyOff[2] != 0;
    if (k >= 0 && !learnt) {
        k = (k + dir + static_cast<int>(list.size())) % static_cast<int>(list.size());
    } else {  // first pick (or from a learnt spot): the bone nearest to where the camera's head spot is now
        const V3 h{g_headLX.load(), g_headLY.load(), g_headLZ.load()};
        float best = 1e9f;
        for (size_t j = 0; j < list.size(); ++j)
            if (const float d = hc::Len(where[j] - h); d < best) best = d, k = static_cast<int>(j);
        if (!g_haveHeadL.load()) k = 0;
    }
    float q[4];
    V3 pos;
    BodyEntry(arr, list[k], q, pos);
    WritePrivateProfileStringW(L"HeadCam", L"BodyHeadPrint", L"", g_ini.c_str());
    g_cfg.havePrint = false;
    SaveBodyHead(list[k], 0, V3{});
    ApplySettings();
    g_trackSerial.fetch_add(1, std::memory_order_release);
    LOG("head bone: body bone %d (%d of %zu at head height), %.2f m above the feet; saved", list[k], k + 1, list.size(),
        ToWorld(m, pos).z - m[14]);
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
    unsigned lastRefound = 0, lastRefoundLoad = 0;
    V3 stillRoot{};
    ULONGLONG stillSince = 0, lastPrintTry = 0, lastAutoFind = 0;
    bool loggedAutoFail = false;
    unsigned lastPrintFound = 0, lastInPlace = 0, lastFrozenEv = 0, lastFrozenNo = 0, lastSwimStarts = 0;
    ULONGLONG lastFrozenLog = 0, lastStaleLog = 0, lastGameFovCheck = 0;
    unsigned lastStale = 0, statStale = 0, lastHandBack = 0;
    unsigned lastTalkStarts = 0, lastTalkEnds = 0, lastTalkFrames = 0;
    int loggedTalkAxis = -1;
    POINT lookCursor{};
    bool haveLookCursor = false;
    unsigned lookCursorBack = 0;
    ULONGLONG lastGameFovFile = 0;
    float loggedGameFov = -1, loggedFovScale = -1;
    FILETIME iniTime = IniTime();
    for (;;) {
        Sleep(15);
        const ULONGLONG now = GetTickCount64();
        const uintptr_t ch = hc::Character();
        if (ch != lastChar) {
            LOG("character: %p%s", reinterpret_cast<void*>(ch), ch ? "" : " (none: loading or title screen)");
            lastChar = ch;
            g_char.store(ch);
            g_boneEntry.store(0);
            g_haveLocal.store(false);
            g_runs.clear();
            g_run = -1;
            g_axis.store(-1);
            g_calibReset.store(true);
            g_headFwd.store(-1), g_headUp.store(-1);
            g_headReset.store(true);
            g_headRunKind = g_headRunCount = -1;
            loggedAxis = loggedHeadFwd = loggedHeadUp = -1;
            searchAt = ch ? now + kSearchDelayMs : 0;
            noHeadTries = preferTries = upgradeTries = 0, upgradeAt = 0;
            g_fovBase.store(0);
            g_trackSerial.fetch_add(1, std::memory_order_release);  // a new character: find the head bone afresh
            lastAutoFind = 0, loggedAutoFail = false;
            bodyWorks = loggedBodyMode = false, bodyFails = 0, lastBodyArr = 0;
        }
        if (const uintptr_t c = g_newCam.exchange(0))
            LOG("camera: a camera object near the player: %p (vtable exe+0x%llX), %.2f m from the feet", reinterpret_cast<void*>(c),
                static_cast<unsigned long long>(hc::ReadPtr(c) - hc::ExeBase()), g_camDist.load());
        const int axis = g_axis.load();
        if (axis != loggedAxis && axis >= 0) {
            LOG("camera: it looks along %s of its rotation (score %.2f of 1)", AxisName(axis), g_axisScore.load());
            loggedAxis = axis;
        }
        const int hf = g_headFwd.load(), hu = g_headUp.load();
        if (hf != loggedHeadFwd && hf >= 0) LOG("head: the bone's front is %s (score %.2f of 1)", AxisName(hf), g_headFwdScore.load());
        if (hu != loggedHeadUp && hu >= 0) LOG("head: the bone's top is %s (score %.2f of 1)", AxisName(hu), g_headUpScore.load());
        loggedHeadFwd = hf, loggedHeadUp = hu;

        // The head bone found again under another number (gear change, a save loaded in other gear): log and keep it.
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
            LOG("swimming: the head is %.2f m above the feet (under %.1f m): the field of view is not taken for aiming, nor "
                "a far camera for the predator arrow, until it has been higher for %.1f s (%u time(s))",
                g_swimStartZ.load(), kSwimZ, kSwimHold, sw - lastSwimStarts);
            lastSwimStarts = sw;
        }
        if (const unsigned ts = g_talkStarts.load(); ts != lastTalkStarts) {
            LOG("dialogue: the game's camera cut to a %.0f %% field of view, %.1f m from the feet: a dialogue (%u so far) - %s",
                g_talkStartFov.load() * 100, g_talkStartDist.load(), ts,
                !g_talkFirst.load()        ? "the game's own camera (DialogueFirstPerson=0)"
                : g_talkFrontOk.load() ? "first person, looking where the head looks"
                                           : "first person, looking where the body faces (the head's front not learnt yet)");
            lastTalkStarts = ts;
        }
        if (const unsigned te = g_talkEnds.load(); te != lastTalkEnds) {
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
        if (const unsigned hb = g_handBacks.load(); hb != lastHandBack && !g_handedBack.load()) {
            LOG("camera: the game's camera flew off while aiming (up to %.1f m: the predator arrow?) - left to the game "
                "until it came back (%u time(s) so far); its view moved %+.2f m right, %+.2f m up (ArrowSide / ArrowUp) "
                "in %u frames; the aiming camera had been moved %+.2f m right, %+.2f m up", g_handBackDist.exchange(0), hb,
                g_arrowSide.load(), g_arrowUp.load(), g_arrowShifted.exchange(0), g_arrowR.load(), g_arrowU.load());
            lastHandBack = hb;
        }
        if (const unsigned se = g_staleEvents.load(); se != lastStale && now - lastStaleLog > 3000) {
            LOG("skeleton: the game stopped updating a copy of the body skeleton (%u time(s) since the last line); the "
                "camera keeps the last live head spot meanwhile", se - lastStale);
            lastStale = se, lastStaleLog = now;
        }
        if (const unsigned ip = g_inPlaceFound.load(); ip != lastInPlace) {
            lastInPlace = ip;
            LOG("head bone: the skeleton was rebuilt in place (same address, bones renumbered): number %d is now %d "
                "(recognised by %d of %d neighbours)", g_inPlaceFrom.load(), g_inPlaceTo.load(), g_inPlaceScore.load(), kPrintN);
        }
        if (const unsigned pf = g_printFound.load(); pf != lastPrintFound) {
            lastPrintFound = pf;
            const int from = g_printFrom.load(), to = g_printTo.load();
            if (to < 0)
                LOG("head bone: not recognised by the bones around it (best %d of %d in place): kept number %d",
                    g_printScore.load(), kPrintN, from);
            else
                LOG("head bone: recognised by the bones around it (%d of %d in place): number %d%s", g_printScore.load(),
                    kPrintN, to, to == from ? " (as saved)" : (" (was " + std::to_string(from) + ")").c_str());
        }
        if (const unsigned r = g_refound.load(), rl = g_refoundLoad.load(); r != lastRefound || rl != lastRefoundLoad) {
            LOG("head bone: the skeleton was %s: head bone %d is now number %d (%.1f cm from where it was)",
                rl != lastRefoundLoad ? "loaded in other gear" : "rebuilt (gear change)", g_refFrom.load(), g_refTo.load(),
                g_refDist.load() * 100);
            lastRefound = r, lastRefoundLoad = rl;
        }
        if (const int b = g_bodyBone.load(); b >= 0 && b != g_cfg.bodyBone)
            SaveBodyHead(b, g_cfg.bodyLayout, V3{g_cfg.bodyOff[0], g_cfg.bodyOff[1], g_cfg.bodyOff[2]});
        // Standing still 5 s: remember the bones around the head bone, to find it again after loads and gear changes
        // (not while the Mod Menu is open)
        if (ch && bodyWorks && !ModMenuOpen()) {
            alignas(16) float m[16];
            if (hc::CharacterMatrix(ch, m)) {
                const V3 root{m[12], m[13], m[14]};
                if (hc::Len(root - stillRoot) > 0.02f || !stillSince) {
                    stillRoot = root, stillSince = now;
                } else if (now - stillSince > kPrintStillMs && !g_cfg.havePrint && g_haveLastPose &&
                           (!lastPrintTry || now - lastPrintTry > kPrintRetryMs)) {
                    lastPrintTry = now;
                    TakePrint();
                }
            }
        } else {
            stillSince = 0;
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
            g_testPickAt = 0;
            if (PickBodyBone(ch, 1)) searchAt = 0, upgradeAt = 0;
        }
        // No head bone saved: look for it by the bones around it
        if (ch && g_useBody.load() && g_bodyBone.load() < 0 && (!lastAutoFind || now - lastAutoFind > kAutoFindMs)) {
            lastAutoFind = now;
            int score = 0;
            if (AutoFindHead(ch, &score)) {
                searchAt = 0, upgradeAt = 0;
            } else if (!loggedAutoFail && BodyArray(ch)) {
                loggedAutoFail = true;
                LOG("head bone: not found by the bones around it yet (best %d of %d in place); still looking - PageUp / "
                    "PageDown pick one by hand", score, kPrintN);
            }
        }

        // The head bone on the full-body skeleton: when it works, no skeleton search is needed.
        if (ch && g_bodyBone.load() >= 0 && g_useBody.load()) {
            V3 hm;
            const bool ok = BodyHeadModel(ch, hm);
            if (ok) {
                bodyFails = 0;
                if (!bodyWorks) LOG("body head: using the learnt head spot on the full-body skeleton (body bone %d, %.2f m "
                                    "above the feet); no skeleton search needed", g_bodyBone.load(), hm.z);
                bodyWorks = true;
            } else if (bodyWorks && ++bodyFails >= 60) {  // ~1 s
                LOG("body head: the learnt spot is not readable for 1 s; the skeleton search takes over meanwhile");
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
            LOG("bones: search skipped: the learnt body head spot works");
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
            LOG("stats: field of view %.3f (usual %.3f), aiming frames %u, camera cuts %u, dialogue frames %u", g_fov.load(),
                g_fovBase.load(), af - lastAimFrames, cu - lastCuts, tf - lastTalkFrames);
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
        if (!ch) info.push_back("no character (loading?)");
        else if (bodyWorks) {
            const bool learnt = g_cfg.bodyOff[0] != 0 || g_cfg.bodyOff[1] != 0 || g_cfg.bodyOff[2] != 0;
            std::snprintf(buf, sizeof buf, "head: full-body skeleton, bone %d (%s)   [%s]/[%s] other bones at head height",
                          g_bodyBone.load(), learnt ? "learnt from the hood" : "picked, saved", KeyText(g_cfg.nextKey).c_str(),
                          KeyText(g_cfg.prevKey).c_str());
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
        std::snprintf(buf, sizeof buf, "view direction: %s", axis >= 0 ? "learnt" : "learning (use a normal third-person camera)");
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
    if (!g_cfg.showInfo) return;
    std::vector<std::string> lines;
    {
        std::lock_guard<std::mutex> l(g_infoLock);
        lines = g_info;
    }
    if (lines.empty()) return;
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const float scale = rc.bottom > 0 ? rc.bottom / 1080.0f : 1.0f;
    const float size = kInfoSize * scale;
    ImFont* font = ImGui::GetFont();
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
    if (const UINT after = GetPrivateProfileIntW(L"Test", L"PickAfter", 0, g_ini.c_str()))
        g_testPickAt = GetTickCount64() + after * 1000ull;
    if (!hc::InitCharacter()) return 0;
    Sleep(2000);
    startup::HookSetupLock hookLock;
    const bool camOk = camhook::Install(&OnCamera);
    const bool overlayOk = overlay::Install(nullptr, Frame, L"");
    g_inputOk.store(input::Install());  // (looking around in dialogues: the mouse's movement kept from the game)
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
