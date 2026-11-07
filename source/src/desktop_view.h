// [VR] DesktopView: what the window on the desktop shows while the headset is running (NOTES.md section 7aa).  The game's picture goes to the headset;
// the window is only a mirror, and it is the window the keyboard and the gamepad belong to, so it has to exist.
//   off    a normal small window with "Playing in VR" and the game's icon (desktop_message.cpp; the game's own Present is skipped between two updates)
//   left / right   a borderless window over the whole monitor showing that eye's view (a crop of the shared picture, the shape of the monitor)
//   both   the same, showing both eyes side by side (the whole picture, with black bars where the monitor's shape needs them)
// All of it needs a windowed device that can Present a piece of its back buffer: the game is made windowed (never exclusive full screen) with the COPY swap
// effect and one back buffer.  Menus and loading screens, which the headset shows on the virtual screen, are shown whole in the eye modes.
#pragma once
#include "common.h"

// The ini values of g_cfg.desktopView
const int kDesktopViewOff = 0, kDesktopViewLeft = 1, kDesktopViewRight = 2, kDesktopViewBoth = 3;

// Is the mod running the game for a headset (Stereo on, the Ex device): the device is windowed and the window is shaped by this module.
bool DesktopViewManaged();
// CreateDevice / Reset parameters: windowed, COPY swap effect, one back buffer (when not multisampled).
void DesktopViewAdjustParams(D3DPRESENT_PARAMETERS* pp);
// The device exists (or was reset): its focus window is the one this module shapes, and the game is told its window is the size it asked for.
void DesktopViewDeviceReady(IDirect3DDevice9* device);
// Called from the Present hook after the headset has its copy: skip = do not Present at all this time; useRect = Present only `source` (a piece in the top-left corner).
void DesktopViewBeforePresent(IDirect3DDevice9* device, RECT* source, bool* useRect, bool* skip);
// The driver turned a source rectangle down: the whole back buffer is presented from now on.
void DesktopViewRectFailed();
// The game's window procedure sees a size / position change of its window: keep it the shape this module wants (only once the headset runs).
void DesktopViewConstrain(HWND window, WINDOWPOS* pos);
// The window the game is told is the foreground one while the headset runs (so it keeps reading its game controller); NULL when the game is not to be told.
HWND DesktopViewInputWindow();
// The user pressed the minimise button of the window (a minimise the game asks for itself is undone while the headset runs).
void DesktopViewNoteUserMinimize();
// The back buffer's surfaces made for the window are the device's: released before every Reset.
void DesktopViewReleaseResources();
