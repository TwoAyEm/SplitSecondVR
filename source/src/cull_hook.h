// Wider culling: the game culls with its own camera, whose field of view (20-73 degrees vertical in races, 50-60 in the menus) is far narrower than the headset's (about
// 110 x 105 degrees per eye), so everything outside it - above and below the road, the sides in a head turn - is never drawn.
//
// The game keeps its camera's frustum as two floats at the start of the camera object, the width and height of the view plane at distance 1 (2*tan(half angle)),
// and builds its projection matrix from them in a function at exe+0x10AAF0 (found with a hardware write watch on the matrix, camera_scan.cpp):
//     BuildProjection(ecx = camera, [esp+4] = out matrix):  a = 2 / width, b = 2 / height, ...
// An execution breakpoint on that function (debugregs.cpp - no code is patched, the copy protection does not see it) widens the two floats of the main camera to
// the headset's field of view before every build, so the game's culling, its object matrices and its cascades all use the wide frustum.  The stereo remap takes the
// projection scales from every draw's matrix, so it follows without further ado.
//
// Which camera object is the main one: the frame's builds are recorded (object, destination matrix); at Present the one whose matrix holds the projection scales the
// frame's main-camera draws used (a, b) is the main camera.
#pragma once
#include "common.h"

// Every frame from the Present hook with the projection scales (a, b) of the last main-camera draw (0 when none): installs the breakpoint once, finds the main camera.
void CullHookOnPresent(double drawA, double drawB);

// The game's main camera was turned to the head's orientation for this frame (CullTurn): its view matrix now includes the rotation R (3x3, columns = the head's axes in the game
// camera's space, as the stereo code's head matrix has them); the eye matrices have to use the head relative to it.  False: the camera is as the game made it.
bool CullTurnRotation(double r[3][3]);

// The game's camera followed the head in the last frame (the 2D layer then was computed for the turned camera: the HUD panel locks to the head, see [VR] HudLock).
bool CullTurnActive();

// A race camera was built or copied during this frame with the mod's near plane (0.2 m) in place of the game's 1 m: that value; else 0.  (The stereo code tells races by the near plane of their draws.)
double CullNearReplaced();
