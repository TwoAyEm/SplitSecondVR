// Import-table hooks in the game's modules.  See iat_hooks.h.
#include "iat_hooks.h"
#include <algorithm>
#include "config.h"
#include "core.h"
#include "probe.h"

static CRITICAL_SECTION g_fileLock;
static bool g_fileLockReady = false;

typedef HANDLE(WINAPI* PFN_CreateFileA)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
typedef HANDLE(WINAPI* PFN_CreateFileW)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
typedef HMODULE(WINAPI* PFN_LoadLibraryA)(LPCSTR);
typedef HMODULE(WINAPI* PFN_LoadLibraryW)(LPCWSTR);
typedef HMODULE(WINAPI* PFN_LoadLibraryExA)(LPCSTR, HANDLE, DWORD);
typedef HMODULE(WINAPI* PFN_LoadLibraryExW)(LPCWSTR, HANDLE, DWORD);
typedef void*(WINAPI* PFN_BinkOpen)(const char*, DWORD);
typedef int(WINAPI* PFN_BinkClose)(void*);

static PFN_CreateFileA g_realCreateFileA;
static PFN_CreateFileW g_realCreateFileW;
static PFN_LoadLibraryA g_realLoadLibraryA;
static PFN_LoadLibraryW g_realLoadLibraryW;
static PFN_LoadLibraryExA g_realLoadLibraryExA;
static PFN_LoadLibraryExW g_realLoadLibraryExW;
static PFN_BinkOpen g_realBinkOpen;
static PFN_BinkClose g_realBinkClose;

static DWORD g_startTick = 0;

// ---- text helpers
static bool SafeString(const char* p, char* out, size_t size)
{
    if (!p || size < 2)
        return false;
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return false;
    size_t room = (size_t)((const char*)mbi.BaseAddress + mbi.RegionSize - p);
    size_t i = 0;
    for (; i < size - 1 && i < room; i++) {
        unsigned char c = (unsigned char)p[i];
        if (c == 0)
            break;
        if (c < 0x20 || c > 0x7e)
            return false;
        out[i] = (char)c;
    }
    out[i] = 0;
    return i > 0;
}
static void Normalise(const char* in, char* out, size_t size)
{
    size_t n = 0;
    for (; in[n] && n < size - 1; n++) {
        char c = in[n] == '/' ? '\\' : in[n];
        out[n] = (char)tolower((unsigned char)c);
    }
    out[n] = 0;
}
static bool EndsWith(const char* s, const char* suffix)
{
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && !strcmp(s + a - b, suffix);
}

// ---- file opens: every distinct game file once
static std::unordered_set<std::string> g_seenFiles;
static unsigned g_openCount = 0, g_loggedFiles = 0;
static void OnFileOpen(const char* path)
{
    if (!path || !path[0] || !g_fileLockReady)
        return;
    char lowered[400];
    Normalise(path, lowered, sizeof(lowered));
    // only what belongs to the game: its folder, its data, the user's documents / appdata, movies and archives
    bool interesting = strstr(lowered, "splitsecond") || strstr(lowered, "split second") || strstr(lowered, "\\data\\") || strstr(lowered, "disney") ||
                       EndsWith(lowered, ".bik") || EndsWith(lowered, ".ark") || EndsWith(lowered, ".gfx") || EndsWith(lowered, ".swf") ||
                       EndsWith(lowered, ".cfg") || EndsWith(lowered, ".sav") || EndsWith(lowered, ".dfe") || strstr(lowered, "_dfe");
    if (strstr(lowered, "\\splitsecondvr\\") || EndsWith(lowered, ".log"))
        interesting = false;
    EnterCriticalSection(&g_fileLock);
    g_openCount++;
    bool isNew = interesting && g_seenFiles.insert(lowered).second;
    unsigned index = g_loggedFiles;
    if (isNew)
        g_loggedFiles++;
    LeaveCriticalSection(&g_fileLock);
    if (!isNew || index >= 2500)
        return;
    const char* what = "file";
    if (EndsWith(lowered, ".bik"))
        what = "MOVIE";
    else if (EndsWith(lowered, ".ark"))
        what = "archive";
    else if (EndsWith(lowered, ".cfg") || EndsWith(lowered, ".sav"))
        what = "settings";
    Log("%s opened (+%.1fs): %s", what, (GetTickCount() - g_startTick) / 1000.0, lowered);
    if (EndsWith(lowered, ".bik") || EndsWith(lowered, ".ark")) {
        const char* base = strrchr(lowered, '\\');
        ProbeSetContext(base ? base + 1 : lowered);
    }
}
static HANDLE WINAPI H_CreateFileA(LPCSTR f, DWORD a, DWORD s, LPSECURITY_ATTRIBUTES sa, DWORD d, DWORD fl, HANDLE t)
{
    if (!g_cfg.createFilePassThrough)
        OnFileOpen(f);
    return g_realCreateFileA(f, a, s, sa, d, fl, t);
}
static HANDLE WINAPI H_CreateFileW(LPCWSTR f, DWORD a, DWORD s, LPSECURITY_ATTRIBUTES sa, DWORD d, DWORD fl, HANDLE t)
{
    if (f && !g_cfg.createFilePassThrough) {
        char tmp[400];
        int n = WideCharToMultiByte(CP_ACP, 0, f, -1, tmp, sizeof(tmp) - 1, NULL, NULL);
        if (n > 0) {
            tmp[n < 400 ? n : 399] = 0;
            OnFileOpen(tmp);
        }
    }
    return g_realCreateFileW(f, a, s, sa, d, fl, t);
}

// ---- DLL loads (which modules the game's protection and middleware bring in, and when)
static void OnModuleLoad(const char* name)
{
    static unsigned logged = 0;
    if (!name || logged >= 300)
        return;
    logged++;
    Log("LoadLibrary (+%.1fs): %s", (GetTickCount() - g_startTick) / 1000.0, name);
}
static HMODULE WINAPI H_LoadLibraryA(LPCSTR n)
{
    OnModuleLoad(n);
    return g_realLoadLibraryA(n);
}
static HMODULE WINAPI H_LoadLibraryW(LPCWSTR n)
{
    char tmp[300];
    if (n && WideCharToMultiByte(CP_ACP, 0, n, -1, tmp, sizeof(tmp) - 1, NULL, NULL) > 0)
        OnModuleLoad(tmp);
    return g_realLoadLibraryW(n);
}
static HMODULE WINAPI H_LoadLibraryExA(LPCSTR n, HANDLE h, DWORD f)
{
    OnModuleLoad(n);
    return g_realLoadLibraryExA(n, h, f);
}
static HMODULE WINAPI H_LoadLibraryExW(LPCWSTR n, HANDLE h, DWORD f)
{
    char tmp[300];
    if (n && WideCharToMultiByte(CP_ACP, 0, n, -1, tmp, sizeof(tmp) - 1, NULL, NULL) > 0)
        OnModuleLoad(tmp);
    return g_realLoadLibraryExW(n, h, f);
}

// ---- Bink movies: the name and the size of every movie the game opens (struct BINK starts: Width, Height, Frames, FrameNum, ... FrameRate, FrameRateDiv)
static void* WINAPI H_BinkOpen(const char* name, DWORD flags)
{
    void* bink = g_realBinkOpen(name, flags);
    char text[300];
    bool haveName = SafeString(name, text, sizeof(text));
    static unsigned logged = 0;
    if (logged++ < 200) {
        if (bink) {
            const DWORD* b = (const DWORD*)bink;
            double fps = b[6] ? (double)b[5] / (double)b[6] : 0.0;
            Log("BinkOpen (+%.1fs): %s flags 0x%x -> %p %ux%u, %u frames, %.2f fps", (GetTickCount() - g_startTick) / 1000.0,
                haveName ? text : "(memory)", (unsigned)flags, bink, (unsigned)b[0], (unsigned)b[1], (unsigned)b[2], fps);
        } else
            Log("BinkOpen: %s flags 0x%x failed", haveName ? text : "(memory)", (unsigned)flags);
    }
    return bink;
}
static int WINAPI H_BinkClose(void* bink)
{
    static unsigned logged = 0;
    if (bink && logged++ < 200) {
        const DWORD* b = (const DWORD*)bink;
        Log("BinkClose (+%.1fs): %p after frame %u of %u", (GetTickCount() - g_startTick) / 1000.0, bink, (unsigned)b[3], (unsigned)b[2]);
    }
    return g_realBinkClose(bink);
}

// ---- the patching
struct ImportHook {
    const char* dll; // import descriptor name, compared by prefix without extension
    const char* name;
    void* hook;
    void** real;
    const char* realModule;
    int group; // 0 CreateFile, 1 LoadLibrary, 2 Bink (see the [Probe] Hook* settings)
};
static bool GroupEnabled(int group)
{
    return group == 0 ? g_cfg.hookCreateFile != 0 : group == 1 ? g_cfg.hookLoadLibrary != 0 : g_cfg.hookBink != 0;
}
static ImportHook g_imports[] = {
    {"kernel32", "CreateFileA", (void*)H_CreateFileA, (void**)&g_realCreateFileA, "kernel32.dll", 0},
    {"kernel32", "CreateFileW", (void*)H_CreateFileW, (void**)&g_realCreateFileW, "kernel32.dll", 0},
    {"kernel32", "LoadLibraryA", (void*)H_LoadLibraryA, (void**)&g_realLoadLibraryA, "kernel32.dll", 1},
    {"kernel32", "LoadLibraryW", (void*)H_LoadLibraryW, (void**)&g_realLoadLibraryW, "kernel32.dll", 1},
    {"kernel32", "LoadLibraryExA", (void*)H_LoadLibraryExA, (void**)&g_realLoadLibraryExA, "kernel32.dll", 1},
    {"kernel32", "LoadLibraryExW", (void*)H_LoadLibraryExW, (void**)&g_realLoadLibraryExW, "kernel32.dll", 1},
    {"binkw32", "_BinkOpen@8", (void*)H_BinkOpen, (void**)&g_realBinkOpen, "binkw32.dll", 2},
    {"binkw32", "_BinkClose@4", (void*)H_BinkClose, (void**)&g_realBinkClose, "binkw32.dll", 2},
};
static unsigned g_patched[sizeof(g_imports) / sizeof(g_imports[0])];

// the game's executable and the copy protection's own modules must keep their kernel32 CreateFile imports untouched: patching them (even with a
// pass-through hook) makes SplitSecond.exe crash inside its protection a second after the start (SplitSecond.exe+0xF179CD, found by bisecting)
static void PatchModule(HMODULE mod, bool allowCreateFile)
{
    BYTE* base = (BYTE*)mod;
    IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return;
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return;
    DWORD rva = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
    if (!rva)
        return;
    for (IMAGE_IMPORT_DESCRIPTOR* imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + rva); imp->Name; imp++) {
        const char* dllName = (const char*)(base + imp->Name);
        if (!imp->OriginalFirstThunk)
            continue;
        bool wanted = false;
        for (const ImportHook& h : g_imports)
            if (!_strnicmp(dllName, h.dll, strlen(h.dll)) || !_strnicmp(dllName, "api-ms-win-core-file", 20) || !_strnicmp(dllName, "api-ms-win-core-libraryloader", 29))
                wanted = true;
        if (!wanted)
            continue;
        IMAGE_THUNK_DATA* oft = (IMAGE_THUNK_DATA*)(base + imp->OriginalFirstThunk);
        IMAGE_THUNK_DATA* ft = (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);
        for (; oft->u1.AddressOfData; oft++, ft++) {
            if (IMAGE_SNAP_BY_ORDINAL(oft->u1.Ordinal))
                continue;
            const char* name = (const char*)((IMAGE_IMPORT_BY_NAME*)(base + oft->u1.AddressOfData))->Name;
            for (size_t i = 0; i < sizeof(g_imports) / sizeof(g_imports[0]); i++) {
                const ImportHook& h = g_imports[i];
                if (strcmp(name, h.name) || (void*)ft->u1.Function == h.hook || !*h.real || (h.group == 0 && !allowCreateFile))
                    continue;
                DWORD old;
                if (VirtualProtect(&ft->u1.Function, sizeof(void*), PAGE_READWRITE, &old)) {
                    ft->u1.Function = (ULONG_PTR)h.hook;
                    VirtualProtect(&ft->u1.Function, sizeof(void*), old, &old);
                    g_patched[i]++;
                }
            }
        }
    }
}

void InstallImportHooks(const char* why)
{
    if (!g_cfg.enabled || !g_cfg.fileHooks)
        return;
    if (!g_fileLockReady) {
        InitializeCriticalSection(&g_fileLock);
        g_fileLockReady = true;
        g_startTick = GetTickCount();
    }
    for (ImportHook& h : g_imports) {
        if (*h.real || !GroupEnabled(h.group))
            continue;
        HMODULE module = GetModuleHandleA(h.realModule);
        if (module)
            *h.real = (void*)GetProcAddress(module, h.name);
    }
    HMODULE k32 = GetModuleHandleA("kernel32.dll"), exe = GetModuleHandleA(NULL);
    memset(g_patched, 0, sizeof(g_patched));
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetCurrentProcessId());
    int modules = 0;
    if (snap != INVALID_HANDLE_VALUE) {
        MODULEENTRY32 me;
        me.dwSize = sizeof(me);
        for (BOOL ok = Module32First(snap, &me); ok; ok = Module32Next(snap, &me)) {
            if (me.hModule == g_selfModule || me.hModule == k32)
                continue;
            bool protectedModule = me.hModule == exe || !_stricmp(me.szModule, "paul.dll") || !_stricmp(me.szModule, "dishp.dll") ||
                                   !_stricmp(me.szModule, "dfa.dll") || !_stricmp(me.szModule, "FirewallInstallHelper.dll");
            PatchModule(me.hModule, g_cfg.createFileInExe || !protectedModule);
            modules++;
        }
        CloseHandle(snap);
    }
    static int calls = 0;
    if (calls++ < 12)
        Log("import hooks (%s; CreateFile %d, LoadLibrary %d, Bink %d): %d modules, new slots patched: CreateFileA %u W %u, LoadLibrary %u/%u/%u/%u, BinkOpen %u BinkClose %u%s", why,
            g_cfg.hookCreateFile, g_cfg.hookLoadLibrary, g_cfg.hookBink, modules,
            g_patched[0], g_patched[1], g_patched[2], g_patched[3], g_patched[4], g_patched[5], g_patched[6], g_patched[7],
            (!g_realBinkOpen) ? " (binkw32 not loaded yet)" : "");
}

void ImportHooksPoll()
{
    static unsigned long long frame = 0;
    frame++;
    if (frame == 2 || frame == 120 || frame == 600 || frame == 3000)
        InstallImportHooks("frame poll");
}

// ---- Enabled=0: the copy protection's LoadLibrary hook
// SecuROM puts a function of its own (inside SplitSecond.exe) into the LoadLibrary* import slots of the modules that load libraries at run time: d3dx9_42.dll calls LoadLibraryA for the shader
// compiler (and d3d9.dll) all the time while a level loads.  With an unsigned d3d9.dll in the process (this proxy, enabled or not) that hook makes every call very slow: a race took 270 s to
// load instead of 80 s, with the GPU idle and one core busy inside the protection's code (found by bisecting the proxy's start-up; the enabled proxy is fast because InstallImportHooks replaces the
// slot with its own wrapper, which calls kernel32 directly).  With Enabled=0 nothing else is touched: d3dx9_42.dll's LoadLibrary slots that point into the executable are set back to kernel32's functions.
static void BypassOnce()
{
    static const char* names[] = {"LoadLibraryA", "LoadLibraryW", "LoadLibraryExA", "LoadLibraryExW"};
    HMODULE k32 = GetModuleHandleA("kernel32.dll"), exe = GetModuleHandleA(NULL);
    if (!k32 || !exe)
        return;
    void* real[4];
    for (int i = 0; i < 4; i++)
        real[i] = (void*)GetProcAddress(k32, names[i]);
    IMAGE_NT_HEADERS* ent = (IMAGE_NT_HEADERS*)((BYTE*)exe + ((IMAGE_DOS_HEADER*)exe)->e_lfanew);
    ULONG_PTR exeLo = (ULONG_PTR)exe, exeHi = exeLo + ent->OptionalHeader.SizeOfImage;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE)
        return;
    MODULEENTRY32 me;
    me.dwSize = sizeof(me);
    for (BOOL ok = Module32First(snap, &me); ok; ok = Module32Next(snap, &me)) {
        if (me.hModule == exe || me.hModule == g_selfModule || me.hModule == k32 || _strnicmp(me.szModule, "d3dx9", 5))
            continue; // (only d3dx9_42.dll matters: it calls LoadLibraryA all the time; the protection's hooks in the other modules are left alone)
        BYTE* base = (BYTE*)me.hModule;
        IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)base;
        if (dos->e_magic != IMAGE_DOS_SIGNATURE)
            continue;
        IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
        DWORD rva = nt->Signature == IMAGE_NT_SIGNATURE ? nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress : 0;
        if (!rva)
            continue;
        for (IMAGE_IMPORT_DESCRIPTOR* imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + rva); imp->Name; imp++) {
            if (!imp->OriginalFirstThunk || _strnicmp((const char*)(base + imp->Name), "kernel32", 8))
                continue;
            IMAGE_THUNK_DATA* oft = (IMAGE_THUNK_DATA*)(base + imp->OriginalFirstThunk);
            IMAGE_THUNK_DATA* ft = (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);
            for (; oft->u1.AddressOfData; oft++, ft++) {
                if (IMAGE_SNAP_BY_ORDINAL(oft->u1.Ordinal) || ft->u1.Function < exeLo || ft->u1.Function >= exeHi)
                    continue;
                const char* name = (const char*)((IMAGE_IMPORT_BY_NAME*)(base + oft->u1.AddressOfData))->Name;
                for (int i = 0; i < 4; i++) {
                    if (strcmp(name, names[i]) || !real[i])
                        continue;
                    DWORD old;
                    if (VirtualProtect(&ft->u1.Function, sizeof(void*), PAGE_READWRITE, &old)) {
                        ft->u1.Function = (ULONG_PTR)real[i];
                        VirtualProtect(&ft->u1.Function, sizeof(void*), old, &old);
                        Log("LoadLibrary bypass: %s's %s slot pointed into the executable; kernel32's function is back in it", me.szModule, names[i]);
                    }
                }
            }
        }
    }
    CloseHandle(snap);
}
static DWORD WINAPI BypassThread(LPVOID)
{
    for (unsigned i = 0;; i++) {
        Sleep(i < 240 ? 250 : 2000); // a minute of quarter seconds (the protection hooks d3dx9_42.dll right after it loads), then every two seconds for the rest of the session
        BypassOnce();
    }
    return 0;
}
void StartLoadLibraryBypass()
{
    static LONG started = 0;
    if (!InterlockedExchange(&started, 1))
        CreateThread(NULL, 0, BypassThread, NULL, 0, NULL);
}
