// Stand-in for True First Person Camera: a window, the game's camera copy (the same 18 bytes the plugin looks
// for, inside a small function in an executable section), a fake character with a fake skeleton, and a "camera
// thread" that runs the copy every 16 ms. The fake body "fades" (a float in the character's component goes 1 -> 0)
// while the drawn camera is within 0.5 m of the head, like the game.
//
// Usage: HeadCamTest.exe <plugin folder> <seconds> [aim | aimgame | pick | zoom | hold | print | freeze | aimclear |
//        stale | fov | step | arrow | airkill | ride | swim | talk | talkgame | nolist | fade | sneak | sneakoff | hang |
//        airstep | crouchload | takedown | lookdown | arrownative | arrownozoom | head]
//        (each mode's setup and checks are described where it is set below)
// Prints the camera's drawn position at a few moments and "head camera ... OK/FAIL". With "aim" the game "aims" from
// 16 to 22 s (its field of view drops from 1.0 to 0.8) and the drawn camera must sit on the game's aim line at 20 s
// (x 100, z 51.6: straight ahead of the game camera) with AimShift=1: "aim line OK/FAIL". "aimgame" (AimShift=0,
// AimGameCamera=1): the same aiming, but the game camera's own position (+0x60) must be on the head camera's line
// of view, AimBack (1 m) behind it: (100.59, 199.10, 51.77).
// "pick" ([Test] PickAfter=8, PickPresses=2; the bone list only through the character's skeleton component): two
// PageUps step from the head (37) to bones 38 and 39; the drawn camera must sit on 39 (100.00, 200.10, 51.56) from
// 12 s on, also after the rebuild at 18 s, and after the body skeleton is rebuilt somewhere else at 20 s with its bones
// renumbered (the head becomes 12, bone 39 becomes 13; the bone list says so); the ini must keep BoneId=10000027.
// "fade" (0.3.0, NoSceneryFade): a real DirectX 11 device and swapchain on the window (Present every 10 ms, so the
// plugin's overlay finds the device and the plugin hooks its context), and four 2048-byte constant buffers written every
// step the way the game writes its PassParams (fade switch 1, 1, CameraTAAFadeStartDist 2.0 at +8, eyePosition and
// last frame's at +0x10 / +0x20): A by Map(WRITE_DISCARD) with the eye on the drawn camera, B the same by
// UpdateSubresource, C by Map with the eye 20 m away (a shadow or reflection view), D by Map with the eye on the camera
// but a first value of 7 (not PassParams). From 9 to 11.5 s (the head camera is drawn from ~8 s) A and B must read 0 at
// +8, C and D 2.0. At 12 s the host
// writes NoSceneryFade=0 to the ini (the Mod Menu's way): from 14 s A must read 2.0 again. Runs of 30 s or more
// skip that (stays on), for the plugin's 30 s stats line in its log.
#include <windows.h>
#include <d3d11.h>

#include <cmath>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <initializer_list>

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

// The game's "is this character in a dialogue?" routine (exe+0x21E3AB0, same bytes), its state lookup (here: returns
// the qword at +64, the fake state object) and its state test (here: the byte at state object + the state's number:
// +0x4C dialogue, +0x04 on foot). Found by the plugin by its bytes like the game's; "talkcut" breaks byte 0 so it is not found.
__declspec(allocate(".hcsite")) unsigned char kFakeInDialogue[72] = {
    0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0xCA, 0xE8, 0x24, 0x00, 0x00, 0x00,  // sub rsp,28h; mov rcx,rdx; call +48
    0x48, 0x85, 0xC0, 0x74, 0x18, 0xBA, 0x4C, 0x00, 0x00, 0x00, 0x48, 0x8B, 0xC8,  // test; jz +41; mov edx,4Ch; mov rcx,rax
    0xE8, 0x1A, 0x00, 0x00, 0x00, 0x84, 0xC0, 0x74, 0x07, 0xB0, 0x01, 0x48, 0x83, 0xC4, 0x28, 0xC3,  // call +56 ... ret 1
    0x32, 0xC0, 0x48, 0x83, 0xC4, 0x28, 0xC3,                    // ret 0
    0x48, 0x8B, 0x05, 0x09, 0x00, 0x00, 0x00, 0xC3,              // +48: mov rax,[rip+9] (= +64); ret
    0x8B, 0xD2, 0x0F, 0xB6, 0x04, 0x11, 0xC3, 0xCC,              // +56: mov edx,edx; movzx eax, byte [rcx+rdx]; ret
    0, 0, 0, 0, 0, 0, 0, 0};                                     // +64: the state object
// The game's light-rig sync (exe+0x2B719A0): its first 57 bytes as in the game, then a call to FakeSyncImpl (the
// imm64 at +59, set at start) and the epilogue. +120: the qword its stack-cookie read points at.
__declspec(allocate(".hcsite")) unsigned char kFakeSync[128] = {
    0x48, 0x89, 0x5C, 0x24, 0x20, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,  // mov [rsp+20h],rbx; pushes
    0x48, 0x8D, 0x6C, 0x24, 0xD9, 0x48, 0x81, 0xEC, 0x00, 0x01, 0x00, 0x00,                          // lea rbp; sub rsp,100h
    0x48, 0x8B, 0x05, 0x55, 0x00, 0x00, 0x00, 0x48, 0x33, 0xC4, 0x48, 0x89, 0x45, 0x1F,              // the cookie (+120)
    0x44, 0x8B, 0xA9, 0xB8, 0x00, 0x00, 0x00, 0x48, 0x8D, 0x45, 0x0B, 0x45, 0x8B, 0x78, 0x08,        // the game's first reads
    0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xD0,                                                  // mov rax, impl; call rax
    0x48, 0x81, 0xC4, 0x00, 0x01, 0x00, 0x00, 0x41, 0x5F, 0x41, 0x5E, 0x41, 0x5D, 0x41, 0x5C,        // add rsp; pops
    0x5F, 0x5E, 0x5D, 0x48, 0x8B, 0x5C, 0x24, 0x20, 0xC3};
static uint8_t* g_lighting = nullptr;       // +0xB0 the lit rigs' keys, +0xB8 count << 17
static uint8_t* g_rigKey[3] = {};           // keys: +0x50 handle, +0x58 id
static uintptr_t g_litKeys[16];
static int g_tornDown = 0;
// The "game": light the wanted rigs, tear down the lit ones not wanted
static uintptr_t FakeSyncImpl(uintptr_t lighting, uintptr_t, uintptr_t wanted) {
    const uintptr_t* items = *reinterpret_cast<uintptr_t**>(wanted);
    const unsigned n = *reinterpret_cast<uint32_t*>(wanted + 8) >> 17;
    const uintptr_t* lit = *reinterpret_cast<uintptr_t**>(lighting + 0xB0);
    const unsigned nl = *reinterpret_cast<uint32_t*>(lighting + 0xB8) >> 17;
    for (unsigned i = 0; i < nl; ++i) {
        bool found = false;
        for (unsigned j = 0; j < n; ++j) found = found || items[j] == lit[i];
        if (!found) ++g_tornDown;
    }
    for (unsigned j = 0; j < n && j < 16; ++j) g_litKeys[j] = items[j];
    *reinterpret_cast<uintptr_t**>(lighting + 0xB0) = g_litKeys;
    *reinterpret_cast<uint32_t*>(lighting + 0xB8) = n << 17;
    return 0;
}
// The game syncs: wanted = the given keys
static void GameSyncsLights(std::initializer_list<int> keys) {
    uintptr_t items[4];
    int n = 0;
    for (int k : keys) items[n++] = reinterpret_cast<uintptr_t>(g_rigKey[k]);
    struct {
        uintptr_t* items;
        uint32_t word, pad;
    } hdr{items, static_cast<uint32_t>(n) << 17, 0};
    using Fn = uintptr_t (*)(uintptr_t, uintptr_t, void*, uintptr_t);
    reinterpret_cast<Fn>(static_cast<void*>(kFakeSync))(reinterpret_cast<uintptr_t>(g_lighting), 0, &hdr, 0);
}
// The game's per-rig update (exe+0x2B7B5E0): its first 59 bytes as in the game (they run: pushes, reads), then undo
// them and jump to FakeRigImpl (imm64 at +73); +0x124 "call Place" and +0x15D "jmp Bright" (rel32 set at start),
// only read by the mod.
__declspec(allocate(".hcsite")) unsigned char kFakeRig[0x170] = {
    0x48, 0x89, 0x4C, 0x24, 0x08, 0x53, 0x55, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x20,  // save, pushes
    0x48, 0x8B, 0xAC, 0x24, 0x90, 0x00, 0x00, 0x00, 0x45, 0x0F, 0xB6, 0xF1, 0x45, 0x0F, 0xB6, 0xE0,        // reads
    0x44, 0x0F, 0xB6, 0xEA, 0x48, 0x85, 0xED, 0x0F, 0x84, 0x00, 0x00, 0x00, 0x00,                          // je +0
    0x48, 0x8B, 0x9C, 0x24, 0x80, 0x00, 0x00, 0x00, 0x48, 0x89, 0x74, 0x24, 0x58,                          // (59 bytes)
    0x48, 0x83, 0xC4, 0x20, 0x41, 0x5E, 0x41, 0x5D, 0x41, 0x5C, 0x5D, 0x5B,                                // undo
    0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0};                                                       // jmp impl
struct FakeLight {
    float pad[4];
    float pos[3];  // +0x10: where Place put it
    float pad2[9];
    float target;  // +0x40: Bright's target
};
static FakeLight g_light;
static uintptr_t g_lightList[1] = {reinterpret_cast<uintptr_t>(&g_light)};
static uint8_t g_rigInst[0x60];  // +0x18 its lights, +0x20 count << 17
alignas(16) static uint8_t g_frameNpc[0x90], g_frameMe[0x90];  // the shot's frame: origin at +0x40
static bool FakePlace(uintptr_t inst, uintptr_t frame, uintptr_t) {
    FakeLight* l = *reinterpret_cast<FakeLight**>(*reinterpret_cast<uintptr_t*>(inst + 0x18));
    std::memcpy(l->pos, reinterpret_cast<void*>(frame + 0x40), 12);
    return true;
}
static void FakeBright(uintptr_t inst, float v, bool) {
    FakeLight* l = *reinterpret_cast<FakeLight**>(*reinterpret_cast<uintptr_t*>(inst + 0x18));
    l->target = v > 0 ? v : 0;
}
// The "game": place the rig by the shot, on (0.8) or off
static void FakeRigImpl(uintptr_t, uintptr_t on, uintptr_t, uintptr_t, uintptr_t, uintptr_t frame, uintptr_t item,
                        uintptr_t, uintptr_t inst) {
    FakePlace(inst, frame, item);
    FakeBright(inst, (on & 1) ? 0.8f : 0.0f, false);
}
// The game updates rig 0: on or off, in the NPC's shot or the player's
static void GameUpdatesRig(bool on, bool npcShot) {
    using Fn = void (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
    const uintptr_t item = reinterpret_cast<uintptr_t>(g_rigKey[0]);
    reinterpret_cast<Fn>(static_cast<void*>(kFakeRig))(0, on, 0, 0, 0, reinterpret_cast<uintptr_t>(npcShot ? g_frameNpc : g_frameMe),
                                                       item, item, reinterpret_cast<uintptr_t>(g_rigInst));
}
static bool LightAtNpc() { return g_light.pos[0] > 104.9f && g_light.pos[0] < 105.1f; }
static int LitCount() { return static_cast<int>(*reinterpret_cast<uint32_t*>(g_lighting + 0xB8) >> 17); }
static uint8_t* g_stateObj = nullptr;  // +0xB00 -> one state set (masks at +8, +0x10), count 1 at +0xB08; +state: on
static void PokeFake(size_t at, const void* v, size_t n) {
    DWORD old = 0;
    VirtualProtect(kFakeInDialogue, sizeof kFakeInDialogue, PAGE_EXECUTE_READWRITE, &old);
    std::memcpy(kFakeInDialogue + at, v, n);
    VirtualProtect(kFakeInDialogue, sizeof kFakeInDialogue, old, &old);
    FlushInstructionCache(GetCurrentProcess(), kFakeInDialogue, sizeof kFakeInDialogue);
}
// One of the player's game states on / off: the byte the game's state test reads, and its bit in the state list
static void SetState(int n, bool on) {
    g_stateObj[n] = on ? 1 : 0;
    uint64_t* m = reinterpret_cast<uint64_t*>(*reinterpret_cast<uint8_t**>(*reinterpret_cast<uint8_t**>(g_stateObj + 0xB00)) + 8);
    const int w = n >= 64 ? 1 : 0, b = (n - 1) & 63;  // the game's bit for state n: masks +0x08 / +0x10, bit n-1
    m[w] = on ? m[w] | (1ull << b) : m[w] & ~(1ull << b);
}
// The game's dialogue state (0x4C: the second mask's bit 11) on / off
static void SetTalkState(bool on) { SetState(0x4C, on); }
static bool LogHas(const std::wstring& path, const char* text) {
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    std::string all;
    char buf[4096];
    for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) all.append(buf, n);
    std::fclose(f);
    return all.find(text) != std::string::npos;
}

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
// "head": the camera thread stops calling the camera copy while set (a menu without a camera of its own); after each
// copy it "renders": every proxy here whose +0x138 is 0 (told to drop its drawing, or new) prepares again (+0x138 = 1),
// counted in g_prepared
static volatile bool g_pauseCam = false;
static uint8_t* volatile g_proxies[8] = {};
static volatile int g_prepared[8] = {};
static int g_fadeOnes = 0, g_fadeN = 0;
// The game's camera-data reader, called before each camera copy with the camera data record in use at +0x18 of its
// second argument (the record's offset object at +0x5B0, its target tracker at +0x6D0): g_camDataRun (tracker: the
// player's), or g_camDataArrow (a ProjectileTargetTracker) while the "arrow" scene's camera flies off (18 to 20.6 s).
// The plugin watches it (HeadCamTest_CameraReader): camtarget.h.
// The trackers' classes: a vtable whose slot 8 points at the type function, "mov eax, id; ret" (only read, never run)
static const uint8_t kTypeMainBehavior[6] = {0xB8, 0x47, 0x4C, 0x89, 0x07, 0xC3};  // MainBehaviorTargetTracker
static const uint8_t kTypeProjectile[6] = {0xB8, 0xBC, 0x45, 0xD6, 0x6F, 0xC3};    // ProjectileTargetTracker
static const void* g_vtMainBehavior[16] = {};
static const void* g_vtProjectile[16] = {};
static uint8_t* g_camDataRun = nullptr;
static uint8_t* g_camDataArrow = nullptr;
static uint8_t* g_camArg = nullptr;
static volatile bool g_arrowFlying = false;
static uint8_t* g_camDataSail = nullptr;  // the big ship's fast-sailing record ("Trireme Travel ACD", Ascension's numbers)
static volatile bool g_fastSailing = false;
static volatile uintptr_t g_readerSink = 0;
extern "C" __declspec(noinline) void FakeCameraReader(void* out, uint8_t* arg) {
    const uint8_t* rec = *reinterpret_cast<uint8_t* const*>(arg + 0x18);
    g_readerSink = *reinterpret_cast<const uintptr_t*>(rec + 0x5B0) + reinterpret_cast<uintptr_t>(out);
}
extern "C" __declspec(dllexport) uintptr_t HeadCamTest_CameraReader() { return reinterpret_cast<uintptr_t>(&FakeCameraReader); }
static DWORD WINAPI CameraThread(LPVOID) {
    using Fn = void (*)(void*);
    auto fn = reinterpret_cast<Fn>(static_cast<unsigned char*>(kFakeCamera));
    LARGE_INTEGER qf, last{};
    QueryPerformanceFrequency(&qf);
    while (g_run) {
        if (g_pauseCam) {
            Sleep(16);
            continue;
        }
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
        if (g_camArg) {
            *reinterpret_cast<uint8_t**>(g_camArg + 0x18) = g_fastSailing ? g_camDataSail : g_arrowFlying ? g_camDataArrow : g_camDataRun;
            FakeCameraReader(nullptr, g_camArg);
        }
        fn(g_cam);
        g_rideRel = reinterpret_cast<float*>(g_cam + 0x90)[1] - reinterpret_cast<float*>(g_char + 0x20)[13];
        g_rideRelZ = reinterpret_cast<float*>(g_cam + 0x90)[2] - reinterpret_cast<float*>(g_char + 0x20)[14];
        if (g_fadeSim) ++g_fadeN, g_fadeOnes += *reinterpret_cast<float*>(g_char + 0xAC) == 1.0f;
        for (int i = 0; i < 8; ++i)
            if (uint8_t* x = g_proxies[i]; x && *reinterpret_cast<uint64_t*>(x + 0x138) == 0)
                *reinterpret_cast<uint64_t*>(x + 0x138) = 1, ++g_prepared[i];
        const float* drawn = reinterpret_cast<float*>(g_cam + 0x90);
        const float* head = reinterpret_cast<float*>(g_bones + (kBones - 1) * 64 + 48);
        const float dx = drawn[0] - head[0], dy = drawn[1] - head[1], dz = drawn[2] - head[2];
        *reinterpret_cast<float*>(g_comp + 0x50) = std::sqrt(dx * dx + dy * dy + dz * dz) < 0.5f ? 0.0f : 1.0f;
        Sleep(16);
    }
    return 0;
}

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }

// "fade": the game's PassParams constant buffer, as the game fills it
struct FadeRig {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    IDXGISwapChain* swap = nullptr;
    ID3D11Buffer* buf[4] = {};    // A Map, B UpdateSubresource, C another eye, D not PassParams
    ID3D11Buffer* stage[4] = {};  // to read them back
};
constexpr UINT kPassBytes = 2048;
static void FillPass(uint8_t* d, const float* eye, uint32_t first) {
    std::memset(d, 0, kPassBytes);
    const uint32_t one = 1;
    const float dist = 2.0f, e[4] = {eye[0], eye[1], eye[2], 0.0f};
    std::memcpy(d, &first, 4), std::memcpy(d + 4, &one, 4), std::memcpy(d + 8, &dist, 4);
    std::memcpy(d + 0x10, e, 16), std::memcpy(d + 0x20, e, 16);
}
static bool MakeFadeRig(HWND wnd, FadeRig& r) {
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 1;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = wnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    D3D_FEATURE_LEVEL fl;
    if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd,
                                             &r.swap, &r.dev, &fl, &r.ctx)))
        return false;
    for (int i = 0; i < 4; ++i) {
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = kPassBytes;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.Usage = i == 1 ? D3D11_USAGE_DEFAULT : D3D11_USAGE_DYNAMIC;
        bd.CPUAccessFlags = i == 1 ? 0 : D3D11_CPU_ACCESS_WRITE;
        D3D11_BUFFER_DESC st{};
        st.ByteWidth = kPassBytes;
        st.Usage = D3D11_USAGE_STAGING;
        st.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(r.dev->CreateBuffer(&bd, nullptr, &r.buf[i])) || FAILED(r.dev->CreateBuffer(&st, nullptr, &r.stage[i]))) return false;
    }
    return true;
}
// One "frame": the four buffers written, then Present
static void FadeFrame(FadeRig& r, const float* drawn) {
    static uint8_t data[kPassBytes];
    const float away[3] = {drawn[0], drawn[1] + 20.0f, drawn[2]};
    for (int i = 0; i < 4; ++i) {
        FillPass(data, i == 2 ? away : drawn, i == 3 ? 7u : 1u);
        if (i == 1) {
            r.ctx->UpdateSubresource(r.buf[i], 0, nullptr, data, 0, 0);
            continue;
        }
        D3D11_MAPPED_SUBRESOURCE m{};
        if (r.ctx->Map(r.buf[i], 0, D3D11_MAP_WRITE_DISCARD, 0, &m) == S_OK) {
            std::memcpy(m.pData, data, kPassBytes);
            r.ctx->Unmap(r.buf[i], 0);
        }
    }
    r.swap->Present(0, 0);
}
// The fade distance (+8) the GPU got in buffer i
static float FadeDist(FadeRig& r, int i) {
    r.ctx->CopyResource(r.stage[i], r.buf[i]);
    D3D11_MAPPED_SUBRESOURCE m{};
    float v = -1.0f;
    if (r.ctx->Map(r.stage[i], 0, D3D11_MAP_READ, 0, &m) == S_OK) {
        std::memcpy(&v, static_cast<uint8_t*>(m.pData) + 8, 4);
        r.ctx->Unmap(r.stage[i], 0);
    }
    return v;
}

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
    // "sneak" / "sneakoff": standing on the head (bone 37, 0.55 m beside the feet: a crouched head far from the hips), the
    // body turns 90 degrees at 9 s while the view stays along +Y. SteadyTurns (sneak): the camera stays where it was.
    // SteadyTurns=0 (sneakoff): it follows the head around the feet.
    const bool sneakOffTest = argc > 3 && _wcsicmp(argv[3], L"sneakoff") == 0;
    // "hang": as "sneak", but the game says the player hangs from a ledge (state 0x04 off, 0x0A on): SteadyTurns does
    // nothing, the camera follows the head around the feet (as "sneakoff"). At 12 s 0x2A goes on (letting go), at 12.5 s
    // 0x0A / 0x2A off and 0x04 on
    const bool hangTest = argc > 3 && _wcsicmp(argv[3], L"hang") == 0;
    // "airstep" (0.3.2): as "sneak", but from 8.8 to 9.4 s the game says the player is in the air (0x04 off, 0x0F on: a
    // step down a ledge while crouched) and the head drops to 0.45 m above the feet (a hard landing): SteadyTurns stays
    // on (the camera where it was at 11 s), and the low head is not taken for swimming (no "swimming:" log line)
    const bool airStepTest = argc > 3 && _wcsicmp(argv[3], L"airstep") == 0;
    // "crouchload" (0.3.2): as "sneak", but the game's camera sits still 1.5 m to the LEFT of the feet, looking along +Y
    // (a still, close camera after loading crouched): the camera looking at the character fits +X better than the true
    // view +Y. The mod must still take +Y (the game's convention): the camera where it was at 11 s, and the log's check
    // names +X as the best fit (before 0.3.2 the mod learnt +X and put the camera beside the body)
    const bool crouchLoadTest = argc > 3 && _wcsicmp(argv[3], L"crouchload") == 0;
    // "takedown" (0.3.2): as "sneak", but from 8.5 s the game says a takedown (0x05 off, 0x15 0x16 on): SteadyTurns
    // lets go, the camera follows the head around the feet (as "sneakoff").
    const bool takedownTest = argc > 3 && _wcsicmp(argv[3], L"takedown") == 0;
    // "lookdown" (0.3.2): as "sneak", but at 9.5 s the view tilts 60 degrees down (looking at the body): SteadyTurns
    // eases off, the camera on the head (x 100.0, not SteadyTurns' 100.55).
    const bool lookDownTest = argc > 3 && _wcsicmp(argv[3], L"lookdown") == 0;
    // "flip" (experimental, FollowHeadInFalls): at 8.5 s a high fall (0x04 0x05 off, 0x0F 0x31 on; 0x32 from 9 s). From
    // 8.6 to 8.9 s the head pitches 40 degrees down in the take-off (0x31): not followed (the view ahead at 8.8 s).
    // From 9.2 to 9.8 s the head pitches 90 degrees nose down (the flip): the drawn view looks down at 9.5 s. Landing
    // at 10 s (0x04 0x3F); 10.3 to 10.8 s the head pitches down again (the landing roll): not followed (ahead at 10.6
    // s). 11 s moving freely (0x05): at 12 s the drawn view is the game's again. "flipoff": the same with the setting
    // as it comes (off): never followed. "jumphead": the setting on, a plain jump (0x03 0x0F, no 0x31 / 0x32): never
    // followed.
    const bool flipOffTest = argc > 3 && _wcsicmp(argv[3], L"flipoff") == 0;
    const bool flipTest = flipOffTest || (argc > 3 && _wcsicmp(argv[3], L"flip") == 0);
    const bool flipFollows = flipTest && !flipOffTest;
    int takeStep = 0;
    bool flipTakeOffOk = false;
    const bool jumpHeadTest = argc > 3 && _wcsicmp(argv[3], L"jumphead") == 0;
    int flipStep = 0;
    bool flipOnHeadOk = false, flipMidOk = false, flipRollOk = false, flipAfterOk = false;
    // "fastsail" (experimental, FastSailFirstPerson): at 8 s the player is on the big ship (0x04 0x05 off, 0x23 0x25 0x53
    // on); 9 to 11 s fast sailing: the reader's record is "Trireme Travel ACD" and the game's camera 27 m behind, 8 m up.
    // At 10 s the drawn camera must be on the head looking along the game's view (no aim-line turn); 12 s normal again.
    // "fastsailoff": FastSailFirstPerson=0: at 10 s the drawn camera is the game's (left alone).
    const bool fastSailOffTest = argc > 3 && _wcsicmp(argv[3], L"fastsailoff") == 0;
    const bool fastSailTest = fastSailOffTest || (argc > 3 && _wcsicmp(argv[3], L"fastsail") == 0);
    int sailStep = 0;
    bool sailMidOk = false, sailAfterOk = false;
    float sailWorstY = 1.0f, sailFovHi = 0.0f;  // the drawn view's least y (1 = ahead), the drawn lens' most change
    const bool sneakTest = sneakOffTest || hangTest || airStepTest || crouchLoadTest || takedownTest || lookDownTest ||
                           (argc > 3 && _wcsicmp(argv[3], L"sneak") == 0);
    // "head" (0.3.1, HideHead): the character's mesh holder (character +0x158, here the body skeleton's first object with
    // the holder's vtable) wears a head (3 draw records), a body (1) and a helmet (2) piece, recognised by their meshes'
    // file ids; each has one render proxy (vtable exe+0x40CBF68, whose slot 4 is a copy of the game's "drop your drawing"
    // at exe+0xD44C10: both placed at those addresses here). In first person (from ~6.5 s) the head's and the helmet's
    // records must keep pass 2 only (9 s; the body untouched). The records belong to the meshes: at 10 s the head's
    // proxy is rebuilt (a new proxy, the same records, "prepared" while they were hidden: the game's inventory). At 11 s
    // the camera goes 30 m away (a menu): every record must be back within 150 ms and the new proxy told to drop its
    // drawing. 12.5 s back in first person: hidden again (14 s). 15 s the helmet is taken off (hidden); 16 s the camera
    // copy stops (a menu with no camera): within 300 ms everything is back, the helmet's records too. 17 s the copy runs
    // again: the head hidden again, the helmet (off) untouched (18.5 s).
    const bool headTest = argc > 3 && _wcsicmp(argv[3], L"head") == 0;
    // "swim": print setup (bone 37, no swap); from 10 s the head lies 0.25 m above the feet (treading water), the
    // game's field of view 15 % narrower and its camera 5.5 m away (as diving: must not count as aiming or the predator
    // arrow); from 14 s the head 0.40 m below the feet, rising at 1.5 m/s (diving up: ForwardSwim 0.20 and UpSwim 0.08
    // in the test's ini, and no step smoothing to trail the head); from 18 s still, back on land (1.70 m, 3 m, 1.0).
    // 0.3.2: the game's states say so too (0x11 in water from 10 s, 0x12 under water from 14 s, 0x04 on foot from 18 s):
    // swimming is taken from them
    const bool swimTest = argc > 3 && _wcsicmp(argv[3], L"swim") == 0;
    // "talk": print setup (bone 37, no swap); at 17 s (the head's front is learnt by then: 300 frames, ~10 s here) a
    // dialogue: the game's camera cuts to 3 m in front of the player, looking back at them, with a 0.40 lens (the view
    // must stay on the head, looking along the head's front, at the usual field of view); at 19 s the head turns 30
    // degrees left (the view follows it); at 21 s another shot (0.60, from the side: nothing changes); at 22 s the
    // camera is back behind the player at 1.0 (the dialogue is over: the game's view again). From 21.55 s the right
    // mouse button is held (DialogueLookKey) and the mouse moves 200 counts down: the game must not get the movement and
    // the view turns 10 degrees down; let go at 21.78 s, a move of 100 counts right then reaches the game, and the view
    // stays turned down. "talkgame": the same with DialogueFirstPerson=0 (the game's own dialogue shots are drawn).
    // 0.3.1: the game's own dialogue state goes on at 16.8 s (before the cut) and off at 22 s: in talkgame the view is
    // the game's from 16.8 s (16.95 s: only the state can do that). "talkcut": talk without the game's routine (not
    // found: another game version): the camera cut tells the dialogue, as before.
    const bool talkGameTest = argc > 3 && _wcsicmp(argv[3], L"talkgame") == 0;
    const bool talkCutTest = argc > 3 && _wcsicmp(argv[3], L"talkcut") == 0;
    const bool talkTest = talkGameTest || talkCutTest || (argc > 3 && _wcsicmp(argv[3], L"talk") == 0);
    const bool printTest = stepTest || freezeTest || clearTest || (argc > 3 && _wcsicmp(argv[3], L"print") == 0);  // 12 and 37 swap at 8 s
    // aimgame + from 18 to 20.6 s the game camera flies off at 12 m/s (the predator arrow), then comes back (2.6 m)
    // (0.1.1: the game zooms to 0.32 - the predator arrow's own aim view - from 16.5 to 17.5 s; only after that view is
    // a far camera handed to the game)
    // 0.3.2: as "arrow", but the arrow is told only by the game (its camera's target, camtarget.h).
    // "arrownative": after the arrow the aiming camera stays 4.5 m out (a far aiming preset): first person at once
    // (the old guess kept the game's view until it came within 3 m: "third person after every predator shot").
    // "arrownozoom": no predator zoom before the shot: still the game's view (the old guess kept first person).
    const bool arrowNativeTest = argc > 3 && _wcsicmp(argv[3], L"arrownative") == 0;
    const bool arrowNoZoomTest = argc > 3 && _wcsicmp(argv[3], L"arrownozoom") == 0;
    const bool arrowTest = arrowNativeTest || arrowNoZoomTest || (argc > 3 && _wcsicmp(argv[3], L"arrow") == 0);
    // "airkill" (0.1.1): aimgame's narrowed view (0.8, no predator zoom), the feet bobbing fast from 16 to 19 s (a fall),
    // the game's camera 6.5 m out from 18 to 20.6 s (an air assassination): the drawn camera must stay on the head at
    // 18.6 s and at 20.3 s (the feet still for 1.3 s by then: the "not the arrow" decision holds), and at 21.5 s
    const bool airKillTest = argc > 3 && _wcsicmp(argv[3], L"airkill") == 0;
    const bool aimGameTest = zoomTest || arrowTest || airKillTest || (argc > 3 && _wcsicmp(argv[3], L"aimgame") == 0);
    const bool pickTest = argc > 3 && _wcsicmp(argv[3], L"pick") == 0;
    // "nolist": UseBodyHead=1, but no bone list either way: the 12-bone skeleton search must take over (head camera OK)
    const bool noListTest = argc > 3 && _wcsicmp(argv[3], L"nolist") == 0;
    const bool fadeTest = argc > 3 && _wcsicmp(argv[3], L"fade") == 0;
    const bool bodyTest = pickTest;  // (0.4.0's "body" mode tested the hood learning, removed in 0.1.0)
    auto alloc = [](size_t n) { return static_cast<uint8_t*>(VirtualAlloc(nullptr, n, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)); };
    g_char = alloc(0x2000), g_comp = alloc(0x1000), g_bones = alloc(0x4000), g_cam = alloc(0x1000);
    {  // the camera-data reader's two records, each with an offset object (numbers from +0x10)
        g_camDataRun = alloc(0x1000), g_camDataArrow = alloc(0x1000), g_camArg = alloc(0x100);
        uint8_t* offs = alloc(0x1000);
        *reinterpret_cast<uint8_t**>(g_camDataRun + 0x5B0) = offs;
        *reinterpret_cast<uint8_t**>(g_camDataArrow + 0x5B0) = offs + 0x200;
        g_vtMainBehavior[8] = kTypeMainBehavior, g_vtProjectile[8] = kTypeProjectile;
        uint8_t* trackers = alloc(0x1000);
        *reinterpret_cast<const void***>(trackers) = g_vtMainBehavior;
        *reinterpret_cast<const void***>(trackers + 0x100) = g_vtProjectile;
        *reinterpret_cast<uint8_t**>(g_camDataRun + 0x6D0) = trackers;
        *reinterpret_cast<uint8_t**>(g_camDataArrow + 0x6D0) = trackers + 0x100;
        g_camDataSail = alloc(0x1000);  // its offsets: "Trireme Travel ACD" as Ascension ships it; no tracker
        *reinterpret_cast<uint8_t**>(g_camDataSail + 0x5B0) = offs + 0x400;
        static const float kSail[12] = {4.0f, -27.5f, -8.0f, 4.0f, -27.5f, -8.0f, -4.0f, -45.0f, -8.0f, -34.0f, -27.5f, -8.0f};
        for (int i = 0; i < 36; ++i) reinterpret_cast<float*>(offs + 0x410)[i] = kSail[i % 12];
        for (int i = 0; i < 36; ++i) {
            reinterpret_cast<float*>(offs + 0x10)[i] = i % 3 == 1 ? -4.0f : 0.0f;          // (0, -4, 0)
            reinterpret_cast<float*>(offs + 0x210)[i] = i % 3 == 1 ? -1.5f : i % 3 ? 0.2f : 0.0f;  // (0, -1.5, 0.2)
        }
    }
    {  // the player's game states: one set, state 0x05 on (something always on), 0x4C (dialogue) off
        g_stateObj = alloc(0x1000);
        uint8_t* list = alloc(0x1000);
        uint8_t* set = list + 0x100;
        *reinterpret_cast<uint8_t**>(list) = set;
        *reinterpret_cast<uint64_t*>(set + 8) = 1ull << 4;
        *reinterpret_cast<uint8_t**>(g_stateObj + 0xB00) = list;
        *reinterpret_cast<uint32_t*>(g_stateObj + 0xB08) = 1u << 17;
        PokeFake(64, &g_stateObj, 8);
        SetState(0x04, !hangTest);  // on foot (off: hanging from a ledge)
        SetState(0x05, !hangTest);  // moving freely (on from the start: the "something always on" state)
        SetState(0x0A, hangTest);   // hanging / climbing
        // the dialogue's lighting and three light rigs
        g_lighting = alloc(0x1000);
        *reinterpret_cast<uintptr_t**>(g_lighting + 0xB0) = g_litKeys;
        uint8_t* keys = alloc(0x1000);
        for (int k = 0; k < 3; ++k) {
            g_rigKey[k] = keys + 0x100 * k;
            *reinterpret_cast<uintptr_t*>(g_rigKey[k] + 0x50) = reinterpret_cast<uintptr_t>(keys + 0x800 + 0x10 * k);
            *reinterpret_cast<uint32_t*>(g_rigKey[k] + 0x58) = 0xA11CE000u + k;
        }
        DWORD old = 0;
        VirtualProtect(kFakeSync, sizeof kFakeSync, PAGE_EXECUTE_READWRITE, &old);
        const uint64_t impl = reinterpret_cast<uint64_t>(&FakeSyncImpl);
        std::memcpy(kFakeSync + 59, &impl, 8);
        VirtualProtect(kFakeSync, sizeof kFakeSync, old, &old);
        FlushInstructionCache(GetCurrentProcess(), kFakeSync, sizeof kFakeSync);
        // the rigs' settings alive (what the game checks before placing); one rig instance with one light; two shots
        for (int k = 0; k < 3; ++k) {
            uint8_t* h = *reinterpret_cast<uint8_t**>(g_rigKey[k] + 0x50);
            *reinterpret_cast<uint64_t*>(h) = 1, *reinterpret_cast<uint64_t*>(h + 8) = 0x80000000ull;
        }
        *reinterpret_cast<uintptr_t*>(g_rigInst + 0x18) = reinterpret_cast<uintptr_t>(g_lightList);
        *reinterpret_cast<uint32_t*>(g_rigInst + 0x20) = 1u << 17;
        const float npcAt[3] = {105.0f, 201.0f, 51.7f}, meAt[3] = {100.0f, 200.0f, 51.7f};
        std::memcpy(g_frameNpc + 0x40, npcAt, 12), std::memcpy(g_frameMe + 0x40, meAt, 12);
        VirtualProtect(kFakeRig, sizeof kFakeRig, PAGE_EXECUTE_READWRITE, &old);
        const uint64_t rigImpl = reinterpret_cast<uint64_t>(&FakeRigImpl);
        std::memcpy(kFakeRig + 73, &rigImpl, 8);
        std::memset(kFakeRig + 83, 0xCC, sizeof kFakeRig - 83);
        const auto rel = [](size_t at, const void* to) {
            kFakeRig[at] = at == 0x124 ? 0xE8 : 0xE9;
            const int32_t r = static_cast<int32_t>(reinterpret_cast<intptr_t>(to) - reinterpret_cast<intptr_t>(kFakeRig + at + 5));
            std::memcpy(kFakeRig + at + 1, &r, 4);
        };
        rel(0x124, reinterpret_cast<const void*>(&FakePlace)), rel(0x15D, reinterpret_cast<const void*>(&FakeBright));
        VirtualProtect(kFakeRig, sizeof kFakeRig, old, &old);
        FlushInstructionCache(GetCurrentProcess(), kFakeRig, sizeof kFakeRig);
        if (talkCutTest) {
            const unsigned char trap = 0xCC;
            PokeFake(0, &trap, 1);
        }
    }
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
    struct FakePiece {
        uint8_t *lsi = nullptr, *mesh = nullptr, *list = nullptr, *recs = nullptr;
        int n = 0;
    };
    FakePiece head, body, helmet;
    int nProxies = 0;
    uint8_t* const exe = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    auto newProxy = [&](uint8_t* list) {
        uint8_t* x = alloc(0x1000);
        *reinterpret_cast<uint8_t**>(x) = exe + 0x40CBF68;
        *reinterpret_cast<uint8_t**>(x + 0x38) = list;
        *reinterpret_cast<uint64_t*>(x + 0x138) = 1;  // prepared
        g_proxies[nProxies++] = x;
        return x;
    };
    if (headTest) {
        // (reservations start on 64 KB boundaries)
        uint8_t* vt = static_cast<uint8_t*>(VirtualAlloc(exe + 0x40C0000, 0x10000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        uint8_t* code = static_cast<uint8_t*>(VirtualAlloc(exe + 0xD40000, 0x10000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (vt != exe + 0x40C0000 || code != exe + 0xD40000) {
            std::printf("could not place the proxy's vtable and code at the game's addresses\n");
            return 5;
        }
        *reinterpret_cast<uint8_t**>(exe + 0x40CBF68 + 4 * 8) = exe + 0xD44C10;
        // test dl, 1; je ret; mov qword ptr [rcx + 0x138], 0; ret
        static const unsigned char kDrop[] = {0xF6, 0xC2, 0x01, 0x74, 0x0B, 0x48, 0xC7, 0x81, 0x38, 0x01, 0, 0, 0, 0, 0, 0, 0xC3};
        std::memcpy(exe + 0xD44C10, kDrop, sizeof kDrop);
        FlushInstructionCache(GetCurrentProcess(), code, 0x10000);
        *reinterpret_cast<uint8_t**>(bodyA) = exe + 0x40A3048;  // the mesh holder (the plugin doesn't check it here as the skeleton's)
        // one piece: records {material passes, flags}; record +0 -> +0x30 -> +0 -> +0xBC = the material's passes
        auto make = [&](FakePiece& p, uint64_t meshId, std::initializer_list<std::pair<uint32_t, uint16_t>> recs, uintptr_t slot) {
            uint8_t *asset = alloc(0x1000), *handle = alloc(0x1000);
            p.lsi = alloc(0x1000), p.mesh = alloc(0x1000), p.list = alloc(0x1000), p.recs = alloc(0x1000);
            *reinterpret_cast<uint8_t**>(p.lsi) = exe + 0x40A3CF8;
            *reinterpret_cast<uint8_t**>(p.lsi + 0x90) = asset;
            *reinterpret_cast<uint8_t**>(p.lsi + 0x98) = p.mesh;
            *reinterpret_cast<uint8_t**>(asset + 0x28) = handle;
            *reinterpret_cast<uint64_t*>(handle + 8) = meshId;
            *reinterpret_cast<uint8_t**>(p.mesh) = exe + 0x40A21A8;
            p.n = static_cast<int>(recs.size());
            *reinterpret_cast<uint8_t**>(p.list) = p.recs;
            *reinterpret_cast<uint32_t*>(p.list + 8) = static_cast<uint32_t>(p.n) << 17;
            int i = 0;
            for (const auto& [mat, flags] : recs) {
                uint8_t *r = p.recs + i * 0x90, *a = alloc(0x1000), *b = alloc(0x1000), *c = alloc(0x1000);
                *reinterpret_cast<uint8_t**>(r) = a, *reinterpret_cast<uint8_t**>(a + 0x30) = b, *reinterpret_cast<uint8_t**>(b) = c;
                *reinterpret_cast<uint32_t*>(c + 0xBC) = mat;
                uint32_t pass = mat;
                if (flags & 0x40) pass &= ~0x10u;
                else if (flags & 0x80) pass &= ~0x1u;
                if (flags & 0x2000) pass |= 0x4u;
                *reinterpret_cast<uint32_t*>(r + 0x88) = pass | (static_cast<uint32_t>(i) << 17);
                *reinterpret_cast<uint16_t*>(r + 0x8C) = flags;
                ++i;
            }
            *reinterpret_cast<uint8_t**>(p.mesh + 0x68) = newProxy(p.list) + 1;  // (bit 0: a tag)
            *reinterpret_cast<uint8_t**>(bodyA + slot) = p.lsi;
        };
        make(head, 0x00000142BCF46047ull, {{0x04001, 0x2104}, {0x10, 0x0104}, {0x10, 0x2146}}, 0x1B8);  // HeadAlexios LOD0
        make(body, 0x00000142BCF46054ull, {{0x04001, 0x2104}}, 0x1C0);                                // BodyAlexios LOD0
        make(helmet, 0x00000181E0F91051ull, {{0x04001, 0x2104}, {0x8, 0x0104}}, 0x1C8);              // SpartanHeroHelmet
    }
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
    if (crouchLoadTest) cam[0x60 / 4] = kRoot[0] - 1.5f, cam[0x64 / 4] = kRoot[1], cam[0x68 / 4] = kRoot[2] + 1.6f;
    cam[0x80 / 4] = 1.0f;

    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"HeadCamTest";
    RegisterClassW(&wc);
    HWND wnd = CreateWindowW(L"HeadCamTest", L"HeadCamTest", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 50, 50, 800, 450, nullptr,
                             nullptr, wc.hInstance, nullptr);
    FadeRig rig;
    if (fadeTest && !MakeFadeRig(wnd, rig)) {
        std::printf("no DirectX 11 device for the fade scene\n");
        return 4;
    }
    bool fadeOnSeen = false, fadeOnOk = true, fadeOffSet = false, fadeOffSeen = false, fadeOffOk = true;
    if (!LoadLibraryW((dir + L"\\TrueFirstPersonCamera.asi").c_str())) {
        std::printf("could not load the plugin (%lu)\n", GetLastError());
        return 3;
    }
    g_fadeSim = staleTest;
    HANDLE ct = CreateThread(nullptr, 0, CameraThread, nullptr, 0, nullptr);
    const ULONGLONG t0 = GetTickCount64();
    int shown = 0;
    bool holdEarly = false, holdSampled = false, swapped = freezeTest || clearTest || rideTest || swimTest || talkTest || sneakTest;  // (no swap)
    bool rideRun = false, rideRunOk = false, rideFast = false, rideFastOk = false, rideSeen = false;
    bool sneakBefore = false, sneakBeforeOk = false, sneakTurned = false, sneakAfter = false, sneakAfterOk = false;
    int headStep = 0, headFarPrepared = 0;
    ULONGLONG headAt = 0, headBackMs = 0;
    bool helmetOn = true, headHidOk = false, headFarOk = false, headHid2Ok = false, headQuietOk = false, headHid3Ok = false;
    uint8_t* headProxy2 = nullptr;
    bool swimSurf = false, swimSurfOk = false, swimDive = false, swimDiveOk = false, swimLand = false, swimLandOk = false;
    float swimSet = 1.70f;  // the head's height above the feet as set now
    bool swimDown = false, swimDownChecked = false, swimDownOk = false;
    int talkStep = 0;  // the dialogue's steps done
    bool talkNativeOk = talkCutTest, talkStateOn = false, talkStateOff = false;
    int lightStep = 0;
    bool lightPcOk = false, lightNpc2Ok = false, lightEndOk = false, rigPcOk = false, rigEndOk = false;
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
        if (fadeTest) {
            const ULONGLONG ms = GetTickCount64() - t0;
            FadeFrame(rig, reinterpret_cast<float*>(g_cam + 0x90));
            if (ms >= 9000 && ms < 11500) {
                const float a = FadeDist(rig, 0), b = FadeDist(rig, 1), c = FadeDist(rig, 2), d = FadeDist(rig, 3);
                if (!fadeOnSeen) std::printf("t=%.1fs fade distances: Map %.3f, UpdateSubresource %.3f, another eye %.3f, not "
                                             "PassParams %.3f (want 0, 0, 2, 2)\n", ms / 1000.0, a, b, c, d);
                fadeOnSeen = true;
                if (!(a == 0.0f && b == 0.0f && c == 2.0f && d == 2.0f)) fadeOnOk = false;
            }
            if (ms >= 12000 && !fadeOffSet && seconds < 30) {  // (a run of 30 s or more keeps it on: the plugin's 30 s stats line)
                fadeOffSet = true;
                WritePrivateProfileStringW(L"HeadCam", L"NoSceneryFade", L"0", (dir + L"\\TrueFirstPersonCamera.ini").c_str());
                std::printf("t=12s NoSceneryFade=0 written to the ini\n");
            }
            if (fadeOffSet && ms >= 14000 && ms < 16000) {
                const float a = FadeDist(rig, 0);
                if (!fadeOffSeen) std::printf("t=%.1fs fade distance by Map %.3f (want 2: the game's own)\n", ms / 1000.0, a);
                fadeOffSeen = true;
                if (a != 2.0f) fadeOffOk = false;
            }
        }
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
            g_arrowFlying = ms >= 18000 && ms < 20600;  // (the reader's record: the arrow's)
            if (ms >= 18000 && ms < 20600) {
                cam[0x60 / 4] = kRoot[0], cam[0x64 / 4] = kRoot[1] - 2.0f - 12.0f * (ms - 18000) / 1000.0f;
                cam[0x68 / 4] = kRoot[2] + 1.6f;
            } else if (ms >= 20600 && !arrowEnd) {
                arrowEnd = true;
                cam[0x60 / 4] = kRoot[0], cam[0x64 / 4] = kRoot[1] - (arrowNativeTest ? 4.5f : 2.0f), cam[0x68 / 4] = kRoot[2] + 1.6f;
                std::printf("t=20.6s the arrow camera is back near the player%s\n",
                            arrowNativeTest ? ": the aiming camera 4.5 m out (still aiming)" : "");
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
        if (headTest) {
            const ULONGLONG ms = GetTickCount64() - t0;
            auto ps = [](const FakePiece& p, int i) { return *reinterpret_cast<uint32_t*>(p.recs + i * 0x90 + 0x88) & 0x1FFFFu; };
            auto all = [&] {
                char b[160];
                std::snprintf(b, sizeof b, "head %05X %05X %05X, helmet %05X %05X, body %05X", ps(head, 0), ps(head, 1),
                              ps(head, 2), ps(helmet, 0), ps(helmet, 1), ps(body, 0));
                return std::string(b);
            };
            const bool helmetFull = ps(helmet, 0) == 0x04005 && ps(helmet, 1) == 0x8;
            const bool hidden = ps(head, 0) == 0x4 && ps(head, 1) == 0 && ps(head, 2) == 0x4 && ps(body, 0) == 0x04005 &&
                                (helmetOn ? ps(helmet, 0) == 0x4 && ps(helmet, 1) == 0 : helmetFull);
            const bool shown = ps(head, 0) == 0x04005 && ps(head, 1) == 0x10 && ps(head, 2) == 0x4 && ps(body, 0) == 0x04005 && helmetFull;
            if (headStep == 0 && ms >= 9000) {
                headStep = 1;
                headHidOk = hidden && g_prepared[0] >= 1;
                std::printf("t=9s first person: %s (want head 00004 00000 00004, helmet 00004 00000, body 04005), the head's "
                            "proxy redrew %d time(s) (want 1 or more)\n", all().c_str(), g_prepared[0]);
            } else if (headStep == 1 && ms >= 10000) {
                headStep = 2;
                headProxy2 = newProxy(head.list);
                *reinterpret_cast<uint8_t**>(head.mesh + 0x68) = headProxy2 + 1;
                std::printf("t=10s the head's proxy rebuilt (a new proxy on the same records, drawn while they were hidden)\n");
            } else if (headStep == 2 && ms >= 11000) {
                headStep = 3, headAt = ms, headBackMs = 0, headFarPrepared = g_prepared[nProxies - 1];
                g_farY = 30.0f;
                std::printf("t=11s the camera goes 30 m away (a menu)\n");
            } else if (headStep == 3) {
                if (!headBackMs && shown) headBackMs = ms - headAt;
                if (ms >= 12000) {
                    headStep = 4;
                    const int redrew = g_prepared[nProxies - 1] - headFarPrepared;
                    headFarOk = headBackMs && headBackMs <= 150 && redrew >= 1;
                    std::printf("t=12s %s: given back after %llu ms (want 150 or less; 0 = never), the rebuilt proxy redrew %d "
                                "time(s) since (want 1 or more)\n", all().c_str(), headBackMs, redrew);
                }
            } else if (headStep == 4 && ms >= 12500) {
                headStep = 5;
                g_farY = 0.0f;
                cam[0x60 / 4] = kRoot[0], cam[0x64 / 4] = kRoot[1] - 3.0f, cam[0x68 / 4] = kRoot[2] + 1.6f;
                std::printf("t=12.5s the camera back in first person\n");
            } else if (headStep == 5 && ms >= 14000) {
                headStep = 6;
                headHid2Ok = hidden;
                std::printf("t=14s %s (want hidden again)\n", all().c_str());
            } else if (headStep == 6 && ms >= 15000) {
                headStep = 7;
                helmetOn = false;
                *reinterpret_cast<uint8_t**>(bodyA + 0x1C8) = nullptr;
                std::printf("t=15s the helmet taken off while hidden: %s\n", all().c_str());
            } else if (headStep == 7 && ms >= 16000) {
                headStep = 8, headAt = ms, headBackMs = 0;
                g_pauseCam = true;
                std::printf("t=16s the camera copy stops (a menu with no camera of its own)\n");
            } else if (headStep == 8) {
                if (!headBackMs && shown) headBackMs = ms - headAt;
                if (ms >= 16800) {
                    headStep = 9;
                    headQuietOk = headBackMs && headBackMs <= 300;
                    std::printf("t=16.8s %s: given back after %llu ms (want 300 or less, the helmet's records too; 0 = never)\n",
                                all().c_str(), headBackMs);
                }
            } else if (headStep == 9 && ms >= 17000) {
                headStep = 10;
                g_pauseCam = false;
                std::printf("t=17s the camera copy runs again\n");
            } else if (headStep == 10 && ms >= 18500) {
                headStep = 11;
                headHid3Ok = hidden;
                std::printf("t=18.5s %s (want the head hidden, the helmet - taken off - untouched: 04005 00008)\n", all().c_str());
            }
        }
        if (sneakTest) {
            const ULONGLONG ms = GetTickCount64() - t0;
            const float* d = reinterpret_cast<float*>(g_cam + 0x90);
            if (!sneakBefore && ms >= 8000) {
                sneakBefore = true;
                sneakBeforeOk = std::fabs(d[0] - 100.55f) < 0.01f && std::fabs(d[1] - 200.10f) < 0.01f && std::fabs(d[2] - 51.70f) < 0.01f;
                std::printf("t=8s the body facing the view: drawn camera %.3f %.3f %.3f (on the head: 100.550 200.100 51.700)\n",
                            d[0], d[1], d[2]);
            }
            if (airStepTest) {  // 8.8 to 9.4 s in the air, the head 1.25 m lower
                const bool air = ms >= 8800 && ms < 9400;
                if (air != (g_stateObj[0x0F] != 0)) {
                    SetState(0x0F, air), SetState(0x04, !air), SetState(0x05, !air);
                    for (int i = 37; i < 56; ++i)
                        if (i == 37 || i >= 40) E(bodyC, i)[6] += air ? -1.25f : 1.25f;
                    std::printf("t=%.1fs %s\n", ms / 1000.0f, air ? "in the air (0x04 off, 0x0F on), the head 0.45 m above the feet"
                                                               : "on foot again, the head back at 1.70 m");
                }
            }
            if (hangTest && ms >= 12000 && ms < 12500 && !g_stateObj[0x2A]) {  // letting go of the ledge (0x2A on)
                SetState(0x2A, true);
                std::printf("t=12s letting go of the ledge (0x2A on)\n");
            } else if (hangTest && ms >= 12500 && g_stateObj[0x0A]) {  // on foot again
                SetState(0x2A, false), SetState(0x0A, false), SetState(0x04, true), SetState(0x05, true);
                std::printf("t=12.5s on foot again (0x0A, 0x2A off, 0x04 on)\n");
            }
            if (takedownTest && ms >= 8500 && !g_stateObj[0x15]) {
                SetState(0x05, false), SetState(0x15, true), SetState(0x16, true);
                std::printf("t=8.5s a takedown (0x05 off, 0x15 0x16 on)\n");
            }
            if (lookDownTest && ms >= 9500 && cam[0x7C / 4] == 1.0f) {  // 60 degrees down about +X: +Y -> (0, 0.5, -0.87)
                cam[0x70 / 4] = -0.5f, cam[0x7C / 4] = 0.8660254f;
                std::printf("t=9.5s the view tilts 60 degrees down\n");
            }
            if (!sneakTurned && ms >= 9000) {  // the body turns 90 degrees left (its front +Y -> -X), the view stays
                sneakTurned = true;
                float* m = reinterpret_cast<float*>(g_char + 0x20);
                m[0] = 0, m[1] = 1.0f, m[4] = -1.0f, m[5] = 0;
                std::printf("t=9s the body turned 90 degrees, the view not\n");
            }
            if (!sneakAfter && ms >= 11000) {
                sneakAfter = true;
                // SteadyTurns: where it was. Off: the head turned around the feet (100, 200.55) + Forward 0.10 along +Y.
                const bool follows = sneakOffTest || hangTest || takedownTest || lookDownTest;
                // (looking down: Forward 0.10 along the tilted view, 0.05 level and 0.087 down)
                const float wx = follows ? 100.0f : 100.55f, wy = lookDownTest ? 200.60f : follows ? 200.65f : 200.10f;
                const float wz = lookDownTest ? 51.613f : 51.70f;
                sneakAfterOk = std::fabs(d[0] - wx) < 0.01f && std::fabs(d[1] - wy) < 0.01f && std::fabs(d[2] - wz) < 0.01f;
                std::printf("t=11s drawn camera %.3f %.3f %.3f (%s: %.3f %.3f %.3f)\n", d[0], d[1], d[2],
                            sneakOffTest   ? "SteadyTurns off, following the head"
                            : hangTest     ? "not on foot, following the head"
                            : takedownTest ? "a takedown, following the head"
                            : lookDownTest ? "looking down, on the head"
                                           : "SteadyTurns, where it was", wx, wy, wz);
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
                SetState(0x11, want == 0.25f);   // in water (swimming)
                SetState(0x12, want == -0.40f);  // under water (diving)
                SetState(0x04, !water);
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
        if (flipTest || jumpHeadTest) {
            const ULONGLONG ms = GetTickCount64() - t0;
            const float* dq = reinterpret_cast<float*>(g_cam + 0xA0);
            auto drawnView = [&](float out[3]) {  // (0, 1, 0) turned by the drawn rotation (x, y, z, w)
                const float x = dq[0], y = dq[1], z = dq[2], w = dq[3];
                out[0] = 2 * (x * y - w * z), out[1] = 1 - 2 * (x * x + z * z), out[2] = 2 * (y * z + w * x);
            };
            auto pitchHead = [&](float deg) {  // the head bone turns about the model's +X (the body's right)
                const float a = deg * 3.14159265f / 360.0f, rx = std::sin(a), rw = std::cos(a);
                const BoneRef e = E(bodyC, 37);
                const float x = e[0], y = e[1], z = e[2], w = e[3];  // (rx, 0, 0, rw) * q
                e[0] = rw * x + rx * w, e[1] = rw * y - rx * z, e[2] = rw * z + rx * y, e[3] = rw * w - rx * x;
            };
            float v[3];
            if (flipStep >= 1 && takeStep == 0 && ms >= 8600) pitchHead(-40.0f), ++takeStep;
            else if (takeStep == 1 && ms >= 8800) {
                drawnView(v);
                flipTakeOffOk = v[1] > 0.98f;
                std::printf("t=8.8s the head pitched 40 degrees down in the take-off: drawn view %.2f %.2f %.2f (not followed: ahead)\n",
                            v[0], v[1], v[2]);
                ++takeStep;
            } else if (takeStep == 2 && ms >= 8900) pitchHead(40.0f), ++takeStep;
            if (flipStep == 0 && ms >= 8500) {
                const float* d = reinterpret_cast<float*>(g_cam + 0x90);
                flipOnHeadOk = std::fabs(d[0] - 100.55f) < 0.01f && std::fabs(d[1] - 200.10f) < 0.01f && std::fabs(d[2] - 51.70f) < 0.01f;
                std::printf("t=8.5s drawn camera %.3f %.3f %.3f (on the head: 100.550 200.100 51.700)\n", d[0], d[1], d[2]);
                SetState(0x04, false), SetState(0x05, false), SetState(0x0F, true), SetState(flipTest ? 0x31 : 0x03, true);
                std::printf("t=8.5s %s\n", flipTest ? "a high fall (0x0F 0x31)" : "a plain jump (0x03 0x0F)");
                ++flipStep;
            } else if (flipStep == 1 && ms >= 9000) {
                if (flipTest) SetState(0x31, false), SetState(0x32, true);
                ++flipStep;
            } else if (flipStep == 2 && ms >= 9200) {
                pitchHead(-90.0f);
                ++flipStep;
            } else if (flipStep == 3 && ms >= 9500) {
                drawnView(v);
                flipMidOk = flipFollows ? v[2] < -0.9f : v[1] > 0.98f;
                std::printf("t=9.5s the head pitched 90 degrees down: drawn view %.2f %.2f %.2f (%s)\n", v[0], v[1], v[2],
                            flipFollows ? "followed: down" : "not followed: ahead");
                ++flipStep;
            } else if (flipStep == 4 && ms >= 9800) {
                pitchHead(90.0f);
                ++flipStep;
            } else if (flipStep == 5 && ms >= 10000) {
                SetState(0x0F, false), SetState(0x31, false), SetState(0x32, false), SetState(0x03, false);
                SetState(0x04, true), SetState(0x3F, true);
                std::printf("t=10s landing (0x04 0x3F)\n");
                ++flipStep;
            } else if (flipStep == 6 && ms >= 10300) {
                pitchHead(-90.0f);
                ++flipStep;
            } else if (flipStep == 7 && ms >= 10600) {
                drawnView(v);
                flipRollOk = v[1] > 0.98f;
                std::printf("t=10.6s the landing roll: drawn view %.2f %.2f %.2f (%s)\n", v[0], v[1], v[2],
                            "not followed: ahead");
                ++flipStep;
            } else if (flipStep == 8 && ms >= 10800) {
                pitchHead(90.0f);
                ++flipStep;
            } else if (flipStep == 9 && ms >= 11000) {
                SetState(0x3F, false), SetState(0x05, true);
                ++flipStep;
            } else if (flipStep == 10 && ms >= 12000) {
                drawnView(v);
                flipAfterOk = v[1] > 0.98f;
                std::printf("t=12s moving freely again: drawn view %.2f %.2f %.2f (the game's: ahead)\n", v[0], v[1], v[2]);
                ++flipStep;
            }
        }
        if (fastSailTest) {
            const ULONGLONG ms = GetTickCount64() - t0;
            const float* d = reinterpret_cast<float*>(g_cam + 0x90);
            const float* dq = reinterpret_cast<float*>(g_cam + 0xA0);
            // as the game does it: the setup read from 9 s; its camera goes out (3 -> 27 m back, 1.6 -> 8 m up, 4 m
            // right) and its lens narrows (1.0 -> 0.9) over 0.8 s; from 11 s the way back over 0.8 s, the setup still
            // read until 11.8 s, the lens back by 12.2 s
            auto sailCam = [&](float k, float lens) {
                cam[0x60 / 4] = kRoot[0] + 4.0f * k, cam[0x64 / 4] = kRoot[1] - 3.0f - 24.0f * k;
                cam[0x68 / 4] = kRoot[2] + 1.6f + 6.4f * k, cam[0x80 / 4] = lens;
            };
            if (ms >= 9000 && ms < 11800) {
                g_fastSailing = true;
                const float k = ms < 11000 ? (std::min)(1.0f, (ms - 9000) / 800.0f) : (std::max)(0.0f, 1.0f - (ms - 11000) / 800.0f);
                sailCam(k, 1.0f - 0.1f * k);
            } else if (ms >= 11800 && ms < 12200) {
                g_fastSailing = false;
                sailCam(0.0f, 0.9f + 0.1f * (ms - 11800) / 400.0f);
            } else if (g_fastSailing || (ms >= 12200 && ms < 12300)) {
                g_fastSailing = false;
                sailCam(0.0f, 1.0f);
            }
            // the drawn view through it all: as the game's (ahead), no swing (the old "views meet" turn: tens of degrees)
            // (setting off: only while the game's camera is still close - from 15 m out the view is the game's)
            if (ms >= 8800 && ms < 13000 && (!fastSailOffTest || std::fabs(d[1] - 200.10f) < 0.01f)) {
                const float x = dq[0], z = dq[2];
                sailWorstY = (std::min)(sailWorstY, 1 - 2 * (x * x + z * z));
                if (ms >= 9000 && ms < 12200) sailFovHi = (std::max)(sailFovHi, std::fabs(*reinterpret_cast<float*>(g_cam + 0xB0) - 1.0f));
            }
            if (sailStep == 0 && ms >= 8000) {
                SetState(0x04, false), SetState(0x05, false), SetState(0x23, true), SetState(0x25, true), SetState(0x53, true);
                std::printf("t=8s on the big ship (0x23 0x25 0x53)\n");
                ++sailStep;
            } else if (sailStep == 1 && ms >= 10000) {
                const float x = dq[0], z = dq[2];
                const float vy = 1 - 2 * (x * x + z * z);  // (0, 1, 0) turned by the drawn rotation: its y
                sailMidOk = fastSailOffTest ? std::fabs(d[1] - (kRoot[1] - 27.0f)) < 0.01f
                                            : std::fabs(d[0] - 100.55f) < 0.01f && std::fabs(d[1] - 200.10f) < 0.01f &&
                                                  std::fabs(d[2] - 51.70f) < 0.01f && vy > 0.9999f;
                std::printf("t=10s fast sailing: drawn camera %.3f %.3f %.3f, view y %.5f (%s)\n", d[0], d[1], d[2], vy,
                            fastSailOffTest ? "the game's, 27 m behind" : "on the head 100.550 200.100 51.700, along the game's view");
                ++sailStep;
            } else if (sailStep == 2 && ms >= 12000) {
                sailAfterOk = std::fabs(d[0] - 100.55f) < 0.01f && std::fabs(d[1] - 200.10f) < 0.01f && std::fabs(d[2] - 51.70f) < 0.01f;
                std::printf("t=12s sailing normally: drawn camera %.3f %.3f %.3f (on the head)\n", d[0], d[1], d[2]);
                ++sailStep;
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
            if (!talkCutTest && !talkStateOn && ms >= 16800) {
                talkStateOn = true;
                SetTalkState(true);
                std::printf("t=16.8s the game's dialogue state goes on (the camera has not cut yet)\n");
            }
            if (!talkCutTest && talkStateOn && talkStep == 1 && !talkNativeOk && ms >= 16950) {
                talkNativeOk = talkGameTest ? std::fabs(d[0] - cam[0x60 / 4]) < 0.01f && std::fabs(d[1] - cam[0x64 / 4]) < 0.01f &&
                                                  std::fabs(d[2] - cam[0x68 / 4]) < 0.01f && std::fabs(dfov - cam[0x80 / 4]) < 0.01f
                                            : std::fabs(d[0] - 100.55f) < 0.01f && std::fabs(d[1] - 200.10f) < 0.01f;
                std::printf("t=16.95s drawn camera %.3f %.3f %.3f, field of view %.3f (%s)\n", d[0], d[1], d[2], dfov,
                            talkGameTest ? "the game's own, before any cut: by the game's state" : "on the head");
            }
            if (!talkCutTest && talkStateOn && !talkStateOff && talkStep == 8) {
                talkStateOff = true;
                SetTalkState(false);
                std::printf("t=22s the game's dialogue state goes off\n");
            }
            // The speaker light: an NPC speaks (rig 0), then the player (no rig), then another NPC (rig 1), then the end
            if (lightStep == 0 && ms >= 17500) {
                lightStep = 1;
                GameSyncsLights({0});
                GameUpdatesRig(true, true);
                std::printf("t=17.5s an NPC speaks: the game lights its rig (lit %d)\n", LitCount());
            }
            if (lightStep == 1 && ms >= 19500) {
                lightStep = 2;
                GameSyncsLights({});
                GameUpdatesRig(false, false), GameUpdatesRig(false, false);  // (two frames)
                rigPcOk = talkGameTest ? g_light.target == 0 : g_light.target > 0.79f && LightAtNpc();
                std::printf("t=19.5s the game puts the NPC's light out (the player's shot): its brightness %.1f at %.0f %.0f (%s)\n",
                            g_light.target, g_light.pos[0], g_light.pos[1],
                            talkGameTest ? "the game's way: 0" : "first person: 0.8 at the NPC, 105 201");
                lightPcOk = talkGameTest ? LitCount() == 0 && g_tornDown == 1 : LitCount() == 1 && g_tornDown == 0;
                std::printf("t=19.5s the player speaks: the game wants no rig; lit %d, torn down %d (%s)\n", LitCount(), g_tornDown,
                            talkGameTest ? "the game's way: 0, 1" : "first person: the NPC's light stays: 1, 0");
            }
            if (lightStep == 2 && ms >= 20000) {
                lightStep = 3;
                GameSyncsLights({1});
                lightNpc2Ok = talkGameTest ? LitCount() == 1 && g_tornDown == 1 : LitCount() == 2 && g_tornDown == 0;
                std::printf("t=20s another NPC speaks: lit %d, torn down %d (%s)\n", LitCount(), g_tornDown,
                            talkGameTest ? "1, 1" : "both NPCs lit: 2, 0");
            }
            if (lightStep == 3 && ms >= 22300) {
                lightStep = 4;
                GameSyncsLights({});
                lightEndOk = LitCount() == 0;
                GameUpdatesRig(false, false);
                rigEndOk = g_light.target == 0;
                std::printf("t=22.3s the rig's brightness after the dialogue %.1f (0)\n", g_light.target);
                std::printf("t=22.3s the dialogue is over: the game wants no rig; lit %d (0)\n", LitCount());
            }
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
            if (arrowTest && !arrowNoZoomTest && ms >= 16500 && ms < 17500) cam[0x80 / 4] = 0.32f;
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
    if (!(printTest || rideTest || swimTest || talkTest || pickTest || sneakTest || flipTest || jumpHeadTest || fastSailTest))
        std::printf("head camera %s\n", ok ? "OK" : "FAIL");
    if (aimTest) std::printf("aim line %s\n", aimOk ? "OK" : "FAIL");
    if (aimGameTest && !arrowTest && !airKillTest) {
        std::printf("game camera on the head while aiming %s\n", aimGameOk ? "OK" : "FAIL");
    }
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
        Sleep(300);  // the log: told by the game's own camera target (camtarget.h), not guessed
        const std::wstring logPath = dir + L"\\TrueFirstPersonCamera.log";
        const bool nativeOk = LogHas(logPath, "camera target: watching the game's camera-data reader") &&
                              LogHas(logPath, "the predator arrow (the game's camera followed a projectile");
        std::printf("the arrow told by the game's own camera target (the log) %s\n", nativeOk ? "OK" : "FAIL");
        ok = ok && nativeOk;
    }
    if (flipTest || jumpHeadTest) {
        const std::wstring logPath = dir + L"\\TrueFirstPersonCamera.log";
        const bool logOk = flipFollows ? LogHas(logPath, "high fall: the view follows the head") && LogHas(logPath, "high fall over")
                                    : !LogHas(logPath, "high fall:");
        const bool takeOk = takeStep < 2 || flipTakeOffOk;  // (the plain jump has its own check: never followed)
        std::printf("%s: on the head before %s, take-off %s, mid-air %s, landing roll %s, afterwards the game's view %s, the log %s\n",
                    flipOffTest ? "a high fall, the setting off: never followed" : flipTest ? "a high fall: the view follows the flip"
                                   : "a plain jump: the view never follows the head",
                    flipOnHeadOk ? "OK" : "FAIL", takeOk ? "OK" : "FAIL", flipMidOk ? "OK" : "FAIL", flipRollOk ? "OK" : "FAIL",
                    flipAfterOk ? "OK" : "FAIL", logOk ? "OK" : "FAIL");
        ok = flipOnHeadOk && takeOk && flipMidOk && flipRollOk && flipAfterOk && logOk;
    }
    if (fastSailTest) {
        const std::wstring logPath = dir + L"\\TrueFirstPersonCamera.log";
        const bool logOk = fastSailOffTest ? !LogHas(logPath, "first person kept") && LogHas(logPath, "fast sailing started")
                                           : LogHas(logPath, "fast sailing: the game's camera is on its fast-sailing setup") &&
                                                 LogHas(logPath, "fast sailing started") && LogHas(logPath, "fast sailing over");
        const bool aimOk = !LogHas(logPath, "aiming started");
        const bool steadyOk = sailWorstY > 0.9994f && sailFovHi < 0.005f;
        std::printf("8.8-13 s: the drawn view's least y %.5f (ahead: 1; 0.9994 = 2 degrees), the drawn lens off the usual by up to %.3f\n",
                        sailWorstY, sailFovHi);
        std::printf("%s: during %s, afterwards %s, the log %s\n",
                    fastSailOffTest ? "fast sailing, setting off: the game's camera" : "fast sailing: first person kept",
                    sailMidOk ? "OK" : "FAIL", sailAfterOk ? "OK" : "FAIL", logOk ? "OK" : "FAIL");
        std::printf("not taken for aiming %s, no swing and the usual lens %s\n", aimOk ? "OK" : "FAIL", steadyOk ? "OK" : "FAIL");
        ok = sailMidOk && sailAfterOk && logOk && aimOk && steadyOk;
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
        Sleep(300);  // (the worker's log lines)
        const std::wstring logPath = dir + L"\\TrueFirstPersonCamera.log";
        const bool logOk = talkCutTest ? LogHas(logPath, "the game's camera cut to a") && !LogHas(logPath, "the game says the player")
                                       : LogHas(logPath, "the game says the player is in a dialogue") &&
                                             LogHas(logPath, "(the game's state 0x4C off)") &&
                                             LogHas(logPath, "game states: on 0x4C (in a dialogue)");
        std::printf("dialogue told by %s: before the cut %s, the log %s\n",
                    talkCutTest ? "the camera cut (the game's routine hidden)" : "the game's own state", talkNativeOk ? "OK" : "FAIL",
                    logOk ? "OK" : "FAIL");
        std::printf("the speaker light: the player speaking %s, another NPC %s, after the dialogue %s; the rig put back on %s, "
                    "out after %s\n", lightPcOk ? "OK" : "FAIL", lightNpc2Ok ? "OK" : "FAIL", lightEndOk ? "OK" : "FAIL",
                    rigPcOk ? "OK" : "FAIL", rigEndOk ? "OK" : "FAIL");
        std::printf("dialogue (%s): in it %s, the head turning %s, another shot %s, after it %s\n",
                    talkGameTest ? "the game's camera" : "first person", talkHeadOk ? "OK" : "FAIL", talkTurnOk ? "OK" : "FAIL",
                    talkShotOk ? "OK" : "FAIL", talkEndOk ? "OK" : "FAIL");
        std::printf("dialogue, the mouse: %s %s, the view turned %s, let go: the game gets it %s, the view stays %s\n",
                    talkGameTest ? "held: the game gets it" : "held: kept from the game", lookKeptOk ? "OK" : "FAIL",
                    lookTurnOk ? "OK" : "FAIL", lookFreeOk ? "OK" : "FAIL", lookStayOk ? "OK" : "FAIL");
        ok = talkHeadOk && talkTurnOk && talkShotOk && talkEndOk && lookKeptOk && lookTurnOk && lookFreeOk && lookStayOk &&
             talkNativeOk && logOk && lightPcOk && lightNpc2Ok && lightEndOk && rigPcOk && rigEndOk;
    }
    if (headTest) {
        std::printf("head hidden, shadow kept: in first person %s, given back at once in a menu (the rebuilt proxy too) %s, "
                    "hidden again %s, given back when the camera stops (a piece taken off too) %s, hidden again %s\n",
                    headHidOk ? "OK" : "FAIL", headFarOk ? "OK" : "FAIL", headHid2Ok ? "OK" : "FAIL", headQuietOk ? "OK" : "FAIL",
                    headHid3Ok ? "OK" : "FAIL");
        ok = ok && headHidOk && headFarOk && headHid2Ok && headQuietOk && headHid3Ok;
    }
    if (sneakTest) {
        std::printf("the body turning under a still view (%s): on the head before %s, after the turn %s\n",
                    sneakOffTest ? "SteadyTurns off" : airStepTest ? "SteadyTurns, a short drop meanwhile"
                    : takedownTest ? "SteadyTurns, a takedown" : lookDownTest ? "SteadyTurns, looking down" : "SteadyTurns",
                    sneakBeforeOk ? "OK" : "FAIL", sneakAfterOk ? "OK" : "FAIL");
        ok = sneakBeforeOk && sneakAfterOk;
        if (crouchLoadTest) {  // the log's check saw the wrong axis fit better, and the mod did not use it
            Sleep(300);
            const std::wstring logPath = dir + L"\\TrueFirstPersonCamera.log";
            const bool checkOk = LogHas(logPath, "the best fit was +X (xyzw)");
            std::printf("a still camera beside the body: the view kept the game's +Y, the log's check found +X %s\n",
                        checkOk ? "OK" : "FAIL");
            ok = ok && checkOk;
        }
        if (airStepTest) {  // the low head while in the air is not swimming
            Sleep(300);
            const std::wstring logPath = dir + L"\\TrueFirstPersonCamera.log";
            const bool noSwim = LogHas(logPath, "game states:") && !LogHas(logPath, "swimming:");
            std::printf("a hard landing is not swimming (no \"swimming:\" log line) %s\n", noSwim ? "OK" : "FAIL");
            ok = ok && noSwim;
        }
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
    if (fadeTest) {
        std::printf("scenery fade: set to 0 in the first-person PassParams only (Map and UpdateSubresource) %s, the game's "
                    "own again with NoSceneryFade=0 %s\n", fadeOnSeen && fadeOnOk ? "OK" : "FAIL",
                    seconds >= 30 ? "(not tested: a long run)" : fadeOffSeen && fadeOffOk ? "OK" : "FAIL");
        ok = ok && fadeOnSeen && fadeOnOk && (seconds >= 30 || (fadeOffSeen && fadeOffOk));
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
