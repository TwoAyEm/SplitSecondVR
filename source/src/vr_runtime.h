// OpenVR / SteamVR session - or, with [VR] Api=openxr, an OpenXR one (OpenXrLoop here, the runtime calls in openxr_runtime.cpp: the stereo scene is a
// projection layer, the virtual screen and the HUD panel are quad layers, recentring is a reference pose kept in this file).
//
// Milestone M1 (this file): the game's finished picture on a virtual screen in front of the player.  Three parties are involved:
//   * the compositor thread (VrThread) owns the OpenVR session: it starts it, then loops on WaitGetPoses and submits a dark scene
//     layer, so SteamVR sees a running application at the headset's rate whatever the game is doing (intro movies, level loads that
//     block the game thread for seconds, a 30 fps game).  It also publishes the head pose and places the virtual screen.
//   * the game thread (VrOnPresent, called from the Present hook) copies the back buffer into a texture shared with Direct3D 11
//     (needs the Direct3D 9Ex device: SharedTransport=1) and hands it to the screen overlay.  No CPU copy of the picture.
//   * hot keys (recenter, frame dump) are polled in VrOnPresent.
// The stereo renderer of the later phases submits per-eye textures from the same shared texture (TextureWithPose, so the compositor
// reprojects a 30 fps game picture to the headset's rate).
#pragma once
#include "common.h"
#include "openvr_wrapper.h"

struct VrPose {
    bool valid = false;
    HmdMatrix34_t head;        // tracking space (seated), as the runtime gives it
    unsigned long long frame = 0;
};

// Start the session on its own thread (once the game has its device).  Safe to call repeatedly.
void VrStart(IDirect3DDevice9* device);
// Per frame, from the Present hook before the real Present: finished picture -> virtual screen.
void VrOnPresent(IDirect3DDevice9* device);
// The device is being reset or lost: drop the shared resources (they are rebuilt on the next frame).
void VrReleaseDeviceResources();
// True once the OpenVR session is up.
bool VrIsActive();
// The surface this frame's UI pass is rendered into (w x h, A8R8G8B8, cleared to transparent on the first request of a frame; a texture shared
// with Direct3D 11 like the picture's).  VrOnPresent shows it as the HUD panel.  NULL when VR cannot take it (no session, no Ex device ...).
IDirect3DSurface9* VrHudTarget(IDirect3DDevice9* device, UINT w, UINT h);
// The copy of this frame's finished picture that went to the headset (a shared surface of the game's device: read it, do not write it), valid until the next
// VrOnPresent; `stereo` says whether it is a side-by-side picture of a stereo scene.  False when this frame has no copy (no session, or the copy failed).
bool VrDesktopSource(IDirect3DSurface9** surface, UINT* width, UINT* height, bool* stereo);
// Latest head pose from the compositor thread.
VrPose VrGetPose();

// Per-eye geometry from the headset (or fixed Index-like values when there is no headset: [VR] Headless=1).
struct VrEyeInfo {
    bool valid = false;
    double left = -1, right = 1, up = 1, down = 1; // tangents of the half angles of the eye's view, y up
    double eyeToHead[3][4];                        // eye -> head transform, right-handed (OpenVR), 3x4
};
VrEyeInfo VrGetEyeInfo(int eye);

// Save a render target as a .bmp in the mod folder (debug aid): A8R8G8B8 / X8R8G8B8 or A16B16G16R16F.
void VrDumpSurface(IDirect3DDevice9* device, IDirect3DSurface9* surface, const char* name);
