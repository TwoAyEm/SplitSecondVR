// Freeze diagnostics: the game thread presents a frame every 33 ms (30 fps cap); level loads take a few seconds, a hang does not end.  When no Present has happened
// for 4 s (and again after 15 s) every thread of the process is stopped for a moment and its instruction pointer and a rough call stack (the words on the stack that
// point into a module) are written to the log, so a freeze can be traced without a debugger.
#pragma once
#include "common.h"

// Call from the Present hook on every frame (cheap): records the time and the game thread, starts the watchdog thread on the first call.
void WatchdogPresent();
