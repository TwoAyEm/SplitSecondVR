// 60 fps for the game, without patching its code.  The game's engine runs 60 simulation steps a second of 1/60 s (two steps per 1/30 s frame); the limiter hands the number of steps of a frame to the current game state.
// Use60Fps halves the three frame-time constants (data) so the limiter works in 1/60 s frames, and halves the step count it hands over (a stub in the +0x14 slot of the eight game-state vtables: no code byte changes, no
// debug register), so the engine keeps its original 60 steps a second of 1/60 s and every step-based timer, animation and physics step behaves as at 30 fps.  The community "60 fps patch" instead halves the step
// length too (120 steps a second): twice the simulation work, and step-counted animations (a gate) ran twice as fast.  [Render] Use60Fps: 1 = on (the default), 0 = the game's own 30 fps.
#pragma once
#include "common.h"

// Every frame from the Present hook: writes the constants and the stubs once, checks that the stubs are called, logs the step counts every 10 s.
void FpsModePresent();
