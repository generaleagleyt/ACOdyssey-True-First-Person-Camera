// Stand-in for True First Person Camera: a window, the game's camera copy (the same 18 bytes the plugin looks
// for, inside a small function in an executable section), a fake character with a fake skeleton, and a "camera
// thread" that runs the copy every 16 ms. The fake body "fades" (a float in the character's component goes 1 -> 0)
// while the drawn camera is within 0.5 m of the head, like the game.
//
// Usage: HeadCamTest.exe <plugin folder> <seconds> [aim | aimgame | pick | zoom | hold | print | freeze | aimclear |
//        stale | fov | step | arrow | airkill | ride | swim | talk | talkgame | nolist]   (each mode's setup and checks are described where it is set below)
// Prints the camera's drawn position at a few moments and "head camera ... OK/FAIL". With "aim" the game "aims" from
// 16 to 22 s (its field of view drops from 1.0 to 0.8) and the drawn camera must sit on the game's aim line at 20 s
// (x 100, z 51.6: straight ahead of the game camera) with AimShift=1: "aim line OK/FAIL". "aimgame" (AimShift=0,
// AimGameCamera=1): the same aiming, but the game camera's own position (+0x60) must be on the head camera's line
// of view, AimBack (1 m) behind it: (100.59, 199.10, 51.77).
// "pick" ([Test] PickAfter=8, PickPresses=2; the bone list only through the character's skeleton component): two
// PageUps step from the head (37) to bones 38 and 39; the drawn camera must sit on 39 (100.00, 200.10, 51.56) from
// 12 s on, also after the rebuild at 18 s, and after the body skeleton is rebuilt somewhere else at 20 s with its bones
// renumbered (the head becomes 12, bone 39 becomes 13; the bone list says so); the ini must keep BoneId=10000027.
#include <windows.h>

#include <cmath>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

// The full-body skeleton's bones as the game lays them out: 0x20 bytes each, position (x, y, z, 0) then rotation
// (x, y, z, w). E(c, i)[k] reads them in the order the tests were written in: k 0..3 the rotation, 4..6 the position.
struct BoneRef {
    uint8_t* b;
    float& operator[](int k) const { return reinterpret_cast<float*>(b)[k < 4 ? 4 + k : k - 4]; }
};
static BoneRef E(uint8_t* c, int i) { return {c + i * 0x20}; }
// v turned by quaternion q (x, y, z, w)
static void RotQ(const BoneRef& q, const float v[3], float out[3]) {
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    const float tx = 2 * (y * v[2] - z * v[1]), ty = 2 * (z * v[0] - x * v[2]), tz = 2 * (x * v[1] - y * v[0]);
    out[0] = v[0] + w * tx + (y * tz - z * ty), out[1] = v[1] + w * ty + (z * tx - x * tz), out[2] = v[2] + w * tz + (x * ty - y * tx);
}
// The game's bone list (main.cpp kCompBoneList): at +0x38 {u32 bone ID, u16 number, u16} sorted by ID, at +0x40 the
// count << 17 (low bits: other flags). Bone k's ID here: the head's real one for 37, else 0x10000000 + k; num[k] = its
// number now.
constexpr int kListBones = 64;
constexpr uint32_t kHeadId = 0x07C159A2;
static uint32_t BoneIdOf(int k) { return k == 37 ? kHeadId : 0x10000000u + k; }
static void WriteList(uint8_t* x, const int* num) {
    uint8_t* e = *reinterpret_cast<uint8_t**>(x + 0x38);
    int j = 0;
    auto put = [&](int k) {
        *reinterpret_cast<uint32_t*>(e + j * 8) = BoneIdOf(k);
        *reinterpret_cast<uint16_t*>(e + j * 8 + 4) = static_cast<uint16_t>(num[k]);
        ++j;
    };
    put(37);  // (the head's ID is the lowest)
    for (int k = 0; k < kListBones; ++k)
        if (k != 37) put(k);
    *reinterpret_cast<uint32_t*>(x + 0x40) = (static_cast<uint32_t>(kListBones) << 17) | 0x5A;
}

#pragma section(".hcsite", read, execute)
// push rsi; push rdi; sub rsp,28h; mov rsi,rcx; movaps xmm0,[rsi+60h]; movaps xmm1,[rsi+70h]; lea rdi,[rsi+0A0h];
// mov eax,[rsi+80h]; <the game's 18 bytes>; add rsp,28h; pop rdi; pop rsi; ret
#pragma comment(linker, "/SECTION:.hcsite,ER")
__declspec(allocate(".hcsite")) unsigned char kFakeCamera[] = {
    0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x48, 0x89, 0xCE, 0x0F, 0x28, 0x46, 0x60, 0x0F, 0x28, 0x4E, 0x70,
    0x48, 0x8D, 0xBE, 0xA0, 0x00, 0x00, 0x00, 0x8B, 0x86, 0x80, 0x00, 0x00, 0x00,
    0x66, 0x0F, 0x7F, 0x86, 0x90, 0x00, 0x00, 0x00, 0x66, 0x0F, 0x7F, 0x0F, 0x89, 0x86, 0xB0, 0x00, 0x00, 0x00,
    0x48, 0x83, 0xC4, 0x28, 0x5F, 0x5E, 0xC3};

static const uint64_t kFakeVtable[4] = {1, 2, 3, 4};  // a "vtable" inside the exe image
static uint8_t* g_char = nullptr;
static uint8_t* g_comp = nullptr;
static uint8_t* g_bones = nullptr;
static uint8_t* g_cam = nullptr;
static volatile bool g_run = true;
constexpr float kRoot[3] = {100.0f, 200.0f, 50.0f};
constexpr int kBones = 60;

extern "C" __declspec(dllexport) uintptr_t HeadCamTest_Character() { return reinterpret_cast<uintptr_t>(g_char); }
// Stand-in raw input: the "game" reads mouse events through GetRawInputData like ACO; the plugin's hook (the kit's
// input module) asks here for the event behind this fake handle, then edits it as it would the game's.
static const HRAWINPUT kFakeRawHandle = reinterpret_cast<HRAWINPUT>(static_cast<uintptr_t>(0x7E570001));
static RAWINPUT g_fakeRaw;
extern "C" __declspec(dllexport) UINT SurvivalTest_RawInput(HRAWINPUT h, void* data, UINT size) {
    if (h != kFakeRawHandle || !data || size < sizeof(RAWINPUT)) return 0;
    std::memcpy(data, &g_fakeRaw, sizeof(RAWINPUT));
    return sizeof(RAWINPUT);
}
// The game reads one raw mouse event (movement dx, dy; button flags); returns what it got after the plugin's hook.
static RAWINPUT GameReadsMouse(long dx, long dy, USHORT buttons) {
    RAWINPUT in{};
    in.header.dwType = RIM_TYPEMOUSE;
    in.header.dwSize = sizeof in;
    in.data.mouse.usFlags = MOUSE_MOVE_RELATIVE;
    in.data.mouse.lLastX = dx, in.data.mouse.lLastY = dy;
    in.data.mouse.usButtonFlags = buttons;
    g_fakeRaw = in;
    RAWINPUT out{};
    UINT size = sizeof out;
    if (GetRawInputData(kFakeRawHandle, RID_INPUT, &out, &size, sizeof(RAWINPUTHEADER)) == static_cast<UINT>(-1)) out.header.dwType = 99;
    return out;
}

static void SetMatrix(float* m, float x, float y, float z) {
    std::memset(m, 0, 64);
    m[0] = m[5] = m[10] = m[15] = 1.0f;
    m[12] = x, m[13] = y, m[14] = z;
}

// "ride": the character (and the game's camera with it) moves along +Y at this speed, moved by the camera thread
// right before each copy; g_rideRel = the drawn camera's y minus the feet's, right after it
static volatile float g_rideSpeed = 0.0f, g_rideRel = 0.0f;
// "swim": the character (and the game's camera) rises at this speed; g_rideRelZ = the drawn camera's z minus the feet's
static volatile float g_riseSpeed = 0.0f, g_rideRelZ = 0.0f;
// "airkill": the feet bob up and down at up to 7.5 m/s (falling, as in an air assassination) while
// g_bob is set, and the game's camera is put g_farY m behind the feet (0 = left alone) right before each copy
static volatile bool g_bob = false;
static volatile float g_farY = 0.0f;
static bool g_fadeSim = false;     // "stale": the game sets the player's fade amount to 0 before each camera frame
static int g_fadeOnes = 0, g_fadeN = 0;
static DWORD WINAPI CameraThread(LPVOID) {
    using Fn = void (*)(void*);
    auto fn = reinterpret_cast<Fn>(static_cast<unsigned char*>(kFakeCamera));
    LARGE_INTEGER qf, last{};
    QueryPerformanceFrequency(&qf);
    while (g_run) {
        LARGE_INTEGER qn;
        QueryPerformanceCounter(&qn);
        if (g_rideSpeed > 0 && last.QuadPart) {
            const float step = g_rideSpeed * static_cast<float>(qn.QuadPart - last.QuadPart) / qf.QuadPart;
            reinterpret_cast<float*>(g_char + 0x20)[13] += step;
            reinterpret_cast<float*>(g_cam)[0x64 / 4] += step;
        }
        if (g_riseSpeed > 0 && last.QuadPart) {
            const float step = g_riseSpeed * static_cast<float>(qn.QuadPart - last.QuadPart) / qf.QuadPart;
            reinterpret_cast<float*>(g_char + 0x20)[14] += step;
            reinterpret_cast<float*>(g_cam)[0x68 / 4] += step;
        }
        last = qn;
        if (g_bob) {
            const double t = static_cast<double>(qn.QuadPart) / qf.QuadPart;
            reinterpret_cast<float*>(g_char + 0x20)[14] = kRoot[2] + 0.3f * static_cast<float>(std::sin(t * 6.2831853 / 0.25));
        } else if (reinterpret_cast<float*>(g_char + 0x20)[14] != kRoot[2] && g_riseSpeed <= 0) {
            reinterpret_cast<float*>(g_char + 0x20)[14] = kRoot[2];
        }
        if (g_farY > 0) {
            float* c = reinterpret_cast<float*>(g_cam);
            c[0x60 / 4] = kRoot[0], c[0x64 / 4] = kRoot[1] - g_farY, c[0x68 / 4] = kRoot[2] + 1.6f;
        }
        if (g_fadeSim) *reinterpret_cast<float*>(g_char + 0xAC) = 0.0f;
        fn(g_cam);
        g_rideRel = reinterpret_cast<float*>(g_cam + 0x90)[1] - reinterpret_cast<float*>(g_char + 0x20)[13];
        g_rideRelZ = reinterpret_cast<float*>(g_cam + 0x90)[2] - reinterpret_cast<float*>(g_char + 0x20)[14];
        if (g_fadeSim) ++g_fadeN, g_fadeOnes += *reinterpret_cast<float*>(g_char + 0xAC) == 1.0f;
        const float* drawn = reinterpret_cast<float*>(g_cam + 0x90);
        const float* head = reinterpret_cast<float*>(g_bones + (kBones - 1) * 64 + 48);
        const float dx = drawn[0] - head[0], dy = drawn[1] - head[1], dz = drawn[2] - head[2];
        *reinterpret_cast<float*>(g_comp + 0x50) = std::sqrt(dx * dx + dy * dy + dz * dz) < 0.5f ? 0.0f : 1.0f;
        Sleep(16);
    }
    return 0;
}

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) {
        std::printf("usage: HeadCamTest.exe <plugin folder> <seconds>\n");
        return 2;
    }
    const std::wstring dir = argv[1];
    const int seconds = _wtoi(argv[2]);
    const bool aimTest = argc > 3 && _wcsicmp(argv[3], L"aim") == 0;
    const bool zoomTest = argc > 3 && _wcsicmp(argv[3], L"zoom") == 0;  // AimZoom=0.5: drawn FOV 0.9 at 20 s
    // FovScale=1.45 with the game's own at 100 % ([Test] GameFovScale100=100): drawn 1.45, aiming 0.8 -> 1.16
    const bool fovTest = argc > 3 && _wcsicmp(argv[3], L"fov") == 0;
    const bool holdTest = argc > 3 && _wcsicmp(argv[3], L"hold") == 0;  // the head moves 5 cm right at 16.1 s
    // print + every bone wiggling until 10 s, then the whole copy stops (the camera stays); the fade amount is 0 each frame
    const bool staleTest = argc > 3 && _wcsicmp(argv[3], L"stale") == 0;
    const bool freezeTest = staleTest || (argc > 3 && _wcsicmp(argv[3], L"freeze") == 0);  // print + bone 37 frozen at 10 s
    // print + a bone 1.05 m behind the eyes (the game's aiming camera must go further back: 2 m); aiming 16-22 s; at
    // 22 s the head moves 30 cm forward (the held camera must not stay behind it; the jump is recorded)
    const bool clearTest = argc > 3 && _wcsicmp(argv[3], L"aimclear") == 0;
    // print + at 10 s the whole body rises 20 cm (a step): the camera's height follows smoothly (StepSmooth 0.10 s)
    const bool stepTest = argc > 3 && _wcsicmp(argv[3], L"step") == 0;
    // "ride": print setup (bone 37, no swap); 10 s running at 5 m/s (Forward 0.10 in front), from 12.5 s 12 m/s (a
    // galloping horse: ForwardRide, 0.40 in the test's ini)
    const bool rideTest = argc > 3 && _wcsicmp(argv[3], L"ride") == 0;
    // "swim": print setup (bone 37, no swap); from 10 s the head lies 0.25 m above the feet (treading water), the
    // game's field of view 15 % narrower and its camera 5.5 m away (as diving: must not count as aiming or the predator
    // arrow); from 14 s the head 0.40 m below the feet, rising at 1.5 m/s (diving up: ForwardSwim 0.20 and UpSwim 0.08
    // in the test's ini, and no step smoothing to trail the head); from 18 s still, back on land (1.70 m, 3 m, 1.0)
    const bool swimTest = argc > 3 && _wcsicmp(argv[3], L"swim") == 0;
    // "talk": print setup (bone 37, no swap); at 17 s (the head's front is learnt by then: 300 frames, ~10 s here) a
    // dialogue: the game's camera cuts to 3 m in front of the player, looking back at them, with a 0.40 lens (the view
    // must stay on the head, looking along the head's front, at the usual field of view); at 19 s the head turns 30
    // degrees left (the view follows it); at 21 s another shot (0.60, from the side: nothing changes); at 22 s the
    // camera is back behind the player at 1.0 (the dialogue is over: the game's view again). From 21.55 s the right
    // mouse button is held (DialogueLookKey) and the mouse moves 200 counts down: the game must not get the movement and
    // the view turns 10 degrees down; let go at 21.78 s, a move of 100 counts right then reaches the game, and the view
    // stays turned down. "talkgame": the same with DialogueFirstPerson=0 (the game's own dialogue shots are drawn).
    const bool talkGameTest = argc > 3 && _wcsicmp(argv[3], L"talkgame") == 0;
    const bool talkTest = talkGameTest || (argc > 3 && _wcsicmp(argv[3], L"talk") == 0);
    const bool printTest = stepTest || freezeTest || clearTest || (argc > 3 && _wcsicmp(argv[3], L"print") == 0);  // 12 and 37 swap at 8 s
    // aimgame + from 18 to 20.6 s the game camera flies off at 12 m/s (the predator arrow), then comes back (2.6 m)
    // (0.1.1: the game zooms to 0.32 - the predator arrow's own aim view - from 16.5 to 17.5 s; only after that view is
    // a far camera handed to the game)
    const bool arrowTest = argc > 3 && _wcsicmp(argv[3], L"arrow") == 0;
    // "airkill" (0.1.1): aimgame's narrowed view (0.8, no predator zoom), the feet bobbing fast from 16 to 19 s (a fall),
    // the game's camera 6.5 m out from 18 to 20.6 s (an air assassination): the drawn camera must stay on the head at
    // 18.6 s and at 20.3 s (the feet still for 1.3 s by then: the "not the arrow" decision holds), and at 21.5 s
    const bool airKillTest = argc > 3 && _wcsicmp(argv[3], L"airkill") == 0;
    const bool aimGameTest = zoomTest || arrowTest || airKillTest || (argc > 3 && _wcsicmp(argv[3], L"aimgame") == 0);
    const bool pickTest = argc > 3 && _wcsicmp(argv[3], L"pick") == 0;
    // "nolist": UseBodyHead=1, but no bone list either way: the 12-bone skeleton search must take over (head camera OK)
    const bool noListTest = argc > 3 && _wcsicmp(argv[3], L"nolist") == 0;
    const bool bodyTest = pickTest;  // (0.4.0's "body" mode tested the hood learning, removed in 0.1.0)
    auto alloc = [](size_t n) { return static_cast<uint8_t*>(VirtualAlloc(nullptr, n, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)); };
    g_char = alloc(0x2000), g_comp = alloc(0x1000), g_bones = alloc(0x4000), g_cam = alloc(0x1000);
    SetMatrix(reinterpret_cast<float*>(g_char + 0x20), kRoot[0], kRoot[1], kRoot[2]);
    *reinterpret_cast<uint8_t**>(g_char + 0x180) = g_comp;
    *reinterpret_cast<const uint64_t**>(g_comp) = kFakeVtable;
    *reinterpret_cast<uint8_t**>(g_comp + 0x40) = g_bones;
    *reinterpret_cast<float*>(g_comp + 0x50) = 1.0f;
    for (int i = 0; i < kBones; ++i)
        SetMatrix(reinterpret_cast<float*>(g_bones + i * 64), kRoot[0] + 0.01f * i, kRoot[1], kRoot[2] + 0.03f * i);
    // a decoy: 8 matrices on the body (too few for a skeleton)
    uint8_t* decoy = alloc(0x1000);
    for (int i = 0; i < 8; ++i) SetMatrix(reinterpret_cast<float*>(decoy + i * 64), kRoot[0], kRoot[1], kRoot[2] + 0.2f * i);
    *reinterpret_cast<uint8_t**>(g_char + 0x188) = decoy;
    // the full-body skeleton: character +0x158 -> A +0x158 -> B +0x158 -> C: 40 x position + quaternion (model space).
    // Bone 37 is the head, turned 90 degrees about Z; the camera's spot is 0.139 m along its +X (main.cpp kHeadTop):
    // (0.55, 0, 1.70), 4 cm beside and 7 cm below the head of the 12-bone skeleton above (its bone 59).
    uint8_t *bodyA = alloc(0x1000), *bodyB = alloc(0x1000), *bodyC = alloc(0x2000);
    *reinterpret_cast<const uint64_t**>(bodyA) = kFakeVtable;
    *reinterpret_cast<uint8_t**>(g_char + 0x158) = bodyA;
    *reinterpret_cast<uint8_t**>(bodyA + 0x158) = bodyB;
    *reinterpret_cast<uint8_t**>(bodyB + 0x158) = bodyC;
    for (int i = 0; i < 40; ++i) {
        const BoneRef e = E(bodyC, i);
        e[0] = e[1] = e[2] = 0, e[3] = 1.0f, e[4] = 0, e[5] = 0, e[6] = 0.04f * i, e[7] = 0;
        if (i == 37) e[2] = 0.70710678f, e[3] = 0.70710678f, e[4] = 0.55f, e[5] = -0.139f, e[6] = 1.70f;
    }
    if (printTest || rideTest || swimTest || talkTest) {  // 16 bones around the camera's spot (they move with the head)
        for (int k = 0; k < 16; ++k) {
            const float a = 0.03f * (k % 4) - 0.045f, b = 0.03f * (k / 4) - 0.045f, c = 0.02f + 0.005f * k;
            const BoneRef e = E(bodyC, 40 + k);
            e[0] = e[1] = e[2] = 0, e[3] = 1.0f, e[4] = 0.55f - b, e[5] = a, e[6] = 1.70f + c, e[7] = 0;
        }
    }
    if (clearTest) {  // bone 60: behind the head (a quiver?)
        const BoneRef e = E(bodyC, 60);
        e[0] = e[1] = e[2] = 0, e[3] = 1.0f, e[4] = 0.55f, e[5] = -0.95f, e[6] = 1.70f, e[7] = 0;
    }
    // The bone list, through the character's skeleton component ([character +0x98][byte character +0x1C2] +0x2B0)
    // and through B +0x140 (the pick test: the component only)
    static int listNum[kListBones];
    for (int k = 0; k < kListBones; ++k) listNum[k] = k;
    uint8_t *boneList = alloc(0x1000), *comps = alloc(0x1000), *skelComp = alloc(0x1000);
    *reinterpret_cast<uint8_t**>(boneList + 0x38) = alloc(0x1000);
    WriteList(boneList, listNum);
    if (!noListTest) *reinterpret_cast<uint8_t**>(g_char + 0x98) = comps;
    g_char[0x1C2] = 3;
    *reinterpret_cast<uint8_t**>(comps + 3 * 8) = skelComp;
    *reinterpret_cast<uint8_t**>(skelComp + 0x2B0) = boneList;
    if (!pickTest && !noListTest) *reinterpret_cast<uint8_t**>(bodyB + 0x140) = boneList;
    const std::wstring testIni = dir + L"\\TrueFirstPersonCamera.ini";
    if (pickTest) WritePrivateProfileStringW(L"HeadCam", L"BoneId", L"", testIni.c_str());  // (the last run saved one)
    float* cam = reinterpret_cast<float*>(g_cam);
    cam[0x60 / 4] = kRoot[0], cam[0x64 / 4] = kRoot[1] - 3.0f, cam[0x68 / 4] = kRoot[2] + 1.6f, cam[0x6C / 4] = 1.0f;
    cam[0x70 / 4] = 0, cam[0x74 / 4] = 0, cam[0x78 / 4] = 0, cam[0x7C / 4] = 1.0f;  // identity rotation (x,y,z,w)
    cam[0x80 / 4] = 1.0f;

    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"HeadCamTest";
    RegisterClassW(&wc);
    HWND wnd = CreateWindowW(L"HeadCamTest", L"HeadCamTest", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 50, 50, 800, 450, nullptr,
                             nullptr, wc.hInstance, nullptr);
    (void)wnd;
    if (!LoadLibraryW((dir + L"\\TrueFirstPersonCamera.asi").c_str())) {
        std::printf("could not load the plugin (%lu)\n", GetLastError());
        return 3;
    }
    g_fadeSim = staleTest;
    HANDLE ct = CreateThread(nullptr, 0, CameraThread, nullptr, 0, nullptr);
    const ULONGLONG t0 = GetTickCount64();
    int shown = 0;
    bool holdEarly = false, holdSampled = false, swapped = freezeTest || clearTest || rideTest || swimTest || talkTest;  // (no swap)
    bool rideRun = false, rideRunOk = false, rideFast = false, rideFastOk = false, rideSeen = false;
    bool swimSurf = false, swimSurfOk = false, swimDive = false, swimDiveOk = false, swimLand = false, swimLandOk = false;
    float swimSet = 1.70f;  // the head's height above the feet as set now
    bool swimDown = false, swimDownChecked = false, swimDownOk = false;
    int talkStep = 0;  // the dialogue's steps done
    float talkFov0 = 0;  // the drawn field of view before the dialogue
    bool talkHeadOk = false, talkTurnOk = false, talkShotOk = false, talkEndOk = false;
    bool lookKeptOk = false, lookTurnOk = false, lookFreeOk = false, lookStayOk = false;
    int lookStep = 0;
    bool clearCamOk = false, clearCamSeen = false, fwdMoved = false, fwdOk = false;
    bool frozenOk = false, frozenSeen = false;
    static float base[56][8];
    for (int i = 0; i < 56; ++i)
        for (int k = 0; k < 8; ++k) base[i][k] = E(bodyC, i)[k];
    bool fovWideOk = false, fovZoomOk = false;
    bool stepUp = false, stepEarly = false, stepLate = false, stepEarlyOk = false, stepLateOk = false;
    bool arrowMid = false, arrowEnd = false, arrowBack = false, arrowMidOk = false, arrowBackOk = false;
    bool arrowFar = false, arrowFarOk = false;
    int airStep = 0;
    bool airMidOk = false, airLateOk = false, airBackOk = false;
    auto onHead = [](const float* d, float tol) {
        return std::fabs(d[0] - 100.59f) < tol && std::fabs(d[1] - 200.10f) < tol && std::fabs(d[2] - 51.77f) < tol;
    };
    bool zoomOk = false, holdOk = false, printOk = true, printSeen = false, moved = false;
    bool ok = false, aimOk = false, aimGameOk = false, bodyOk = true, bodySeen = false, rebuilt = false, renumbered = false;
    while (GetTickCount64() - t0 < static_cast<ULONGLONG>(seconds) * 1000) {
        if (bodyTest && !rebuilt && GetTickCount64() - t0 >= 18000) {
            rebuilt = true;
            for (int i = 0; i < kBones; ++i) SetMatrix(reinterpret_cast<float*>(g_bones + i * 64), 0, 0, 0);
            std::printf("t=18s the skeleton in use is rebuilt (moved away)\n");
        }
        if (pickTest && !renumbered && GetTickCount64() - t0 >= 20000) {
            renumbered = true;
            uint8_t *c2 = alloc(0x2000), *list2 = alloc(0x1000);
            *reinterpret_cast<uint8_t**>(list2 + 0x38) = alloc(0x1000);
            auto other = [](int i) { return i == 12 ? 37 : i == 37 ? 12 : i == 13 ? 39 : i == 39 ? 13 : i; };
            for (int i = 0; i < kListBones; ++i) std::memcpy(c2 + i * 0x20, bodyC + other(i) * 0x20, 0x20);
            for (int k = 0; k < kListBones; ++k) listNum[k] = other(k);
            WriteList(list2, listNum);
            *reinterpret_cast<uint8_t**>(bodyB + 0x158) = c2;
            *reinterpret_cast<uint8_t**>(skelComp + 0x2B0) = list2;
            std::printf("t=20s the body skeleton is rebuilt elsewhere, its bones renumbered (head 37 -> 12, 39 -> 13)\n");
        }
        if (printTest && !swapped && GetTickCount64() - t0 >= 8000) {
            swapped = true;
            uint8_t tmp[0x20];
            std::swap(listNum[12], listNum[37]);
            WriteList(boneList, listNum);
            std::memcpy(tmp, bodyC + 12 * 0x20, 0x20);
            std::memcpy(bodyC + 12 * 0x20, bodyC + 37 * 0x20, 0x20);
            std::memcpy(bodyC + 37 * 0x20, tmp, 0x20);
            std::printf("t=8s the body skeleton is rebuilt in place: bones 12 and 37 swap (the bone list says so)\n");
        }
        if (freezeTest) {  // everything moves a little every step; from 10 s bone 37 stops, the rest sinks 30 cm
            const ULONGLONG ms = GetTickCount64() - t0;
            const float wig = 0.001f * std::sin(static_cast<float>(ms) / 50.0f);
            const float drop = staleTest ? 0.0f : 0.3f * std::clamp((static_cast<float>(ms) - 10000.0f) / 2000.0f, 0.0f, 1.0f);
            for (int i = 0; i < 56; ++i) {
                if ((i == 37 || staleTest) && ms >= 10000) continue;
                const BoneRef e = E(bodyC, i);
                e[4] = base[i][4] + wig, e[6] = base[i][6] - drop;
            }
        }
        if (stepTest) {
            const ULONGLONG ms = GetTickCount64() - t0;
            const float* d = reinterpret_cast<float*>(g_cam + 0x90);
            if (!stepUp && ms >= 10000) {
                stepUp = true;
                for (int i = 0; i < 56; ++i) E(bodyC, i)[6] += 0.20f;
                std::printf("t=10s the body rises 20 cm (a step)\n");
            }
            if (stepUp && !stepEarly && ms >= 10050) {
                stepEarly = true;
                stepEarlyOk = d[2] > 51.785f && d[2] < 51.885f;
                std::printf("t=10.05s drawn camera z %.3f (partly risen: 51.79..51.88)\n", d[2]);
            }
            if (stepUp && !stepLate && ms >= 10700) {
                stepLate = true;
                stepLateOk = std::fabs(d[2] - 51.90f) < 0.01f;
                std::printf("t=10.7s drawn camera z %.3f (risen: 51.900)\n", d[2]);
            }
        }
        if (airKillTest) {
            const ULONGLONG ms = GetTickCount64() - t0;
            const float* d = reinterpret_cast<float*>(g_cam + 0x90);
            g_bob = ms >= 16000 && ms < 19000;
            g_farY = ms >= 18000 && ms < 20600 ? 6.5f : 0.0f;
            if (ms >= 20600 && airStep <= 0) {
                airStep = 1;
                cam[0x60 / 4] = kRoot[0], cam[0x64 / 4] = kRoot[1] - 2.0f, cam[0x68 / 4] = kRoot[2] + 1.6f;
            }
            if (ms >= 18600 && airStep == 0 && ms < 18800) {
                airStep = -1;
                airMidOk = onHead(d, 0.6f);
                std::printf("t=18.6s drawn camera %.3f %.3f %.3f, the game's %.2f m out (on the head: 100.59 200.10 51.77, "
                            "within 0.6 m while the feet bob)\n", d[0], d[1], d[2], kRoot[1] - cam[0x64 / 4]);
            }
            if (ms >= 20300 && airStep == -1 && ms < 20500) {
                airStep = -2;
                airLateOk = onHead(d, 0.3f);
                std::printf("t=20.3s drawn camera %.3f %.3f %.3f (the feet still 1.3 s, the game's camera still out: on the "
                            "head)\n", d[0], d[1], d[2]);
            }
            if (ms >= 21500 && airStep == 1 && ms < 21700) {
                airStep = 2;
                airBackOk = onHead(d, 0.01f);
                std::printf("t=21.5s drawn camera %.3f %.3f %.3f (on the head: 100.590 200.100 51.770)\n", d[0], d[1], d[2]);
            }
        }
        if (arrowTest) {
            const ULONGLONG ms = GetTickCount64() - t0;
            const float* d = reinterpret_cast<float*>(g_cam + 0x90);
            if (ms >= 18000 && ms < 20600) {
                cam[0x60 / 4] = kRoot[0], cam[0x64 / 4] = kRoot[1] - 2.0f - 12.0f * (ms - 18000) / 1000.0f;
                cam[0x68 / 4] = kRoot[2] + 1.6f;
            } else if (ms >= 20600 && !arrowEnd) {
                arrowEnd = true;
                cam[0x60 / 4] = kRoot[0], cam[0x64 / 4] = kRoot[1] - 2.0f, cam[0x68 / 4] = kRoot[2] + 1.6f;
                std::printf("t=20.6s the arrow camera is back near the player\n");
            }
            if (!arrowMid && ms >= 18600) {
                arrowMid = true;
                const float dy = d[1] - kRoot[1], gy = cam[0x64 / 4] - kRoot[1];
                arrowMidOk = dy < -4.0f && std::fabs(d[1] - cam[0x64 / 4]) < 1.0f && std::fabs(d[0] - 100.25f) < 0.01f &&
                             std::fabs(d[2] - 51.70f) < 0.01f;
                std::printf("t=18.6s drawn camera %.2f m from the feet, the game's %.2f (the game's own view), x %.3f z %.3f "
                            "(moved by ArrowSide / ArrowUp: 100.250, 51.700)\n", -dy, -gy, d[0], d[2]);
            }
            if (!arrowFar && ms >= 19500) {
                arrowFar = true;
                arrowFarOk = d[1] - kRoot[1] < -15.0f && std::fabs(d[0] - 100.25f) < 0.01f && std::fabs(d[2] - 51.70f) < 0.01f;
                std::printf("t=19.5s drawn camera %.2f m out, x %.3f z %.3f (still moved beyond 15 m: 100.250, 51.700)\n",
                            kRoot[1] - d[1], d[0], d[2]);
            }
            if (!arrowBack && ms >= 21500) {
                arrowBack = true;
                arrowBackOk = std::fabs(d[0] - 100.59f) < 0.01f && std::fabs(d[1] - 200.10f) < 0.01f && std::fabs(d[2] - 51.77f) < 0.01f;
                std::printf("t=21.5s drawn camera %.3f %.3f %.3f (on the head again: 100.590 200.100 51.770)\n", d[0], d[1], d[2]);
            }
        }
        if (rideTest) {
            const ULONGLONG ms = GetTickCount64() - t0;
            if (ms >= 10000 && ms < 12500) g_rideSpeed = 5.0f;
            if (ms >= 12500) g_rideSpeed = 12.0f;
            if (!rideRun && ms >= 12000) {
                rideRun = true;
                rideRunOk = std::fabs(g_rideRel - 0.10f) < 0.03f;
                std::printf("t=12s running 5 m/s: drawn camera %.3f m ahead of the feet (Forward: 0.100)\n", g_rideRel);
            }
            if (!rideFast && ms >= 15000) {
                rideFast = true;
                rideFastOk = std::fabs(g_rideRel - 0.40f) < 0.03f;
                std::printf("t=15s galloping 12 m/s: drawn camera %.3f m ahead of the feet (ForwardRide: 0.400)\n", g_rideRel);
            }
            if (ms >= 8000 && ms < 9000 && !rideSeen) {
                rideSeen = true;  // standing on 37 first
                const float* d = reinterpret_cast<float*>(g_cam + 0x90);
                rideSeen = std::fabs(d[0] - 100.55f) < 0.01f && std::fabs(d[2] - 51.70f) < 0.01f;
                std::printf("t=8s standing: drawn camera %.3f %.3f %.3f (on bone 37: 100.550 200.100 51.700)\n", d[0], d[1], d[2]);
            }
        }
        if (swimTest) {
            const ULONGLONG ms = GetTickCount64() - t0;
            const float want = ms >= 18000 ? 1.70f : ms >= 14000 ? -0.40f : ms >= 10000 ? 0.25f : 1.70f;
            if (want != swimSet) {  // the head bone and its 16 neighbours move together
                for (int i = 37; i < 56; ++i)
                    if (i == 37 || i >= 40) E(bodyC, i)[6] += want - swimSet;
                swimSet = want;
                const bool water = want < 1.0f;
                cam[0x64 / 4] = kRoot[1] - (water ? 5.5f : 3.0f);
                cam[0x80 / 4] = water ? 0.85f : 1.0f;
                std::printf("t=%.1fs the head %.2f m above the feet, the game's camera %.1f m away, field of view %.2f\n",
                            ms / 1000.0f, want, water ? 5.5f : 3.0f, cam[0x80 / 4]);
            }
            g_riseSpeed = ms >= 14000 && ms < 18000 ? 1.5f : 0.0f;
            const float* d = reinterpret_cast<float*>(g_cam + 0x90);
            if (!swimSurf && ms >= 13000) {
                swimSurf = true;
                swimSurfOk = std::fabs(d[0] - 100.55f) < 0.01f && std::fabs(d[1] - 200.10f) < 0.01f &&
                             std::fabs(d[2] - 50.25f) < 0.01f;
                std::printf("t=13s swimming: drawn camera %.3f %.3f %.3f (on the head: 100.550 200.100 50.250)\n", d[0], d[1], d[2]);
            }
            if (!swimDive && ms >= 17000) {
                swimDive = true;
                const float rz = g_rideRelZ;
                swimDiveOk = std::fabs(d[0] - 100.55f) < 0.01f && std::fabs(d[1] - 200.20f) < 0.01f &&
                             std::fabs(rz + 0.32f) < 0.01f;
                std::printf("t=17s diving up at 1.5 m/s: drawn camera x %.3f y %.3f, %.3f m above the feet (on the head with "
                            "ForwardSwim and UpSwim: 100.550 200.200 -0.320)\n", d[0], d[1], rz);
            }
            if (ms >= 17200 && ms < 17900 && !swimDown) {  // still rising: look 60 degrees down
                swimDown = true;
                cam[0x70 / 4] = -0.5f, cam[0x7C / 4] = 0.8660254f;
            }
            if (swimDown && !swimDownChecked && ms >= 17600) {
                swimDownChecked = true;
                const float rz = g_rideRelZ;
                // view (0, 0.5, -0.866): head + view * ForwardSwim 0.20, no UpSwim (gone looking down)
                swimDownOk = std::fabs(d[1] - 200.10f) < 0.01f && std::fabs(rz + 0.5732f) < 0.01f;
                std::printf("t=17.6s diving up, looking 60 degrees down: drawn camera y %.3f, %.3f m above the feet (no UpSwim: "
                            "200.100 -0.573)\n", d[1], rz);
            }
            if (ms >= 17900 && swimDown) {
                swimDown = false;
                cam[0x70 / 4] = 0, cam[0x7C / 4] = 1.0f;
            }
            if (!swimLand && ms >= 21000) {
                swimLand = true;
                const float rz = g_rideRelZ;
                swimLandOk = std::fabs(d[0] - 100.55f) < 0.01f && std::fabs(d[1] - 200.10f) < 0.01f &&
                             std::fabs(rz - 1.70f) < 0.01f;
                std::printf("t=21s on land: drawn camera x %.3f y %.3f, %.3f m above the feet (on the head: 100.550 200.100 "
                            "1.700)\n", d[0], d[1], rz);
            }
        }
        if (talkTest) {
            const ULONGLONG ms = GetTickCount64() - t0;
            const float* d = reinterpret_cast<float*>(g_cam + 0x90);
            const float* dq = reinterpret_cast<float*>(g_cam + 0xA0);
            const float dfov = *reinterpret_cast<float*>(g_cam + 0xB0);
            // the drawn view: (0, 1, 0) turned by the drawn rotation (x, y, z, w)
            auto drawnView = [&](float out[3]) {
                const float x = dq[0], y = dq[1], z = dq[2], w = dq[3];
                out[0] = 2 * (x * y - w * z), out[1] = 1 - 2 * (x * x + z * z), out[2] = 2 * (y * z + w * x);
            };
            // the head (bone 37) and its 16 neighbours turn about Z around the camera's spot (deg > 0: to the left)
            auto turnHead = [&](float deg) {
                const float a = deg * 3.14159265f / 180.0f, c = std::cos(a), s = std::sin(a);
                const BoneRef h = E(bodyC, 37);
                static const float kTop[3] = {0.139f, 0, 0};
                float top[3];
                RotQ(h, kTop, top);
                const float hx = h[4] + top[0], hy = h[5] + top[1];
                for (int i = 37; i < 56; ++i) {
                    if (i != 37 && i < 40) continue;
                    const BoneRef e = E(bodyC, i);
                    const float x = e[4] - hx, y = e[5] - hy;
                    e[4] = hx + c * x - s * y, e[5] = hy + s * x + c * y;
                }
                const BoneRef e = E(bodyC, 37);
                const float rz = std::sin(a / 2), rw = std::cos(a / 2);  // (0, 0, rz, rw) * q
                const float x = e[0], y = e[1], z = e[2], w = e[3];
                e[0] = rw * x - rz * y, e[1] = rw * y + rz * x, e[2] = rw * z + rz * w, e[3] = rw * w - rz * z;
            };
            if (talkStep == 0 && ms >= 16500) {
                talkStep = 1, talkFov0 = dfov;
                std::printf("t=16.5s before the dialogue: drawn camera %.3f %.3f %.3f, field of view %.3f\n", d[0], d[1], d[2], dfov);
            }
            if (talkStep == 1 && ms >= 17000) {
                talkStep = 2;
                cam[0x60 / 4] = 101.5f, cam[0x64 / 4] = 203.0f, cam[0x68 / 4] = 51.7f;
                cam[0x70 / 4] = 0, cam[0x74 / 4] = 0, cam[0x78 / 4] = 1.0f, cam[0x7C / 4] = 0;  // looking back (-Y)
                cam[0x80 / 4] = 0.40f;
                std::printf("t=17s a dialogue: the game's camera cuts to 3 m in front, looking back, field of view 0.40\n");
            }
            if (talkStep == 2 && ms >= 18500) {
                talkStep = 3;
                float v[3];
                drawnView(v);
                if (talkGameTest)
                    talkHeadOk = std::fabs(d[0] - 101.5f) < 0.01f && std::fabs(d[1] - 203.0f) < 0.01f &&
                                 std::fabs(d[2] - 51.7f) < 0.01f && std::fabs(v[1] + 1.0f) < 0.01f && std::fabs(dfov - 0.40f) < 0.01f;
                else
                    talkHeadOk = std::fabs(d[0] - 100.55f) < 0.01f && std::fabs(d[1] - 200.10f) < 0.01f &&
                                 std::fabs(d[2] - 51.70f) < 0.01f && std::fabs(v[1] - 1.0f) < 0.01f &&
                                 std::fabs(dfov - talkFov0) < 0.01f;
                std::printf("t=18.5s in the dialogue: drawn camera %.3f %.3f %.3f looking %.2f %.2f %.2f, field of view %.3f (%s)\n",
                            d[0], d[1], d[2], v[0], v[1], v[2], dfov,
                            talkGameTest ? "the game's shot: 101.500 203.000 51.700 looking 0 -1 0, 0.400"
                                         : "on the head looking along its front: 100.550 200.100 51.700 looking 0 1 0, as before");
            }
            if (talkStep == 3 && ms >= 19000) {
                talkStep = 4;
                turnHead(30.0f);
                std::printf("t=19s the head turns 30 degrees left\n");
            }
            if (talkStep == 4 && ms >= 20500) {
                talkStep = 5;
                float v[3];
                drawnView(v);
                talkTurnOk = talkGameTest || (std::fabs(v[0] + 0.5f) < 0.03f && std::fabs(v[1] - 0.866f) < 0.03f &&
                                              std::fabs(d[0] - 100.50f) < 0.01f && std::fabs(d[1] - 200.087f) < 0.01f);
                std::printf("t=20.5s drawn camera %.3f %.3f %.3f looking %.2f %.2f %.2f (%s)\n", d[0], d[1], d[2], v[0], v[1], v[2],
                            talkGameTest ? "not checked" : "with the head: 100.500 200.087, looking -0.50 0.87 0");
            }
            if (talkStep == 5 && ms >= 21000) {
                talkStep = 6;
                cam[0x60 / 4] = 99.0f, cam[0x64 / 4] = 201.5f, cam[0x68 / 4] = 51.8f;
                cam[0x70 / 4] = 0, cam[0x74 / 4] = 0, cam[0x78 / 4] = 0.70710678f, cam[0x7C / 4] = 0.70710678f;  // looking -X
                cam[0x80 / 4] = 0.60f;
                std::printf("t=21s another shot: from the side, field of view 0.60\n");
            }
            if (talkStep == 6 && ms >= 21500) {
                talkStep = 7;
                float v[3];
                drawnView(v);
                talkShotOk = talkGameTest ? std::fabs(d[0] - 99.0f) < 0.01f && std::fabs(dfov - 0.60f) < 0.01f
                                          : std::fabs(v[0] + 0.5f) < 0.03f && std::fabs(v[1] - 0.866f) < 0.03f &&
                                                std::fabs(d[0] - 100.50f) < 0.01f && std::fabs(dfov - talkFov0) < 0.01f;
                std::printf("t=21.5s drawn camera %.3f %.3f %.3f looking %.2f %.2f %.2f, field of view %.3f (%s)\n", d[0], d[1],
                            d[2], v[0], v[1], v[2], dfov, talkGameTest ? "the game's shot: x 99.000, 0.600" : "unchanged");
            }
            // looking around with the mouse (talk) / the mouse left to the game (talkgame: the game's own shots)
            if (talkStep == 7 && lookStep == 0 && ms >= 21550) {
                lookStep = 1;
                GameReadsMouse(0, 0, RI_MOUSE_RIGHT_BUTTON_DOWN);
                std::printf("t=21.55s the right mouse button held\n");
            }
            if (lookStep == 1 && ms >= 21650) {
                lookStep = 2;
                const RAWINPUT r = GameReadsMouse(0, 200, 0);
                lookKeptOk = talkGameTest ? r.data.mouse.lLastY == 200 : r.data.mouse.lLastY == 0;
                std::printf("t=21.65s the mouse moves 200 counts down: the game got %ld (%s)\n", r.data.mouse.lLastY,
                            talkGameTest ? "all: 200" : "none: 0");
            }
            if (lookStep == 2 && ms >= 21750) {
                lookStep = 3;
                float v[3];
                drawnView(v);
                lookTurnOk = talkGameTest || (std::fabs(v[2] + 0.174f) < 0.02f && std::fabs(v[0] + 0.492f) < 0.03f &&
                                              std::fabs(v[1] - 0.853f) < 0.03f);
                std::printf("t=21.75s looking %.3f %.3f %.3f (%s)\n", v[0], v[1], v[2],
                            talkGameTest ? "not checked" : "10 degrees down: -0.492 0.853 -0.174");
            }
            if (lookStep == 3 && ms >= 21780) {
                lookStep = 4;
                GameReadsMouse(0, 0, RI_MOUSE_RIGHT_BUTTON_UP);
                std::printf("t=21.78s the right mouse button let go\n");
            }
            if (lookStep == 4 && ms >= 21850) {
                lookStep = 5;
                const RAWINPUT r = GameReadsMouse(100, 0, 0);
                lookFreeOk = r.data.mouse.lLastX == 100;
                std::printf("t=21.85s the mouse moves 100 counts right: the game got %ld (all: 100)\n", r.data.mouse.lLastX);
            }
            if (lookStep == 5 && ms >= 21950) {
                lookStep = 6;
                float v[3];
                drawnView(v);
                lookStayOk = talkGameTest || std::fabs(v[2] + 0.174f) < 0.02f;
                std::printf("t=21.95s looking %.3f %.3f %.3f (%s)\n", v[0], v[1], v[2],
                            talkGameTest ? "not checked" : "still 10 degrees down");
            }
            if (talkStep == 7 && ms >= 22000) {
                talkStep = 8;
                cam[0x60 / 4] = kRoot[0], cam[0x64 / 4] = kRoot[1] - 3.0f, cam[0x68 / 4] = kRoot[2] + 1.6f;
                cam[0x70 / 4] = 0, cam[0x74 / 4] = 0, cam[0x78 / 4] = 0, cam[0x7C / 4] = 1.0f;
                cam[0x80 / 4] = 1.0f;
                turnHead(-30.0f);
                std::printf("t=22s the dialogue is over: the game's camera behind the player again, field of view 1.0\n");
            }
            if (talkStep == 8 && ms >= 23500) {
                talkStep = 9;
                float v[3];
                drawnView(v);
                talkEndOk = std::fabs(d[0] - 100.55f) < 0.01f && std::fabs(d[1] - 200.10f) < 0.01f &&
                            std::fabs(d[2] - 51.70f) < 0.01f && std::fabs(v[1] - 1.0f) < 0.01f && std::fabs(dfov - talkFov0) < 0.01f;
                std::printf("t=23.5s after the dialogue: drawn camera %.3f %.3f %.3f looking %.2f %.2f %.2f, field of view %.3f "
                            "(the game's view on the head: 100.550 200.100 51.700 looking 0 1 0, as before)\n",
                            d[0], d[1], d[2], v[0], v[1], v[2], dfov);
            }
        }
        if (holdTest && !moved && GetTickCount64() - t0 >= 16100) {
            moved = true;
            for (int i = 0; i < kBones; ++i)
                SetMatrix(reinterpret_cast<float*>(g_bones + i * 64), kRoot[0] + 0.01f * i + 0.05f, kRoot[1], kRoot[2] + 0.03f * i);
            std::printf("t=16.1s the head moves 5 cm right (aiming stance)\n");
        }
        if (holdTest && moved && !holdSampled && GetTickCount64() - t0 >= 16250) {
            holdSampled = true;
            const float hx = *reinterpret_cast<float*>(g_cam + 0x90);
            holdEarly = std::fabs(hx - 100.59f) < 0.005f;
            std::printf("t=16.25s drawn camera x %.3f (held: 100.590)\n", hx);
        }
        if (clearTest && !fwdMoved && GetTickCount64() - t0 >= 22000) {
            fwdMoved = true;
            for (int i = 37; i < 56; ++i)
                if (i == 37 || i >= 40) E(bodyC, i)[5] += 0.30f;
            std::printf("t=22s aiming ends and the head moves 30 cm forward\n");
        }
        if (clearTest && fwdMoved && !fwdOk && GetTickCount64() - t0 >= 22150 && GetTickCount64() - t0 < 22300) {
            const float* d = reinterpret_cast<float*>(g_cam + 0x90);
            fwdOk = std::fabs(d[1] - 200.40f) < 0.01f;
            std::printf("t=22.15s drawn camera y %.3f (with the head: 200.400)\n", d[1]);
        }
        if (aimTest || aimGameTest || holdTest || clearTest || fovTest) {
            const ULONGLONG ms = GetTickCount64() - t0;
            cam[0x80 / 4] = ms >= 16000 && ms < 22000 ? 0.8f : 1.0f;
            if (arrowTest && ms >= 16500 && ms < 17500) cam[0x80 / 4] = 0.32f;
        }
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
        const int s = static_cast<int>((GetTickCount64() - t0) / 1000);
        if (s >= shown + 2) {
            shown = s;
            const float* d = reinterpret_cast<float*>(g_cam + 0x90);
            std::printf("t=%2ds drawn camera %.3f %.3f %.3f (game camera %.3f %.3f %.3f), fade %.0f\n", s, d[0], d[1], d[2],
                        cam[0x60 / 4], cam[0x64 / 4], cam[0x68 / 4], *reinterpret_cast<float*>(g_comp + 0x50));
            // expected with StartOn=1: the highest bone (59: 100.59, 200, 51.77) + 0.10 m forward (+Y)
            if (std::fabs(d[0] - 100.59f) < 0.01f && std::fabs(d[1] - 200.10f) < 0.01f && std::fabs(d[2] - 51.77f) < 0.01f) ok = true;
            if (aimTest && s >= 19 && s <= 21 && std::fabs(d[0] - 100.0f) < 0.01f && std::fabs(d[1] - 200.10f) < 0.01f &&
                std::fabs(d[2] - 51.6f) < 0.01f)
                aimOk = true;
            if (aimGameTest && !arrowTest && !airKillTest && s >= 19 && s <= 21 && std::fabs(cam[0x60 / 4] - 100.59f) < 0.01f &&
                std::fabs(cam[0x64 / 4] - 199.10f) < 0.01f && std::fabs(cam[0x68 / 4] - 51.77f) < 0.01f &&
                std::fabs(d[0] - 100.59f) < 0.01f && std::fabs(d[1] - 200.10f) < 0.01f && std::fabs(d[2] - 51.77f) < 0.01f)
                aimGameOk = true;
            if (holdTest && s >= 19 && s <= 21 && std::fabs(d[0] - 100.64f) < 0.005f && std::fabs(d[1] - 200.10f) < 0.01f) holdOk = true;
            if (clearTest && s >= 19 && s <= 21) {
                clearCamSeen = true;
                clearCamOk = std::fabs(cam[0x60 / 4] - 100.55f) < 0.01f && std::fabs(cam[0x64 / 4] - 198.10f) < 0.01f &&
                             std::fabs(cam[0x68 / 4] - 51.70f) < 0.01f;
            }
            if (freezeTest && s >= 13 && s <= 16) {
                frozenSeen = true;
                frozenOk = std::fabs(d[2] - (staleTest ? 51.70f : 51.40f)) < 0.01f && std::fabs(d[0] - 100.55f) < 0.01f;
            }
            if (printTest && s >= 4 && s <= (freezeTest || clearTest || stepTest ? 9 : 16)) {
                printSeen = true;
                if (!(std::fabs(d[0] - 100.55f) < 0.01f && std::fabs(d[1] - 200.10f) < 0.01f && std::fabs(d[2] - 51.70f) < 0.01f))
                    printOk = false;
            }
            if (zoomTest && s >= 19 && s <= 21 && std::fabs(*reinterpret_cast<float*>(g_cam + 0xB0) - 0.9f) < 0.005f) zoomOk = true;
            if (fovTest) {
                const float df = *reinterpret_cast<float*>(g_cam + 0xB0);
                std::printf("      drawn field of view %.3f (game %.3f)\n", df, cam[0x80 / 4]);
                if (s >= 6 && s <= 12 && std::fabs(df - 1.45f) < 0.005f) fovWideOk = true;
                if (s >= 19 && s <= 21 && std::fabs(df - 1.16f) < 0.005f) fovZoomOk = true;
            }
            if (zoomTest) std::printf("      drawn field of view %.3f (game %.3f)\n", *reinterpret_cast<float*>(g_cam + 0xB0), cam[0x80 / 4]);
            if (bodyTest && !pickTest && s >= 20 && s <= 24) {
                bodySeen = true;
                if (!(std::fabs(d[0] - 100.59f) < 0.01f && std::fabs(d[1] - 200.10f) < 0.01f && std::fabs(d[2] - 51.77f) < 0.01f))
                    bodyOk = false;
            }
            if (pickTest && s >= 12 && s <= 26) {
                bodySeen = true;
                if (!(std::fabs(d[0] - 100.00f) < 0.01f && std::fabs(d[1] - 200.10f) < 0.01f && std::fabs(d[2] - 51.56f) < 0.01f))
                    bodyOk = false;
            }
        }
        Sleep(10);
    }
    g_run = false;
    WaitForSingleObject(ct, 1000);
    // (the full-body scenes sit on the body's head spot, not on the 12-bone skeleton's: that check is not theirs)
    if (!(printTest || rideTest || swimTest || talkTest || pickTest)) std::printf("head camera %s\n", ok ? "OK" : "FAIL");
    if (aimTest) std::printf("aim line %s\n", aimOk ? "OK" : "FAIL");
    if (aimGameTest && !arrowTest && !airKillTest) std::printf("game camera on the head while aiming %s\n", aimGameOk ? "OK" : "FAIL");
    if (zoomTest) std::printf("half the zoom %s\n", zoomOk ? "OK" : "FAIL");
    ok = ok && (!zoomTest || zoomOk);
    if (holdTest) std::printf("held a moment, then on the head %s\n", holdEarly && holdOk ? "OK" : "FAIL");
    ok = ok && (!holdTest || (holdEarly && holdOk));
    if (printTest) std::printf("bone recognised by its neighbours %s\n", printOk && printSeen ? "OK" : "FAIL");
    if (printTest) ok = printOk && printSeen;
    if (freezeTest) std::printf("frozen head bone: the camera follows the body %s\n", frozenOk && frozenSeen ? "OK" : "FAIL");
    if (staleTest) {
        const bool fadeOk = g_fadeN > 100 && g_fadeOnes > g_fadeN * 3 / 4;  // (the head camera starts ~1 s in)
        std::printf("the player's fade amount set back to 1 in %d of %d frames %s\n", g_fadeOnes, g_fadeN, fadeOk ? "OK" : "FAIL");
        ok = ok && fadeOk;
    }
    if (freezeTest) ok = ok && frozenOk && frozenSeen;
    if (stepTest) {
        std::printf("a step: the camera rises smoothly %s, then sits on the head %s\n", stepEarlyOk ? "OK" : "FAIL",
                    stepLateOk ? "OK" : "FAIL");
        ok = ok && stepEarlyOk && stepLateOk;
    }
    if (arrowTest) {
        std::printf("the predator arrow: the game's own view moved aside %s, beyond 15 m too %s, then the head again %s\n",
                    arrowMidOk ? "OK" : "FAIL", arrowFarOk ? "OK" : "FAIL",
                    arrowBackOk ? "OK" : "FAIL");
        ok = ok && arrowMidOk && arrowFarOk && arrowBackOk;
    }
    if (airKillTest) {
        std::printf("an air assassination (far camera, the feet falling, no deep zoom): first person kept %s, still kept "
                    "after the feet stopped %s, then on the head %s\n", airMidOk ? "OK" : "FAIL", airLateOk ? "OK" : "FAIL",
                    airBackOk ? "OK" : "FAIL");
        ok = ok && airMidOk && airLateOk && airBackOk;
    }
    if (swimTest) {
        std::printf("swimming: on the head %s, diving up below the feet (ForwardSwim, UpSwim) %s, no UpSwim looking down %s, "
                    "back on land %s\n", swimSurfOk ? "OK" : "FAIL", swimDiveOk ? "OK" : "FAIL", swimDownOk ? "OK" : "FAIL",
                    swimLandOk ? "OK" : "FAIL");
        ok = swimSurfOk && swimDiveOk && swimDownOk && swimLandOk;
    }
    if (talkTest) {
        std::printf("dialogue (%s): in it %s, the head turning %s, another shot %s, after it %s\n",
                    talkGameTest ? "the game's camera" : "first person", talkHeadOk ? "OK" : "FAIL", talkTurnOk ? "OK" : "FAIL",
                    talkShotOk ? "OK" : "FAIL", talkEndOk ? "OK" : "FAIL");
        std::printf("dialogue, the mouse: %s %s, the view turned %s, let go: the game gets it %s, the view stays %s\n",
                    talkGameTest ? "held: the game gets it" : "held: kept from the game", lookKeptOk ? "OK" : "FAIL",
                    lookTurnOk ? "OK" : "FAIL", lookFreeOk ? "OK" : "FAIL", lookStayOk ? "OK" : "FAIL");
        ok = talkHeadOk && talkTurnOk && talkShotOk && talkEndOk && lookKeptOk && lookTurnOk && lookFreeOk && lookStayOk;
    }
    if (rideTest) {
        std::printf("riding: on the head %s, running keeps Forward %s, galloping uses ForwardRide %s\n", rideSeen ? "OK" : "FAIL",
                    rideRunOk ? "OK" : "FAIL", rideFastOk ? "OK" : "FAIL");
        ok = rideSeen && rideRunOk && rideFastOk;
    }
    if (fovTest) {
        std::printf("our field of view (145 %% over the game's 100 %%) %s, with the bow's zoom %s\n", fovWideOk ? "OK" : "FAIL",
                    fovZoomOk ? "OK" : "FAIL");
        ok = ok && fovWideOk && fovZoomOk;
    }
    if (clearTest) {
        std::printf("aiming camera kept clear of the body (2 m back) %s\n", clearCamOk && clearCamSeen ? "OK" : "FAIL");
        std::printf("after aiming the camera does not stay behind the head %s\n", fwdOk ? "OK" : "FAIL");
        ok = ok && clearCamOk && clearCamSeen && fwdOk;
    }
    if (bodyTest) std::printf("%s %s\n", pickTest ? "picked body bone" : "body head spot after the rebuild",
                              bodyOk && bodySeen ? "OK" : "FAIL");
    if (pickTest) {  // the camera moves to the picked bone at 8 s: the 4 s "head camera OK" check doesn't apply
        wchar_t saved[32];
        GetPrivateProfileStringW(L"HeadCam", L"BoneId", L"", saved, 32, testIni.c_str());
        const bool savedOk = !_wcsicmp(saved, L"10000027");
        std::printf("the pick saved by its bone ID (BoneId=%ls, want 10000027) %s\n", saved, savedOk ? "OK" : "FAIL");
        ok = savedOk;
    }
    ok = ok && (!aimTest || aimOk) && (!aimGameTest || arrowTest || airKillTest || aimGameOk) && (!bodyTest || (bodyOk && bodySeen));
    std::fflush(stdout);
    TerminateProcess(GetCurrentProcess(), ok ? 0 : 1);  // the plugin's threads are still running
    return 0;
}
