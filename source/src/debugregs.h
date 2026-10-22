// Hardware breakpoints as hooks.  The game's code is protected (SecuROM): patching its bytes, or the CreateFile imports, makes it crash.  The x86 debug registers
// change nothing in memory: an execution breakpoint on a function's first instruction gives a callback with the thread's registers (and the stack) before the
// function runs, a write breakpoint gives one right after the game wrote a value; both can change registers and memory, then the thread goes on.
// (Found out by trying: the game does not mind; 69 threads armed, no complaint from the protection.)
#pragma once
#include "common.h"

enum DrKind { DR_EXEC = 0, DR_WRITE = 1, DR_READWRITE = 2 };
// Called on the thread that hit the breakpoint, from a vectored exception handler: keep it short.  `slot` is the debug register (0..3).
typedef void (*DrCallback)(CONTEXT* context, int slot);

// Arm debug register `slot` for `address` (4 bytes for DR_WRITE) in every thread of the process, now.  Returns false if the slot is taken.
bool DrInstall(int slot, uintptr_t address, DrKind kind, DrCallback callback);
// Change where slot `slot` points in the calling thread only (inside a callback, to follow an object that moved).
void DrRetarget(CONTEXT* context, int slot, uintptr_t address);
// Safe memory access to this process (never faults).
bool DrReadMemory(uintptr_t address, void* out, size_t bytes);
bool DrWriteMemory(uintptr_t address, const void* data, size_t bytes);
