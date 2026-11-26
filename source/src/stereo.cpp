// True stereo for the scenes the game renders itself.  See stereo.h.
#include "stereo.h"
#include "config.h"
#include "core.h"
#include "d3d_hooks.h"
#include "cull_hook.h"
#include "fps_counter.h"
#include "probe.h"
#include "vr_runtime.h"
#include <set>

// ---------------------------------------------------------------------------------------------------------------------------
// small 4x4 maths, column-vector convention (out = M * v), doubles
// ---------------------------------------------------------------------------------------------------------------------------
struct M4 {
    double m[4][4];
};
static M4 Id()
{
    M4 r;
    memset(&r, 0, sizeof(r));
    for (int i = 0; i < 4; i++)
        r.m[i][i] = 1.0;
    return r;
}
static M4 Mul(const M4& a, const M4& b)
{
    M4 r;
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            double s = 0;
            for (int k = 0; k < 4; k++)
                s += a.m[i][k] * b.m[k][j];
            r.m[i][j] = s;
        }
    return r;
}
// general 4x4 inverse (Gauss-Jordan with pivoting); false when singular
static bool Inverse(const M4& a, M4* out)
{
    double m[4][8];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 8; j++)
            m[i][j] = j < 4 ? a.m[i][j] : (j - 4 == i ? 1.0 : 0.0);
    for (int c = 0; c < 4; c++) {
        int p = c;
        for (int r = c + 1; r < 4; r++)
            if (fabs(m[r][c]) > fabs(m[p][c]))
                p = r;
        if (fabs(m[p][c]) < 1e-14)
            return false;
        if (p != c)
            for (int j = 0; j < 8; j++) {
                double t = m[c][j];
                m[c][j] = m[p][j];
                m[p][j] = t;
            }
        double d = m[c][c];
        for (int j = 0; j < 8; j++)
            m[c][j] /= d;
        for (int r = 0; r < 4; r++)
            if (r != c) {
                double f = m[r][c];
                for (int j = 0; j < 8; j++)
                    m[r][j] -= f * m[c][j];
            }
    }
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            out->m[i][j] = m[i][j + 4];
    return true;
}
// inverse of a rigid transform [R t; 0 1] (R orthonormal)
static M4 RigidInverse(const M4& a)
{
    M4 r = Id();
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            r.m[i][j] = a.m[j][i];
    for (int i = 0; i < 3; i++) {
        double s = 0;
        for (int k = 0; k < 3; k++)
            s += r.m[i][k] * a.m[k][3];
        r.m[i][3] = -s;
    }
    return r;
}
// An OpenVR 3x4 (right-handed, -Z forward) as a 4x4 in the game's left-handed camera space (+Z forward): conjugation by diag(1,1,-1,1)
static M4 FromOpenVr(const double t[3][4])
{
    M4 r = Id();
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 4; j++)
            r.m[i][j] = t[i][j] * ((i == 2) ? -1.0 : 1.0) * ((j == 2) ? -1.0 : 1.0);
    return r;
}

// ---------------------------------------------------------------------------------------------------------------------------
// state
// ---------------------------------------------------------------------------------------------------------------------------
static UINT g_mainW = 0, g_mainH = 0; // size of the multiple-render-target pass (the G-buffer): everything else of this size is the main camera
static unsigned g_stereoDraws = 0, g_lastStereoDraws = 0;
// A frame is a stereo frame when any of its draws was duplicated: dialogs over a quiet 3D scene (the pre-race tutorial has 3 scene draws) are stereo frames
// too, or their side-by-side picture would land on the flat screen.  (Flat frames - intro movies, loading - have no TransViewProj draws at the main size.)
static const unsigned kMinStereoDraws = 1;
static unsigned long long g_eyeFrame = ~0ull;
static HmdMatrix34_t g_renderPose;   // the head pose this frame's eye matrices were built from (seated tracking space)
static M4 g_Ce[2];            // per eye: camera -> eye (view space delta)
static double g_box[2][5];     // per eye: tangents left, right, up, down and the x offset of its half (-0.5 / +0.5)
static bool g_eyesReady = false;
static M4 g_G[2]; // per eye: P_e * C_e for the current draw's depth offset
static unsigned g_failures = 0;
static double g_lastMainA = 0, g_lastMainB = 0; // (kept across frames: the last main-camera projection)
static double g_lastMainDelta = 1.0;             // ... and the depth offset of its world draws
static double g_turnPrev[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}; // the camera turn applied in the previous frame (identity when none)
static double g_mainA = 0, g_mainB = 0; // the main camera's projection scales this frame (from its duplicated draws): low-res passes of the same camera match them
static struct {
    unsigned scene, notMain, noDepth, noEyes, shape, aspect, duplicated, lowRes;
} g_st; // draws with TransViewProj this second, by what happened to them
static IDirect3DSurface9* g_gbuffer[3] = {NULL, NULL, NULL};
static IDirect3DSurface9* g_hdr = NULL;
static IDirect3DSurface9* g_refl = NULL; // research: the texture the menu floor samples for its reflection (sampler 12)
// the UI pass redirect (see stereo.h)
static bool g_uiActive = false;              // the device's render target 0 is the HUD surface, not the game's
static IDirect3DSurface9* g_uiGameRt = NULL; // the game's render target 0 while redirected (a reference is held)
static int g_uiAlphaMode = 0;                // how alpha accumulates in the HUD texture: 0 = coverage (src + dst * (1 - src)), 1 = untouched (additive draws)
// Research: draws of these vertex shaders (menu scenes only) can be switched off with Num1..Num4 and Num/ to find which draws make the dark copy of the title logo
static const DWORD kSkipHashes[5][2] = {{0xee932523, 0}, {0x6c61ebc6, 0}, {0xee7fddf0, 0}, {0x1c6e5d76, 0}, {0x53f8eaf1, 0x9891cd60}};
static bool g_skipGroup[5] = {false, false, false, false, false};
static bool g_liveSkip = true;
static double g_Rcw[3][3]; // the game camera's view space (x right, y up, z forward) -> world rotation, columns = right, up, forward (from the last corner rays)
static bool g_rcwValid = false;
static IDirect3DTexture9* g_softDummy = NULL; // 1x1 R32F texture holding 1.0 (far): bound as the scene depth of cloud sprites so they do not fade near surfaces
static bool g_inSoftOverride = false;
// Research: groups of the 2D layer's draws (the redirected UI pass) that can be switched off with Insert / Delete / Home / End:
// 0 = sprites (vertex shader 71a1d24b) with normal alpha blending, 1 = the same with additive blending, 2 = stencil masks (8cb69e07), 3 = menu sprites (caf48d57)
static bool g_uiSkipGroup[4] = {false, false, false, false};
static unsigned g_votesRace = 0, g_votesMenu = 0; // this frame's duplicated draws by depth offset: >= 0.5 (race camera) / 0..0.5 (menu camera)
static bool g_isRace = false;                      // what the scene was taken for, after a few frames of agreement
static unsigned g_kindStreak = 0;
// The game's cinematic bars and fades are Scaleform quads of its 2D layer (vertex shader caf48d57, pixel shader ecc66c37, no texture): two black bars sliding in and out
// (vertex colour black, colour multiplier white; each is 0.2549 of NDC high, at rest the top one hangs from the top edge and the bottom one stands on the bottom edge, 12.75 %
// of the height each) and full-screen black quads with an alpha colour multiplier (fades).  They are taken out of the HUD texture and drawn into both eyes at Present instead.
static const DWORD kBarVsCode = 0xfd7ab434, kBarPsCode = 0xa015a399; // instruction hashes (ShaderInfo::codeHash) of the bars' vertex shader (full hash caf48d57 in the Steam build, 3aaae556 in the retail release) and pixel shader (ecc66c37)
static const double kBarRest = 0.1275, kBarNdc = 0.2549, kBarCinemaAspect = (16.0 / 9.0) / (1.0 - 2.0 * 0.1275);
static double g_lbTop = 0, g_lbBottom = 0; // this frame: the game's bars as fractions of the picture height (0 = none)
static double g_fadeKeep = 1.0;            // this frame: what of the scene a fade leaves (1 = nothing dimmed)
static IDirect3DStateBlock9* g_fadeBlock = NULL;
static bool g_lbActive = false; // the last frame had bars or a fade

bool StereoEnabled()
{
    return g_cfg.enabled && g_cfg.stereo != 0 && VrIsActive();
}

static void Release(IDirect3DSurface9*& s)
{
    if (s) {
        s->Release();
        s = NULL;
    }
}
void StereoReleaseDeviceResources()
{
    for (int i = 0; i < 3; i++)
        Release(g_gbuffer[i]);
    Release(g_hdr);
    Release(g_refl);
    Release(g_uiGameRt);
    if (g_fadeBlock) {
        g_fadeBlock->Release();
        g_fadeBlock = NULL;
    }
    ReleaseFpsCounter();
    g_lbTop = g_lbBottom = 0;
    g_fadeKeep = 1.0;
    if (g_softDummy) {
        g_softDummy->Release();
        g_softDummy = NULL;
    }
    g_uiActive = false;
    g_mainW = g_mainH = 0;
    g_eyeFrame = ~0ull;
}

// Eye matrices for this frame: the head pose is read once per frame, so every draw of the frame sees the same eyes.
static bool UpdateEyes()
{
    unsigned long long frame = ProbeFrameIndex();
    if (g_eyeFrame == frame)
        return g_eyesReady;
    g_eyeFrame = frame;
    g_eyesReady = false;
    VrEyeInfo eye[2] = {VrGetEyeInfo(0), VrGetEyeInfo(1)};
    if (!eye[0].valid || !eye[1].valid)
        return false;
    // head pose in the game's camera space (the seated zero pose is the car seat: no pose = the head sits at the camera)
    M4 head = Id();
    VrPose pose = VrGetPose();
    memset(&g_renderPose, 0, sizeof(g_renderPose));
    g_renderPose.m[0][0] = g_renderPose.m[1][1] = g_renderPose.m[2][2] = 1.0f;
    if (pose.valid) {
        g_renderPose = pose.head;
        double t[3][4];
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 4; j++)
                t[i][j] = pose.head.m[i][j];
        head = FromOpenVr(t);
        double rc[3][3];
        if (CullTurnRotation(rc)) { // the game's camera was turned to the head (CullTurn): the head relative to it is R_c^T * H
            M4 rel = head;
            for (int i = 0; i < 3; i++)
                for (int j = 0; j < 4; j++) {
                    double sum = 0;
                    for (int k = 0; k < 3; k++)
                        sum += rc[k][i] * head.m[k][j];
                    rel.m[i][j] = sum;
                }
            head = rel;
        }
    }
    // sit further back than the game's camera: along its view axis (the game's +Z); menus and races have their own distance
    bool race = g_cfg.sceneKind == 2 || (g_cfg.sceneKind == 0 && g_isRace);
    if (!race && !g_cfg.menuHeadMove) // menu scenes are viewed from where the game put the camera: turning the head turns the view, moving it does not (it shows the sides of the 3D title letters)
        head.m[0][3] = head.m[1][3] = head.m[2][3] = 0.0;
    head.m[2][3] -= race ? g_cfg.racePullBack : g_cfg.menuPullBack;
    if (!race)
        head.m[1][3] += g_cfg.menuLift; // (the game camera's +Y is up)
    for (int e = 0; e < 2; e++) {
        M4 eyeToHead = FromOpenVr(eye[e].eyeToHead);
        M4 eyeInCamera = Mul(head, eyeToHead);
        g_Ce[e] = RigidInverse(eyeInCamera);
        g_box[e][0] = eye[e].left;
        g_box[e][1] = eye[e].right;
        g_box[e][2] = eye[e].up;
        g_box[e][3] = eye[e].down;
        g_box[e][4] = (e == 0) ? -0.5 : 0.5; // left eye: x in [-1, 0], right eye: [0, 1]
    }
    g_eyesReady = true;
    return true;
}

// a and b of the game camera's projection from the four registers of one draw (rows r0..r3 of the clip transform).
static bool ProjectionFromRegisters(const float* reg, double* a, double* b, double* delta)
{
    const float *r0 = reg, *r1 = reg + 4, *r2 = reg + 8, *r3 = reg + 12;
    double n3 = sqrt((double)r3[0] * r3[0] + (double)r3[1] * r3[1] + (double)r3[2] * r3[2]);
    if (n3 < 1e-6)
        return false;
    // z_clip = w_clip - 1 for every point: r3 - r2 = (0, 0, 0, 1)
    for (int k = 0; k < 3; k++)
        if (fabs(((double)r3[k] - r2[k]) / n3) > 2e-3)
            return false;
    *delta = (double)r3[3] - r2[3]; // z_clip = z_view - delta (the world is drawn with delta 1 - in races 0.2, see cull_hook.cpp -, other parts of the scene with their own near plane, backdrops with 0)
    if (fabs(*delta) > 100.0)
        return false;
    double n0 = sqrt((double)r0[0] * r0[0] + (double)r0[1] * r0[1] + (double)r0[2] * r0[2]);
    double n1 = sqrt((double)r1[0] * r1[0] + (double)r1[1] * r1[1] + (double)r1[2] * r1[2]);
    *a = n0 / n3;
    *b = n1 / n3;
    return *a > 0.05 && *a < 20 && *b > 0.05 && *b < 20;
}

// P_e for eye e into its half of the picture, with the depth mapping z_clip = z_view - delta of the draw
static M4 EyeProjection(int e, double delta)
{
    double l = g_box[e][0], r = g_box[e][1], u = g_box[e][2], d = g_box[e][3], off = g_box[e][4];
    M4 p;
    memset(&p, 0, sizeof(p));
    p.m[0][0] = 1.0 / (r - l);
    p.m[0][2] = -0.5 * (r + l) / (r - l) + off;
    p.m[1][1] = 2.0 / (u + d);
    p.m[1][2] = -(u - d) / (u + d);
    p.m[2][2] = 1.0;
    p.m[2][3] = -delta;
    p.m[3][2] = 1.0;
    return p;
}

// G_e = P_e * C_e.  A draw's four registers are the rows of its clip transform M (clip = M * p), M = P * W with the game camera's projection P and W = world -> view;
// the view-space point is  V * p  with  V = [r0 / a; r1 / b; r3; (0 0 0 1)]  (x = clip.x / a, y = clip.y / b, z = clip.w, and the homogeneous 1 is a constant row), so
// the draw seen from eye e is  M' = G_e * V.  (Written like this - not with inverse(P) - it also holds for a depth offset of 0 and does not depend on the shape of r2.)
static void BuildRemap(double a, double b, double delta)
{
    (void)a;
    (void)b;
    for (int e = 0; e < 2; e++)
        g_G[e] = Mul(EyeProjection(e, delta), g_Ce[e]);
    static unsigned shown = 0;
    static double lastDelta = -1;
    if (shown < 6 && fabs(delta - lastDelta) > 1e-3) {
        shown++;
        lastDelta = delta;
        Log("stereo: game camera projection a=%.4f b=%.4f (vertical fov %.1f deg, aspect %.3f), depth offset %.4f", a, b, 2.0 * atan(1.0 / b) * 57.29578, b / a, delta);
        for (int e = 0; e < 2; e++)
            Log("stereo: eye %d  P_e * C_e rows: [%.4f %.4f %.4f %.4f] [%.4f %.4f %.4f %.4f] [%.4f %.4f %.4f %.4f] [%.4f %.4f %.4f %.4f]", e, g_G[e].m[0][0],
                g_G[e].m[0][1], g_G[e].m[0][2], g_G[e].m[0][3], g_G[e].m[1][0], g_G[e].m[1][1], g_G[e].m[1][2], g_G[e].m[1][3], g_G[e].m[2][0],
                g_G[e].m[2][1], g_G[e].m[2][2], g_G[e].m[2][3], g_G[e].m[3][0], g_G[e].m[3][1], g_G[e].m[3][2], g_G[e].m[3][3]);
    }
}

static void Remember(IDirect3DSurface9*& slot, IDirect3DSurface9* surface)
{
    if (slot == surface)
        return;
    if (surface)
        surface->AddRef();
    if (slot)
        slot->Release();
    slot = surface;
}

// Is the current UI draw one of the game's cinematic bars or fades?  Then it is noted for the headset view (see ApplyLetterbox) and left out of the HUD texture.
static bool UiLetterboxDraw(IDirect3DDevice9* device)
{
    if (!g_cfg.letterbox && !g_cfg.fades)
        return false;
    const ShaderInfo *vs = ProbeCurrentVs(), *ps = ProbeCurrentPs();
    if (!vs || !ps || ProbeGameRenderState(D3DRS_ALPHABLENDENABLE) != 1)
        return false;
    if (vs->codeHash != kBarVsCode || ps->codeHash != kBarPsCode) // (the instructions, not the whole shader: the retail release's copy of the vertex shader differs in its comment bytes only)
        return false;
    IDirect3DBaseTexture9* tex = NULL;
    bool textured = SUCCEEDED(device->GetTexture(0, &tex)) && tex;
    UINT texW = 0, texH = 0; (void)texW; (void)texH;
    if (tex) {
        D3DSURFACE_DESC sd;
        if (tex->GetType() == D3DRTYPE_TEXTURE && SUCCEEDED(((IDirect3DTexture9*)tex)->GetLevelDesc(0, &sd))) {
            texW = sd.Width;
            texH = sd.Height;
        }
        tex->Release();
    }
    const float* v = ProbeVsConstants();
    const float* p = ProbePsConstants();
    double xs = v[0], xo = v[3], ys = v[5], yo = v[7];
    if (xs < 6.2e-5 || xs > 7.0e-5 || ys > -4.5e-5 || ys < -1.25e-4 || fabs(xo + 1.0) > 0.03) // (stage-wide quads only: other sizes are buttons, glows, ...; the menus' frame bars are half as steep as the cinematic bars)
        return false;
    bool add = p[12] > 0.02f || p[13] > 0.02f || p[14] > 0.02f;
    if (add)
        return false;
    bool white = p[8] > 0.98f && p[9] > 0.98f && p[10] > 0.98f && p[11] > 0.98f;
    bool black = p[8] < 0.02f && p[9] < 0.02f && p[10] < 0.02f && p[11] > 0.0f;
    if (textured && !white)
        return false;
    if (white && g_cfg.letterbox) {
        double fraction;
        if (textured && fabs(yo) < 0.7) // (a textured stage-wide quad away from the edges is not a bar)
            return false;
        if (yo > 0.5) // the top bar: it hangs from yo, the visible part reaches down to yo - 0.2549
            fraction = (1.0 - (yo - kBarNdc)) * 0.5;
        else if (yo < -0.5) // the bottom bar: it stands on yo, the visible part is what is below it
            fraction = (yo + 1.0) * 0.5;
        else
            return false;
        if (fraction < 0)
            fraction = 0;
        if (fraction > 0.5)
            fraction = 0.5;
        double& slot = yo > 0 ? g_lbTop : g_lbBottom;
        if (fraction > slot)
            slot = fraction;
        static bool logged = false;
        if (!logged) {
            logged = true;
            Log("stereo: the game's cinematic bars are drawn as head-locked bars in both eyes now (Letterbox=1; first bar: %s, %.1f %% of the height, %s)", yo > 0 ? "top" : "bottom", fraction * 100.0,
                textured ? "textured" : "untextured");
        }
        return true;
    }
    if (black && g_cfg.fades && ys < -1.1e-4 && fabs(yo - 1.0) < 0.05) { // a full-screen black quad: a fade
        g_fadeKeep *= 1.0 - (p[11] > 1.0f ? 1.0 : p[11]);
        static bool logged = false;
        if (!logged) {
            logged = true;
            Log("stereo: the game's black fades dim both eyes now (Fades=1; first fade quad: alpha %.2f)", p[11]);
        }
        return true;
    }
    return false;
}

// Blend states of the draws of the redirected UI pass, one log line per distinct combination (research: which of them the HUD texture has to treat specially)
static bool UiNoteDraw(IDirect3DDevice9* device)
{
    // Additive draws (flares, glows, light streaks: blend SRCALPHA / ONE or similar) must add light, not coverage: with the coverage rule they would darken the picture
    // behind the HUD panel instead of brightening it.  The alpha channel stays as it is for them (premultiplied compositing: out = colour + scene * (1 - alpha)).
    DWORD enable = ProbeGameRenderState(D3DRS_ALPHABLENDENABLE), dst = ProbeGameRenderState(D3DRS_DESTBLEND);
    int mode = (enable != 0 && enable != 0xFFFFFFFF && (dst == D3DBLEND_ONE || dst == D3DBLEND_INVSRCCOLOR)) ? 1 : 0;
    if (mode != g_uiAlphaMode) {
        g_uiAlphaMode = mode;
        auto setState = ORIG(PFN_SetRenderState, VT_SetRenderState);
        setState(device, D3DRS_SRCBLENDALPHA, mode ? D3DBLEND_ZERO : D3DBLEND_ONE);
        setState(device, D3DRS_DESTBLENDALPHA, mode ? D3DBLEND_ONE : D3DBLEND_INVSRCALPHA);
    }
    if (UiLetterboxDraw(device)) {
        return true;
    }
    static std::set<unsigned long long> seen;
    unsigned long long key = 0;
    const D3DRENDERSTATETYPE states[] = {D3DRS_ALPHABLENDENABLE, D3DRS_SRCBLEND, D3DRS_DESTBLEND, D3DRS_BLENDOP, D3DRS_COLORWRITEENABLE, D3DRS_STENCILENABLE, D3DRS_ALPHATESTENABLE};
    for (D3DRENDERSTATETYPE st : states)
        key = key * 257 + (ProbeGameRenderState(st) & 0xFF);
    const ShaderInfo* vs = ProbeCurrentVs();
    key = key * 1000003ull + (vs ? vs->hash : 0);
    if (seen.size() < 60 && seen.insert(key).second)
        Log("stereo: UI draw blend: enable %lu src %lu dst %lu op %lu colorwrite %lu stencil %lu alphatest %lu (vertex shader %08lx / code %08lx, pixel shader %08lx / code %08lx; constants vs [%s] ps [%s])", (unsigned long)ProbeGameRenderState(D3DRS_ALPHABLENDENABLE),
            (unsigned long)ProbeGameRenderState(D3DRS_SRCBLEND), (unsigned long)ProbeGameRenderState(D3DRS_DESTBLEND), (unsigned long)ProbeGameRenderState(D3DRS_BLENDOP),
            (unsigned long)ProbeGameRenderState(D3DRS_COLORWRITEENABLE), (unsigned long)ProbeGameRenderState(D3DRS_STENCILENABLE), (unsigned long)ProbeGameRenderState(D3DRS_ALPHATESTENABLE),
            (unsigned long)(vs ? vs->hash : 0), (unsigned long)(vs ? vs->codeHash : 0), (unsigned long)(ProbeCurrentPs() ? ProbeCurrentPs()->hash : 0), (unsigned long)(ProbeCurrentPs() ? ProbeCurrentPs()->codeHash : 0), vs ? vs->signature.c_str() : "", ProbeCurrentPs() ? ProbeCurrentPs()->signature.c_str() : "");
    DWORD hash = vs ? vs->codeHash : 0; // (instruction hashes of vertex shaders 71a1d24b / 8cb69e07 / caf48d57 of the Steam build)
    if (hash == 0xbd90da3c)
        return g_uiSkipGroup[mode ? 1 : 0];
    if (hash == 0xe7aef728)
        return g_uiSkipGroup[2];
    if (hash == 0xfd7ab434)
        return g_uiSkipGroup[3];
    return false;
}

// The deferred local lights.  Each light is a volume (a sphere) drawn with its own view-projection `deferred_lighting_LocalViewProj` - 4 registers in the row-vector
// layout, not TransViewProj - first into the stencil, then with a pixel shader that finds the world position of every covered pixel from the depth buffer with
// `sslighting_matInvViewProj` (row-vector clip -> world).  Both use the game's one camera, so on the side-by-side picture the lights land in the wrong places (dark
// patches, very dark scenes).  Here every such draw is issued once per eye into that eye's half, with the volume's matrix remapped like any other matrix
// (M' = R_e * M, R_e = P_e * C_e * inverse(P) of the draw's own projection) and the inverse matrix of the pixel shader replaced by M^-1 * R_e^-1.
static HRESULT RunLocalLight(IDirect3DDevice9* device, const DrawCall& draw, const ShaderInfo* vs, const ProbeSurfaceView& rt0)
{
    static unsigned failures = 0;
    if (!UpdateEyes())
        return draw();
    const float* reg = ProbeVsConstants() + vs->regLocalViewProj * 4;
    // column-vector form (clip = M * p) of the row-vector matrix held in the registers: Mcol[i][j] = reg[j*4 + i]
    float colRows[16];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            colRows[i * 4 + j] = reg[j * 4 + i];
    double a, b, delta;
    if (!ProjectionFromRegisters(colRows, &a, &b, &delta)) {
        if (failures++ < 4)
            Log("stereo: a light volume's matrix is not of the expected shape: %g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g", reg[0], reg[1], reg[2], reg[3], reg[4], reg[5],
                reg[6], reg[7], reg[8], reg[9], reg[10], reg[11], reg[12], reg[13], reg[14], reg[15]);
        return draw();
    }
    BuildRemap(a, b, delta);
    M4 pinv; // game clip -> (view x, y, z, 1)
    memset(&pinv, 0, sizeof(pinv));
    pinv.m[0][0] = 1.0 / a;
    pinv.m[1][1] = 1.0 / b;
    pinv.m[2][3] = 1.0;
    pinv.m[3][2] = -1.0 / delta;
    pinv.m[3][3] = 1.0 / delta;
    const ShaderInfo* ps = ProbeCurrentPs();
    bool hasInv = ps && ps->regInvViewProj != 0xFFFF;
    float psOriginal[16];
    M4 invGame;
    memset(&invGame, 0, sizeof(invGame));
    if (hasInv) {
        memcpy(psOriginal, ProbePsConstants() + ps->regInvViewProj * 4, sizeof(psOriginal));
        for (int i = 0; i < 4; i++)
            for (int j = 0; j < 4; j++)
                invGame.m[i][j] = psOriginal[j * 4 + i];
    }
    auto setVs = ORIG(PFN_SetShaderConstantF, VT_SetVertexShaderConstantF);
    auto setPs = ORIG(PFN_SetShaderConstantF, VT_SetPixelShaderConstantF);
    auto setScissor = ORIG(PFN_SetScissorRect, VT_SetScissorRect);
    auto setState = ORIG(PFN_SetRenderState, VT_SetRenderState);
    float vsOriginal[16];
    memcpy(vsOriginal, reg, sizeof(vsOriginal));
    DWORD scissorWas = ProbeGameRenderState(D3DRS_SCISSORTESTENABLE);
    RECT gameScissor = ProbeGameScissor();
    setState(device, D3DRS_SCISSORTESTENABLE, TRUE);
    M4 view;
    for (int k = 0; k < 4; k++) {
        view.m[0][k] = (double)colRows[k] / a;
        view.m[1][k] = (double)colRows[4 + k] / b;
        view.m[2][k] = (double)colRows[12 + k];
        view.m[3][k] = ((double)colRows[12 + k] - (double)colRows[8 + k]) / delta;
    }
    HRESULT hr = D3D_OK;
    for (int e = 0; e < 2; e++) {
        M4 eyeM = Mul(g_G[e], view); // = R_e * M (column-vector form)
        float out[16];
        for (int i = 0; i < 4; i++)
            for (int j = 0; j < 4; j++)
                out[j * 4 + i] = (float)eyeM.m[i][j]; // back to the row-vector layout
        setVs(device, vs->regLocalViewProj, out, 4);
        if (hasInv) {
            M4 rEye = Mul(g_G[e], pinv), rInv, inv;
            if (Inverse(rEye, &rInv)) {
                inv = Mul(invGame, rInv);
                float pout[16];
                for (int i = 0; i < 4; i++)
                    for (int j = 0; j < 4; j++)
                        pout[j * 4 + i] = (float)inv.m[i][j];
                setPs(device, ps->regInvViewProj, pout, 4);
            }
        }
        RECT half = {e == 0 ? 0 : (LONG)(rt0.w / 2), 0, e == 0 ? (LONG)(rt0.w / 2) : (LONG)rt0.w, (LONG)rt0.h};
        setScissor(device, &half);
        hr = draw();
    }
    setVs(device, vs->regLocalViewProj, vsOriginal, 4);
    if (hasInv)
        setPs(device, ps->regInvViewProj, psOriginal, 4);
    setScissor(device, &gameScissor);
    if (scissorWas != 0xFFFFFFFF)
        setState(device, D3DRS_SCISSORTESTENABLE, scissorWas);
    g_stereoDraws++;
    g_st.duplicated++;
    static bool logged = false;
    if (!logged) {
        logged = true;
        Log("stereo: deferred local lights are drawn per eye now (first light volume: a=%.4f b=%.4f depth offset %.4f, %s)", a, b, delta, hasInv ? "with the pixel shader's inverse matrix" : "volume only");
    }
    return hr;
}

// The full-screen passes of the deferred renderer (lighting with its specular term, and others) are one quad over the whole picture whose vertex shader gets
// `QuadRenderer_FrustumCorners`: the world-space rays through the four corners of the game camera's picture, scaled so that ray * view depth = position - camera.
// The pixel shader interpolates them to get the view direction / position of every pixel.  On the side-by-side picture each eye's half would get only half of the
// game's rays (and none of the eye's own), so everything view dependent - highlights, the dim gloss that makes the names on the menu cards readable - changes
// with the position on the screen.  Here the quad is drawn once per eye into its half with that eye's rays:
//   ray_e(k) = Rcw * R^T * (tan_x, tan_y, 1),
// Rcw = the game camera's view-space -> world rotation, read from the four corners (centre = forward, half spans = right and up), R = the camera -> eye rotation,
// (tan_x, tan_y) = the tangents of the eye's field of view at the vertex's position in the eye's half.
static HRESULT RunQuadRays(IDirect3DDevice9* device, const DrawCall& draw, const ShaderInfo* vs, const ProbeSurfaceView& rt0)
{
    static unsigned failures = 0;
    if (!UpdateEyes())
        return draw();
    const float* reg = ProbeVsConstants() + vs->regFrustumCorners * 4;
    double c[4][3];
    for (int k = 0; k < 4; k++)
        for (int i = 0; i < 3; i++)
            c[k][i] = reg[k * 4 + i];
    double f[3], x[3], y[3];
    for (int i = 0; i < 3; i++) {
        f[i] = 0.25 * (c[0][i] + c[1][i] + c[2][i] + c[3][i]);
        x[i] = 0.25 * ((c[0][i] + c[2][i]) - (c[1][i] + c[3][i])); // corners 0 and 2 are on the picture's right, 1 and 3 on its left
        y[i] = 0.25 * ((c[2][i] + c[3][i]) - (c[0][i] + c[1][i])); // corners 2 and 3 are at the top
    }
    // the four corners have to form a parallelogram (c0 + c3 = c1 + c2), the half spans have to be about perpendicular to each other and to the forward ray
    double par = 0, lx = 0, ly = 0, lf = 0, dxy = 0, dxf = 0, dyf = 0;
    for (int i = 0; i < 3; i++) {
        par += fabs(c[0][i] + c[3][i] - c[1][i] - c[2][i]);
        lx += x[i] * x[i];
        ly += y[i] * y[i];
        lf += f[i] * f[i];
        dxy += x[i] * y[i];
        dxf += x[i] * f[i];
        dyf += y[i] * f[i];
    }
    lx = sqrt(lx);
    ly = sqrt(ly);
    lf = sqrt(lf);
    if (par > 0.02 * (lx + ly + lf) || lx < 1e-6 || ly < 1e-6 || lf < 1e-6 || fabs(dxy) > 0.05 * lx * ly || fabs(dxf) > 0.05 * lx * lf || fabs(dyf) > 0.05 * ly * lf) {
        if (failures++ < 4)
            Log("stereo: the corner rays of a full-screen pass do not look like a camera's: %g %g %g | %g %g %g | %g %g %g | %g %g %g", c[0][0], c[0][1], c[0][2], c[1][0], c[1][1],
                c[1][2], c[2][0], c[2][1], c[2][2], c[3][0], c[3][1], c[3][2]);
        return draw();
    }
    double colx[3], coly[3], colz[3];
    for (int i = 0; i < 3; i++) {
        colx[i] = x[i] / lx;
        coly[i] = y[i] / ly;
        colz[i] = f[i];
    }
    for (int i = 0; i < 3; i++) {
        g_Rcw[i][0] = colx[i];
        g_Rcw[i][1] = coly[i];
        g_Rcw[i][2] = colz[i];
    }
    g_rcwValid = true;
    auto setVs = ORIG(PFN_SetShaderConstantF, VT_SetVertexShaderConstantF);
    auto setScissor = ORIG(PFN_SetScissorRect, VT_SetScissorRect);
    auto setState = ORIG(PFN_SetRenderState, VT_SetRenderState);
    float original[16];
    memcpy(original, reg, sizeof(original));
    DWORD scissorWas = ProbeGameRenderState(D3DRS_SCISSORTESTENABLE);
    RECT gameScissor = ProbeGameScissor();
    setState(device, D3DRS_SCISSORTESTENABLE, TRUE);
    HRESULT hr = D3D_OK;
    static const double qx[4] = {1, -1, 1, -1}, qy[4] = {-1, -1, 1, 1}; // the corners' places on the picture (right / left, bottom / top)
    for (int e = 0; e < 2; e++) {
        float out[16];
        for (int k = 0; k < 4; k++) {
            double enx = 2.0 * qx[k] + (e == 0 ? 1.0 : -1.0); // x in the eye's own picture, -1..1 across its half
            double tx = g_box[e][0] + (enx + 1.0) * 0.5 * (g_box[e][1] - g_box[e][0]);
            double ty = -g_box[e][3] + (qy[k] + 1.0) * 0.5 * (g_box[e][2] + g_box[e][3]);
            double d[3] = {tx, ty, 1.0}, dc[3]; // eye-space direction -> camera space (R^T)
            for (int i = 0; i < 3; i++)
                dc[i] = g_Ce[e].m[0][i] * d[0] + g_Ce[e].m[1][i] * d[1] + g_Ce[e].m[2][i] * d[2];
            for (int i = 0; i < 3; i++)
                out[k * 4 + i] = (float)(colx[i] * dc[0] + coly[i] * dc[1] + colz[i] * dc[2]);
            out[k * 4 + 3] = original[k * 4 + 3];
        }
        setVs(device, vs->regFrustumCorners, out, 4);
        RECT half = {e == 0 ? 0 : (LONG)(rt0.w / 2), 0, e == 0 ? (LONG)(rt0.w / 2) : (LONG)rt0.w, (LONG)rt0.h};
        setScissor(device, &half);
        hr = draw();
    }
    setVs(device, vs->regFrustumCorners, original, 4);
    setScissor(device, &gameScissor);
    if (scissorWas != 0xFFFFFFFF)
        setState(device, D3DRS_SCISSORTESTENABLE, scissorWas);
    g_stereoDraws++;
    g_st.duplicated++;
    static bool logged = false;
    if (!logged) {
        logged = true;
        Log("stereo: full-screen passes with corner rays are drawn per eye now (first: forward %.3f %.3f %.3f, half spans %.3f / %.3f)", f[0], f[1], f[2], lx, ly);
    }
    return hr;
}

// Where eye e is, as an offset from the game camera, in world space.  The eye's pose in the game camera's view space is the inverse of C_e = [R t]: -R^T t.
static bool EyeOffsetWorld(int e, double out[3])
{
    if (!g_rcwValid || !g_eyesReady)
        return false;
    double pc[3];
    for (int i = 0; i < 3; i++)
        pc[i] = -(g_Ce[e].m[0][i] * g_Ce[e].m[0][3] + g_Ce[e].m[1][i] * g_Ce[e].m[1][3] + g_Ce[e].m[2][i] * g_Ce[e].m[2][3]);
    for (int i = 0; i < 3; i++)
        out[i] = g_Rcw[i][0] * pc[0] + g_Rcw[i][1] * pc[1] + g_Rcw[i][2] * pc[2];
    return true;
}

// The colour grading pass at the end of the post chain (colour cube, a vertical gradient and a vignette) is one quad over the whole picture.  Its vignette is a circle
// around the picture's centre (computed from the second texture coordinate with `sspostprocessing_uvOffsetAndScale` and `ss_gradient_and_vignette_vigParams`: x, y scale the
// centred coordinates, z / w the inner / outer radius), which on the side-by-side picture is the seam between the eyes: dark outer corners of the pair, nothing at the nose side.
// Drawn once per eye into its half with the offset / scale of that half (the texture coordinate used for the picture itself is untouched) the vignette is centred in each eye;
// the horizontal scale is reduced by the half's narrower shape and both scales are raised so the corners get the darkening the game intended.
static HRESULT RunVignette(IDirect3DDevice9* device, const DrawCall& draw, const ShaderInfo* ps, const ProbeSurfaceView& rt0)
{
    const float* vig = ProbePsConstants() + ps->regVigParams * 4;
    const float* uv = ProbePsConstants() + ps->regUvOffsetScale * 4;
    float vigOriginal[4], uvOriginal[4];
    memcpy(vigOriginal, vig, sizeof(vigOriginal));
    memcpy(uvOriginal, uv, sizeof(uvOriginal));
    auto setPs = ORIG(PFN_SetShaderConstantF, VT_SetPixelShaderConstantF);
    auto setScissor = ORIG(PFN_SetScissorRect, VT_SetScissorRect);
    auto setState = ORIG(PFN_SetRenderState, VT_SetRenderState);
    DWORD scissorWas = ProbeGameRenderState(D3DRS_SCISSORTESTENABLE);
    RECT gameScissor = ProbeGameScissor();
    setState(device, D3DRS_SCISSORTESTENABLE, TRUE);
    float vigNew[4] = {vigOriginal[0], vigOriginal[1], vigOriginal[2], vigOriginal[3]};
    if (g_cfg.vignette == 0) { // no vignette: the inner radius is out of reach
        vigNew[2] = 100.0f;
        vigNew[3] = 101.0f;
    } else {
        double x = vigOriginal[0] * 0.5, y = vigOriginal[1]; // each eye's half is half as wide as the picture
        double d0 = sqrt(vigOriginal[0] * vigOriginal[0] + vigOriginal[1] * vigOriginal[1]), d1 = sqrt(x * x + y * y);
        double k = d1 > 1e-6 ? d0 / d1 : 1.0; // keep the corner distance the game designed the radii for
        vigNew[0] = (float)(x * k);
        vigNew[1] = (float)(y * k);
    }
    HRESULT hr = D3D_OK;
    for (int e = 0; e < 2; e++) {
        float u[4] = {uvOriginal[0] + (e == 0 ? 0.0f : 0.5f * uvOriginal[2]), uvOriginal[1], 0.5f * uvOriginal[2], uvOriginal[3]};
        if (g_cfg.vignette == 0)
            memcpy(u, uvOriginal, sizeof(u)); // (nothing to centre)
        setPs(device, ps->regVigParams, vigNew, 1);
        setPs(device, ps->regUvOffsetScale, u, 1);
        RECT half = {e == 0 ? 0 : (LONG)(rt0.w / 2), 0, e == 0 ? (LONG)(rt0.w / 2) : (LONG)rt0.w, (LONG)rt0.h};
        setScissor(device, &half);
        hr = draw();
    }
    setPs(device, ps->regVigParams, vigOriginal, 1);
    setPs(device, ps->regUvOffsetScale, uvOriginal, 1);
    setScissor(device, &gameScissor);
    if (scissorWas != 0xFFFFFFFF)
        setState(device, D3DRS_SCISSORTESTENABLE, scissorWas);
    g_stereoDraws++;
    g_st.duplicated++;
    static bool logged = false;
    if (!logged) {
        logged = true;
        Log("stereo: the vignette / colour grading pass is drawn per eye now (mode %d, vignette %.3f %.3f %.3f %.3f -> %.3f %.3f)", g_cfg.vignette, vigOriginal[0], vigOriginal[1],
            vigOriginal[2], vigOriginal[3], vigNew[0], vigNew[1]);
    }
    return hr;
}

// The lens flare: the sources (the light sprites, drawn with TransViewProj into a quarter-size target, see StereoRunDraw) are drawn per eye like any scene draw, and the ghost
// passes - a full-screen quad whose vertex shader projects the flare's world position (`LensFlare_Aberration_PassN_kFlarePosAngle`) with its own 3-register ViewProj (x, y, w rows,
// c8-c10) to find where the ghosts line up - run once per eye into that half with the eye's rows instead.
static HRESULT RunFlareGhosts(IDirect3DDevice9* device, const DrawCall& draw, const ShaderInfo* vs, const ProbeSurfaceView& rt0)
{
    static unsigned failures = 0;
    if (!UpdateEyes())
        return draw();
    const float* reg = ProbeVsConstants() + vs->regFlareVp * 4;
    float original[12];
    memcpy(original, reg, sizeof(original));
    double n0 = sqrt((double)original[0] * original[0] + (double)original[1] * original[1] + (double)original[2] * original[2]);
    double n1 = sqrt((double)original[4] * original[4] + (double)original[5] * original[5] + (double)original[6] * original[6]);
    double nw = sqrt((double)original[8] * original[8] + (double)original[9] * original[9] + (double)original[10] * original[10]);
    if (nw < 1e-6 || fabs(nw - 1.0) > 0.05 || n0 / nw < 0.05 || n1 / nw < 0.05) {
        if (failures++ < 4)
            Log("stereo: the lens flare ViewProj is not of the expected shape: %g %g %g %g | %g %g %g %g | %g %g %g %g", original[0], original[1], original[2], original[3], original[4],
                original[5], original[6], original[7], original[8], original[9], original[10], original[11]);
        return draw();
    }
    double a = n0 / nw, b = n1 / nw;
    M4 v2; // the world point as (view x, y, z, 1) of the game camera
    memset(&v2, 0, sizeof(v2));
    for (int k = 0; k < 4; k++) {
        v2.m[0][k] = (double)original[k] / a;
        v2.m[1][k] = (double)original[4 + k] / b;
        v2.m[2][k] = (double)original[8 + k];
    }
    v2.m[3][3] = 1.0;
    auto setVs = ORIG(PFN_SetShaderConstantF, VT_SetVertexShaderConstantF);
    auto setScissor = ORIG(PFN_SetScissorRect, VT_SetScissorRect);
    auto setState = ORIG(PFN_SetRenderState, VT_SetRenderState);
    DWORD scissorWas = ProbeGameRenderState(D3DRS_SCISSORTESTENABLE);
    RECT gameScissor = ProbeGameScissor();
    setState(device, D3DRS_SCISSORTESTENABLE, TRUE);
    HRESULT hr = D3D_OK;
    for (int e = 0; e < 2; e++) {
        M4 m = Mul(Mul(EyeProjection(e, 0.0), g_Ce[e]), v2);
        float out[12];
        for (int k = 0; k < 4; k++) {
            out[k] = (float)m.m[0][k];     // x
            out[4 + k] = (float)m.m[1][k]; // y
            out[8 + k] = (float)m.m[3][k]; // w
        }
        setVs(device, vs->regFlareVp, out, 3);
        RECT half = {e == 0 ? 0 : (LONG)(rt0.w / 2), 0, e == 0 ? (LONG)(rt0.w / 2) : (LONG)rt0.w, (LONG)rt0.h};
        setScissor(device, &half);
        hr = draw();
    }
    setVs(device, vs->regFlareVp, original, 3);
    setScissor(device, &gameScissor);
    if (scissorWas != 0xFFFFFFFF)
        setState(device, D3DRS_SCISSORTESTENABLE, scissorWas);
    g_stereoDraws++;
    g_st.duplicated++;
    static bool logged = false;
    if (!logged) {
        logged = true;
        Log("stereo: the lens flare ghost passes are drawn per eye now (game camera a=%.4f b=%.4f)", a, b);
    }
    return hr;
}

// The game's camera motion blur (MB_matMotion360: positions from the depth, reprojected with the game camera's previous / current matrices; also the older screen velocity
// blurs) reads the finished picture and writes a blurred copy.  On a side-by-side picture with one camera it smears the wrong way in each eye, which is the most uncomfortable
// thing in a race.  Instead of the blur the source picture is copied into the pass's target (the pass wrote every pixel, so the copy is equivalent to a blur of zero).
static bool MotionBlurPassThrough(IDirect3DDevice9* device, WORD sampler);

// Per-eye camera motion blur (MotionBlur=1).  The game's pass (MB_matMotion360) takes each pixel's NDC position and depth u = (x, y, d, 1), picks one of 32 4x4 matrices by the motion id in the
// picture's alpha and gets the pixel's place in the previous frame as M u (perspective divide by its w); the blur runs along the difference.  The matrices belong to the game's one camera
// (M = Pg T Pg^-1 with Pg its projection and T the view-space motion of the pixel's object, current view space -> previous).  Per eye, the same motion is applied in the eye's own picture:
//   M_e = Q_e * (R * T) * Q_e^-1,   T = Pg^-1 M Pg,   Q_e = P_e * C_e  (view space of the game camera -> the side-by-side picture's NDC, see EyeProjection)
// where R = Qc^T * Qp removes the head's turn between the two frames from the camera's motion (the camera follows the head: its matrices carry it), so only the car's / the world's motion blurs.
// The eye keeps its pose relative to the camera: head movement is never blurred.  Both eyes are drawn with their own matrices into their halves.
static bool RunMotionBlur(IDirect3DDevice9* device, const DrawCall& draw, const ShaderInfo* ps, HRESULT* result)
{
    if (!UpdateEyes() || g_lastMainA <= 0 || g_lastMainB <= 0 || ps->regMbMatrices == 0xFFFF)
        return false;
    ProbeSurfaceView rt0 = ProbeGetRt(0);
    if (!rt0.ptr || rt0.w != g_mainW || rt0.h != g_mainH)
        return false;
    double delta = g_lastMainDelta;
    M4 pg;
    memset(&pg, 0, sizeof(pg));
    pg.m[0][0] = g_lastMainA;
    pg.m[1][1] = g_lastMainB;
    pg.m[2][2] = 1.0;
    pg.m[2][3] = -delta;
    pg.m[3][2] = 1.0;
    M4 pgInv;
    if (!Inverse(pg, &pgInv))
        return false;
    double qc[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    CullTurnRotation(qc); // (stays the identity when the camera is not following the head)
    M4 corr = Id();
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) {
            double sum = 0;
            for (int k = 0; k < 3; k++)
                sum += qc[k][i] * g_turnPrev[k][j];
            corr.m[i][j] = sum;
        }
    const float* game = ProbePsConstants() + ps->regMbMatrices * 4;
    M4 T[32];
    for (int id = 0; id < 32; id++) {
        M4 m;
        for (int i = 0; i < 4; i++)
            for (int j = 0; j < 4; j++)
                m.m[i][j] = game[(id * 4 + i) * 4 + j];
        T[id] = Mul(corr, Mul(pgInv, Mul(m, pg)));
    }
    auto setPsConst = ORIG(PFN_SetShaderConstantF, VT_SetPixelShaderConstantF);
    auto setScissor = ORIG(PFN_SetScissorRect, VT_SetScissorRect);
    auto setState = ORIG(PFN_SetRenderState, VT_SetRenderState);
    float params[4] = {0, 0, 0, 0};
    bool haveParams = ps->regMbParams != 0xFFFF;
    if (haveParams)
        memcpy(params, ProbePsConstants() + ps->regMbParams * 4, sizeof(params));
    float original[128 * 4];
    memcpy(original, game, sizeof(original));
    DWORD scissorWas = ProbeGameRenderState(D3DRS_SCISSORTESTENABLE);
    RECT gameScissor = ProbeGameScissor();
    setState(device, D3DRS_SCISSORTESTENABLE, TRUE);
    HRESULT hr = D3D_OK;
    for (int e = 0; e < 2; e++) {
        M4 qe = Mul(EyeProjection(e, delta), g_Ce[e]), qeInv;
        if (!Inverse(qe, &qeInv))
            continue;
        float out[128 * 4];
        for (int id = 0; id < 32; id++) {
            M4 me = Mul(qe, Mul(T[id], qeInv));
            for (int i = 0; i < 4; i++)
                for (int j = 0; j < 4; j++)
                    out[(id * 4 + i) * 4 + j] = (float)me.m[i][j];
        }
        setPsConst(device, ps->regMbMatrices, out, 128);
        if (haveParams) {
            float p[4] = {params[0], (float)(params[1] * g_cfg.motionBlurStrength), params[2], params[3]};
            setPsConst(device, ps->regMbParams, p, 1);
        }
        RECT half = {e == 0 ? 0 : (LONG)(rt0.w / 2), 0, e == 0 ? (LONG)(rt0.w / 2) : (LONG)rt0.w, (LONG)rt0.h};
        setScissor(device, &half);
        hr = draw();
    }
    setPsConst(device, ps->regMbMatrices, original, 128);
    if (haveParams)
        setPsConst(device, ps->regMbParams, params, 1);
    setScissor(device, &gameScissor);
    if (scissorWas != 0xFFFFFFFF)
        setState(device, D3DRS_SCISSORTESTENABLE, scissorWas);
    static bool logged = false;
    if (!logged) {
        logged = true;
        Log("stereo: the game's motion blur pass is drawn per eye now (MotionBlur=1, strength %.2f; Pg a %.4f b %.4f delta %.3f)", g_cfg.motionBlurStrength, g_lastMainA, g_lastMainB, delta);
    }
    *result = hr;
    return true;
}

static bool MotionBlurPassThrough(IDirect3DDevice9* device, WORD sampler)
{
    ProbeSurfaceView dst = ProbeGetRt(0);
    if (!dst.ptr)
        return false;
    bool done = false;
    IDirect3DBaseTexture9* base = NULL;
    if (SUCCEEDED(device->GetTexture(sampler, &base)) && base) {
        IDirect3DTexture9* tex = NULL;
        if (SUCCEEDED(base->QueryInterface(__uuidof(IDirect3DTexture9), (void**)&tex)) && tex) {
            IDirect3DSurface9* src = NULL;
            if (SUCCEEDED(tex->GetSurfaceLevel(0, &src)) && src) {
                D3DSURFACE_DESC sd;
                src->GetDesc(&sd);
                if (src != dst.ptr && sd.Width == dst.w && sd.Height == dst.h && sd.Format == dst.fmt) {
                    done = SUCCEEDED(device->StretchRect(src, NULL, dst.ptr, NULL, D3DTEXF_NONE));
                    static bool logged = false;
                    if (!logged) {
                        logged = true;
                        Log("stereo: the game's motion blur pass (%ux%u) is replaced by a copy (copy %s)", dst.w, dst.h, done ? "ok" : "failed");
                    }
                }
                src->Release();
            }
            tex->Release();
        }
        base->Release();
    }
    return done;
}

// The power-play meter of the bumper / bonnet view.  The game renders it into a texture and then draws that as one quad (instruction hashes of the vertex shader d6fb07a2, pixel
// shader 30f62b15; world-space vertices, no depth test) tied to the camera, lying flat on the hood at the bottom edge of the picture: below what you look at in the headset.  That
// draw goes onto the HUD panel instead, so the meter is at the same distance as the rest of the HUD: upright, centred, its centre BumperMeterHeight degrees above (negative: below)
// the line of sight, BumperMeterScale x 0.75 x HudDistance wide.
// The chase view draws its meter on the car with the same shaders (3.0 m and more from the camera, drifting with the car): only the quad that sits where the bumper view puts it is
// taken (1.875 near planes ahead, in the middle).  False: not the bumper meter (or no HUD panel), the caller draws it like any other scene draw.
static bool RunBumperMeter(IDirect3DDevice9* device, const DrawCall& draw, const ShaderInfo* vs, const float* reg, double a, double b, const ProbeSurfaceView& rt0, HRESULT* result)
{
    const ShaderInfo* ps = ProbeCurrentPs();
    if (vs->codeHash != 0xd6fb07a2 || !ps || ps->codeHash != 0x30f62b15 || !g_cfg.hudOverlay || g_stereoDraws < kMinStereoDraws)
        return false;
    double w[6][3]; // the quad's corners (two triangles), world space
    bool haveVerts = false;
    IDirect3DVertexBuffer9* vb = NULL;
    UINT vbOffset = 0, vbStride = 0;
    if (SUCCEEDED(device->GetStreamSource(0, &vb, &vbOffset, &vbStride)) && vb && vbStride >= 12) {
        D3DVERTEXBUFFER_DESC vd;
        void* data = NULL;
        if (SUCCEEDED(vb->GetDesc(&vd)) && vbOffset + 6 * vbStride <= vd.Size && SUCCEEDED(vb->Lock(vbOffset, 6 * vbStride, &data, D3DLOCK_READONLY)) && data) {
            haveVerts = true;
            for (int i = 0; i < 6; i++) {
                const float* f = (const float*)((const char*)data + (size_t)i * vbStride);
                for (int k = 0; k < 3; k++) {
                    w[i][k] = f[k];
                    if (!(fabs(w[i][k]) < 1e6))
                        haveVerts = false;
                }
            }
            vb->Unlock();
        }
    }
    if (vb)
        vb->Release();
    if (!haveVerts)
        return false;

    // the rectangle's frame: centre, the long leg u, the short leg v, from the first triangle (a right triangle, half of the rectangle)
    double c[3], e[3][3], len[3];
    for (int k = 0; k < 3; k++) {
        double lo = w[0][k], hi = w[0][k];
        for (int i = 1; i < 6; i++) {
            lo = w[i][k] < lo ? w[i][k] : lo;
            hi = w[i][k] > hi ? w[i][k] : hi;
        }
        c[k] = 0.5 * (lo + hi);
        e[0][k] = w[1][k] - w[0][k];
        e[1][k] = w[2][k] - w[1][k];
        e[2][k] = w[0][k] - w[2][k];
    }
    int hyp = 0; // the longest edge is the diagonal
    for (int i = 0; i < 3; i++) {
        len[i] = sqrt(e[i][0] * e[i][0] + e[i][1] * e[i][1] + e[i][2] * e[i][2]);
        if (len[i] > len[hyp])
            hyp = i;
    }
    int l1 = (hyp + 1) % 3, l2 = (hyp + 2) % 3, lu = len[l1] >= len[l2] ? l1 : l2, lv = lu == l1 ? l2 : l1;
    double legU = len[lu], legV = len[lv];
    if (legU < 1e-4 || legV < 1e-4)
        return false;
    double u[3], v[3];
    for (int k = 0; k < 3; k++) {
        u[k] = e[lu][k] / legU;
        v[k] = e[lv][k] / legV;
    }
    double n[3] = {u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]};

    // the same in view space (x right, y up, z forward): the rows of the draw's matrix without the projection scales
    auto toView = [&](const double* p, double point, double* out) {
        const float* r[3] = {reg, reg + 4, reg + 12};
        const double scale[3] = {1.0 / a, 1.0 / b, 1.0};
        for (int i = 0; i < 3; i++)
            out[i] = (r[i][0] * p[0] + r[i][1] * p[1] + r[i][2] * p[2] + r[i][3] * point) * scale[i];
    };
    double cv[3], uv[3], vv[3], nv[3];
    toView(c, 1.0, cv);
    toView(u, 0.0, uv);
    toView(v, 0.0, vv);
    toView(n, 0.0, nv);
    // In the middle and 1.875 near planes ahead (+- the camera's shake): the game places the quad that far out.  With the mod's near plane it comes much closer and stands more upright
    // (measured: z 1.875 at 1 m, 0.375 at 0.2 m), so its tilt is no test.  The chase view's quads are 3 m and more away.
    const double replaced = CullNearReplaced();
    auto at = [&](double nearPlane) { return fabs(cv[2] - 1.875 * nearPlane) < (0.15 * nearPlane > 0.08 ? 0.15 * nearPlane : 0.08); };
    bool bumper = (at(1.0) || (replaced > 0 && at(replaced))) && fabs(cv[0]) < 0.4;
    static int wasBumper = -1;
    if (wasBumper != (bumper ? 1 : 0)) {
        wasBumper = bumper ? 1 : 0;
        static unsigned changes = 0;
        if (changes++ < 40)
            Log("stereo: meter quad at %.3f %.3f %.3f (view space), %.3f x %.3f: %s", cv[0], cv[1], cv[2], legU, legV, bumper ? "the bumper view's, drawn on the HUD panel" : "left in the scene");
    }
    if (!bumper)
        return false;
    IDirect3DSurface9* hud = VrHudTarget(device, rt0.w, rt0.h);
    if (!hud)
        return false;
    if (uv[0] < 0) // the long leg points right on the panel
        for (int k = 0; k < 3; k++)
            u[k] = -u[k];
    if (vv[1] + vv[2] < 0) // the short leg's far end is the top
        for (int k = 0; k < 3; k++)
            v[k] = -v[k];

    // The panel is HudWidth wide (16:9 like the picture) and HudHeight above the eyes at HudDistance; the quad is mapped straight to its clip space.
    double panelW = g_cfg.hudWidth, panelH = panelW * rt0.h / rt0.w;
    double width = g_cfg.bumperMeterScale * 0.75 * g_cfg.hudDistance; // (the game's own meter is 0.75 of its distance wide)
    double centreY = g_cfg.hudDistance * tan(g_cfg.bumperMeterHeight * 3.14159265358979 / 180.0) - g_cfg.hudHeight;
    double height = width * 1.44 / 3.506; // (the quad's shape with the game's own near plane; the mod's near plane squashes the one in the scene)
    double sx = 2.0 * width / panelW / legU, sy = 2.0 * height / panelH / legV, y0 = centreY / (panelH * 0.5);
    float m[16] = {0};
    for (int k = 0; k < 3; k++) {
        m[k] = (float)(sx * u[k]);
        m[4 + k] = (float)(sy * v[k]);
    }
    m[3] = (float)(-sx * (c[0] * u[0] + c[1] * u[1] + c[2] * u[2]));
    m[7] = (float)(y0 - sy * (c[0] * v[0] + c[1] * v[1] + c[2] * v[2]));
    m[11] = 0.5f; // z
    m[15] = 1.0f; // w

    typedef HRESULT(STDMETHODCALLTYPE * PFN_SetDepth)(IDirect3DDevice9*, IDirect3DSurface9*);
    auto setRt = ORIG(PFN_SetRenderTarget, VT_SetRenderTarget);
    auto setDepth = ORIG(PFN_SetDepth, VT_SetDepthStencilSurface);
    auto setState = ORIG(PFN_SetRenderState, VT_SetRenderState);
    auto setConst = ORIG(PFN_SetShaderConstantF, VT_SetVertexShaderConstantF);
    IDirect3DSurface9 *oldRt = NULL, *oldDepth = NULL;
    D3DVIEWPORT9 viewport;
    RECT scissor;
    if (FAILED(ORIG(PFN_GetRenderTarget, VT_GetRenderTarget)(device, 0, &oldRt)) || !oldRt)
        return false;
    device->GetDepthStencilSurface(&oldDepth);
    device->GetViewport(&viewport);
    device->GetScissorRect(&scissor);
    float original[16];
    memcpy(original, reg, sizeof(original));
    DWORD scissorTest = ProbeGameRenderState(D3DRS_SCISSORTESTENABLE);
    bool done = false;
    if (SUCCEEDED(setRt(device, 0, hud))) {
        setDepth(device, NULL);
        setState(device, D3DRS_SCISSORTESTENABLE, FALSE);
        setState(device, D3DRS_SEPARATEALPHABLENDENABLE, TRUE); // alpha: coverage, as for the rest of the panel
        setState(device, D3DRS_SRCBLENDALPHA, D3DBLEND_ONE);
        setState(device, D3DRS_DESTBLENDALPHA, D3DBLEND_INVSRCALPHA);
        setState(device, D3DRS_BLENDOPALPHA, D3DBLENDOP_ADD);
        setConst(device, vs->regViewProj, m, 4);
        *result = draw();
        done = true;
        setConst(device, vs->regViewProj, original, 4);
        setState(device, D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
        setRt(device, 0, oldRt);
        setDepth(device, oldDepth);
        device->SetViewport(&viewport); // (setting a render target resets the viewport and the scissor rectangle)
        ORIG(PFN_SetScissorRect, VT_SetScissorRect)(device, &scissor);
        setState(device, D3DRS_SCISSORTESTENABLE, scissorTest == 0xFFFFFFFF ? FALSE : scissorTest);
    }
    oldRt->Release();
    if (oldDepth)
        oldDepth->Release();
    return done;
}

HRESULT StereoRunDraw(IDirect3DDevice9* device, const DrawCall& draw)
{
    if (!StereoEnabled())
        return draw();
    if (g_uiActive && UiNoteDraw(device))
        return D3D_OK;
    if (!g_uiActive) { // the camera blur works on the side-by-side picture with one camera (wrong in both eyes): per eye ([VR] MotionBlur=1) or a plain copy
        const ShaderInfo* mb = ProbeCurrentPs();
        HRESULT mbResult = D3D_OK;
        if (mb && g_cfg.motionBlur && mb->regMbMatrices != 0xFFFF && RunMotionBlur(device, draw, mb, &mbResult))
            return mbResult;
        if (mb && mb->regMbSource != 0xFFFF && MotionBlurPassThrough(device, mb->regMbSource))
            return D3D_OK;
    }
    if (!g_cfg.menuSoftParticles && !g_inSoftOverride && !g_uiActive && !(g_cfg.sceneKind == 2 || (g_cfg.sceneKind == 0 && g_isRace))) {
        const ShaderInfo* cloudPs = ProbeCurrentPs();
        if (cloudPs && cloudPs->regSoftDepth != 0xFFFF) { // the cloud / smoke sprites: their pixel shader fades them against the scene depth (StandardParticle_SceneDepthTex)
            if (!g_softDummy && SUCCEEDED(device->CreateTexture(1, 1, 1, D3DUSAGE_DYNAMIC, D3DFMT_R32F, D3DPOOL_DEFAULT, &g_softDummy, NULL)) && g_softDummy) {
                D3DLOCKED_RECT lr;
                if (SUCCEEDED(g_softDummy->LockRect(0, &lr, NULL, D3DLOCK_DISCARD))) {
                    *(float*)lr.pBits = 1.0f;
                    g_softDummy->UnlockRect(0);
                }
            }
            if (g_softDummy) {
                auto setTexture = ORIG(PFN_SetTexture, VT_SetTexture);
                IDirect3DBaseTexture9* previous = NULL;
                device->GetTexture(cloudPs->regSoftDepth, &previous);
                setTexture(device, cloudPs->regSoftDepth, g_softDummy);
                // and the clouds are pushed back in depth: they sit behind the menu cards (a depth bias moves them away from the viewer before the depth test), so a
                // cloud sprite that happens to be nearer than the far cards of the carousel no longer shows through them
                auto setState = ORIG(PFN_SetRenderState, VT_SetRenderState);
                DWORD biasWas = ProbeGameRenderState(D3DRS_DEPTHBIAS);
                float bias = (float)g_cfg.menuCloudBias;
                if (bias != 0.0f)
                    setState(device, D3DRS_DEPTHBIAS, *(DWORD*)&bias);
                g_inSoftOverride = true;
                HRESULT hr = StereoRunDraw(device, draw);
                g_inSoftOverride = false;
                if (bias != 0.0f)
                    setState(device, D3DRS_DEPTHBIAS, biasWas == 0xFFFFFFFF ? 0 : biasWas);
                setTexture(device, cloudPs->regSoftDepth, previous);
                if (previous)
                    previous->Release();
                return hr;
            }
        }
    }
    const ShaderInfo* vs = ProbeCurrentVs();
    ProbeSurfaceView rt0 = ProbeGetRt(0);
    if (!rt0.ptr)
        return draw();
    ProbeSurfaceView rt1 = ProbeGetRt(1), rt2 = ProbeGetRt(2);
    if (rt1.ptr && rt2.ptr && rt0.w >= 640) { // the G-buffer pass: its size is the main camera's
        if (g_mainW != rt0.w || g_mainH != rt0.h)
            Log("stereo: main render size %ux%u (G-buffer pass)", rt0.w, rt0.h);
        g_mainW = rt0.w;
        g_mainH = rt0.h;
        Remember(g_gbuffer[0], rt0.ptr);
        Remember(g_gbuffer[1], rt1.ptr);
        Remember(g_gbuffer[2], rt2.ptr);
    }
    if (vs && g_liveSkip && !(g_cfg.sceneKind == 2 || (g_cfg.sceneKind == 0 && g_isRace))) { // research keys Num1-4 / Num/ (see StereoOnPresent)
        for (int i = 0; i < 5; i++)
            if (g_skipGroup[i] && vs->hash == kSkipHashes[i][0])
                return D3D_OK;
        if (g_skipGroup[4] && vs->hash == kSkipHashes[4][1])
            return D3D_OK;
    }
    if (g_mainW && g_cfg.vignette != 2) {
        const ShaderInfo* gradePs = ProbeCurrentPs();
        if (gradePs && gradePs->regVigParams != 0xFFFF && gradePs->regUvOffsetScale != 0xFFFF && rt0.w == g_mainW && rt0.h == g_mainH && UpdateEyes())
            return RunVignette(device, draw, gradePs, rt0);
    }
    if (vs && g_cfg.lensFlare && vs->regFlareVp != 0xFFFF && g_mainW && rt0.w * 4 == g_mainW && rt0.h * 4 == g_mainH)
        return RunFlareGhosts(device, draw, vs, rt0);
    if (vs && g_cfg.eyeLights && vs->regLocalViewProj != 0xFFFF && g_mainW && rt0.w == g_mainW && rt0.h == g_mainH && ProbeGetDepth().ptr)
        return RunLocalLight(device, draw, vs, rt0);
    if (vs && g_cfg.eyeRays && vs->regFrustumCorners != 0xFFFF && g_mainW && rt0.w == g_mainW && rt0.h == g_mainH && ProbeGetDepth().ptr)
        return RunQuadRays(device, draw, vs, rt0);
    if (!vs || !vs->hasViewProj)
        return draw();
    g_st.scene++;
    bool mainSize = g_mainW && rt0.w == g_mainW && rt0.h == g_mainH;
    // The low-resolution HDR pass of the particles (smoke, sparks, dust: 1440x648 at 1080p, with its own downsampled copy of the depth) is a rescaled
    // version of the main picture: its draws use the main camera.  Recognised by the HDR format, a depth texture, a smaller size and the main camera's
    // projection scales (checked below); the other small passes (reflections, mirrors, shadow maps) use other cameras.
    ProbeSurfaceView depth = ProbeGetDepth();
    // (a pass drawn before the main camera's G-buffer pass of this frame compares with the last frame's projection)
    double refA = g_mainA > 0 ? g_mainA : g_lastMainA, refB = g_mainA > 0 ? g_mainB : g_lastMainB;
    bool lowRes = !mainSize && g_mainW && refA > 0 && rt0.fmt == D3DFMT_A16B16G16R16F && depth.ptr && depth.fmt == (D3DFORMAT)MAKEFOURCC('I', 'N', 'T', 'Z') &&
                  rt0.w >= 320 && rt0.w < g_mainW && rt0.h < g_mainH;
    // The menu floor's reflection: the scene again, mirrored, in an HDR target a quarter of the main size (480x270 at 1080p) with its own depth, drawn before the main
    // passes and looked up by the floor with the screen coordinates of the picture.  Left alone (mono) it comes out as smeared fans in stereo.
    if (lowRes && rt0.w * 4 == g_mainW && rt0.h * 4 == g_mainH && !(g_cfg.sceneKind == 2 || (g_cfg.sceneKind == 0 && g_isRace))) {
        if (g_cfg.menuReflections == 0)
            return D3D_OK; // no reflection
        if (g_cfg.menuReflections == 1)
            lowRes = false; // as the game draws it
        // 2: drawn per eye into the halves of its small target, like the other low-resolution passes
    }
    // the lens flare's source sprites: TransViewProj draws into a quarter-size A8R8G8B8 target without depth, blended against the scene depth by their pixel shader
    const ShaderInfo* spritePs = ProbeCurrentPs();
    bool flareSrc = g_cfg.lensFlare && !mainSize && !lowRes && g_mainW && spritePs && spritePs->isZtexBlend && rt0.fmt == D3DFMT_A8R8G8B8 && rt0.w * 4 == g_mainW && rt0.h * 4 == g_mainH &&
                    refA > 0;
    if (!mainSize && !lowRes && !flareSrc) {
        g_st.notMain++;
        return draw();
    }
    if (!depth.ptr && !flareSrc) {
        g_st.noDepth++;
        return draw();
    }
    if (mainSize && rt0.fmt == D3DFMT_A16B16G16R16F)
        Remember(g_hdr, rt0.ptr);
    if (!UpdateEyes()) {
        g_st.noEyes++;
        return draw();
    }
    const float* reg = ProbeVsConstants() + vs->regViewProj * 4;
    double a, b, delta;
    if (!ProjectionFromRegisters(reg, &a, &b, &delta)) {
        g_st.shape++;
        if (g_failures++ < 8)
            Log("stereo: a draw's TransViewProj is not of the expected shape (r3-r2 != 0,0,0,1): %g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g", reg[0],
                reg[1], reg[2], reg[3], reg[4], reg[5], reg[6], reg[7], reg[8], reg[9], reg[10], reg[11], reg[12], reg[13], reg[14], reg[15]);
        return draw();
    }
    if (lowRes || flareSrc) {
        // The menu floor's reflection is the only quarter-size HDR pass of a menu, and it is not tied to the main camera's projection scales: the widened culling (cull_hook.cpp) changes them every
        // frame while the head turns, the reflection pass is drawn before the main passes (it sees the last frame's), and its own camera is built at another moment - a 0.6 % difference sent it
        // back to the game's plain mono draw (misplaced in both eyes, black when the pass is skipped).  The remap below needs only the pass's own projection.
        bool menuReflection = lowRes && rt0.w * 4 == g_mainW && rt0.h * 4 == g_mainH && !(g_cfg.sceneKind == 2 || (g_cfg.sceneKind == 0 && g_isRace));
        if (!menuReflection && (fabs(a - refA) > 0.005 * refA || fabs(b - refB) > 0.005 * refB)) { // another camera
            g_st.notMain++;
            return draw();
        }
        g_st.lowRes++;
    } else {
        g_mainA = g_lastMainA = a;
        g_mainB = g_lastMainB = b;
    }
    // Not checked: the aspect of the projection.  Cinematic cameras use other ones and Power Play camera effects animate it (b/a 1.0 - 2.6 within a second);
    // the remap does not depend on it, and every TransViewProj draw into the main-size target is the main camera.  Only counted, to see how often it happens.
    if (fabs(b / a - (double)g_mainW / g_mainH) > 0.10 * ((double)g_mainW / g_mainH))
        g_st.aspect++;
    if (!lowRes && !flareSrc) {
        const double replaced = CullNearReplaced(); // (the race camera's draws have the mod's near plane, not 1 m: see cull_hook.cpp)
        const bool raceDraw = delta >= 0.5 || (replaced > 0 && delta > 0.6 * replaced && delta < 1.4 * replaced);
        if (replaced > 0) { // say once whether the draws' projection took the near plane over
            static unsigned follow = 0, stay = 0;
            static bool told = false;
            if (delta > 0.6 * replaced && delta < 1.4 * replaced)
                follow++;
            else if (delta > 0.85)
                stay++;
            if (!told && follow + stay >= 20000) {
                told = true;
                Log("stereo: near plane %.3f: %u scene draws with it, %u still with the game's 1 m", replaced, follow, stay);
            }
        }
        if (raceDraw)
            g_lastMainDelta = delta;
        if (raceDraw)
            g_votesRace++;
        else if (delta > 0)
            g_votesMenu++;
    }
    BuildRemap(a, b, delta);
    HRESULT meterResult = D3D_OK;
    if (mainSize && !lowRes && RunBumperMeter(device, draw, vs, reg, a, b, rt0, &meterResult))
        return meterResult;

    auto setConst = ORIG(PFN_SetShaderConstantF, VT_SetVertexShaderConstantF);
    auto setScissor = ORIG(PFN_SetScissorRect, VT_SetScissorRect);
    auto setState = ORIG(PFN_SetRenderState, VT_SetRenderState);
    float original[16];
    memcpy(original, reg, sizeof(original));
    // The floor material of the menus finds its reflection by projecting the reflected point with the game camera's view-projection (pixel shader constant
    // ViewProj, c4-c7, column-vector rows): every eye needs its own, remapped like a vertex matrix, or the reflection pinches with the viewing angle.
    const ShaderInfo* floorPs = ProbeCurrentPs();
    bool floorVp = floorPs && floorPs->regViewProjPs != 0xFFFF;
    float psVpOriginal[16];
    double fa = 0, fb = 0, fdelta = 0;
    if (floorVp) {
        memcpy(psVpOriginal, ProbePsConstants() + floorPs->regViewProjPs * 4, sizeof(psVpOriginal));
        floorVp = ProjectionFromRegisters(psVpOriginal, &fa, &fb, &fdelta);
    }
    auto setPsConst = ORIG(PFN_SetShaderConstantF, VT_SetPixelShaderConstantF);
    // WorldCameraPos (vertex and / or pixel shader) and the floor's reflected camera position: the game camera's, moved to each eye
    const ShaderInfo* camPs = ProbeCurrentPs();
    float vsCamOriginal[4] = {0, 0, 0, 1}, psCamOriginal[4] = {0, 0, 0, 1}, reflOriginal[4] = {0, 0, 0, 1}, planeN[4] = {0, 1, 0, 0};
    bool vsCam = (g_cfg.eyeCameraPos & 1) && g_rcwValid && vs->regCameraPos != 0xFFFF;
    bool psCam = (g_cfg.eyeCameraPos & 1) && g_rcwValid && camPs && camPs->regCameraPos != 0xFFFF;
    bool psRefl = psCam && (g_cfg.eyeCameraPos & 2) && camPs->regReflCam != 0xFFFF;
    if (vsCam)
        memcpy(vsCamOriginal, ProbeVsConstants() + vs->regCameraPos * 4, sizeof(vsCamOriginal));
    if (psCam)
        memcpy(psCamOriginal, ProbePsConstants() + camPs->regCameraPos * 4, sizeof(psCamOriginal));
    if (psRefl) {
        memcpy(reflOriginal, ProbePsConstants() + camPs->regReflCam * 4, sizeof(reflOriginal));
        if (camPs->regReflPlane != 0xFFFF)
            memcpy(planeN, ProbePsConstants() + camPs->regReflPlane * 4, sizeof(planeN));
    }
    bool floorLogNow = false;
    if (floorVp && camPs && camPs->regReflCam != 0xFFFF) { // research: keep the floor's reflection texture for the Num6 dump
        IDirect3DBaseTexture9* base = NULL;
        if (SUCCEEDED(device->GetTexture(12, &base)) && base) {
            IDirect3DTexture9* tex = NULL;
            if (SUCCEEDED(base->QueryInterface(__uuidof(IDirect3DTexture9), (void**)&tex)) && tex) {
                IDirect3DSurface9* surf = NULL;
                if (SUCCEEDED(tex->GetSurfaceLevel(0, &surf)) && surf) {
                    Remember(g_refl, surf);
                    surf->Release();
                }
                tex->Release();
            }
            base->Release();
        }
    }
    if (floorVp && camPs && camPs->regReflCam != 0xFFFF && camPs->regCameraPos != 0xFFFF) { // research: the floor's reflection constants
        static int floorLogs = 0;
        static unsigned lastFrame = 0;
        static DWORD lastTick = 0;
        DWORD now = GetTickCount();
        if (floorLogs < 12 && now - lastTick > 1500) {
            lastTick = now;
            floorLogs++;
            floorLogNow = true;
            const float* pc = ProbePsConstants();
            auto c = [&](int r) { return pc + r * 4; };
            Log("floor: c15 cam %.3f %.3f %.3f %.3f | c100 %.4f %.4f %.4f %.4f | c101 plane %.4f %.4f %.4f %.4f | c102 reflCam %.3f %.3f %.3f %.3f", c(camPs->regCameraPos)[0],
                c(camPs->regCameraPos)[1], c(camPs->regCameraPos)[2], c(camPs->regCameraPos)[3], c(100)[0], c(100)[1], c(100)[2], c(100)[3], c(101)[0], c(101)[1], c(101)[2],
                c(101)[3], c(camPs->regReflCam)[0], c(camPs->regReflCam)[1], c(camPs->regReflCam)[2], c(camPs->regReflCam)[3]);
            for (int r = 0; r < 4; r++)
                Log("floor: ViewProj row %d: %.5f %.5f %.5f %.5f", r, psVpOriginal[r * 4], psVpOriginal[r * 4 + 1], psVpOriginal[r * 4 + 2], psVpOriginal[r * 4 + 3]);
            Log("floor: a %.4f b %.4f delta %.4f | vs a %.4f b %.4f | eyes: L %.3f %.3f %.3f R %.3f %.3f %.3f (game camera space, translation of C_e)", fa, fb, fdelta, a, b, g_Ce[0].m[0][3],
                g_Ce[0].m[1][3], g_Ce[0].m[2][3], g_Ce[1].m[0][3], g_Ce[1].m[1][3], g_Ce[1].m[2][3]);
            (void)lastFrame;
        }
    }
    DWORD scissorWas = ProbeGameRenderState(D3DRS_SCISSORTESTENABLE);
    RECT gameScissor = ProbeGameScissor();
    setState(device, D3DRS_SCISSORTESTENABLE, TRUE);
    HRESULT hr = D3D_OK;
    M4 view; // the draw's view-space point as a function of the object point (see BuildRemap)
    for (int k = 0; k < 4; k++) {
        view.m[0][k] = (double)original[k] / a;
        view.m[1][k] = (double)original[4 + k] / b;
        view.m[2][k] = (double)original[12 + k];
        view.m[3][k] = k == 3 ? 1.0 : 0.0;
        if (fabs(delta) > 1e-6)
            view.m[3][k] = ((double)original[12 + k] - (double)original[8 + k]) / delta; // (through inverse(P))
    }
    const ShaderInfo* skyPs = ProbeCurrentPs();
    bool skyDraw = skyPs && skyPs->isSky; // the sky dome is drawn from the eyes' orientation only (no eye separation / head translation)
    for (int e = 0; e < 2; e++) {
        float out[16];
        M4 ge = g_G[e];
        if (skyDraw) { // the sky dome is a small mesh around the camera that the game draws without depth write: from the eyes it must sit at infinity (no eye separation, no head movement), or its rim lifts off the horizon
            M4 ce = g_Ce[e];
            ce.m[0][3] = ce.m[1][3] = ce.m[2][3] = 0.0;
            ge = Mul(EyeProjection(e, delta), ce);
        }
        M4 eyeM = Mul(ge, view);
        for (int i = 0; i < 4; i++)
            for (int k = 0; k < 4; k++)
                out[i * 4 + k] = (float)eyeM.m[i][k];
        RECT half = {e == 0 ? 0 : (LONG)(rt0.w / 2), 0, e == 0 ? (LONG)(rt0.w / 2) : (LONG)rt0.w, (LONG)rt0.h};
        setScissor(device, &half);
        setConst(device, vs->regViewProj, out, 4);
        double off[3] = {0, 0, 0};
        if ((vsCam || psCam) && EyeOffsetWorld(e, off)) {
            if (vsCam) {
                float p[4] = {(float)(vsCamOriginal[0] + off[0]), (float)(vsCamOriginal[1] + off[1]), (float)(vsCamOriginal[2] + off[2]), vsCamOriginal[3]};
                setConst(device, vs->regCameraPos, p, 1);
            }
            if (psCam) {
                float p[4] = {(float)(psCamOriginal[0] + off[0]), (float)(psCamOriginal[1] + off[1]), (float)(psCamOriginal[2] + off[2]), psCamOriginal[3]};
                setPsConst(device, camPs->regCameraPos, p, 1);
                if (psRefl) { // mirror the eye's position in the plane the game's own pair of positions defines: n.p = k with k = n.(camera + reflected camera) / 2
                    double n[3] = {planeN[0], planeN[1], planeN[2]};
                    double nn = sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                    if (nn > 1e-6) {
                        for (int i = 0; i < 3; i++)
                            n[i] /= nn;
                        double k = 0;
                        for (int i = 0; i < 3; i++)
                            k += 0.5 * n[i] * (psCamOriginal[i] + reflOriginal[i]);
                        double pe[3] = {psCamOriginal[0] + off[0], psCamOriginal[1] + off[1], psCamOriginal[2] + off[2]};
                        double dist = n[0] * pe[0] + n[1] * pe[1] + n[2] * pe[2] - k;
                        float r[4] = {(float)(pe[0] - 2.0 * dist * n[0]), (float)(pe[1] - 2.0 * dist * n[1]), (float)(pe[2] - 2.0 * dist * n[2]), reflOriginal[3]};
                        setPsConst(device, camPs->regReflCam, r, 1);
                    }
                }
            }
        }
        if (floorVp) {
            M4 v2;
            for (int k = 0; k < 4; k++) {
                v2.m[0][k] = (double)psVpOriginal[k] / fa;
                v2.m[1][k] = (double)psVpOriginal[4 + k] / fb;
                v2.m[2][k] = (double)psVpOriginal[12 + k];
                v2.m[3][k] = k == 3 ? 1.0 : 0.0; // (exact: this matrix is applied to world positions ~800 m from the origin, where the float noise of r3 - r2 divided by delta would put metres of error into the eye matrix)
            }
            M4 e2 = Mul(Mul(EyeProjection(e, fdelta), g_Ce[e]), v2);
            float pout[16];
            for (int i = 0; i < 4; i++)
                for (int k = 0; k < 4; k++)
                    pout[i * 4 + k] = (float)e2.m[i][k];
            setPsConst(device, floorPs->regViewProjPs, pout, 4);
            if (floorLogNow) {
                Log("floor: eye %d PS ViewProj rows: [%.5f %.5f %.5f %.5f] [%.5f %.5f %.5f %.5f] [%.5f %.5f %.5f %.5f] [%.5f %.5f %.5f %.5f]", e, pout[0], pout[1], pout[2], pout[3],
                    pout[4], pout[5], pout[6], pout[7], pout[8], pout[9], pout[10], pout[11], pout[12], pout[13], pout[14], pout[15]);
                Log("floor: eye %d offset %.4f %.4f %.4f (world) rcw valid %d | vsCam %d psCam %d psRefl %d | box %.3f %.3f %.3f %.3f", e, off[0], off[1], off[2], (int)g_rcwValid, (int)vsCam,
                    (int)psCam, (int)psRefl, g_box[e][0], g_box[e][1], g_box[e][2], g_box[e][3]);
            }
        }
        hr = draw();
    }
    if (floorVp)
        setPsConst(device, floorPs->regViewProjPs, psVpOriginal, 4);
    setConst(device, vs->regViewProj, original, 4);
    if (vsCam)
        setConst(device, vs->regCameraPos, vsCamOriginal, 1);
    if (psCam)
        setPsConst(device, camPs->regCameraPos, psCamOriginal, 1);
    if (psRefl)
        setPsConst(device, camPs->regReflCam, reflOriginal, 1);
    setScissor(device, &gameScissor);
    if (scissorWas != 0xFFFFFFFF)
        setState(device, D3DRS_SCISSORTESTENABLE, scissorWas);
    g_stereoDraws++;
    g_st.duplicated++;
    return hr;
}

// ---------------------------------------------------------------------------------------------------------------------------
// the UI pass -> HUD texture
// ---------------------------------------------------------------------------------------------------------------------------
// The game draws its UI (Scaleform) with 2D shaders straight into the finished picture's render target, which has a D24S8 depth-stencil
// bound (the stencil is for masks).  In a stereo frame that picture is the side-by-side pair, so the UI would span both eyes (text on the
// seam is cut in half and out of each eye's overlap).  While that pass runs the real render target 0 is a transparent texture instead
// (alpha blending accumulates coverage there, premultiplied), which becomes a panel in the headset.  The game's state is untouched:
// the probe's shadow, and GetRenderTarget, still say "the finished picture".
static bool UiWanted()
{
    if (!g_cfg.hudOverlay || !StereoEnabled() || !g_mainW || g_stereoDraws < kMinStereoDraws)
        return false;
    ProbeSurfaceView rt0 = ProbeGetRt(0), ds = ProbeGetDepth();
    if (!rt0.ptr || rt0.w != g_mainW || rt0.h != g_mainH || rt0.fmt != D3DFMT_A8R8G8B8 || ProbeGetRt(1).ptr)
        return false;
    return ds.ptr && ds.fmt == D3DFMT_D24S8 && ds.w == g_mainW && ds.h == g_mainH;
}
static void UiBegin(IDirect3DDevice9* device)
{
    ProbeSurfaceView rt0 = ProbeGetRt(0);
    IDirect3DSurface9* hud = VrHudTarget(device, rt0.w, rt0.h);
    if (!hud || FAILED(ORIG(PFN_SetRenderTarget, VT_SetRenderTarget)(device, 0, hud)))
        return;
    auto setState = ORIG(PFN_SetRenderState, VT_SetRenderState);
    setState(device, D3DRS_SEPARATEALPHABLENDENABLE, TRUE); // colour: the game's blend; alpha: coverage accumulates as src + dst * (1 - src)
    setState(device, D3DRS_SRCBLENDALPHA, D3DBLEND_ONE);
    setState(device, D3DRS_DESTBLENDALPHA, D3DBLEND_INVSRCALPHA);
    setState(device, D3DRS_BLENDOPALPHA, D3DBLENDOP_ADD);
    g_uiAlphaMode = 0;
    DWORD mask = ProbeGameRenderState(D3DRS_COLORWRITEENABLE); // the UI draws with RGB only (7): the coverage in alpha has to be written too
    if (mask != 0xFFFFFFFF && (mask & 7) && !(mask & 8))
        setState(device, D3DRS_COLORWRITEENABLE, mask | 8);
    rt0.ptr->AddRef();
    if (g_uiGameRt)
        g_uiGameRt->Release();
    g_uiGameRt = rt0.ptr;
    g_uiActive = true;
    static bool logged = false;
    if (!logged) {
        logged = true;
        Log("stereo: the game's UI pass (%ux%u, D24S8 depth-stencil on the finished picture) now draws into the HUD texture", rt0.w, rt0.h);
    }
}
// restoreTarget: the device still has the HUD surface as render target 0 (the game did not set another one itself)
static void UiEnd(IDirect3DDevice9* device, bool restoreTarget)
{
    if (!g_uiActive)
        return;
    g_uiActive = false;
    if (restoreTarget && g_uiGameRt)
        ORIG(PFN_SetRenderTarget, VT_SetRenderTarget)(device, 0, g_uiGameRt);
    ORIG(PFN_SetRenderState, VT_SetRenderState)(device, D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
    DWORD mask = ProbeGameRenderState(D3DRS_COLORWRITEENABLE);
    if (mask != 0xFFFFFFFF)
        ORIG(PFN_SetRenderState, VT_SetRenderState)(device, D3DRS_COLORWRITEENABLE, mask);
    Release(g_uiGameRt);
}
static void UiEvaluate(IDirect3DDevice9* device)
{
    bool want = UiWanted();
    if (want && !g_uiActive)
        UiBegin(device);
    else if (!want && g_uiActive)
        UiEnd(device, true);
}
DWORD StereoFilterRenderState(D3DRENDERSTATETYPE state, DWORD value)
{
    if (g_uiActive && state == D3DRS_COLORWRITEENABLE && (value & 7))
        return value | 8;
    return value;
}
void StereoAfterSetRenderTarget(IDirect3DDevice9* device, DWORD index)
{
    if (index != 0)
        return;
    if (g_uiActive)
        UiEnd(device, false); // the game chose a render target itself: the device has it now
    UiEvaluate(device);
}
void StereoAfterSetDepthStencil(IDirect3DDevice9* device)
{
    UiEvaluate(device);
}
HRESULT StereoGetRenderTarget(IDirect3DDevice9* device, DWORD index, IDirect3DSurface9** out)
{
    if (g_uiActive && index == 0 && out && g_uiGameRt) { // the game never sees the HUD surface
        g_uiGameRt->AddRef();
        *out = g_uiGameRt;
        return D3D_OK;
    }
    return ORIG(PFN_GetRenderTarget, VT_GetRenderTarget)(device, index, out);
}

// ---------------------------------------------------------------------------------------------------------------------------
// frame boundary
// ---------------------------------------------------------------------------------------------------------------------------
bool StereoLastFrameWasStereo()
{
    return g_lastStereoDraws >= kMinStereoDraws;
}

void StereoLastMainProjection(double* a, double* b)
{
    *a = g_lastMainA;
    *b = g_lastMainB;
}

// A black rectangle with an alpha over the whole back buffer (the fade), with the game's device state saved and restored around it.  Only the original (unhooked) entry
// points are used, so the proxy's own view of the game's state stays what the game set.
static void DrawFadeQuad(IDirect3DDevice9* device, IDirect3DSurface9* backBuffer, UINT w, UINT h, double alpha)
{
    if (!g_fadeBlock && FAILED(device->CreateStateBlock(D3DSBT_ALL, &g_fadeBlock))) {
        g_fadeBlock = NULL;
        return;
    }
    IDirect3DSurface9* oldRt = NULL;
    ORIG(PFN_GetRenderTarget, VT_GetRenderTarget)(device, 0, &oldRt);
    g_fadeBlock->Capture();
    auto rs = ORIG(PFN_SetRenderState, VT_SetRenderState);
    ORIG(PFN_SetRenderTarget, VT_SetRenderTarget)(device, 0, backBuffer);
    D3DVIEWPORT9 vp = {0, 0, w, h, 0.0f, 1.0f};
    ORIG(PFN_SetViewport, VT_SetViewport)(device, &vp);
    ORIG(PFN_SetVertexShader, VT_SetVertexShader)(device, NULL);
    ORIG(PFN_SetPixelShader, VT_SetPixelShader)(device, NULL);
    ORIG(PFN_SetTexture, VT_SetTexture)(device, 0, NULL);
    device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    device->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
    device->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    device->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
    device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    device->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    rs(device, D3DRS_ZENABLE, FALSE);
    rs(device, D3DRS_ZWRITEENABLE, FALSE);
    rs(device, D3DRS_STENCILENABLE, FALSE);
    rs(device, D3DRS_CULLMODE, D3DCULL_NONE);
    rs(device, D3DRS_FILLMODE, D3DFILL_SOLID);
    rs(device, D3DRS_ALPHATESTENABLE, FALSE);
    rs(device, D3DRS_SCISSORTESTENABLE, FALSE);
    rs(device, D3DRS_FOGENABLE, FALSE);
    rs(device, D3DRS_LIGHTING, FALSE);
    rs(device, D3DRS_SRGBWRITEENABLE, FALSE);
    rs(device, D3DRS_COLORWRITEENABLE, 0xF);
    rs(device, D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
    rs(device, D3DRS_ALPHABLENDENABLE, TRUE);
    rs(device, D3DRS_BLENDOP, D3DBLENDOP_ADD);
    rs(device, D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    rs(device, D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    DWORD c = ((DWORD)(alpha * 255.0 + 0.5) << 24);
    struct V {
        float x, y, z, rhw;
        DWORD color;
    } quad[4] = {{-0.5f, -0.5f, 0.0f, 1.0f, c}, {(float)w - 0.5f, -0.5f, 0.0f, 1.0f, c}, {-0.5f, (float)h - 0.5f, 0.0f, 1.0f, c}, {(float)w - 0.5f, (float)h - 0.5f, 0.0f, 1.0f, c}};
    ORIG(PFN_DrawPrimitiveUP, VT_DrawPrimitiveUP)(device, D3DPT_TRIANGLESTRIP, 2, quad, sizeof(V));
    g_fadeBlock->Apply();
    if (oldRt) {
        ORIG(PFN_SetRenderTarget, VT_SetRenderTarget)(device, 0, oldRt);
        oldRt->Release();
    }
}

// The game's cinematic bars and fades (noted while its 2D layer was drawn, see UiLetterboxDraw) as the headset sees them: black bars locked to the head in both eyes, which
// make the view as wide as the game's cinematic picture (about 2.39:1; the visible height of an eye is its width / 2.39 at full strength), sliding in and out as the game's
// do, and a black fade over both eyes.  This runs before the picture is handed to SteamVR.  The eye images are in tangent space (row = (up - tan) / (up + down) of the height).
static void ApplyLetterbox(IDirect3DDevice9* device)
{
    double top = g_lbTop, bottom = g_lbBottom, keep = g_fadeKeep;
    g_lbTop = g_lbBottom = 0;
    g_fadeKeep = 1.0;
    g_lbActive = top > 0.002 || bottom > 0.002 || keep < 0.996;
    if (!g_lbActive || !g_eyesReady)
        return;
    IDirect3DSurface9* backBuffer = NULL;
    if (FAILED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer)) || !backBuffer)
        return;
    D3DSURFACE_DESC desc;
    backBuffer->GetDesc(&desc);
    auto fill = ORIG(PFN_ColorFill, VT_ColorFill);
    double strength = g_cfg.letterboxStrength < 0 ? 0 : g_cfg.letterboxStrength;
    double bar = top > bottom ? top : bottom; // how far the game's bars are in (they move together)
    double sideHalf = (g_cfg.hudWidth * 0.5 / (g_cfg.hudDistance > 0.1 ? g_cfg.hudDistance : 0.1)) * (g_cfg.letterboxSideScale > 0.05 ? g_cfg.letterboxSideScale : 0.05); // tangent: the HUD panel's half width
    UINT halfW = desc.Width / 2;
    for (int e = 0; e < 2 && strength > 0 && bar > 0.002; e++) {
        double l = g_box[e][0], r = g_box[e][1], u = g_box[e][2], d = g_box[e][3];
        if (!(u + d > 0.01) || !(r - l > 0.01))
            continue;
        double depth = strength * bar / kBarRest; // 1 = the bars at rest
        // the cinematic window in tangents around the head's forward axis: the panel's footprint with the cinematic aspect, or (no side bars) as wide as the view
        double hwRest = g_cfg.letterboxSides ? sideHalf : (r - l) * 0.5, hhRest = hwRest / kBarCinemaAspect;
        double hw1 = -l > r ? -l : r; // (the view's half widths: bar edges beyond them do nothing)
        double left = (-l) - depth * ((-l) - hwRest), right = r - depth * (r - hwRest); // window edges as positive tangents from the axis (left, right)
        double up = u - depth * (u - hhRest), down = d - depth * (d - hhRest);
        if (!g_cfg.letterboxSides)
            left = right = hw1 + 1.0; // no side bars
        if (up < 0.03)
            up = 0.03;
        if (down < 0.03)
            down = 0.03;
        if (left < 0.03)
            left = 0.03;
        if (right < 0.03)
            right = 0.03;
        double rowsPerTan = desc.Height / (u + d), colsPerTan = halfW / (r - l);
        LONG x0 = (LONG)(e * halfW), topRows = (LONG)((u - up) * rowsPerTan + 0.5), bottomRows = (LONG)((d - down) * rowsPerTan + 0.5);
        LONG leftCols = (LONG)(((-l) - left) * colsPerTan + 0.5), rightCols = (LONG)((r - right) * colsPerTan + 0.5); // (bar widths: from the view's edge to the window's edge)
        if (topRows > (LONG)desc.Height / 2)
            topRows = desc.Height / 2;
        if (bottomRows > (LONG)desc.Height / 2)
            bottomRows = desc.Height / 2;
        if (leftCols > (LONG)halfW / 2)
            leftCols = halfW / 2;
        if (rightCols > (LONG)halfW / 2)
            rightCols = halfW / 2;
        if (topRows >= 1) {
            RECT t = {x0, 0, x0 + (LONG)halfW, topRows};
            fill(device, backBuffer, &t, 0xFF000000);
        }
        if (bottomRows >= 1) {
            RECT b = {x0, (LONG)desc.Height - bottomRows, x0 + (LONG)halfW, (LONG)desc.Height};
            fill(device, backBuffer, &b, 0xFF000000);
        }
        if (leftCols >= 1) {
            RECT sl = {x0, topRows, x0 + leftCols, (LONG)desc.Height - bottomRows};
            fill(device, backBuffer, &sl, 0xFF000000);
        }
        if (rightCols >= 1) {
            RECT sr = {x0 + (LONG)halfW - rightCols, topRows, x0 + (LONG)halfW, (LONG)desc.Height - bottomRows};
            fill(device, backBuffer, &sr, 0xFF000000);
        }
    }
    if (keep < 0.996)
        DrawFadeQuad(device, backBuffer, desc.Width, desc.Height, 1.0 - (keep < 0 ? 0 : keep));
    backBuffer->Release();
}

bool StereoIsRace()
{
    return g_cfg.sceneKind == 2 || (g_cfg.sceneKind == 0 && g_isRace);
}

void StereoMainSize(unsigned* w, unsigned* h)
{
    *w = g_mainW;
    *h = g_mainH;
}

bool StereoUiActive()
{
    return g_uiActive;
}

bool StereoLetterboxActive()
{
    return g_lbActive;
}

void StereoOnPresent(IDirect3DDevice9* device)
{
    {
        double r[3][3];
        if (CullTurnRotation(r))
            memcpy(g_turnPrev, r, sizeof(g_turnPrev));
        else
            for (int i = 0; i < 3; i++)
                for (int j = 0; j < 3; j++)
                    g_turnPrev[i][j] = i == j ? 1.0 : 0.0;
    }
    {
        static bool uiDown[4] = {false, false, false, false};
        static const int uiKeys[4] = {0x2D, 0x2E, 0x24, 0x23};
        static const char* const uiNames[4] = {"sprites (alpha)", "sprites (additive)", "stencil masks", "menu sprites"};
        for (int i = 0; i < 4; i++) {
            bool k = (GetAsyncKeyState(uiKeys[i]) & 0x8000) != 0;
            if (k && !uiDown[i]) {
                g_uiSkipGroup[i] = !g_uiSkipGroup[i];
                Log("stereo: 2D layer draws \"%s\" are now %s", uiNames[i], g_uiSkipGroup[i] ? "LEFT OUT" : "drawn");
            }
            uiDown[i] = k;
        }
        static bool down[5] = {false, false, false, false, false};
        static const int keys[5] = {0x61, 0x62, 0x63, 0x64, 0x6F};
        for (int i = 0; i < 5; i++) {
            bool k = (GetAsyncKeyState(keys[i]) & 0x8000) != 0;
            if (k && !down[i]) {
                g_skipGroup[i] = !g_skipGroup[i];
                Log("stereo: menu draws of vertex shader %08lx%s are now %s", (unsigned long)kSkipHashes[i][0], i == 4 ? " + 9891cd60" : "", g_skipGroup[i] ? "LEFT OUT" : "drawn");
            }
            down[i] = k;
        }
    }
    if (g_uiActive)
        UiEnd(device, true);
    ApplyLetterbox(device);
    FpsCounterFrame();
    if (g_stereoDraws >= kMinStereoDraws) // (a stereo frame: the gauge goes into both eyes of the picture the headset gets)
        FpsCounterDraw(device);
    CullHookOnPresent(g_mainA, g_mainB);
    if (g_stereoDraws >= kMinStereoDraws) { // (a loading frame in between does not change what the last scene was)
        // The game's cameras differ in their near plane: the menu scenes draw the world with a depth offset of ~0.25 (sky -0.15), races with ~1.0
        // (captures of both: no menu frame had more than 5 draws >= 0.5; a race frame has hundreds).  A new kind has to hold for 8 frames.
        bool race = g_votesRace >= 16; // (race frames can have many near-plane draws too - the car -, menu frames had at most 5 draws of the race kind)
        if (race == g_isRace)
            g_kindStreak = 0;
        else if (++g_kindStreak >= 8) {
            g_isRace = race;
            g_kindStreak = 0;
            Log("stereo: the scene looks like %s now (%u / %u draws with a race / menu depth offset; viewer pulled back %.1f m%s)", g_isRace ? "a race" : "a menu",
                g_votesRace, g_votesMenu, g_isRace ? g_cfg.racePullBack : g_cfg.menuPullBack, g_cfg.sceneKind ? ", SceneKind forces one kind" : "");
        }
        g_votesRace = g_votesMenu = 0;
    }
    g_lastStereoDraws = g_stereoDraws;
    g_stereoDraws = 0;
    g_mainA = g_mainB = 0;
    static unsigned frames = 0;
    if (StereoEnabled() && ++frames % 60 == 0 && g_st.scene) {
        Log("stereo: last 60 frames: %u draws with TransViewProj: %u duplicated (%u of them in low-res passes), %u other render size, %u without depth, %u no eye data, %u odd matrix, %u odd aspect (main size %ux%u)",
            g_st.scene, g_st.duplicated, g_st.lowRes, g_st.notMain, g_st.noDepth, g_st.noEyes, g_st.shape, g_st.aspect, g_mainW, g_mainH);
        memset(&g_st, 0, sizeof(g_st));
    }
    static bool down = false;
    bool key = g_cfg.dumpKey2 && (GetAsyncKeyState(g_cfg.dumpKey2) & 0x8000) != 0;
    if (key && !down && StereoEnabled()) { // Num6: the G-buffer render targets and the HDR target as the game left them
        for (int i = 0; i < 3; i++) {
            char name[40];
            snprintf(name, sizeof(name), "gbuffer%d", i);
            VrDumpSurface(device, g_gbuffer[i], name);
        }
        VrDumpSurface(device, g_hdr, "hdr");
        VrDumpSurface(device, g_refl, "refl");
    }
    down = key;
}

HmdMatrix34_t StereoRenderPose()
{
    return g_renderPose;
}
