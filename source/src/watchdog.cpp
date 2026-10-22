// Freeze diagnostics.  See watchdog.h.
#include "watchdog.h"
#include "core.h"

namespace {

volatile LONG g_lastTick = 0;
volatile LONG g_gameThread = 0;
volatile LONG g_started = 0;

const char* Where(uintptr_t address, char* buf, size_t size)
{
    HMODULE module = NULL;
    char path[MAX_PATH];
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)address, &module) && module &&
        GetModuleFileNameA(module, path, sizeof(path))) {
        const char* slash = strrchr(path, '\\');
        snprintf(buf, size, "%s+0x%lx", slash ? slash + 1 : path, (unsigned long)(address - (uintptr_t)module));
    } else
        snprintf(buf, size, "%p", (void*)address);
    return buf;
}

void ReportThread(DWORD tid, bool isGame)
{
    HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, tid);
    if (!t)
        return;
    if (SuspendThread(t) != (DWORD)-1) {
        CONTEXT c;
        memset(&c, 0, sizeof(c));
        c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        if (GetThreadContext(t, &c)) {
            uintptr_t stack[160];
            memset(stack, 0, sizeof(stack));
            SIZE_T got = 0;
            ReadProcessMemory(GetCurrentProcess(), (LPCVOID)(uintptr_t)c.Esp, stack, sizeof(stack), &got);
            char w[MAX_PATH + 40], line[2048];
            int n = snprintf(line, sizeof(line), "   thread %lu%s: eip %s | stack:", (unsigned long)tid, isGame ? " (GAME)" : "", Where(c.Eip, w, sizeof(w)));
            int shown = 0;
            for (size_t i = 0; i < got / sizeof(uintptr_t) && shown < (isGame ? 14 : 5) && n < (int)sizeof(line) - 120; i++) {
                HMODULE m = NULL;
                if (stack[i] > 0x10000 && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)stack[i], &m) && m) {
                    n += snprintf(line + n, sizeof(line) - n, " %s", Where(stack[i], w, sizeof(w)));
                    shown++;
                }
            }
            ResumeThread(t);
            Log("%s", line);
        } else
            ResumeThread(t);
    }
    CloseHandle(t);
}

void Report(DWORD seconds)
{
    Log("WATCHDOG: no Present for %lu s - positions of the threads (a long level load looks like this too; a hang does not end):", (unsigned long)seconds);
    DWORD me = GetCurrentThreadId(), pid = GetCurrentProcessId(), game = (DWORD)g_gameThread;
    ReportThread(game, true);
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return;
    THREADENTRY32 te;
    te.dwSize = sizeof(te);
    unsigned count = 0;
    for (BOOL ok = Thread32First(snap, &te); ok && count < 80; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == me || te.th32ThreadID == game)
            continue;
        ReportThread(te.th32ThreadID, false);
        count++;
    }
    CloseHandle(snap);
}

DWORD WINAPI WatchdogThread(LPVOID)
{
    bool first = false, second = false;
    for (;;) {
        Sleep(1000);
        LONG last = g_lastTick;
        if (!last)
            continue;
        DWORD idle = GetTickCount() - (DWORD)last;
        if (idle < 3000) {
            first = second = false;
            continue;
        }
        if (idle >= 4000 && !first) {
            first = true;
            Report(idle / 1000);
        } else if (idle >= 15000 && !second) {
            second = true;
            Report(idle / 1000);
        }
    }
    return 0;
}

} // namespace

void WatchdogPresent()
{
    g_lastTick = (LONG)GetTickCount();
    g_gameThread = (LONG)GetCurrentThreadId();
    if (!InterlockedExchange(&g_started, 1))
        CreateThread(NULL, 0, WatchdogThread, NULL, 0, NULL);
}
