// Frame timing probe (Num7 in game, or [Test]-free: only the key): GPU time per rendering phase from Direct3D 9 timestamp queries, and the CPU time of the draw path split into what the proxy
// adds (classification, constants, duplicated draws) and the real draw calls (the driver), summarised in SplitSecondVR.log once a second (needs Log=1).  A branch per draw while it is off.
#pragma once
#include "common.h"

enum PerfPhase {
    PH_OTHER,    // shadow maps, cube maps, small or oddly shaped targets, the back buffer
    PH_GBUFFER,  // the geometry pass into the main-sized G-buffer (the stereo-duplicated pass)
    PH_LIGHTS,   // deferred lights: light volumes and full-screen passes that read the depth
    PH_MAIN,     // other draws into main-sized targets (sky, particles, tone mapping, composite)
    PH_REDUCED,  // draws into half / quarter size targets (reflection, glow, bloom chain)
    PH_UI,       // the game's 2D layer, diverted into the HUD texture
    PH_MOD,      // the proxy's own work at Present: bars and fades, HUD composition, the copy of the picture for SteamVR
    PH_COUNT
};

extern bool g_perfActive;

// Before / after every draw call the game makes (device_hooks.cpp).  `driverTicks` accumulates the real draw calls.
void PerfDrawBegin(IDirect3DDevice9* device);
void PerfDrawEnd(unsigned realCalls);
long long PerfNow();
void PerfAddDriver(long long ticks);
// From the Present hook: toggles on the key, closes the frame being recorded, collects finished ones and writes the once-a-second summary.
void PerfOnPresent(IDirect3DDevice9* device);
// First thing in the Present hook: everything the GPU does from here to the end of the frame is the proxy's (PH_MOD).
void PerfPresentStart(IDirect3DDevice9* device);
void PerfAddPresent(long long ticks);
void ReleasePerf();
