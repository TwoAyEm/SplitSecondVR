// Extra display mode for the game's resolution list, and the IDirect3D9 hooks.
#pragma once
#include "common.h"

// Make a request for the custom resolution windowed when the monitor has no such mode; V-Sync off when asked.
void AdjustPresentParams(D3DPRESENT_PARAMETERS* pp);
// Patch the IDirect3D9 vtable: extra display mode, format-check log, CreateDevice.
void HookDirect3D(IDirect3D9* d3d);
