// OpenVR / SteamVR session ([VR] Api=openvr), or the OpenXR one ([VR] Api=openxr, the session itself is in openxr_runtime.cpp).  See vr_runtime.h.
#include "vr_runtime.h"
#include "config.h"
#include "core.h"
#include "cull_hook.h"
#include "d3d_hooks.h"
#include "openxr_runtime.h"
#include "probe.h"
#include "stereo.h"
#include "upscale_d3d11.h"
#include <stdint.h>
#include <math.h>

typedef intptr_t (*PFN_VR_InitInternal)(EVRInitError*, EVRApplicationType);
typedef bool (*PFN_VR_IsHmdPresent)();
typedef intptr_t (*PFN_VR_GetGenericInterface)(const char*, EVRInitError*);

static struct VrGlobals {
    HMODULE dll = NULL;
    PFN_VR_GetGenericInterface getIface = NULL;
    struct VR_IVRSystem_FnTable* system = NULL;
    struct VR_IVRCompositor_FnTable* compositor = NULL;
    struct VR_IVROverlay_FnTable* overlay = NULL;
    struct VR_IVRChaperone_FnTable* chaperone = NULL;
    VROverlayHandle_t screen = 0, hud = 0;
    ID3D11Device* d3d11 = NULL;
    ID3D11DeviceContext* d3d11Context = NULL;
    ID3D11Texture2D* dark = NULL;

    VrEyeInfo eyes[2];
    UINT recommendedW = 0, recommendedH = 0; // the runtime's own render size per eye (logged)
    volatile LONG started = 0, active = 0, failed = 0, stop = 0;
    volatile LONG placeRequest = 1, recenterRequest = 0, placeUntil = 0;
    CRITICAL_SECTION poseLock;
    VrPose pose;

    // game thread only
    static const int kRing = 3; // shared textures: the game writes one while the compositor thread may still hold the previous ones
    IDirect3DTexture9* shared9[kRing] = {};
    IDirect3DSurface9* sharedSurface[kRing] = {};
    ID3D11Texture2D* shared11[kRing] = {};
    int writeSlot = 0;
    CRITICAL_SECTION texLock; // the compositor thread submits shared11[latestSlot] under it, the game thread releases / publishes under it
    volatile LONG latestSlot = -1, latestStereo = 0, latestSeq = 0;
    HmdMatrix34_t latestPose;
    DWORD latestTick = 0;
    IDirect3DSurface9* opaque = NULL; // X8R8G8B8 render target: copying through it makes the alpha channel opaque
    IDirect3DQuery9* fence = NULL;
    UINT sharedW = 0, sharedH = 0;
    IDirect3DSurface9* desktopSurface = NULL; // this frame's copy for the headset (the desktop window may show a piece of it); NULL when the frame was not copied
    bool desktopStereo = false;
    bool sharedFailed = false, overlayShown = false, notExLogged = false;
    unsigned long long frames = 0;

    // the HUD panel (stereo frames): the game's UI pass renders into hudSurface[hudWriteSlot], a ring of shared textures like the picture's
    IDirect3DTexture9* hud9[kRing] = {};
    IDirect3DSurface9* hudSurface[kRing] = {};
    ID3D11Texture2D* hud11[kRing] = {};
    int hudWriteSlot = 0;
    UINT hudW = 0, hudH = 0;
    unsigned long long hudStamp = ~0ull; // probe frame index of the last request: the first one of a frame picks a slot and clears it
    bool hudRequested = false, hudShown = false, hudFailed = false; // (hudShown / overlayShown: owned by the compositor thread)

    // what the game thread wants the overlays to show; the compositor thread (which owns OpenVR) applies it - an overlay call from the game thread
    // once blocked inside vrclient for good at the end of a race.  All under texLock.
    ID3D11Texture2D* ovHud = NULL;    // AddRef'd: the HUD texture to hand to the overlay
    ID3D11Texture2D* ovScreen = NULL; // AddRef'd: the flat picture for the virtual screen
    bool wantHud = false, wantScreen = false, hudNew = false, screenNew = false, hudWidthDirty = false;
    bool wantHudLock = false, hudLocked = false; // the HUD panel follows the head (wish from the game thread / what the compositor thread did)
    volatile LONG hudSeq = 0;                    // counts the HUD textures handed over (OpenXR copies the HUD into its swapchain when this changes)

    // OpenXR only (compositor thread): the runtime cannot recentre for us, so the seated zero pose is kept here: tracking space = ref * (the space the game sees)
    float ref[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};
    float screenPose[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, -3}}; // the virtual screen in the game's space (PlaceScreen)
} g;

// 3x4 [R | t] helpers for the OpenXR recentre reference (rotation about the vertical axis only, so the inverse is the transpose)
static void ComposeMatrix(const float a[3][4], const float b[3][4], float out[3][4])
{
    float r[3][4];
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++)
            r[i][j] = a[i][0] * b[0][j] + a[i][1] * b[1][j] + a[i][2] * b[2][j];
        r[i][3] = a[i][0] * b[0][3] + a[i][1] * b[1][3] + a[i][2] * b[2][3] + a[i][3];
    }
    memcpy(out, r, sizeof(r));
}
static void InvertMatrix(const float a[3][4], float out[3][4])
{
    float r[3][4];
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++)
            r[i][j] = a[j][i];
        r[i][3] = -(r[i][0] * a[0][3] + r[i][1] * a[1][3] + r[i][2] * a[2][3]);
    }
    memcpy(out, r, sizeof(r));
}
// The reference for "straight ahead, here": the head's position and its heading (yaw only, like SteamVR's seated zero pose).
static void SetReferenceFromHead(const float head[3][4])
{
    double fx = -head[0][2], fz = -head[2][2], n = sqrt(fx * fx + fz * fz);
    if (n < 0.2) {
        fx = 0;
        fz = -1;
        n = 1;
    }
    fx /= n;
    fz /= n;
    const float s = (float)-fx, c = (float)-fz; // rotation about +Y that turns -Z onto the heading
    const float r[3][4] = {{c, 0, s, head[0][3]}, {0, 1, 0, head[1][3]}, {-s, 0, c, head[2][3]}};
    memcpy(g.ref, r, sizeof(r));
}
static void ResetReference()
{
    static const float identity[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};
    memcpy(g.ref, identity, sizeof(identity));
}

// ---------------------------------------------------------------------------------------------------------------------------
// the compositor thread
// ---------------------------------------------------------------------------------------------------------------------------
// One attempt to open the OpenVR session: 1 = open, 0 = not yet (headset or SteamVR not ready: try again later), -1 = never (no runtime).
static int OpenSession(int attempt)
{
    if (!g.dll) {
        std::string dllPath = std::string(g_modDir) + "openvr_api.dll";
        g.dll = LoadLibraryExA(dllPath.c_str(), NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!g.dll)
            g.dll = LoadLibraryA("openvr_api.dll");
        if (!g.dll) {
            Log("VR: could not load openvr_api.dll (%s)", dllPath.c_str());
            return -1;
        }
    }
    auto init = (PFN_VR_InitInternal)GetProcAddress(g.dll, "VR_InitInternal");
    auto hmdPresent = (PFN_VR_IsHmdPresent)GetProcAddress(g.dll, "VR_IsHmdPresent");
    auto errorSymbol = (const char*(*)(EVRInitError))GetProcAddress(g.dll, "VR_GetVRInitErrorAsSymbol");
    g.getIface = (PFN_VR_GetGenericInterface)GetProcAddress(g.dll, "VR_GetGenericInterface");
    if (!init || !g.getIface) {
        Log("VR: openvr_api.dll has no VR_InitInternal / VR_GetGenericInterface");
        return -1;
    }
    if (hmdPresent && !hmdPresent()) {
        if (attempt == 0)
            Log("VR: no headset connected - waiting for one (the game runs flat meanwhile)");
        return 0;
    }
    EVRInitError error = EVRInitError_VRInitError_None;
    init(&error, EVRApplicationType_VRApplication_Scene);
    if (error != EVRInitError_VRInitError_None) {
        if (attempt < 3 || attempt % 12 == 0)
            Log("VR: VR_InitInternal failed: %d (%s) - SteamVR or the headset is not ready yet, trying again every 5 s", (int)error,
                errorSymbol ? errorSymbol(error) : "?");
        auto shutdown = (void (*)())GetProcAddress(g.dll, "VR_ShutdownInternal");
        if (shutdown)
            shutdown();
        return (error >= 100 && error <= 107) ? -1 : 0; // (installation / client dll problems never fix themselves)
    }
    return 1;
}

// The rest of the session set-up once OpenVR is open: interfaces, the Direct3D 11 device, the screen overlay.
static bool PrepareSession()
{
    EVRInitError error = EVRInitError_VRInitError_None;
    auto iface = [&](const char* version) { return g.getIface((std::string("FnTable:") + version).c_str(), &error); };
    g.system = (struct VR_IVRSystem_FnTable*)iface(IVRSystem_Version);
    g.compositor = (struct VR_IVRCompositor_FnTable*)iface(IVRCompositor_Version);
    g.overlay = (struct VR_IVROverlay_FnTable*)iface(IVROverlay_Version);
    g.chaperone = (struct VR_IVRChaperone_FnTable*)iface(IVRChaperone_Version);
    if (!g.system || !g.compositor) {
        Log("VR: IVRSystem / IVRCompositor interfaces failed");
        return false;
    }
    {
        char name[128] = "";
        ETrackedPropertyError pe;
        g.system->GetStringTrackedDeviceProperty(k_unTrackedDeviceIndex_Hmd, ETrackedDeviceProperty_Prop_ModelNumber_String, name, sizeof(name), &pe);
        float refresh = g.system->GetFloatTrackedDeviceProperty(k_unTrackedDeviceIndex_Hmd, ETrackedDeviceProperty_Prop_DisplayFrequency_Float, &pe);
        uint32_t rw = 0, rh = 0;
        g.system->GetRecommendedRenderTargetSize(&rw, &rh);
        g.recommendedW = rw;
        g.recommendedH = rh;
        Log("VR: headset \"%s\", %.0f Hz, SteamVR's recommended render size %ux%u per eye", name, refresh, rw, rh);
        for (int eye = 0; eye < 2; eye++) {
            float l, r, t, b;
            g.system->GetProjectionRaw((EVREye)eye, &l, &r, &t, &b);
            Log("VR: eye %d tangents left %.3f right %.3f top %.3f bottom %.3f", eye, l, r, t, b);
            // GetProjectionRaw counts the vertical tangents +y downwards: `bottom` is how far the eye sees up, `-top` how far down (BlurVR NOTES 24)
            VrEyeInfo& e = g.eyes[eye];
            e.left = l;
            e.right = r;
            if (t < b) {
                e.up = b;
                e.down = -t;
            } else {
                e.up = t;
                e.down = -b;
            }
            HmdMatrix34_t m;
            ((HmdMatrix34_t * (__stdcall*)(HmdMatrix34_t*, EVREye))(void*)g.system->GetEyeToHeadTransform)(&m, (EVREye)eye);
            for (int i = 0; i < 3; i++)
                for (int j = 0; j < 4; j++)
                    e.eyeToHead[i][j] = m.m[i][j];
            e.valid = true;
            Log("VR: eye %d to head: offset %.1f %.1f %.1f mm", eye, m.m[0][3] * 1000.0, m.m[1][3] * 1000.0, m.m[2][3] * 1000.0);
        }
    }

    // a Direct3D 11 device on the adapter SteamVR renders with: the shared texture of the game's Ex device is opened on it
    int32_t adapterIndex = 0;
    g.system->GetDXGIOutputInfo(&adapterIndex);
    IDXGIFactory1* factory = NULL;
    IDXGIAdapter1* adapter = NULL;
    if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory)) && factory)
        if (adapterIndex < 0 || FAILED(factory->EnumAdapters1((UINT)adapterIndex, &adapter)))
            adapter = NULL;
    D3D_FEATURE_LEVEL level;
    HRESULT hr = D3D11CreateDevice(adapter, adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0,
                                   D3D11_SDK_VERSION, &g.d3d11, &level, &g.d3d11Context);
    if (adapter)
        adapter->Release();
    if (factory)
        factory->Release();
    if (FAILED(hr)) {
        Log("VR: D3D11CreateDevice failed 0x%08x", (unsigned)hr);
        return false;
    }
    Log("VR: Direct3D 11 device on adapter %d (feature level 0x%x)", (int)adapterIndex, (unsigned)level);

    // the scene layer behind the virtual screen: a dark texture
    static UINT pixels[16 * 16];
    for (int i = 0; i < 16 * 16; i++)
        pixels[i] = 0xFF0A0A10;
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof(td));
    td.Width = td.Height = 16;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init2 = {pixels, 16 * 4, 0};
    g.d3d11->CreateTexture2D(&td, &init2, &g.dark);

    if (g.overlay) {
        EVROverlayError oe = g.overlay->CreateOverlay((char*)"splitsecondvr.screen", (char*)"Split/Second", &g.screen);
        if (oe != EVROverlayError_VROverlayError_None) {
            Log("VR: CreateOverlay failed %d", (int)oe);
            g.overlay = NULL;
        } else {
            g.overlay->SetOverlayWidthInMeters(g.screen, (float)g_cfg.screenWidth);
            Log("VR: virtual screen created (%.1f m wide, %.1f m away)", g_cfg.screenWidth, g_cfg.screenDistance);
            if (g_cfg.hudOverlay) {
                oe = g.overlay->CreateOverlay((char*)"splitsecondvr.hud", (char*)"Split/Second UI", &g.hud);
                if (oe != EVROverlayError_VROverlayError_None) {
                    Log("VR: CreateOverlay (HUD) failed %d", (int)oe);
                    g.hud = 0;
                } else {
                    g.overlay->SetOverlayWidthInMeters(g.hud, (float)g_cfg.hudWidth);
                    g.overlay->SetOverlayFlag(g.hud, VROverlayFlags_IsPremultiplied, true); // (alpha accumulates as premultiplied colour in the HUD texture)
                    if (g_cfg.hudCurve > 0.0)
                        g.overlay->SetOverlayCurvature(g.hud, (float)(g_cfg.hudCurve > 1.0 ? 1.0 : g_cfg.hudCurve));
                    g.overlay->SetOverlaySortOrder(g.hud, 10);
                    Log("VR: HUD panel created (%.1f m wide, %.1f m away)", g_cfg.hudWidth, g_cfg.hudDistance);
                }
            }
        }
    }
    g.compositor->SetTrackingSpace(ETrackingUniverseOrigin_TrackingUniverseSeated);
    Log("VR: session up");
    return true;
}

// The pose of a flat panel in front of the head: yaw-only facing of the viewer, `distance` metres ahead and `height` above the head.
static void FacingPanelPose(const HmdMatrix34_t& head, double distance, double height, HmdMatrix34_t& t)
{
    // yaw-only forward direction of the head in the tracking space (right-handed, -Z is forward at yaw 0)
    double fx = -head.m[0][2], fz = -head.m[2][2], n = sqrt(fx * fx + fz * fz);
    if (n < 0.2) {
        fx = 0;
        fz = -1;
        n = 1;
    }
    fx /= n;
    fz /= n;
    double zx = -fx, zz = -fz; // overlay +Z faces the viewer
    double xx = zz, xz = -zx;  // up x z
    t.m[0][0] = (float)xx;
    t.m[0][1] = 0;
    t.m[0][2] = (float)zx;
    t.m[0][3] = (float)(head.m[0][3] + fx * distance);
    t.m[1][0] = 0;
    t.m[1][1] = 1;
    t.m[1][2] = 0;
    t.m[1][3] = (float)(head.m[1][3] + height);
    t.m[2][0] = (float)xz;
    t.m[2][1] = 0;
    t.m[2][2] = (float)zz;
    t.m[2][3] = (float)(head.m[2][3] + fz * distance);
}
static void PlaceOverlay(VROverlayHandle_t handle, const HmdMatrix34_t& head, double distance, double height)
{
    if (!g.overlay || !handle)
        return;
    HmdMatrix34_t t;
    FacingPanelPose(head, distance, height, t);
    g.overlay->SetOverlayTransformAbsolute(handle, ETrackingUniverseOrigin_TrackingUniverseSeated, &t);
}
// The HUD panel of a stereo scene sits on the scene's own forward axis: the stereo picture is rendered with the head pose relative to the seated zero pose, so the
// game camera looks along -Z of the seated space; the game's 2D layer (menu highlights, flares, text) is designed to line up with what the camera sees, so the panel is
// fixed at (0, height, -distance) facing the origin - not where the head happened to look when the panels were last placed (it then lined up only after an F9).
static void PlaceHud()
{
    if (!g.overlay || !g.hud)
        return;
    HmdMatrix34_t t;
    memset(&t, 0, sizeof(t));
    t.m[0][0] = t.m[1][1] = t.m[2][2] = 1.0f;
    t.m[1][3] = (float)g_cfg.hudHeight;
    t.m[2][3] = (float)-g_cfg.hudDistance;
    if (g.hudLocked) // locked to the head: the same place relative to the headset
        g.overlay->SetOverlayTransformTrackedDeviceRelative(g.hud, k_unTrackedDeviceIndex_Hmd, &t);
    else
        g.overlay->SetOverlayTransformAbsolute(g.hud, ETrackingUniverseOrigin_TrackingUniverseSeated, &t);
}
// the screen for flat pictures (intro, loading) faces the viewer straight ahead (yaw only); the HUD panel is fixed to the scene's axis
static void PlaceScreen(const HmdMatrix34_t& head)
{
    if (g_cfg.vrApi == kVrApiOpenXr) { // (the quad layers are placed when the frame is made: the screen is remembered here, the HUD panel is fixed)
        HmdMatrix34_t t;
        FacingPanelPose(head, g_cfg.screenDistance, g_cfg.screenHeight, t);
        memcpy(g.screenPose, t.m, sizeof(g.screenPose));
        return;
    }
    PlaceOverlay(g.screen, head, g_cfg.screenDistance, g_cfg.screenHeight);
    PlaceHud();
}

static void PollEvents()
{
    VREvent_t event;
    for (int n = 0; n < 64 && g.system->PollNextEvent(&event, sizeof(event)); n++) {
        switch (event.eventType) {
            case EVREventType_VREvent_SeatedZeroPoseReset:
            case EVREventType_VREvent_StandingZeroPoseReset:
            case 502: // dashboard activated / deactivated: the pose is unreliable for a moment
            case 503:
                InterlockedExchange(&g.placeRequest, 1);
                InterlockedExchange(&g.placeUntil, 45);
                break;
            case EVREventType_VREvent_Quit: {
                static bool logged = false;
                if (!logged) {
                    logged = true;
                    Log("VR: SteamVR asked the application to quit");
                }
                break;
            }
            default: break;
        }
    }
}

// Test mode without a headset ([VR] Headless=1): no OpenVR, only a Direct3D 11 device to open the shared texture on, so that the copy, the
// shared handle and the frame dump (Num5) can be checked on any machine.
static DWORD WINAPI HeadlessThread(LPVOID)
{
    D3D_FEATURE_LEVEL level;
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0, D3D11_SDK_VERSION, &g.d3d11, &level,
                                   &g.d3d11Context);
    if (FAILED(hr)) {
        Log("VR (headless): D3D11CreateDevice failed 0x%08x", (unsigned)hr);
        return 0;
    }
    Log("VR (headless): Direct3D 11 device ready, no SteamVR session; frames are copied to the shared texture (Num5 saves one)");
    InterlockedExchange(&g.active, 1);
    return 0;
}

// The overlay calls, on the compositor thread: show / hide the two panels and hand them new textures.
static void ApplyOverlays()
{
    if (!g.overlay)
        return;
    ID3D11Texture2D *hudTex = NULL, *screenTex = NULL;
    bool wantHud, wantScreen, widthDirty, wantLock;
    EnterCriticalSection(&g.texLock);
    wantHud = g.wantHud;
    wantLock = g.wantHudLock;
    wantScreen = g.wantScreen;
    widthDirty = g.hudWidthDirty;
    g.hudWidthDirty = false;
    if (g.hudNew && g.ovHud) {
        hudTex = g.ovHud;
        hudTex->AddRef();
    }
    if (g.screenNew && g.ovScreen) {
        screenTex = g.ovScreen;
        screenTex->AddRef();
    }
    g.hudNew = g.screenNew = false;
    LeaveCriticalSection(&g.texLock);
    static int hudErrors = 0, screenErrors = 0;
    if (g.hud && wantLock != g.hudLocked) {
        g.hudLocked = wantLock;
        PlaceHud();
        Log("VR: the HUD panel is %s now", wantLock ? "locked to your head" : "fixed to the scene axis");
    }
    if (g.hud) {
        if (widthDirty)
            g.overlay->SetOverlayWidthInMeters(g.hud, (float)g_cfg.hudWidth);
        if (wantHud) {
            if (hudTex) {
                Texture_t texture;
                texture.handle = hudTex;
                texture.eType = ETextureType_TextureType_DirectX;
                texture.eColorSpace = EColorSpace_ColorSpace_Gamma;
                EVROverlayError oe = g.overlay->SetOverlayTexture(g.hud, &texture);
                if (oe != EVROverlayError_VROverlayError_None && hudErrors++ < 10)
                    Log("VR: SetOverlayTexture (HUD) error %d", (int)oe);
                if (!g.hudShown) {
                    g.hudShown = true;
                    EVROverlayError se = g.overlay->ShowOverlay(g.hud);
                    Log("VR: HUD panel shown -> %d", (int)se);
                }
            }
        } else if (g.hudShown) {
            g.overlay->HideOverlay(g.hud);
            g.hudShown = false;
        }
    }
    if (wantScreen) {
        if (screenTex) {
            Texture_t texture;
            texture.handle = screenTex;
            texture.eType = ETextureType_TextureType_DirectX;
            texture.eColorSpace = EColorSpace_ColorSpace_Gamma;
            EVROverlayError oe = g.overlay->SetOverlayTexture(g.screen, &texture);
            if (oe != EVROverlayError_VROverlayError_None && screenErrors++ < 10)
                Log("VR: SetOverlayTexture error %d", (int)oe);
            if (!g.overlayShown) {
                g.overlayShown = true;
                EVROverlayError se = g.overlay->ShowOverlay(g.screen);
                Log("VR: ShowOverlay -> %d (frame %llu)", (int)se, g.frames);
            }
        }
    } else if (g.overlayShown) {
        g.overlay->HideOverlay(g.screen);
        g.overlayShown = false;
    }
    if (hudTex)
        hudTex->Release();
    if (screenTex)
        screenTex->Release();
}

// The enlarged, sharpened picture for `source` (the finished stereo picture, the two eyes side by side) of frame `sequence` ([VR] Upscale): the loops run at the headset's rate and
// the game at its own, so the same frame again gives the same texture.  NULL: the picture goes on as it is.  Compositor thread.
static ID3D11Texture2D* UpscaledPicture(ID3D11Texture2D* source, unsigned long long sequence)
{
    static unsigned long long lastSequence = ~0ull;
    static ID3D11Texture2D *lastSource = NULL, *lastResult = NULL;
    if (lastResult && lastSequence == sequence && lastSource == source)
        return lastResult;
    D3D11_TEXTURE2D_DESC desc;
    source->GetDesc(&desc);
    UINT width = 0, height = 0;
    UpscaleOutputSize(desc.Width, desc.Height, g_cfg.upscaleFactor, &width, &height);
    ID3D11Texture2D* result = UpscaleFrame(g.d3d11, g.d3d11Context, source, desc.Width, desc.Height, width, height, g_cfg.upscaleSharpness);
    if (result && g_cfg.vrApi != kVrApiOpenXr)
        g.d3d11Context->Flush(); // (OpenXR flushes after its copy into the swapchain)
    lastSequence = sequence;
    lastSource = source;
    lastResult = result;
    return result;
}

// The OpenXR flavour of VrThread: the same jobs (start the session, publish the head pose, show the latest picture at the headset's rate), done with
// frames: wait for the runtime's next frame, locate the head, and end the frame with the layers - the stereo scene as a projection layer, the virtual screen
// and the HUD panel as quads.
static DWORD OpenXrLoop()
{
    int opened = 0;
    float tangents[2][4], eyeToHead[2][3][4];
    ID3D11Device* device = NULL;
    ID3D11DeviceContext* context = NULL;
    for (int attempt = 0; attempt < 120 && !g.stop; attempt++) { // 10 minutes of trying: the runtime may be starting, the headset switching on
        opened = XrRuntimeInit(attempt, tangents, eyeToHead, &device, &context);
        if (opened != 0)
            break;
        Sleep(5000);
    }
    if (opened != 1) {
        if (opened == 0)
            Log("VR: gave up waiting for the OpenXR runtime / the headset");
        InterlockedExchange(&g.failed, 1);
        return 0;
    }
    g.d3d11 = device; // (the game thread opens its shared textures on it once the session is marked active)
    g.d3d11Context = context;
    for (int eye = 0; eye < 2; eye++) {
        VrEyeInfo& e = g.eyes[eye];
        e.left = tangents[eye][0];
        e.right = tangents[eye][1];
        e.up = tangents[eye][2];
        e.down = -tangents[eye][3]; // (OpenXR's down angle is negative)
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 4; j++)
                e.eyeToHead[i][j] = eyeToHead[eye][i][j];
        e.valid = true;
        Log("VR: eye %d tangents left %.3f right %.3f up %.3f down %.3f", eye, e.left, e.right, e.up, e.down);
    }
    XrRuntimeRecommendedSize(&g.recommendedW, &g.recommendedH);
    ResetReference();
    Log("VR: session up (OpenXR)");
    InterlockedExchange(&g.active, 1);
    unsigned long long frame = 0, pictureSeq = ~0ull, hudSeq = ~0ull;
    while (!g.stop) {
        XrPoseResult pr;
        bool have = XrRuntimeNextPose(&pr);
        if (pr.recenter) { // the runtime moved its local space (a recentre in SteamVR / the runtime itself): that is the seated zero pose again
            ResetReference();
            InterlockedExchange(&g.placeRequest, 1);
            InterlockedExchange(&g.placeUntil, 45);
        } else if (pr.coverChanged) {
            InterlockedExchange(&g.placeRequest, 1);
            InterlockedExchange(&g.placeUntil, 45);
        }
        if (have) {
            if (InterlockedExchange(&g.recenterRequest, 0)) { // F9: here and facing this way is the new seated zero pose
                SetReferenceFromHead(pr.head);
                Log("VR: recentred (OpenXR: the mod's own reference pose)");
                InterlockedExchange(&g.placeRequest, 1);
                InterlockedExchange(&g.placeUntil, 45);
            }
            float inverse[3][4], relative[3][4];
            InvertMatrix(g.ref, inverse);
            ComposeMatrix(inverse, pr.head, relative);
            HmdMatrix34_t headPose;
            memcpy(headPose.m, relative, sizeof(headPose.m));
            EnterCriticalSection(&g.poseLock);
            g.pose.valid = true;
            g.pose.head = headPose;
            g.pose.frame = frame;
            LeaveCriticalSection(&g.poseLock);
            LONG until = g.placeUntil;
            if (until > 0)
                InterlockedDecrement(&g.placeUntil);
            if (InterlockedExchange(&g.placeRequest, until > 0 ? 1 : 0))
                PlaceScreen(headPose);
        }
        { // the layers (the lock is held only to pick the textures up)
            XrLayerDesc layers[2];
            memset(layers, 0, sizeof(layers));
            int count = 0;
            ID3D11Texture2D *picture = NULL, *hudTexture = NULL;
            bool stereo = false, wantHud = false, wantLock = false;
            HmdMatrix34_t renderPose;
            memset(&renderPose, 0, sizeof(renderPose));
            unsigned long long seq = 0, hudCounter = 0;
            EnterCriticalSection(&g.texLock);
            LONG slot = g.latestSlot;
            stereo = g.latestStereo && slot >= 0 && g.shared11[slot] && GetTickCount() - g.latestTick < 600;
            if (stereo) {
                picture = g.shared11[slot];
                renderPose = g.latestPose;
            } else if (g.wantScreen && g.ovScreen)
                picture = g.ovScreen;
            if (picture)
                picture->AddRef();
            seq = (unsigned long long)g.latestSeq;
            wantHud = g.wantHud && g.ovHud && stereo;
            wantLock = g.wantHudLock;
            if (wantHud) {
                hudTexture = g.ovHud;
                hudTexture->AddRef();
            }
            hudCounter = (unsigned long long)g.hudSeq;
            LeaveCriticalSection(&g.texLock);
            if (stereo && picture && g_cfg.upscale) { // the enlarged, sharpened picture goes into the swapchain in place of the game's
                ID3D11Texture2D* enlarged = UpscaledPicture(picture, seq);
                if (enlarged) {
                    enlarged->AddRef();
                    picture->Release();
                    picture = enlarged;
                }
            }
            if (picture) {
                D3D11_TEXTURE2D_DESC desc;
                picture->GetDesc(&desc);
                XrLayerDesc& layer = layers[count++];
                layer.scene = stereo;
                layer.channel = kXrChannelPicture;
                layer.texture = picture;
                layer.copy = seq != pictureSeq;
                layer.width = desc.Width;
                layer.height = desc.Height;
                if (stereo) { // the head pose the picture was rendered for, in the runtime's space
                    ComposeMatrix(g.ref, renderPose.m, layer.pose);
                } else {
                    layer.widthMetres = g_cfg.screenWidth;
                    ComposeMatrix(g.ref, g.screenPose, layer.pose);
                }
            }
            if (hudTexture) {
                D3D11_TEXTURE2D_DESC desc;
                hudTexture->GetDesc(&desc);
                XrLayerDesc& layer = layers[count++];
                layer.scene = false;
                layer.channel = kXrChannelHud;
                layer.texture = hudTexture;
                layer.copy = hudCounter != hudSeq;
                layer.width = desc.Width;
                layer.height = desc.Height;
                layer.alpha = true;
                layer.widthMetres = g_cfg.hudWidth;
                layer.headLocked = wantLock;
                const float panel[3][4] = {{1, 0, 0, 0}, {0, 1, 0, (float)g_cfg.hudHeight}, {0, 0, 1, (float)-g_cfg.hudDistance}}; // (like PlaceHud: on the scene's axis)
                if (wantLock)
                    memcpy(layer.pose, panel, sizeof(panel));
                else
                    ComposeMatrix(g.ref, panel, layer.pose);
            }
            unsigned prepared = XrRuntimeEndFrame(layers, count); // (also ends the frame when there was no pose or nothing to show)
            if (prepared & (1u << kXrChannelPicture))
                pictureSeq = seq;
            if (prepared & (1u << kXrChannelHud))
                hudSeq = hudCounter;
            if (picture)
                picture->Release();
            if (hudTexture)
                hudTexture->Release();
        }
        if (!have)
            Sleep(5);
        frame++;
    }
    return 0;
}

static DWORD WINAPI VrThread(LPVOID)
{
    if (g_cfg.vrApi == kVrApiOpenXr)
        return OpenXrLoop();
    int opened = 0;
    for (int attempt = 0; attempt < 120 && !g.stop; attempt++) { // 10 minutes of trying: SteamVR may be starting, the headset switching on
        opened = OpenSession(attempt);
        if (opened != 0)
            break;
        Sleep(5000);
    }
    if (opened != 1 || !PrepareSession()) {
        if (opened == 0)
            Log("VR: gave up waiting for SteamVR / the headset");
        InterlockedExchange(&g.failed, 1);
        return 0;
    }
    InterlockedExchange(&g.active, 1);
    unsigned long long frame = 0;
    while (!g.stop) {
        PollEvents();
        TrackedDevicePose_t poses[k_unMaxTrackedDeviceCount];
        EVRCompositorError ce = g.compositor->WaitGetPoses(poses, k_unMaxTrackedDeviceCount, NULL, 0);
        if (ce != EVRCompositorError_VRCompositorError_None) {
            Sleep(5);
            continue;
        }
        const TrackedDevicePose_t& hp = poses[k_unTrackedDeviceIndex_Hmd];
        if (hp.bPoseIsValid) {
            EnterCriticalSection(&g.poseLock);
            g.pose.valid = true;
            g.pose.head = hp.mDeviceToAbsoluteTracking;
            g.pose.frame = frame;
            LeaveCriticalSection(&g.poseLock);
            if (InterlockedExchange(&g.recenterRequest, 0) && g.chaperone) {
                g.chaperone->ResetZeroPose(ETrackingUniverseOrigin_TrackingUniverseSeated);
                Log("VR: recentred through SteamVR");
                InterlockedExchange(&g.placeRequest, 1);
                InterlockedExchange(&g.placeUntil, 45);
            }
            LONG until = g.placeUntil;
            if (until > 0)
                InterlockedDecrement(&g.placeUntil);
            if (InterlockedExchange(&g.placeRequest, until > 0 ? 1 : 0))
                PlaceScreen(hp.mDeviceToAbsoluteTracking);
        }
        { // the scene layer: the compositor needs a frame from the application every time
            // (the lock is held only to pick the texture up: Submit may block for a while - SteamVR busy, dashboard - and must not hold the game thread up)
            VRTextureBounds_t full = {0, 0, 1, 1}, leftBounds = {0.0f, 0.0f, 0.5f, 1.0f}, rightBounds = {0.5f, 0.0f, 1.0f, 1.0f};
            ID3D11Texture2D* picture = NULL;
            HmdMatrix34_t renderPose;
            unsigned long long pictureSequence = 0;
            EnterCriticalSection(&g.texLock);
            LONG slot = g.latestSlot;
            bool stereo = g.latestStereo && slot >= 0 && g.shared11[slot] && GetTickCount() - g.latestTick < 600;
            if (stereo) {
                picture = g.shared11[slot];
                picture->AddRef();
                renderPose = g.latestPose;
                pictureSequence = (unsigned long long)g.latestSeq;
            }
            LeaveCriticalSection(&g.texLock);
            ID3D11Texture2D* submitted = picture; // (the enlarged, sharpened picture when Upscale is on; the module owns it)
            if (stereo && g_cfg.upscale) {
                ID3D11Texture2D* enlarged = UpscaledPicture(picture, pictureSequence);
                if (enlarged)
                    submitted = enlarged;
            }
            VRTextureWithPose_t scene;
            if (stereo) {
                scene.handle = submitted;
                scene.eType = ETextureType_TextureType_DirectX;
                scene.eColorSpace = EColorSpace_ColorSpace_Gamma;
                scene.mDeviceToAbsoluteTracking = renderPose;
            }
            Texture_t darkTexture;
            darkTexture.handle = g.dark;
            darkTexture.eType = ETextureType_TextureType_DirectX;
            darkTexture.eColorSpace = EColorSpace_ColorSpace_Gamma;
            for (int eye = 0; eye < 2; eye++) {
                EVRCompositorError se;
                if (stereo)
                    se = g.compositor->Submit((EVREye)eye, (Texture_t*)&scene, eye == 0 ? &leftBounds : &rightBounds, EVRSubmitFlags_Submit_TextureWithPose);
                else if (g.dark)
                    se = g.compositor->Submit((EVREye)eye, &darkTexture, &full, EVRSubmitFlags_Submit_Default);
                else
                    break;
                static int errors = 0;
                if (se != EVRCompositorError_VRCompositorError_None && errors++ < 10)
                    Log("VR: Submit(eye %d) error %d%s", eye, (int)se, stereo ? " (stereo picture)" : "");
            }
            if (picture)
                picture->Release();
        }
        ApplyOverlays();
        frame++;
    }
    return 0;
}

void VrStart(IDirect3DDevice9* device)
{
    (void)device;
    if (!g_cfg.enabled || !g_cfg.stereo || InterlockedExchange(&g.started, 1))
        return;
    if (!g_deviceIsEx) {
        Log("VR: the game runs on a plain Direct3D 9 device; set SharedTransport=1 in SplitSecondVR.ini (VR hands the picture to SteamVR as a shared texture)");
        return;
    }
    InitializeCriticalSection(&g.poseLock); // (before the thread: the game thread reads the pose under it)
    InitializeCriticalSection(&g.texLock);
    CreateThread(NULL, 0, g_cfg.vrHeadless ? HeadlessThread : VrThread, NULL, 0, NULL);
}

VrEyeInfo VrGetEyeInfo(int eye)
{
    VrEyeInfo e = g.eyes[eye & 1];
    if (!e.valid && g_cfg.vrHeadless) { // no headset: Index-like geometry (tangents from a BlurVR log) and a 64 mm eye separation
        static const double box[2][4] = {{-1.544, 1.047, 1.411, 1.405}, {-1.052, 1.538, 1.415, 1.404}};
        e.left = box[eye & 1][0];
        e.right = box[eye & 1][1];
        e.up = box[eye & 1][2];
        e.down = box[eye & 1][3];
        memset(e.eyeToHead, 0, sizeof(e.eyeToHead));
        e.eyeToHead[0][0] = e.eyeToHead[1][1] = e.eyeToHead[2][2] = 1.0;
        e.eyeToHead[0][3] = (eye == 0 ? -0.5 : 0.5) * g_cfg.ipd;
        e.valid = true;
    }
    return e;
}

bool VrIsActive()
{
    return g.active != 0;
}

VrPose VrGetPose()
{
    VrPose p;
    if (!g.active)
        return p;
    EnterCriticalSection(&g.poseLock);
    p = g.pose;
    LeaveCriticalSection(&g.poseLock);
    if (!p.valid && g_cfg.vrHeadless && (g_cfg.fakeHeadYaw != 0 || g_cfg.fakeHeadPitch != 0 || g_cfg.fakeHeadSweep != 0)) { // research: a head turned by [Probe] FakeHeadYaw / FakeHeadPitch degrees (yaw positive = to the left)
        double y = (g_cfg.fakeHeadYaw + g_cfg.fakeHeadSweep * (double)(GetTickCount64() % 3600000ull) / 1000.0) * 3.14159265358979 / 180.0, q = g_cfg.fakeHeadPitch * 3.14159265358979 / 180.0;
        double cy = cos(y), sy = sin(y), cq = cos(q), sq = sin(q);
        // R = Ry(yaw) * Rx(pitch), right-handed, y up, -z forward
        double r[3][3] = {{cy, sy * sq, sy * cq}, {0, cq, -sq}, {-sy, cy * sq, cy * cq}};
        memset(&p.head, 0, sizeof(p.head));
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++)
                p.head.m[i][j] = (float)r[i][j];
        p.valid = true;
    }
    return p;
}

// ---------------------------------------------------------------------------------------------------------------------------
// the game thread: back buffer -> shared texture -> virtual screen
// ---------------------------------------------------------------------------------------------------------------------------
void VrReleaseDeviceResources()
{
    EnterCriticalSection(&g.texLock);
    g.latestSlot = -1;
    g.latestStereo = 0;
    for (int i = 0; i < g.kRing; i++) {
        if (g.shared11[i]) {
            g.shared11[i]->Release();
            g.shared11[i] = NULL;
        }
        if (g.sharedSurface[i]) {
            g.sharedSurface[i]->Release();
            g.sharedSurface[i] = NULL;
        }
        if (g.shared9[i]) {
            g.shared9[i]->Release();
            g.shared9[i] = NULL;
        }
    }
    LeaveCriticalSection(&g.texLock);
    for (int i = 0; i < g.kRing; i++) { // the HUD ring: only the game thread touches it (the overlay was told to drop the texture below)
        if (g.hud11[i]) {
            g.hud11[i]->Release();
            g.hud11[i] = NULL;
        }
        if (g.hudSurface[i]) {
            g.hudSurface[i]->Release();
            g.hudSurface[i] = NULL;
        }
        if (g.hud9[i]) {
            g.hud9[i]->Release();
            g.hud9[i] = NULL;
        }
    }
    EnterCriticalSection(&g.texLock);
    g.wantHud = g.wantScreen = g.hudNew = g.screenNew = false; // (the compositor thread hides the panels)
    if (g.ovHud) {
        g.ovHud->Release();
        g.ovHud = NULL;
    }
    if (g.ovScreen) {
        g.ovScreen->Release();
        g.ovScreen = NULL;
    }
    LeaveCriticalSection(&g.texLock);
    g.hudW = g.hudH = 0;
    g.hudStamp = ~0ull;
    g.hudRequested = false;
    if (g.fence) {
        g.fence->Release();
        g.fence = NULL;
    }
    if (g.opaque) {
        g.opaque->Release();
        g.opaque = NULL;
    }
    g.sharedW = g.sharedH = 0;
}

static bool SharedFailed(const char* what, HRESULT hr)
{
    Log("VR: shared texture: %s failed 0x%08x - the picture cannot be handed to SteamVR", what, (unsigned)hr);
    VrReleaseDeviceResources();
    g.sharedFailed = true;
    return false;
}

// An A8R8G8B8 render-target texture of the game's device, shared with the Direct3D 11 device (also opened there).
static HRESULT MakeSharedTexture(IDirect3DDevice9* device, UINT w, UINT h, IDirect3DTexture9** t9, IDirect3DSurface9** surface, ID3D11Texture2D** t11)
{
    HANDLE handle = NULL;
    HRESULT hr = device->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, t9, &handle);
    if (FAILED(hr))
        return hr;
    if (!handle)
        return E_FAIL;
    (*t9)->GetSurfaceLevel(0, surface);
    return g.d3d11->OpenSharedResource(handle, __uuidof(ID3D11Texture2D), (void**)t11);
}

static bool EnsureShared(IDirect3DDevice9* device, UINT w, UINT h)
{
    if (g.shared11[0] && g.sharedW == w && g.sharedH == h)
        return true;
    if (g.sharedFailed || !g.d3d11)
        return false;
    VrReleaseDeviceResources();
    HRESULT hr = device->CreateRenderTarget(w, h, D3DFMT_X8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &g.opaque, NULL);
    if (FAILED(hr))
        return SharedFailed("creating the opaque intermediate", hr);
    hr = device->CreateQuery(D3DQUERYTYPE_EVENT, &g.fence);
    if (FAILED(hr))
        return SharedFailed("creating the fence", hr);
    EnterCriticalSection(&g.texLock);
    for (int i = 0; i < g.kRing; i++) {
        hr = MakeSharedTexture(device, w, h, &g.shared9[i], &g.sharedSurface[i], &g.shared11[i]);
        if (FAILED(hr))
            break;
    }
    LeaveCriticalSection(&g.texLock);
    if (FAILED(hr) || !g.shared11[g.kRing - 1])
        return SharedFailed("creating / opening the shared textures", hr);
    D3D11_TEXTURE2D_DESC d;
    g.shared11[0]->GetDesc(&d);
    g.sharedW = w;
    g.sharedH = h;
    g.writeSlot = 0;
    Log("VR: %d shared textures %ux%u ready (Direct3D 11 format %d, bind 0x%x, misc 0x%x)", g.kRing, d.Width, d.Height, (int)d.Format, d.BindFlags, d.MiscFlags);
    return true;
}

// Copy the finished picture into the shared texture on the GPU and wait for the GPU (an event query), so the compositor never reads a
// half-written frame.
static bool CopyToShared(IDirect3DDevice9* device, IDirect3DSurface9* source, const D3DSURFACE_DESC& desc, int slot)
{
    if (!EnsureShared(device, desc.Width, desc.Height))
        return false;
    HRESULT hr = device->StretchRect(source, NULL, g.opaque, NULL, D3DTEXF_NONE);
    if (SUCCEEDED(hr))
        hr = device->StretchRect(g.opaque, NULL, g.sharedSurface[slot], NULL, D3DTEXF_NONE);
    if (SUCCEEDED(hr))
        hr = g.fence->Issue(D3DISSUE_END);
    if (FAILED(hr)) {
        static int failures = 0;
        if (failures++ < 5)
            Log("VR: StretchRect into the shared texture failed 0x%08x", (unsigned)hr);
        return false;
    }
    LARGE_INTEGER frequency, start, now;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);
    HRESULT state;
    for (unsigned spins = 0; (state = g.fence->GetData(NULL, 0, D3DGETDATA_FLUSH)) == S_FALSE; spins++) {
        YieldProcessor();
        if ((spins & 255) == 255) {
            QueryPerformanceCounter(&now);
            if ((now.QuadPart - start.QuadPart) * 1000 > 200 * frequency.QuadPart) {
                static int timeouts = 0;
                if (timeouts++ < 5)
                    Log("VR: the GPU did not finish the copy within 200 ms");
                return false;
            }
        }
    }
    return state == S_OK;
}

IDirect3DSurface9* VrHudTarget(IDirect3DDevice9* device, UINT w, UINT h)
{
    if (!g.active || !g_deviceIsEx || (!g.hud && !g_cfg.vrHeadless && g_cfg.vrApi != kVrApiOpenXr) || !g_cfg.hudOverlay || !g.d3d11 || g.hudFailed)
        return NULL;
    if (!g.hud11[g.kRing - 1] || g.hudW != w || g.hudH != h) {
        for (int i = 0; i < g.kRing; i++) { // (re)create the ring for this size
            if (g.hud11[i])
                g.hud11[i]->Release();
            if (g.hudSurface[i])
                g.hudSurface[i]->Release();
            if (g.hud9[i])
                g.hud9[i]->Release();
            g.hud11[i] = NULL;
            g.hudSurface[i] = NULL;
            g.hud9[i] = NULL;
        }
        HRESULT hr = S_OK;
        for (int i = 0; i < g.kRing && SUCCEEDED(hr); i++)
            hr = MakeSharedTexture(device, w, h, &g.hud9[i], &g.hudSurface[i], &g.hud11[i]);
        if (FAILED(hr)) {
            Log("VR: HUD textures %ux%u: creating / opening the shared textures failed 0x%08x - the UI stays in the picture", w, h, (unsigned)hr);
            g.hudFailed = true;
            return NULL;
        }
        g.hudW = w;
        g.hudH = h;
        g.hudWriteSlot = 0;
        g.hudStamp = ~0ull;
        Log("VR: %d HUD textures %ux%u ready", g.kRing, w, h);
    }
    unsigned long long frame = ProbeFrameIndex();
    if (g.hudStamp != frame) { // first request of this frame: the next slot, empty
        g.hudStamp = frame;
        g.hudWriteSlot = (g.hudWriteSlot + 1) % g.kRing;
        ORIG(PFN_ColorFill, VT_ColorFill)(device, g.hudSurface[g.hudWriteSlot], NULL, 0x00000000);
    }
    g.hudRequested = true;
    return g.hudSurface[g.hudWriteSlot];
}

static float HalfToFloat(uint16_t h)
{
    uint32_t sign = (h >> 15) & 1, exponent = (h >> 10) & 31, mantissa = h & 1023, bits;
    if (exponent == 0)
        bits = mantissa ? 0 : (sign << 31); // (denormals flushed to zero)
    else if (exponent == 31)
        bits = (sign << 31) | 0x7F800000u | (mantissa << 13);
    else
        bits = (sign << 31) | ((exponent + 112) << 23) | (mantissa << 13);
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

// Save a render target (A8R8G8B8 / X8R8G8B8, or A16B16G16R16F tone-clamped) as SplitSecondVR_<name>_NN.bmp (at most 40 files per name).
void VrDumpSurface(IDirect3DDevice9* device, IDirect3DSurface9* surface, const char* name)
{
    static std::unordered_map<std::string, int> counts;
    int& count = counts[name];
    if (count >= 40 || !surface)
        return;
    D3DSURFACE_DESC desc;
    if (FAILED(surface->GetDesc(&desc)) || desc.MultiSampleType != D3DMULTISAMPLE_NONE)
        return;
    bool half = desc.Format == D3DFMT_A16B16G16R16F;
    if (!half && desc.Format != D3DFMT_A8R8G8B8 && desc.Format != D3DFMT_X8R8G8B8) {
        Log("VR: frame dump %s: format %d is not supported", name, (int)desc.Format);
        return;
    }
    IDirect3DSurface9* system = NULL;
    HRESULT hr = device->CreateOffscreenPlainSurface(desc.Width, desc.Height, desc.Format, D3DPOOL_SYSTEMMEM, &system, NULL);
    if (FAILED(hr)) {
        Log("VR: frame dump %s: CreateOffscreenPlainSurface failed 0x%08x", name, (unsigned)hr);
        return;
    }
    hr = device->GetRenderTargetData(surface, system);
    if (FAILED(hr))
        Log("VR: frame dump %s: GetRenderTargetData failed 0x%08x (%ux%u format %d)", name, (unsigned)hr, desc.Width, desc.Height, (int)desc.Format);
    D3DLOCKED_RECT lr;
    if (SUCCEEDED(hr) && SUCCEEDED(system->LockRect(&lr, NULL, D3DLOCK_READONLY))) {
        char path[MAX_PATH + 64];
        snprintf(path, sizeof(path), "%sSplitSecondVR_%s_%02d.bmp", g_modDir, name, ++count);
        FILE* f = fopen(path, "wb");
        if (f) {
            uint32_t pixelBytes = desc.Width * desc.Height * 4;
            uint8_t header[54] = {'B', 'M'};
            uint32_t fileSize = 54 + pixelBytes, offset = 54, infoSize = 40, planesBits = (32u << 16) | 1u;
            int32_t w = (int32_t)desc.Width, hh = -(int32_t)desc.Height; // top-down
            memcpy(header + 2, &fileSize, 4);
            memcpy(header + 10, &offset, 4);
            memcpy(header + 14, &infoSize, 4);
            memcpy(header + 18, &w, 4);
            memcpy(header + 22, &hh, 4);
            memcpy(header + 26, &planesBits, 4);
            memcpy(header + 34, &pixelBytes, 4);
            fwrite(header, 1, 54, f);
            std::vector<uint32_t> row(desc.Width);
            for (UINT y = 0; y < desc.Height; y++) {
                const BYTE* src = (const BYTE*)lr.pBits + (size_t)y * lr.Pitch;
                if (!half) {
                    fwrite(src, 1, (size_t)desc.Width * 4, f);
                    continue;
                }
                for (UINT x = 0; x < desc.Width; x++) {
                    const uint16_t* p = (const uint16_t*)(src + x * 8); // R, G, B, A
                    uint32_t c[3];
                    for (int k = 0; k < 3; k++) {
                        float v = HalfToFloat(p[k]);
                        v = v < 0 ? 0 : v > 1 ? 1 : v;
                        c[k] = (uint32_t)(sqrtf(v) * 255.0f + 0.5f); // (rough gamma, so dark parts show)
                    }
                    row[x] = 0xFF000000u | (c[0] << 16) | (c[1] << 8) | c[2];
                }
                fwrite(row.data(), 4, desc.Width, f);
            }
            fclose(f);
            Log("VR: frame dump written: %s (%ux%u, format %d)", path, desc.Width, desc.Height, (int)desc.Format);
        }
        system->UnlockRect();
    }
    system->Release();
}

bool VrDesktopSource(IDirect3DSurface9** surface, UINT* width, UINT* height, bool* stereo)
{
    if (!g.desktopSurface || !g.sharedW || !g.sharedH)
        return false;
    *surface = g.desktopSurface;
    *width = g.sharedW;
    *height = g.sharedH;
    *stereo = g.desktopStereo;
    return true;
}

void VrOnPresent(IDirect3DDevice9* device)
{
    g.desktopSurface = NULL;
    if (!g.active || !g_deviceIsEx)
        return;
    static bool recenterDown = false, dumpDown = false;
    bool rc = g_cfg.recenterKey && (GetAsyncKeyState(g_cfg.recenterKey) & 0x8000) != 0;
    if (rc && !recenterDown) {
        InterlockedExchange(&g.recenterRequest, 1);
        InterlockedExchange(&g.placeRequest, 1);
    }
    recenterDown = rc;
    { // Num+ / Num-: make the HUD panel 5 % bigger / smaller (width and height together) while playing; the log gives the HudWidth to put into the ini
        static bool plusDown = false, minusDown = false;
        bool plus = (GetAsyncKeyState(0x6B) & 0x8000) != 0, minus = (GetAsyncKeyState(0x6D) & 0x8000) != 0;
        if ((plus && !plusDown) || (minus && !minusDown)) {
            g_cfg.hudWidth *= plus ? 1.05 : 1.0 / 1.05;
            g.hudWidthDirty = true;
            Log("VR: HUD panel width now %.2f m (HudWidth=%.2f in the ini keeps it)", g_cfg.hudWidth, g_cfg.hudWidth);
        }
        plusDown = plus;
        minusDown = minus;
    }
    bool dump = g_cfg.dumpKey && (GetAsyncKeyState(g_cfg.dumpKey) & 0x8000) != 0;
    bool wantDump = dump && !dumpDown;
    dumpDown = dump;
    bool hudDrawn = g.hudRequested; // (this frame's UI pass went to the HUD texture)
    g.hudRequested = false;

    IDirect3DSurface9* backBuffer = NULL;
    if (FAILED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer)) || !backBuffer)
        return;
    D3DSURFACE_DESC desc;
    backBuffer->GetDesc(&desc);
    int slot = (g.writeSlot + 1) % g.kRing;
    bool copied = desc.MultiSampleType == D3DMULTISAMPLE_NONE && CopyToShared(device, backBuffer, desc, slot);
    backBuffer->Release();
    if (!copied)
        return;
    g.writeSlot = slot;
    if (wantDump) {
        Log("dump: frame index %llu", ProbeFrameIndex());
        VrDumpSurface(device, g.sharedSurface[slot], "frame");
        if (hudDrawn && g.hudSurface[g.hudWriteSlot])
            VrDumpSurface(device, g.hudSurface[g.hudWriteSlot], "hud");
    }
    bool stereoFrame = g_cfg.stereo && StereoLastFrameWasStereo();
    g.desktopSurface = g.sharedSurface[slot];
    g.desktopStereo = stereoFrame;
    // publish: the compositor thread resubmits the latest stereo picture every vsync (with the pose it was rendered for, so the
    // compositor reprojects a 30 fps picture to the headset's rate)
    EnterCriticalSection(&g.texLock);
    g.latestSlot = slot;
    g.latestStereo = stereoFrame ? 1 : 0;
    if (stereoFrame)
        g.latestPose = StereoRenderPose();
    g.latestTick = GetTickCount();
    g.latestSeq++;
    LeaveCriticalSection(&g.texLock);
    static bool wasStereo = false;
    if (stereoFrame != wasStereo) {
        wasStereo = stereoFrame;
        Log("VR: now showing %s", stereoFrame ? "the stereo scene" : "the flat picture on the virtual screen");
    }
    { // the overlays: told to the compositor thread, which makes the OpenVR calls
        EnterCriticalSection(&g.texLock);
        g.wantHudLock = g_cfg.hudLock == 1 || (g_cfg.hudLock == 2 && (StereoLetterboxActive() || CullTurnActive()));
        if (stereoFrame && hudDrawn && g.hud11[g.hudWriteSlot]) { // the UI of a stereo scene: a panel of its own
            if (g.ovHud)
                g.ovHud->Release();
            g.ovHud = g.hud11[g.hudWriteSlot];
            g.ovHud->AddRef();
            g.hudNew = true;
            g.hudSeq++;
            g.wantHud = true;
        } else
            g.wantHud = false;
        if (!stereoFrame && g.shared11[slot]) {
            if (g.ovScreen)
                g.ovScreen->Release();
            g.ovScreen = g.shared11[slot];
            g.ovScreen->AddRef();
            g.screenNew = true;
            g.wantScreen = true;
        } else
            g.wantScreen = false;
        LeaveCriticalSection(&g.texLock);
    }
    g.frames++;
}
