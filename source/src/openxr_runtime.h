// OpenXR session ([VR] Api=openxr): the other half of vr_runtime.cpp.  It does what the OpenVR calls do there - start the runtime, give the head pose
// once per frame, take the pictures - and nothing else; vr_runtime.cpp keeps the game side (shared textures, the recentre reference, where the panels sit).
// This header has no OpenXR types so that only openxr_runtime.cpp needs the OpenXR headers.
//
// How the pieces map: the stereo scene (the side-by-side picture) is one projection layer, the virtual screen for flat pictures and the HUD panel are
// quad layers.  Every layer's picture is copied on the GPU into an OpenXR swapchain (one swapchain per channel), and only when it is new: a layer that
// is submitted again without a copy shows the swapchain's last released image, so a 60 fps game costs nothing extra on a 90 Hz headset.
#pragma once
#include "common.h"

struct XrPoseResult {
    float head[3][4];   // the head in the runtime's local (seated) space, OpenVR's layout: [R | t], column vectors, right-handed, -Z forward
    bool recenter;      // the runtime moved its local space (its own recentre): the reference pose of the mod is void
    bool coverChanged;  // the dashboard / a system menu came or went: the head pose is unreliable for a moment
};

enum { kXrChannelPicture = 0, kXrChannelHud = 1, kXrChannels = 2 };

struct XrLayerDesc {
    bool scene;            // true: a projection layer from the side-by-side picture (left half = left eye); false: a quad
    int channel;           // which swapchain the picture goes through
    ID3D11Texture2D* texture; // the picture (copied when copy is set); may be NULL when copy is not set
    bool copy;             // the picture is new: copy it into the swapchain first
    UINT width, height;    // the picture's size in pixels
    float pose[3][4];      // scene: the head pose the picture was rendered for (local space); quad: the quad's centre (the quad faces +Z), in the local space or, if headLocked, the head's
    bool headLocked;       // quad: pose is relative to the head
    double widthMetres;    // quad: its width (the height follows the picture's aspect)
    bool alpha;            // quad: the picture has premultiplied alpha
};

// Load openxr_loader.dll, create the instance, session and spaces, make the Direct3D 11 device the runtime wants and read the field of view.
// tangents: per eye left, right, up, down (tan of the half angles, left and down negative like angles); eyeToHead: per eye the pose in OpenVR's layout.
// Returns 1 = running, 0 = not yet (the runtime has no headset yet: try again later), -1 = never (no runtime / not usable); the reason is in the log.
int XrRuntimeInit(int attempt, float tangents[2][4], float eyeToHead[2][3][4], ID3D11Device** device, ID3D11DeviceContext** context);
// The runtime's own render size per eye (recommendedImageRect), as read by XrRuntimeInit; 0 x 0 before.
void XrRuntimeRecommendedSize(UINT* width, UINT* height);
// Once per frame, after the previous frame was ended: handle the runtime's events, wait for the next frame, begin it and locate the head.
// False: no usable pose this frame (the frame, when begun, is ended by XrRuntimeEndFrame).
bool XrRuntimeNextPose(XrPoseResult* result);
// End the frame XrRuntimeNextPose began with these layers (bottom first).  count 0 = an empty frame.  Safe to call when no frame is open.
// Returns a mask (1 << channel) of the channels whose swapchain holds the layer's picture now (so a layer with copy not set can be submitted
// again); a layer that could not be made is left out of the frame.
unsigned XrRuntimeEndFrame(const XrLayerDesc* layers, int count);
// The session's state as a word ("synchronized", "visible", "focused", ...), for logs.
const char* XrRuntimeSessionState();
