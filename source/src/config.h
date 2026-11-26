// SplitSecondVR.ini settings.  Every key has a default; the shipped ini only carries Enabled, Stereo, MotionBlur, Api and Use60Fps.
#pragma once
#include "common.h"

// What g_cfg.vrApi is for [VR] Api=openvr / openxr
const int kVrApiOpenVr = 0, kVrApiOpenXr = 1;

struct Config {
    // The settings of the shipped ini ([General] Enabled, [VR] Stereo, [VR] MotionBlur, [Render] Use60Fps)
    int enabled = 1;     // 0 = the proxy does nothing at all (the game runs as it is)
    int stereo = 1;      // the VR mod as a whole: stereo scenes, the SteamVR session, the shared-texture device and the wider culling; 0 = the plain game
    int use60Fps = 1;    // 60 fps: the game's engine keeps its original 60 simulation steps a second (see fps_mode.h); 0 = the game's own 30 fps

    // Advanced settings (ini keys that are documented in README.md but left out of the shipped ini)
    int log = 0;         // [General] SplitSecondVR.log
    // [VR]
    int vrApi = kVrApiOpenVr;                        // Api: how the headset is reached: openvr (SteamVR, the default) or openxr (the system's active OpenXR runtime; vr_runtime.cpp, openxr_runtime.cpp)
    char openxrRuntime[MAX_PATH] = "";               // OpenXRRuntime: the .json of the OpenXR runtime to use instead of the system's active one (empty = the system's); only with Api=openxr
    int desktopView = 0;                             // DesktopView: what the window on the desktop shows while the headset runs: 0 = off (a small window with "Playing in VR"), 1 = left eye, 2 = right eye, 3 = both (the last three borderless over the monitor); desktop_view.cpp
    int upscale = 0;                                 // Upscale: 1 = the game renders at its resolution and the headset gets a larger picture, made on the Direct3D 11 side (upscale_d3d11.cpp)
    double upscaleFactor = 1.5;                      // UpscaleFactor: the headset picture is this many times as wide and high as the game's (1 to 4)
    double upscaleSharpness = 0.75;                  // UpscaleSharpness: 0 = no sharpening after the upscale, 1 = the strongest
    double ipd = 0.064;                             // eye separation (metres) when there is no headset to ask (Headless=1)
    int vrHeadless = 0;                              // test mode without a headset: shared texture and frame dump only
    double fakeHeadSweep = 0;                        // test (headless only): the fake head turns by this many degrees per second
    double fakeHeadYaw = 0, fakeHeadPitch = 0;       // test (headless only): a head turned by this many degrees, to test the culling
    double screenWidth = 3.6, screenDistance = 3.0, screenHeight = 0.0; // the virtual screen: width, distance and height relative to the eyes, metres
    int hudOverlay = 1;                              // stereo frames: the game's UI (menus, text, HUD) goes to its own sharp panel in front of you instead of being drawn across both eyes
    double hudWidth = 8.64, hudDistance = 6.0, hudHeight = 0.0, hudCurve = 0.0; // that panel: width, distance, height relative to the eyes (metres), curvature 0..1
    int hudLock = 2;                                 // the HUD panel: 0 = fixed to the scene axis (labels over cars line up), 1 = locked to the head, 2 = locked to the head while the game's bars / fades are up (cinematics, pause, tutorials)
    double menuPullBack = 3.0, menuLift = 0.4;       // menu scenes: the viewer is moved back along the game camera's view axis / up by this many metres
    double racePullBack = 0.0;                       // races: the viewer is moved back along the game camera's view axis by this many metres
    int sceneKind = 0;                               // 0 = tell menus from races automatically, 1 = always a menu, 2 = always a race
    int cullWiden = 2;                               // widen the game camera's culling frustum to the headset's field of view (cull_hook.cpp): 2 = races only, 1 = everywhere, 0 = off; forced off without Stereo
    double cullMargin = 0.3;                         // ... plus this much (tangent of the angle) on every side, for head turns between two frames
    int cullToggleKey = 0x60;                        // Num0: switch the wider culling off / on while playing (to compare)
    int cullWidenExtra = 1;                          // the widening also reaches the other camera objects (the ones the draws and the culling use)
    double cullPredict = 1.0;                        // the camera turn looks this many frames ahead along the head's last turn (the game builds its camera ~15 ms after the pose is taken and shows it ~40 ms later)
    int cullTurnNode = 2;                            // the head turn goes into the game's own camera object (the one its camera controller fills), before the copies the scene is built from are made
    int cullTurnExtra = 1;                           // the camera turn also reaches the other camera objects that hold the main camera's view (the draws read those; found by a memory scan at a race's start)
    int cullTurn = 1;                                // races: the game's camera is turned to the head's orientation (its view matrix, at BuildProjection), so its culling, cascades and
                                                     // draws cover what the headset sees in every direction, also behind you; the eye matrices then only add the small difference to the pose
    int cullHeadAware = 1;                           // the widened frustum follows the head: it is fitted around where the headset looks now (0 = as wide as the headset's field of view plus CullMargin, around the game camera's axis)
    double cullMarginDeg = 12.0;                     // head-aware fit: plus this many degrees on every side (the head moves between two frames)
    int motionBlur = 1;                              // 0 = the game's camera motion blur (drawn at High quality and up) is replaced by a plain copy, 1 (default) = drawn per eye (the game's own, with one camera for both eyes, is wrong in both; Stereo=0 leaves it alone)
    double motionBlurStrength = 0.5;                 // MotionBlur=1: scale of the per-eye blur (1 = the game's)
    int vignette = 1;                                // the colour grading pass's vignette: 1 = per eye (centred in each eye), 0 = none, 2 = as the game draws it (centred on the seam)
    int lensFlare = 1;                               // lens flares: 1 = per eye (sources and ghosts from each eye's own view), 0 = as the game draws it (wrong in both eyes)
    int eyeLights = 1;                               // the deferred local lights (light volumes + position lookup from depth) are drawn per eye with the eye's own matrices
    int eyeRays = 1;                                 // the full-screen passes that find positions / view directions from depth with the game camera's corner rays get each eye's own rays
    int eyeCameraPos = 3;                            // bit 0: every duplicated draw gets each eye's world position as WorldCameraPos; bit 1: the floor reflection gets the eye's reflected position too
    double bumperMeterHeight = -17.0;                // bumper / bonnet view: the power-play meter goes onto the HUD panel, its centre at this elevation (degrees, negative = below the line of sight)
    double bumperMeterScale = 1.0;                   // ... this many times as wide as the game makes it (0.75 of HudDistance)
    int fpsCounter = 0;                              // 1 = a small frame rate gauge (the figure and a graph, locked to your head) is painted into both eyes of the stereo frames (fps_counter.cpp)
    int fpsKey = 0x77;                               // F8: gauge on / off while playing
    int recenterKey = 0x78;                          // F9: recenter (SteamVR's seated zero pose) and put the screen in front of you
    int dumpKey = 0x65;                              // Num5: save the picture handed to SteamVR as SplitSecondVR_frame_NN.bmp
    // [Render]
    int customWidth = 0, customHeight = 0; // Resolution: the extra display mode offered to the game, and when written in the ini the resolution it starts with (with Stereo: 2880x1620 unless set; 0 = off)
    bool customExplicit = false;           // [Render] Resolution=WIDTHxHEIGHT is written in the ini: that size is also the one the game starts with (window_spoof.cpp, ApplyIniResolution)
    int forceNoVsync = 0;                  // 1 = present without V-Sync (with Stereo: on unless set)
    int startAtSavedSize = 0;              // 1 = answer the game's window-size queries with its saved video mode (window_spoof.cpp)
    int startWidth = 0, startHeight = 0;
    int fitDesktopWindow = 0; // 1 = never make the game's window bigger than its monitor's work area
    int sharedTransport = 0;  // the game gets a Direct3D 9Ex device (managed pool becomes default pool); follows Stereo, no ini key

    // Fixed values (no ini key): what the earlier settings were left at
    static constexpr int deviceHooks = 1;        // patch the IDirect3DDevice9 vtable
    static constexpr int fileHooks = 1;          // patch kernel32 CreateFile and binkw32 BinkOpen imports (file and movie log)
    static constexpr int windowHooks = 1;        // patch user32 window imports
    static constexpr int hookCreateFile = 1, hookLoadLibrary = 1, hookBink = 1; // which imports fileHooks patches (kernel32 CreateFile*, kernel32 LoadLibrary*, binkw32 BinkOpen/Close)
    static constexpr int createFilePassThrough = 0;
    static constexpr int createFileInExe = 0;    // 1 would also patch CreateFile in the game's executable: this crashes the game (SecuROM checks it)
    static constexpr int passive = 0;
    static constexpr int capture = 1;            // Num8 writes frame captures, Num9 the shader summary (probe.cpp)
    static constexpr int captureFrames = 2;
    static constexpr int keyCapture = 0x68;      // Num8
    static constexpr int keyShaderDump = 0x69;   // Num9
    static constexpr int dumpKey2 = 0x66;        // Num6: save the G-buffer and HDR render targets (stereo debugging)
    static constexpr int letterbox = 1;          // the game's cinematic black bars (in its 2D layer) are drawn as head-locked bars in both eyes instead
    static constexpr double letterboxStrength = 1.0; // 1 = the bars crop each eye's view to the game's cinematic aspect (about 2.39:1)
    static constexpr int letterboxSides = 1;     // side bars too: the window is as wide as the HUD panel
    static constexpr double letterboxSideScale = 1.0; // the window's width relative to the HUD panel's
    static constexpr int fades = 1;              // the game's black fades dim both eyes instead of the HUD panel
    static constexpr int menuHeadMove = 0;       // menu scenes: 1 = leaning / moving your head moves the view (parallax), 0 = only turning does
    static constexpr int menuSoftParticles = 0;  // menu scenes: 1 = the game's depth fade of its cloud sprites (carves a dark logo-shaped hole into the title mist), 0 = no fade
    static constexpr int menuReflections = 2;    // menu scenes: 0 = none, 1 = as the game draws it (smeared fans in stereo), 2 = drawn per eye
    static constexpr double menuCloudBias = 0.5; // menu scenes: depth bias that pushes the cloud / smoke sprites behind the cards
};

extern Config g_cfg;
// Read SplitSecondVR.ini from the mod folder; keys that are missing keep their defaults.
void LoadConfig();
