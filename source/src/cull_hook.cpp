// Wider culling and the camera that follows the head.  See cull_hook.h.
#include "cull_hook.h"
#include "config.h"
#include "core.h"
#include "debugregs.h"
#include "probe.h"
#include "stereo.h"
#include "vr_runtime.h"

namespace {

const uintptr_t kBuilderRva = 0x10AAF0; // BuildProjection in SplitSecond.exe (build 385319): mov eax,[esp+4] ; xorps xmm0,xmm0 ; movss xmm1,[..] ; movss xmm2,[..] ...
const unsigned char kBuilderStart[11] = {0x8B, 0x44, 0x24, 0x04, 0x0F, 0x57, 0xC0, 0xF3, 0x0F, 0x10, 0x0D};
const unsigned char kBuilderMore[4] = {0xF3, 0x0F, 0x10, 0x15};
// the camera object: the view plane's width / height (floats at +0), the view matrix (row vectors, 4x4, clean w column) at +0xD8 and a copy of it (w column holds garbage) at +0x118,
// the projection at +0x158, the view-projection at +0x198
const uintptr_t kViewOffset = 0xD8, kViewCopyOffset = 0x118, kProjOffset = 0x158, kViewProjOffset = 0x198;

struct Build {
    uintptr_t camera, dest;
};
Build g_builds[16];
volatile LONG g_buildCount = 0;
uintptr_t g_main = 0;           // the camera object taken for the main camera
float g_wantW = 0, g_wantH = 0; // the extents the headset needs (0 = leave the game's camera alone)
bool g_installed = false, g_failed = false;
volatile LONG g_logged = 0, g_widened = 0, g_calls = 0;
volatile LONG g_okMain = 0, g_failMain = 0, g_okExtra = 0, g_failExtra = 0; // turns this second (logged with the stats line)
double g_maxStep = 0;           // largest head turn between two frames in the last 150 frames, degrees
volatile LONG g_failWhy = 0;                                                 // which check of TurnCamera failed last (1 read, 2 rows, 3 w column / corner, 4 copy)

// CullTurn: the camera follows the head.  The head's orientation is taken at Present (g_turn) and applied when the next frame's camera is built (OnBuild), which happens just before that
// frame's draws (found with a test that turned the camera in every other frame only): g_turnUsed is what those draws see, and what the eye matrices have to subtract.
double g_turn[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}; // the head's orientation in the game camera's space
bool g_turnWanted = false;
double g_turnUsed[3][3];       // what OnBuild applied during this frame
volatile LONG g_turnApplied = 0;
double g_turnDraw[3][3];       // what the draws of the frame that is just starting see
bool g_turnDrawOn = false;
// The view of the main camera is not the only copy the draws read: the game keeps the same view in other camera objects of the heap too (found by a scan of its memory, once per race
// and camera), and the draws use those.  They are turned along with it, and their view-projection is recomputed from their own projection.
uintptr_t g_extra[8];
int g_extraN = 0;
bool g_extraNeedScan = true;    // (the objects differ from race to race)
int g_extraHold = 0;            // frames the turn was held back so the scan sees the game's own, unturned views
int g_extraFail = 0;            // builds in a row without one of them turning out to be a camera
float g_entryView[16];          // the main camera's view as the game left it at the projection build (before our turn)
bool g_entryValid = false;
bool g_stateHooked = false;
uintptr_t g_sceneCam = 0;  // the camera object the main camera is copied from (found by watching the copies), and the one that is copied into it: the game's own
bool g_nodeHooked = false;

// The near plane of the race cameras.  The game's is 1 m (planes at +0x50 / +0x54 of a camera object: near, far), which cuts the road away under a low (bumper) camera when you look
// down.  kRaceNear is written there instead, into every race camera before its projection is built and before it is copied: the draws' projection comes from a temporary camera on
// the game's stack (built first in a frame, far 12000), the lighting's depth constants from the camera that is copied into the main one, and the main camera has a far plane of 2000
// when it is built; all of them have to agree.  Only race cameras: near 1 m (or what was written before) and a far plane from 2 km (the menu and 2D cameras: 60 to 1000 m).
const uintptr_t kPlanesOffset = 0x50;
const float kGameNear = 1.0f, kRaceNear = 0.2f;
float g_wantNear = 0;      // what a race camera should hold now (0 = not decided yet; the game's own when there is no stereo)
float g_writtenNear = 0;   // the last value written into a camera (to recognise it again, also to put the game's back)
volatile float g_nearSeen = 0; // a race camera had this replaced near plane during this frame (0 = the game's)

void SetNear(uintptr_t camera)
{
    float planes[2];
    if (g_wantNear <= 0 || !DrReadMemory(camera + kPlanesOffset, planes, sizeof(planes)) || !(planes[1] >= 1999.0f && planes[1] < 100000.0f))
        return;
    bool ours = g_writtenNear > 0 && fabsf(planes[0] - g_writtenNear) < 1e-5f;
    if (!ours && !(fabsf(planes[0] - kGameNear) < 0.05f))
        return;
    if (fabsf(planes[0] - g_wantNear) > 1e-5f) {
        if (!DrWriteMemory(camera + kPlanesOffset, &g_wantNear, sizeof(float)))
            return;
        if (g_wantNear != kGameNear)
            g_writtenNear = g_wantNear;
    }
    if (g_wantNear != kGameNear) {
        g_nearSeen = g_wantNear;
        static LONG logs = 0;
        if (InterlockedIncrement(&logs) <= 4)
            Log("cull hook: camera %p (far %.0f): near plane %.3f m instead of %.3f", (void*)camera, planes[1], g_wantNear, kGameNear);
    }
}

bool Near(double v, double target, double relative)
{
    return fabs(v - target) <= relative * fabs(target) + 1e-9;
}

// Turn one camera object's view (V' = V * Q in row vectors, Q = g_turn) and its copy; with recomputeProj also its view-projection from its own projection.  False when the memory does not
// look like a camera's view (the object is gone).
bool TurnCamera(uintptr_t base, bool recomputeViewProj, bool strictCopy = true)
{
    float v[16], cp[16], p[16];
    if (!DrReadMemory(base + kViewOffset, v, sizeof(v)) || !DrReadMemory(base + kViewCopyOffset, cp, sizeof(cp)))
    {
        g_failWhy = 1;
        return false;
    }
    for (int i = 0; i < 3; i++) {
        double n = sqrt((double)v[i * 4] * v[i * 4] + (double)v[i * 4 + 1] * v[i * 4 + 1] + (double)v[i * 4 + 2] * v[i * 4 + 2]);
        if (!(fabs(n - 1.0) < 0.02)) {
            g_failWhy = 2;
            return false;
        }
        if (v[i * 4 + 3] != 0.0f) {
            g_failWhy = 3;
            return false;
        }
    }
    if (v[15] != 1.0f) {
        g_failWhy = 3;
        return false;
    }
    for (int i = 0; i < 3 && strictCopy; i++) // (the copy holds the same rotation: a game that keeps them apart is left alone)
        for (int j = 0; j < 3; j++)
            if (!(fabs(cp[i * 4 + j] - v[i * 4 + j]) <= 1e-4f)) {
                g_failWhy = 4;
                return false;
            }
    float nv[16], nc[16];
    memcpy(nv, v, sizeof(nv));
    memcpy(nc, cp, sizeof(nc));
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 3; j++) {
            double sum = 0;
            for (int k = 0; k < 3; k++)
                sum += (double)v[i * 4 + k] * g_turn[k][j];
            nv[i * 4 + j] = (float)sum;
            nc[i * 4 + j] = (float)sum;
        }
    DrWriteMemory(base + kViewOffset, nv, sizeof(nv));
    DrWriteMemory(base + kViewCopyOffset, nc, sizeof(nc));
    if (recomputeViewProj && DrReadMemory(base + kProjOffset, p, sizeof(p))) {
        float vp[16];
        for (int i = 0; i < 4; i++)
            for (int j = 0; j < 4; j++) {
                double sum = 0;
                for (int k = 0; k < 4; k++)
                    sum += (double)nv[i * 4 + k] * p[k * 4 + j];
                vp[i * 4 + j] = (float)sum;
            }
        DrWriteMemory(base + kViewProjOffset, vp, sizeof(vp));
    }
    return true;
}

// Make another camera object's frustum at least as wide as the one wanted: its extents (view plane width / height at distance 1) and the a, b of its projection matrix.  The draws and the
// culling of the scene use these objects, not the main camera's.
void WidenCamera(uintptr_t base)
{
    float e[2], p[16];
    if (g_wantW <= 0 || !DrReadMemory(base, e, sizeof(e)) || !DrReadMemory(base + kProjOffset, p, sizeof(p)))
        return;
    if (!(e[0] > 0.1f) || !(e[1] > 0.1f) || !(fabsf(p[0] - 2.0f / e[0]) < 0.02f * p[0]) || !(fabsf(p[5] - 2.0f / e[1]) < 0.02f * p[5]))
        return; // (not a camera whose projection is built from these extents)
    float w = e[0] < g_wantW ? g_wantW : e[0], h = e[1] < g_wantH ? g_wantH : e[1];
    if (w == e[0] && h == e[1])
        return;
    float we[2] = {w, h};
    p[0] = 2.0f / w;
    p[5] = 2.0f / h;
    DrWriteMemory(base, we, sizeof(we));
    DrWriteMemory(base + kProjOffset, p, sizeof(p));
}

// The breakpoint: before BuildProjection runs.  Runs on the game thread inside an exception handler.
void OnBuild(CONTEXT* c, int slot)
{
    (void)slot;
    InterlockedIncrement(&g_calls);
    uintptr_t camera = (uintptr_t)c->Ecx, dest = 0;
    DrReadMemory((uintptr_t)c->Esp + 4, &dest, 4);
    LONG n = g_buildCount;
    if (n < 16) {
        g_builds[n].camera = camera;
        g_builds[n].dest = dest;
        g_buildCount = n + 1;
    }
    float extent[2];
    if (!DrReadMemory(camera, extent, sizeof(extent)))
        return;
    SetNear(camera);
    bool isMain = camera == g_main;
    if (isMain && DrReadMemory(camera + kViewOffset, g_entryView, sizeof(g_entryView)))
        g_entryValid = true;
    if (g_logged < 24) {
        InterlockedIncrement(&g_logged);
        float planes[2] = {0, 0};
        DrReadMemory(camera + 0x50, planes, sizeof(planes));
        Log("cull hook: BuildProjection(camera %p, out %p): width %.4f height %.4f (a %.4f b %.4f), [+0x50] %g [+0x54] %g%s", (void*)camera, (void*)dest, extent[0], extent[1],
            extent[0] > 0 ? 2.0 / extent[0] : 0.0, extent[1] > 0 ? 2.0 / extent[1] : 0.0, planes[0], planes[1], isMain ? " <- the main camera" : "");
    }
    if (!isMain)
        return;
    if (g_turnWanted && !g_turnApplied) { // the camera turns to the head
        if (TurnCamera(camera, false)) {
            InterlockedIncrement(&g_okMain);
            int turned = 0;
            for (int x = 0; x < g_extraN; x++) {
                if (g_cfg.cullWidenExtra)
                    WidenCamera(g_extra[x]);
                if (TurnCamera(g_extra[x], true)) {
                    turned++;
                    InterlockedIncrement(&g_okExtra);
                } else
                    InterlockedIncrement(&g_failExtra);
            }
            if (g_extraN > 0 && turned == 0) {
                if (++g_extraFail >= 20)
                    g_extraNeedScan = true; // (a new race: the objects the draws read are elsewhere now)
            } else
                g_extraFail = 0;
            memcpy(g_turnUsed, g_turn, sizeof(g_turnUsed));
            InterlockedExchange(&g_turnApplied, 1);
        } else {
            InterlockedIncrement(&g_failMain);
            static LONG warned = 0;
            if (InterlockedIncrement(&warned) <= 3)
                Log("cull hook: the main camera's view matrix at %p+0x%lx does not look as expected (check %ld): not turned", (void*)camera, (unsigned long)kViewOffset, (long)g_failWhy);
        }
    }
    if (g_wantW <= 0)
        return;
    float widened[2] = {extent[0] < g_wantW ? g_wantW : extent[0], extent[1] < g_wantH ? g_wantH : extent[1]};
    if (widened[0] != extent[0] || widened[1] != extent[1]) {
        DrWriteMemory(camera, widened, sizeof(widened));
        InterlockedIncrement(&g_widened);
    }
}

// The tangents the game camera's view plane has to cover so that everything either eye sees right now (the eyes' four corner rays, turned by the head's pose, as seen from the game
// camera, which looks along -Z of the seated space like the head at the zero pose) is inside it, plus the margin in degrees on every side.
bool HeadFrustum(const VrEyeInfo eye[2], const VrPose& pose, double marginDeg, double* tanH, double* tanV)
{
    double rh[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    if (pose.valid)
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++)
                rh[i][j] = pose.head.m[i][j];
    double maxX = 0, maxY = 0; // largest angles from the axis, radians
    const double kCap = 80.0 * 3.14159265358979 / 180.0;
    for (int e = 0; e < 2; e++) {
        double xs[2] = {eye[e].left, eye[e].right}, ys[2] = {eye[e].up, -eye[e].down};
        for (int cx = 0; cx < 2; cx++)
            for (int cy = 0; cy < 2; cy++) {
                double d[3] = {xs[cx], ys[cy], -1.0}, h[3], s[3]; // (right-handed eye space: -Z forward)
                for (int i = 0; i < 3; i++)
                    h[i] = eye[e].eyeToHead[i][0] * d[0] + eye[e].eyeToHead[i][1] * d[1] + eye[e].eyeToHead[i][2] * d[2];
                for (int i = 0; i < 3; i++)
                    s[i] = rh[i][0] * h[0] + rh[i][1] * h[1] + rh[i][2] * h[2];
                double fwd = -s[2]; // along the game camera's axis
                double ax = fwd > 0.02 ? atan(fabs(s[0]) / fwd) : kCap, ay = fwd > 0.02 ? atan(fabs(s[1]) / fwd) : kCap;
                if (ax > maxX)
                    maxX = ax;
                if (ay > maxY)
                    maxY = ay;
            }
    }
    double margin = marginDeg * 3.14159265358979 / 180.0;
    maxX = fmin(maxX + margin, kCap);
    maxY = fmin(maxY + margin, kCap);
    *tanH = tan(maxX);
    *tanV = tan(maxY);
    return true;
}

// Where else do the main camera's view matrix (the 3x3 and the translation, as the game left them at the projection build) live?  Scans the process's memory; the camera objects with a clean
// w column that are not the main camera go into g_extra.  Takes about half a second; it runs when a race starts, in a frame in which the camera is not being turned.
void ScanForViews()
{
    g_extraN = 0;
    if (!g_entryValid)
        return;
    const float* v = g_entryView;
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    uintptr_t addr = (uintptr_t)si.lpMinimumApplicationAddress, end = (uintptr_t)si.lpMaximumApplicationAddress;
    unsigned found = 0;
    while (addr < end && found < 60) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((void*)addr, &mbi, sizeof(mbi)))
            break;
        uintptr_t base = (uintptr_t)mbi.BaseAddress, size = mbi.RegionSize;
        bool ok = mbi.State == MEM_COMMIT && (mbi.Protect == PAGE_READWRITE || mbi.Protect == PAGE_EXECUTE_READWRITE) && !(mbi.Protect & PAGE_GUARD);
        if (ok && size >= 64) {
            const float* f = (const float*)base;
            size_t n = size / 4;
            for (size_t i = 0; i + 16 <= n && found < 60; i++) {
                if (!(fabsf(f[i] - v[0]) <= 2e-5f) || !(fabsf(f[i + 1] - v[1]) <= 2e-5f) || !(fabsf(f[i + 2] - v[2]) <= 2e-5f))
                    continue;
                if (!(fabsf(f[i + 4] - v[4]) <= 2e-5f) || !(fabsf(f[i + 5] - v[5]) <= 2e-5f) || !(fabsf(f[i + 6] - v[6]) <= 2e-5f))
                    continue;
                if (!(fabsf(f[i + 8] - v[8]) <= 2e-5f) || !(fabsf(f[i + 9] - v[9]) <= 2e-5f) || !(fabsf(f[i + 10] - v[10]) <= 2e-5f))
                    continue;
                if (!(fabsf(f[i + 12] - v[12]) <= 1e-2f) || !(fabsf(f[i + 13] - v[13]) <= 1e-2f) || !(fabsf(f[i + 14] - v[14]) <= 1e-2f))
                    continue;
                if (&f[i] == g_entryView)
                    continue;
                found++;
                uintptr_t at = (uintptr_t)&f[i];
                if (f[i + 3] == 0.0f && f[i + 7] == 0.0f && f[i + 11] == 0.0f && f[i + 15] == 1.0f && at != g_main + kViewOffset && g_extraN < 8)
                    g_extra[g_extraN++] = at - kViewOffset;
            }
        }
        addr = base + size;
    }
    Log("cull hook: camera objects holding the main camera's view (scan): %d besides the main camera %p", g_extraN, (void*)g_main);
}

// The game's camera is a class with an assignment operator at exe+0x38B630 (this = ecx, source = [esp+4]); every frame its controller's camera (G0) is copied into the scene camera (S), and that into
// the main camera (R, the object BuildProjection gets), whose view is then computed from its position (+0x10) and orientation (+0x20: three rows of three floats, 4-float stride).  Track sections,
// cars and the rest are chosen from these before R exists, so turning R alone leaves the world behind you missing (found by comparing the game's own look-back with a head turn).  The turn goes
// into G0 before it is copied: N' = W * N with W = C * Q^T * C, C = diag(-1, 1, 1) (the game's view is the transpose of C * N, and the turn is Q applied to the view).
uintptr_t g_playerState = 0;  // research: [builder this + 8]: the game state; the per-player camera state lives at + i * 0x660 + 0x440 (position at +0x440, three axes at +0x450 / +0x460 / +0x470, fov at +0x480)
uintptr_t g_pendingState = 0;
void OnSceneCameras(CONTEXT* c, int slot)
{
    (void)slot;
    uintptr_t state = 0;
    if (DrReadMemory((uintptr_t)c->Ecx + 8, &state, 4) && state && state != g_playerState)
        g_pendingState = state;
}
void StateAccess(CONTEXT* c, int slot)
{
    static LONG logs = 0;
    static uintptr_t seen[24];
    static int seenN = 0;
    uintptr_t base = (uintptr_t)GetModuleHandleA(NULL);
    uintptr_t eip = c->Eip;
    for (int i = 0; i < seenN; i++)
        if (seen[i] == eip)
            return;
    if (seenN >= 24 || InterlockedIncrement(&logs) > 400)
        return;
    seen[seenN++] = eip;
    DWORD stack[12] = {0};
    DrReadMemory((uintptr_t)c->Esp, stack, sizeof(stack));
    char text[200];
    int len = 0;
    for (int i = 0; i < 12; i++)
        len += snprintf(text + len, sizeof(text) - len, " %lx", (unsigned long)(stack[i] - base));
    Log("state access: new accessor eip exe+0x%lx (slot %d); stack:%s", (unsigned long)(eip - base), slot, text);
}
// The game keeps each player's camera as a state object (0x544 bytes, assigned with a memcpy by exe+0xAC2F0, this = ecx, source = [esp+4]; the per-player struct holds it so that the position is at
// +0x440, three axes (rows of the camera's orientation, 4-float stride) at +0x450 / +0x460 / +0x470 and the field of view at +0x480, stride 0x660 per player).  Every system that needs the camera
// (the camera objects, track and car visibility, ...) copies these numbers.  The turn goes in right after the assignment - the state is then turned whenever anyone reads it - as
// A' = W * A (A = the three axes as rows, W = C Q^T C, see TurnNode).  The controller's own camera, the source of the assignment, is not touched, so nothing feeds back.
const uintptr_t kStateCopyRva = 0xAC2F0;
const unsigned char kStateCopyStart[12] = {0x8B, 0x44, 0x24, 0x04, 0x56, 0x68, 0x44, 0x05, 0x00, 0x00, 0x8B, 0xF1};
uintptr_t g_stateRet = 0;

bool TurnAxes(uintptr_t axes)
{
    float m[12];
    if (!DrReadMemory(axes, m, sizeof(m)))
        return false;
    for (int i = 0; i < 3; i++) {
        double n = sqrt((double)m[i * 4] * m[i * 4] + (double)m[i * 4 + 1] * m[i * 4 + 1] + (double)m[i * 4 + 2] * m[i * 4 + 2]);
        if (!(fabs(n - 1.0) < 0.02))
            return false;
    }
    static const double c[3] = {-1.0, 1.0, 1.0};
    double w[3][3];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            w[i][j] = c[i] * g_turn[j][i] * c[j];
    float nm[12];
    memcpy(nm, m, sizeof(nm));
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) {
            double sum = 0;
            for (int k = 0; k < 3; k++)
                sum += w[i][k] * m[k * 4 + j];
            nm[i * 4 + j] = (float)sum;
        }
    return DrWriteMemory(axes, nm, sizeof(nm));
}

void OnStateCopy(CONTEXT* c, int slot)
{
    uintptr_t entry = (uintptr_t)GetModuleHandleA(NULL) + kStateCopyRva;
    if (c->Eip == entry) {
        uintptr_t dest = (uintptr_t)c->Ecx, ret = 0;
        if (!g_playerState || !g_turnWanted || g_cfg.cullTurnNode != 2)
            return;
        uintptr_t first = g_playerState + 0x440;
        if (dest > first || first >= dest + 0x544 || !DrReadMemory((uintptr_t)c->Esp, &ret, 4) || !ret)
            return;
        g_stateRet = ret;
        DrRetarget(c, slot, ret); // (this thread: break once more when the assignment has returned)
        return;
    }
    if (c->Eip == g_stateRet && g_stateRet) { // the assignment is done: turn the state
        DrRetarget(c, slot, entry);
        g_stateRet = 0;
        if (g_playerState && g_turnWanted && TurnAxes(g_playerState + 0x450)) { // (after every assignment: each one overwrites the whole state, so nothing accumulates)
            memcpy(g_turnUsed, g_turn, sizeof(g_turnUsed));
            InterlockedExchange(&g_turnApplied, 1);
            InterlockedIncrement(&g_okMain);
            static LONG logs = 0;
            if (InterlockedIncrement(&logs) == 1)
                Log("cull hook: the game's camera state at %p is turned to the head", (void*)(g_playerState + 0x440));
        }
    }
}
const uintptr_t kCameraCopyRva = 0x38B630;
const unsigned char kCameraCopyStart[10] = {0x56, 0x57, 0x8B, 0x7C, 0x24, 0x0C, 0x57, 0x8B, 0xF1, 0xE8};

bool TurnNode(uintptr_t node)
{
    float m[12];
    if (!DrReadMemory(node + 0x20, m, sizeof(m)))
        return false;
    for (int i = 0; i < 3; i++) {
        double n = sqrt((double)m[i * 4] * m[i * 4] + (double)m[i * 4 + 1] * m[i * 4 + 1] + (double)m[i * 4 + 2] * m[i * 4 + 2]);
        if (!(fabs(n - 1.0) < 0.02))
            return false;
    }
    static const double c[3] = {-1.0, 1.0, 1.0};
    double w[3][3];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            w[i][j] = c[i] * g_turn[j][i] * c[j];
    float nm[12];
    memcpy(nm, m, sizeof(nm));
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) {
            double sum = 0;
            for (int k = 0; k < 3; k++)
                sum += w[i][k] * m[k * 4 + j];
            nm[i * 4 + j] = (float)sum;
        }
    DrWriteMemory(node + 0x20, nm, sizeof(nm));
    if (g_wantW > 0) { // (the frustum the game's own tests use: width and height of the view plane at distance 1)
        float e[2];
        if (DrReadMemory(node, e, sizeof(e)) && e[0] > 0.1f && e[1] > 0.1f) {
            float we[2] = {e[0] < g_wantW ? g_wantW : e[0], e[1] < g_wantH ? g_wantH : e[1]};
            DrWriteMemory(node, we, sizeof(we));
        }
    }
    return true;
}

void OnCameraCopy(CONTEXT* c, int slot)
{
    (void)slot;
    uintptr_t dest = (uintptr_t)c->Ecx, src = 0;
    if (!g_main || !DrReadMemory((uintptr_t)c->Esp + 4, &src, 4) || !src)
        return;
    if (dest == g_main) { // R = S
        g_sceneCam = src;
        SetNear(src);
        return;
    }
    if (dest == g_sceneCam)
        SetNear(src);
    if (dest == g_sceneCam && g_cfg.cullTurnNode == 2 && g_wantW > 0) { // (state mode: the turn is already in; the extents of the camera the scene is made from are widened here)
        float e[2];
        if (DrReadMemory(src, e, sizeof(e)) && e[0] > 0.1f && e[1] > 0.1f) {
            float we[2] = {e[0] < g_wantW ? g_wantW : e[0], e[1] < g_wantH ? g_wantH : e[1]};
            DrWriteMemory(src, we, sizeof(we));
        }
        return;
    }
    if (dest == g_sceneCam && g_turnWanted && !g_turnApplied && g_cfg.cullTurnNode == 1) { // S = G0: turn G0 first
        static LONG logs = 0;
        if (TurnNode(src)) {
            TurnCamera(src, true, false); // (its view, computed before the copy, is what the scene's other camera objects are made from)
            memcpy(g_turnUsed, g_turn, sizeof(g_turnUsed));
            InterlockedExchange(&g_turnApplied, 1);
            if (InterlockedIncrement(&logs) == 1)
                Log("cull hook: the game's own camera object %p (copied into %p, then %p) is turned to the head", (void*)src, (void*)dest, (void*)g_main);
        }
    }
}

bool BuilderLooksRight(uintptr_t address)
{
    unsigned char code[32];
    if (!DrReadMemory(address, code, sizeof(code)))
        return false;
    return memcmp(code, kBuilderStart, sizeof(kBuilderStart)) == 0 && memcmp(code + 15, kBuilderMore, sizeof(kBuilderMore)) == 0;
}

} // namespace

void CullHookOnPresent(double drawA, double drawB)
{
    if (!g_cfg.cullWiden || g_failed)
        return;
    g_turnDrawOn = g_turnApplied != 0; // (the camera built during this frame is the one the next frame draws with)
    if (g_turnDrawOn)
        memcpy(g_turnDraw, g_turnUsed, sizeof(g_turnDraw));
    InterlockedExchange(&g_turnApplied, 0);
    g_nearSeen = 0;
    g_wantNear = StereoEnabled() ? kRaceNear : kGameNear;
    if (!StereoEnabled()) { // (flat frames, or no headset: the game's own camera stays as it is)
        g_wantW = g_wantH = 0;
        g_turnWanted = false;
        g_buildCount = 0;
        return;
    }
    VrEyeInfo e0 = VrGetEyeInfo(0), e1 = VrGetEyeInfo(1);
    if (!e0.valid || !e1.valid) {
        g_buildCount = 0;
        return;
    }
    double tanH = fmax(fmax(-e0.left, e0.right), fmax(-e1.left, e1.right)) + g_cfg.cullMargin;
    double tanV = fmax(fmax(e0.up, e0.down), fmax(e1.up, e1.down)) + g_cfg.cullMargin;
    if (g_cfg.cullHeadAware) { // fitted around where the headset looks now; shrinks slowly after a head turn
        static double heldH = 0, heldV = 0;
        VrEyeInfo eyes[2] = {e0, e1};
        double h, v;
        HeadFrustum(eyes, VrGetPose(), g_cfg.cullMarginDeg, &h, &v);
        heldH = fmax(h, heldH * 0.93);
        heldV = fmax(v, heldV * 0.93);
        tanH = heldH;
        tanV = heldV;
    }
    bool wanted = g_cfg.cullWiden != 2 || StereoIsRace(); // 2 = races only (the menus' debris is culled by the game's own frustum, which the title needs)
    {
        // CullTurn: in races the camera itself is turned to the head's orientation (from the next build on), so the frustum only has to cover the headset's own field of view around it
        VrPose pose = VrGetPose();
        bool turn = g_cfg.cullTurn && StereoIsRace() && pose.valid;
        if (turn && g_cfg.cullTurnExtra && g_extraNeedScan && !(g_cfg.cullTurnNode && g_nodeHooked)) { // (a few frames without the turn, then one scan: the other camera objects still hold the game's own view)
            turn = false;
            if (g_entryValid && ++g_extraHold >= 3) {
                ScanForViews();
                g_extraNeedScan = false;
                g_extraHold = 0;
                g_extraFail = 0;
            }
        }
        if (turn) {
            for (int i = 0; i < 3; i++)
                for (int j = 0; j < 3; j++)
                    g_turn[i][j] = (double)pose.head.m[i][j] * ((i == 2) ? -1.0 : 1.0) * ((j == 2) ? -1.0 : 1.0); // (OpenVR right-handed -> the game's left-handed camera space)
            {
                // look ahead along the head's last turn: R_pred = R * D^k with D = R_prev^T * R (rotation in the head's own axes)
                static double prev[3][3];
                static bool prevValid = false;
                static unsigned long long prevFrame = 0;
                double cur[3][3];
                memcpy(cur, g_turn, sizeof(cur));
                if (ProbeFrameIndex() != prevFrame + 1) // (only consecutive frames tell how fast the head turns)
                    prevValid = false;
                prevFrame = ProbeFrameIndex();
                if (prevValid) {
                    double d[3][3];
                    for (int i = 0; i < 3; i++)
                        for (int j = 0; j < 3; j++)
                            d[i][j] = prev[0][i] * cur[0][j] + prev[1][i] * cur[1][j] + prev[2][i] * cur[2][j];
                    double cth = (d[0][0] + d[1][1] + d[2][2] - 1.0) * 0.5;
                    cth = cth > 1.0 ? 1.0 : cth < -1.0 ? -1.0 : cth;
                    double th = acos(cth);
                    if (th * 57.29578 > g_maxStep)
                        g_maxStep = th * 57.29578;
                    double sth = sin(th);
                    if (g_cfg.cullPredict > 0 && th > 1e-4 && th < 0.35 && sth > 1e-6) { // (up to 20 degrees per frame: ~600 degrees per second)
                        double ax[3] = {(d[2][1] - d[1][2]) / (2 * sth), (d[0][2] - d[2][0]) / (2 * sth), (d[1][0] - d[0][1]) / (2 * sth)};
                        double phi = th * g_cfg.cullPredict, cp = cos(phi), sp = sin(phi), t = 1.0 - cp;
                        double rp[3][3] = {{cp + ax[0] * ax[0] * t, ax[0] * ax[1] * t - ax[2] * sp, ax[0] * ax[2] * t + ax[1] * sp},
                                           {ax[1] * ax[0] * t + ax[2] * sp, cp + ax[1] * ax[1] * t, ax[1] * ax[2] * t - ax[0] * sp},
                                           {ax[2] * ax[0] * t - ax[1] * sp, ax[2] * ax[1] * t + ax[0] * sp, cp + ax[2] * ax[2] * t}};
                        for (int i = 0; i < 3; i++)
                            for (int j = 0; j < 3; j++)
                                g_turn[i][j] = cur[i][0] * rp[0][j] + cur[i][1] * rp[1][j] + cur[i][2] * rp[2][j];
                    }
                }
                memcpy(prev, cur, sizeof(prev));
                prevValid = true;
            }
            VrEyeInfo eyes[2] = {e0, e1};
            double h, v;
            VrPose none;
            HeadFrustum(eyes, none, g_cfg.cullMarginDeg, &h, &v); // (identity pose: the headset's field of view around the turned camera's axis)
            tanH = h;
            tanV = v;
        }
        static bool was = false;
        if (turn != was) {
            was = turn;
            Log("cull hook: the game's camera %s the head now", turn ? "follows" : "no longer follows");
        }
        g_turnWanted = turn;
    }
    g_wantW = wanted ? (float)(2.0 * tanH) : 0.0f;
    g_wantH = wanted ? (float)(2.0 * tanV) : 0.0f;

    if (!g_installed) {
        uintptr_t builder = (uintptr_t)GetModuleHandleA(NULL) + kBuilderRva;
        if (!BuilderLooksRight(builder)) {
            Log("cull hook: the code at SplitSecond.exe+0x%lx is not the projection builder of build 385319: not installed", (unsigned long)kBuilderRva);
            g_failed = true;
            return;
        }
        g_installed = true;
        DrInstall(2, builder, DR_EXEC, OnBuild);
        {
            unsigned char code[sizeof(kCameraCopyStart)];
            uintptr_t copy = (uintptr_t)GetModuleHandleA(NULL) + kCameraCopyRva;
            if (DrReadMemory(copy, code, sizeof(code)) && memcmp(code, kCameraCopyStart, sizeof(code)) == 0) {
                g_nodeHooked = DrInstall(3, copy, DR_EXEC, OnCameraCopy);
                Log("cull hook: the game's camera assignment (SplitSecond.exe+0x%lx) is watched: %s", (unsigned long)kCameraCopyRva, g_nodeHooked ? "ok" : "slot busy");
            } else
                Log("cull hook: the code at SplitSecond.exe+0x%lx is not the camera assignment expected: the head turn only reaches the render copies", (unsigned long)kCameraCopyRva);
        }
        Log("cull hook: the main camera's view plane will be widened to %.3f x %.3f at distance 1 (%.1f x %.1f degrees; the headset sees %.1f x %.1f degrees per eye plus a margin of %.2f)",
            g_wantW, g_wantH, 2.0 * atan(tanH) * 57.29578, 2.0 * atan(tanV) * 57.29578,
            (atan(fmax(-e0.left, -e1.left)) + atan(fmax(e0.right, e1.right))) * 57.29578, (atan(fmax(e0.up, e1.up)) + atan(fmax(e0.down, e1.down))) * 57.29578, g_cfg.cullMargin);
    }

    // which of this frame's builds made the matrix the main-camera draws used?
    LONG n = g_buildCount;
    if (drawA > 0 && drawB > 0) {
        uintptr_t found = 0;
        for (LONG i = 0; i < n && i < 16; i++) {
            float m[16];
            if (!DrReadMemory(g_builds[i].dest, m, sizeof(m)))
                continue;
            // [a 0 0 0 | 0 b 0 0 | 0 0 f/(f-n) 1 | ...]: the main view's far plane is far away, the cascades' are not
            if (Near(m[0], drawA, 2e-4) && Near(m[5], drawB, 2e-4) && fabs(m[10] - 1.0) < 2e-3) {
                found = g_builds[i].camera;
                break;
            }
        }
        if (found && found != g_main) {
            Log("cull hook: main camera object is %p now (was %p)", (void*)found, (void*)g_main);
            g_main = found;
            g_extraNeedScan = true;
            g_extraN = 0;
            g_extraHold = 0;
        }
    }
    g_buildCount = 0;
    static unsigned frames = 0;
    if (++frames % 150 == 0 && g_main)
        Log("cull hook: %ld builds, %ld widened in the last 150 frames; main camera %p, game projection a=%.4f b=%.4f; turn: main %ld ok / %ld failed (last check %ld), other objects %ld ok / %ld failed of %d", (long)g_calls,
            (long)g_widened, (void*)g_main, drawA, drawB, (long)g_okMain, (long)g_failMain, (long)g_failWhy, (long)g_okExtra, (long)g_failExtra, g_extraN);
    if (frames % 150 == 0) {
        Log("cull hook:   largest head turn between two frames %.1f degrees (predicting %.1f frames ahead)", g_maxStep, g_cfg.cullPredict);
        g_maxStep = 0;
    }
    if (!g_stateHooked && g_cfg.cullTurnNode == 2) {
        g_stateHooked = true;
        unsigned char code[sizeof(kStateCopyStart)];
        uintptr_t copy = (uintptr_t)GetModuleHandleA(NULL) + kStateCopyRva;
        if (DrReadMemory(copy, code, sizeof(code)) && memcmp(code, kStateCopyStart, sizeof(code)) == 0) {
            DrInstall(1, (uintptr_t)GetModuleHandleA(NULL) + 0xB8DD0, DR_EXEC, OnSceneCameras);
            DrInstall(0, copy, DR_EXEC, OnStateCopy);
            Log("cull hook: the camera state assignment (SplitSecond.exe+0x%lx) and the camera builder are watched", (unsigned long)kStateCopyRva);
        } else
            Log("cull hook: the code at SplitSecond.exe+0x%lx is not the camera state assignment expected", (unsigned long)kStateCopyRva);
    }
    if (g_pendingState) {
        g_playerState = g_pendingState;
        g_pendingState = 0;
        Log("cull hook: the per-player camera state is at %p", (void*)(g_playerState + 0x440));
    }
    if (frames % 150 == 0 && g_main) { // what the camera objects hold now: extents (width, height of the view plane) and the projection's a, b
        float e[2], p[16];
        if (DrReadMemory(g_main, e, sizeof(e)) && DrReadMemory(g_main + kProjOffset, p, sizeof(p)))
            Log("cull hook:   main %p: extent %.3f x %.3f, projection a %.4f b %.4f", (void*)g_main, e[0], e[1], p[0], p[5]);
        for (int x = 0; x < g_extraN; x++)
            if (DrReadMemory(g_extra[x], e, sizeof(e)) && DrReadMemory(g_extra[x] + kProjOffset, p, sizeof(p)))
                Log("cull hook:   other %p: extent %.3f x %.3f, projection a %.4f b %.4f", (void*)g_extra[x], e[0], e[1], p[0], p[5]);
    }
    if (frames % 150 == 0) {
        g_calls = 0;
        g_widened = 0;
        g_okMain = g_failMain = g_okExtra = g_failExtra = 0;
    }
}

bool CullTurnRotation(double r[3][3])
{
    if (!g_turnApplied) // (the draws of a frame see the camera built in that frame, before them)
        return false;
    memcpy(r, g_turnUsed, sizeof(g_turnUsed));
    return true;
}

bool CullTurnActive()
{
    return g_turnDrawOn;
}

double CullNearReplaced()
{
    return g_nearSeen;
}
