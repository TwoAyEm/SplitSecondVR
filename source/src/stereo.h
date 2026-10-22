// True stereo for the scenes the game renders itself (menus and races): every draw of the main camera is issued twice, once per eye, into
// the left and right half of the game's render target (a side-by-side picture), with the camera matrix of that draw rewritten for the eye.
//
// The game's vertex shaders get one 4x4 per draw in c33-c36, `TransViewProj`: the object's world x view x projection, as four registers
// that are the rows r0..r3 of a column-vector transform (clip = M * p).  The projection is the game camera's
//     P = [a 0 0 0; 0 b 0 0; 0 0 1 -delta; 0 0 1 0]    (z_clip = z_view - delta, w = z_view; delta is 1 for the world, about 0.25 for other parts
//                                                      of the scene and -0.25 for sky-like draws; read from every draw as r3.w - r2.w)
// with a, b = the x and y scales.  a and b are recovered from every draw as |r0.xyz| / |r3.xyz| and |r1.xyz| / |r3.xyz| (the object's scale
// cancels out).  For eye e with view-space delta C (camera -> eye) and the eye's projection P_e into its half of the picture,
//     M' = P_e * C * V,   V = [r0 / a; r1 / b; r3; (0 0 0 1)]  (the view-space point of the object point: x = clip.x / a, y = clip.y / b, z = clip.w, 1)
// (the same as P_e * C * inverse(P) * M, but also valid for a depth offset of 0 and independent of the shape of r2); it is built per draw: two 4x4 products per eye.
#pragma once
#include "common.h"
#include "openvr_wrapper.h"

// Stereo rendering is switched on ([VR] Stereo=1) and the session / test mode can give eye geometry.
bool StereoEnabled();
// A draw call of the game: untouched, or once per eye.
HRESULT StereoRunDraw(IDirect3DDevice9* device, const DrawCall& draw);
// The game's UI pass (Scaleform: menus, text, HUD) is drawn into the finished picture as a 2D layer; in a stereo frame it would span both eyes.
// These hooks (after the game's SetRenderTarget / SetDepthStencilSurface, and for GetRenderTarget) send that pass to the HUD texture instead
// (transparent background, premultiplied alpha), which the VR runtime shows as a sharp panel in front of the player.
void StereoAfterSetRenderTarget(IDirect3DDevice9* device, DWORD index);
void StereoAfterSetDepthStencil(IDirect3DDevice9* device);
HRESULT StereoGetRenderTarget(IDirect3DDevice9* device, DWORD index, IDirect3DSurface9** out);
// A render state the game sets, as it should reach the device: the UI pass also writes alpha (the HUD texture's coverage).
DWORD StereoFilterRenderState(D3DRENDERSTATETYPE state, DWORD value);
// Frame boundary (before the real Present): hot keys for the debug dumps; counts reset.
void StereoOnPresent(IDirect3DDevice9* device);
// The projection scales (a, b) of the last main-camera draw (0 before the first one).
void StereoLastMainProjection(double* a, double* b);
// True when the frame just finished was drawn in stereo (enough duplicated draws).
bool StereoLastFrameWasStereo();
// The game's cinematic bars or a fade were up in the last frame (the HUD panel locks to the head then, see [VR] HudLock)
bool StereoLetterboxActive();
// The scene was taken for a race (see StereoOnPresent)
bool StereoIsRace();
// The size of the main (G-buffer) render targets, 0 x 0 before the first stereo scene.
void StereoMainSize(unsigned* w, unsigned* h);
// The game's 2D layer is being drawn into the HUD texture right now (research hooks)
bool StereoUiActive();
void StereoReleaseDeviceResources();
// The head pose (seated tracking space) the last stereo frame was rendered with: submitted with the picture so the compositor can reproject it.
HmdMatrix34_t StereoRenderPose();
