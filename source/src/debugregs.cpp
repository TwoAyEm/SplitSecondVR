// Hardware breakpoints as hooks.  See debugregs.h.
#include "debugregs.h"
#include "core.h"

namespace {

struct Slot {
    bool used = false;
    uintptr_t address = 0;
    DrKind kind = DR_EXEC;
    DrCallback callback = NULL;
} g_slots[4];
bool g_handlerAdded = false;

DWORD Dr7Bits(int slot, DrKind kind)
{
    DWORD enable = 1u << (slot * 2);                         // local enable
    DWORD rw = kind == DR_WRITE ? 1u : kind == DR_READWRITE ? 3u : 0u; // 00 = execute, 01 = write, 11 = read or write
    DWORD len = kind == DR_EXEC ? 0u : 3u;                             // 11 = 4 bytes (00 for execute)
    return enable | (rw << (16 + slot * 4)) | (len << (18 + slot * 4));
}
DWORD Dr7Mask(int slot)
{
    return (3u << (slot * 2)) | (0xFu << (16 + slot * 4));
}

LONG CALLBACK Handler(EXCEPTION_POINTERS* ep)
{
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP)
        return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* c = ep->ContextRecord;
    bool handled = false;
    for (int i = 0; i < 4; i++) {
        if ((c->Dr6 & (1u << i)) && g_slots[i].used) {
            handled = true;
            if (g_slots[i].kind == DR_EXEC)
                c->EFlags |= 0x10000; // resume flag: the instruction itself runs this time, without trapping again
            if (g_slots[i].callback)
                g_slots[i].callback(c, i);
        }
    }
    if (!handled)
        return EXCEPTION_CONTINUE_SEARCH;
    c->Dr6 = 0;
    return EXCEPTION_CONTINUE_EXECUTION;
}

void Apply(HANDLE thread, int slot, uintptr_t address, DrKind kind, bool self)
{
    CONTEXT c;
    memset(&c, 0, sizeof(c));
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (!GetThreadContext(thread, &c))
        return;
    switch (slot) {
        case 0: c.Dr0 = (DWORD)address; break;
        case 1: c.Dr1 = (DWORD)address; break;
        case 2: c.Dr2 = (DWORD)address; break;
        default: c.Dr3 = (DWORD)address; break;
    }
    c.Dr7 = (c.Dr7 & ~Dr7Mask(slot)) | Dr7Bits(slot, kind);
    c.Dr6 = 0;
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (!SetThreadContext(thread, &c) && self)
        Log("debug registers: SetThreadContext failed (%lu)", (unsigned long)GetLastError());
}

} // namespace

bool DrInstall(int slot, uintptr_t address, DrKind kind, DrCallback callback)
{
    if (slot < 0 || slot > 3 || g_slots[slot].used)
        return false;
    g_slots[slot].used = true;
    g_slots[slot].address = address;
    g_slots[slot].kind = kind;
    g_slots[slot].callback = callback;
    if (!g_handlerAdded) {
        g_handlerAdded = true;
        AddVectoredExceptionHandler(1, Handler);
    }
    DWORD me = GetCurrentThreadId(), pid = GetCurrentProcessId();
    unsigned threads = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te;
        te.dwSize = sizeof(te);
        for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
            if (te.th32OwnerProcessID != pid)
                continue;
            if (te.th32ThreadID == me) {
                Apply(GetCurrentThread(), slot, address, kind, true);
                threads++;
                continue;
            }
            HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, te.th32ThreadID);
            if (!t)
                continue;
            if (SuspendThread(t) != (DWORD)-1) {
                Apply(t, slot, address, kind, false);
                ResumeThread(t);
                threads++;
            }
            CloseHandle(t);
        }
        CloseHandle(snap);
    }
    Log("debug registers: DR%d set to %s %p in %u threads", slot, kind == DR_EXEC ? "execute" : "write", (void*)address, threads);
    return true;
}

void DrRetarget(CONTEXT* context, int slot, uintptr_t address)
{
    g_slots[slot].address = address;
    switch (slot) {
        case 0: context->Dr0 = (DWORD)address; break;
        case 1: context->Dr1 = (DWORD)address; break;
        case 2: context->Dr2 = (DWORD)address; break;
        default: context->Dr3 = (DWORD)address; break;
    }
}

bool DrReadMemory(uintptr_t address, void* out, size_t bytes)
{
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), (LPCVOID)address, out, bytes, &got) && got == bytes;
}

bool DrWriteMemory(uintptr_t address, const void* data, size_t bytes)
{
    SIZE_T put = 0;
    return WriteProcessMemory(GetCurrentProcess(), (LPVOID)address, data, bytes, &put) && put == bytes;
}
