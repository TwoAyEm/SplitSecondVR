// 60 fps for the game.  See fps_mode.h.
#include "fps_mode.h"
#include "config.h"
#include "core.h"
#include "debugregs.h"

namespace {

struct Constant {
    uintptr_t rva;
    float original;
    bool frame; // a frame-time constant (halved); the others are simulation step lengths (left alone)
};
// The ten float constants of build 385319 the community 60 fps patch halves (.rdata / .data): all are checked (this is the build), only the three frame-time ones are changed.
const Constant kConstants[10] = {{0x7A0C14, 1.0f / 30, true},  {0x7A0D20, 1.0f / 60, false}, {0x7C17A4, 1.0f / 120, false}, {0x7C3C9C, 1.0f / 60, false}, {0x7C3F30, 1.0f / 15, true},
                                 {0x7EF378, 1.0f / 30, true},  {0x818744, 1.0f / 60, false}, {0x8199C0, 1.0f / 60, false},  {0x84AF94, 1.0f / 60, false}, {0x95A494, 1.0f / 60, false}};
const uintptr_t kCallRva = 0x15899B; // in the frame limiter (exe+0x158880): `push esi; mov ecx, edi; call eax` hands the number of simulation steps of this frame to the game state (esi)
const unsigned char kCallCode[5] = {0x56, 0x8B, 0xCF, 0xFF, 0xD0};
const uintptr_t kReturnRva = 0x1589A0; // the instruction after that call (`mov edx, [edi]`)

// The limiter (exe+0x158880) is a base-class method that drives whichever game state object is current (intro, menus, race ...) through a virtual call on it: `mov edx,[edi]; mov eax,[edx+0x14]; ... call eax`.
// The eight state classes (their vtables are the only places that hold the base method 0x413530 at +0x8; found by searching the executable and confirmed with a one-time breakpoint that logged the objects the
// limiter calls) each get a small stub of ours in the +0x14 slot (the state's update function): it halves the step count when the return address is the one after that call (other callers of the slot get the
// game's own function) and jumps on to the original.  The stubs' counters tell how many calls they saw.
struct StateVtable {
    uintptr_t rva;  // the vtable
    DWORD original; // what the +0x14 slot holds
};
const StateVtable kVtables[8] = {{0xBA2AA4 - 0x400000, 0x411A30}, {0xBA3110 - 0x400000, 0x413E10}, {0xBA32DC - 0x400000, 0x414EB0}, {0xBA3398 - 0x400000, 0x4151F0},
                                 {0xBA3518 - 0x400000, 0x417310}, {0xBA36A4 - 0x400000, 0x417940}, {0xBA3894 - 0x400000, 0x418BF0}, {0xBA38C0 - 0x400000, 0x419000}};

struct StubData {
    DWORD original;      // the game's function
    volatile LONG calls; // calls from the limiter
    volatile LONG sumIn; // the step counts it asked for
};
StubData* g_stubData = NULL;
int g_stubs = 0;
DWORD g_installTick = 0;
bool g_tried = false, g_active = false, g_reverted = false;
float g_savedFrame[10]; // the original values of the constants that were changed

// Writes the stub for one vtable slot and points the slot at it.
bool InstallStub(BYTE* exe, const StateVtable& vt, StubData* data, BYTE* code)
{
    DWORD* slot = (DWORD*)(exe + vt.rva + 0x14);
    DWORD original = 0;
    if (!DrReadMemory((uintptr_t)slot, &original, 4) || original != vt.original) {
        Log("60 fps: the vtable at exe+0x%lx holds %08lx at +0x14, not the expected %08lx: not patched", (unsigned long)vt.rva, (unsigned long)original, (unsigned long)vt.original);
        return false;
    }
    data->original = original;
    BYTE* p = code;
    auto put = [&](const void* bytes, size_t n) {
        memcpy(p, bytes, n);
        p += n;
    };
    auto put32 = [&](DWORD v) { put(&v, 4); };
    const BYTE cmpRet[3] = {0x81, 0x3C, 0x24}; // cmp dword ptr [esp], imm32
    put(cmpRet, 3);
    put32((DWORD)(uintptr_t)exe + (DWORD)kReturnRva);
    const BYTE jne = 0x75;
    put(&jne, 1);
    BYTE* jneOffset = p;
    BYTE zero = 0;
    put(&zero, 1);
    BYTE* body = p;
    const BYTE movEaxArg[4] = {0x8B, 0x44, 0x24, 0x04}; // mov eax, [esp+4]
    put(movEaxArg, 4);
    const BYTE addSum[2] = {0x01, 0x05};                 // add [sumIn], eax
    put(addSum, 2);
    put32((DWORD)(uintptr_t)&data->sumIn);
    const BYTE half[3] = {0x40, 0xD1, 0xE8};             // inc eax; shr eax, 1  ((n + 1) / 2: 2 -> 1, 3 -> 2, 4 -> 2)
    put(half, 3);
    const BYTE storeArg[4] = {0x89, 0x44, 0x24, 0x04};   // mov [esp+4], eax
    put(storeArg, 4);
    const BYTE incCalls[2] = {0xFF, 0x05};               // inc dword ptr [calls]
    put(incCalls, 2);
    put32((DWORD)(uintptr_t)&data->calls);
    *jneOffset = (BYTE)(p - body);
    const BYTE jmpOrig[2] = {0xFF, 0x25};                // jmp dword ptr [original]
    put(jmpOrig, 2);
    put32((DWORD)(uintptr_t)&data->original);
    FlushInstructionCache(GetCurrentProcess(), code, (size_t)(p - code));
    DWORD old = 0;
    if (!VirtualProtect(slot, 4, PAGE_READWRITE, &old))
        return false;
    *slot = (DWORD)(uintptr_t)code;
    VirtualProtect(slot, 4, old, &old);
    return true;
}

bool Applies()
{
    BYTE* exe = (BYTE*)GetModuleHandleA(NULL);
    for (const Constant& k : kConstants) {
        float have = 0;
        if (!DrReadMemory((uintptr_t)exe + k.rva, &have, 4) || fabsf(have - k.original) > k.original * 1e-4f) {
            Log("60 fps: the constant at exe+0x%lx is %.9g, expected %.9g: this is not build 385319, nothing changed", (unsigned long)k.rva, (double)have, (double)k.original);
            return false;
        }
    }
    unsigned char code[5], after[2];
    if (!DrReadMemory((uintptr_t)exe + kCallRva, code, 5) || memcmp(code, kCallCode, 5) != 0 || !DrReadMemory((uintptr_t)exe + kReturnRva, after, 2) || after[0] != 0x8B || after[1] != 0x17) {
        Log("60 fps: the code of the frame limiter's call at exe+0x%lx is not what is expected, nothing changed", (unsigned long)kCallRva);
        return false;
    }
    return true;
}

void WriteFloat(BYTE* where, float value)
{
    DWORD old = 0;
    if (VirtualProtect(where, 4, PAGE_READWRITE, &old)) {
        *(float*)where = value;
        VirtualProtect(where, 4, old, &old);
    }
}

} // namespace

void FpsModePresent()
{
    if (!g_cfg.use60Fps || g_reverted)
        return;
    if (!g_tried) {
        g_tried = true;
        if (!Applies())
            return;
        BYTE* exe = (BYTE*)GetModuleHandleA(NULL);
        BYTE* mem = (BYTE*)VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        if (!mem) {
            Log("60 fps: no memory for the step-count stubs, nothing changed");
            return;
        }
        g_stubData = (StubData*)mem;
        for (int i = 0; i < 8; i++)
            if (InstallStub(exe, kVtables[i], &g_stubData[i], mem + 256 + i * 64))
                g_stubs++;
        if (g_stubs < 8) { // (a game state without its stub would run at twice the speed)
            Log("60 fps: only %d of 8 game states could be patched: the frame time is not changed", g_stubs);
            g_reverted = true;
            return;
        }
        for (const Constant& k : kConstants)
            if (k.frame) {
                g_savedFrame[&k - kConstants] = *(float*)(exe + k.rva);
                WriteFloat(exe + k.rva, k.original * 0.5f);
            }
        g_installTick = GetTickCount();
        g_active = true;
        Log("60 fps: the three frame-time constants are halved and the limiter's step count is halved by stubs in the vtable slots of the 8 game states: 60 steps of 1/60 s a second, as at 30 fps");
    }
    if (!g_active)
        return;
    LONG calls = 0, sum = 0;
    for (int k = 0; k < 8; k++) {
        calls += g_stubData[k].calls;
        sum += g_stubData[k].sumIn;
    }
    if (!calls && GetTickCount() - g_installTick > 8000) { // the frame time is halved but the steps only by the stubs: no call seen = the game would run at twice its speed
        BYTE* exe = (BYTE*)GetModuleHandleA(NULL);
        for (const Constant& k : kConstants)
            if (k.frame)
                WriteFloat(exe + k.rva, g_savedFrame[&k - kConstants]);
        g_active = false;
        g_reverted = true;
        Log("60 fps: the step-count stubs were never called: the frame-time constants are put back, the game keeps its own 30 fps");
        return;
    }
    static DWORD last = 0;
    static LONG lastCalls = 0, lastSum = 0;
    DWORD now = GetTickCount();
    if (now - last >= 10000) {
        last = now;
        Log("60 fps: the limiter handed the game %ld step counts in the last 10 s (%.1f a second), asking for %ld steps in all, and got about half", (long)(calls - lastCalls), (calls - lastCalls) / 10.0,
            (long)(sum - lastSum));
        lastCalls = calls;
        lastSum = sum;
    }
}
