// Import-table hooks in the game's modules: file opens (what is loaded when: movies, level archives, saved settings), Bink movie opens,
// and DLL loads.  Import slots are patched in place; nothing is written into the game's code.
#pragma once
#include "common.h"

// Patch the kernel32 / binkw32 imports of every loaded module (safe to repeat; the game's protection may rewrite its imports late).
void InstallImportHooks(const char* why);
// Enabled=0: undo the game's copy protection's LoadLibrary hook in the other modules' import tables (see the .cpp) on a small background thread; starts once.
void StartLoadLibraryBypass();
// Called once per frame: repeats the patching at a few fixed frames.
void ImportHooksPoll();
