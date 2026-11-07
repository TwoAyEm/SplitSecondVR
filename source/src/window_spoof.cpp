#include "window_spoof.h"
#include <shlobj.h>
#include <tlhelp32.h>
#include "config.h"
#include "core.h"
#include "desktop_view.h"

static bool g_deviceCreated = false;
static bool g_deviceWindowed = true; // as the game last asked (before the first device: what its settings say)
static bool g_savedKnown = false;
static UINT g_savedWidth = 0, g_savedHeight = 0;
static UINT g_intendedWidth = 0, g_intendedHeight = 0; // what the game asked for last (starts as the saved mode)
// The windows whose procedure is wrapped (GameProcHook): the game's first window with a caption, and the device's focus window (DesktopView)
struct WrappedWindow {
    HWND window;
    WNDPROC proc;
    bool unicode;
};
static WrappedWindow g_wrapped[4];
static int g_wrappedCount = 0;
static WrappedWindow* FindWrapped(HWND window)
{
    for (int i = 0; i < g_wrappedCount; i++)
        if (g_wrapped[i].window == window)
            return &g_wrapped[i];
    return NULL;
}

// Is a window with this real client size one that Windows (or DesktopView) made much smaller than the game wanted?
static bool ClampedSize(LONG width, LONG height)
{
    return g_intendedWidth && (g_cfg.startAtSavedSize || DesktopViewManaged()) && width >= 640 && height >= 360 &&
           ((UINT)width * 10 < g_intendedWidth * 9 || (UINT)height * 10 < g_intendedHeight * 9);
}

// The game's settings: Documents\Disney Interactive Studios\Split Second\config_ss.cfg, a small binary file.  After the 4-byte header it holds
// (name hash, value) dwords; from a saved 1920x1080 setup the width is the dword after 0x69239f97 and the height the dword after 0xe21008e6.
// (Both are guesses until a different resolution has been saved and read back; the whole file is hex-dumped to the log once.)
static std::string SettingsPath()
{
    char documents[MAX_PATH];
    if (FAILED(SHGetFolderPathA(NULL, CSIDL_PERSONAL, NULL, SHGFP_TYPE_CURRENT, documents)))
        return std::string();
    return std::string(documents) + "\\Disney Interactive Studios\\Split Second\\config_ss.cfg";
}
bool ReadSavedVideoSize(UINT* width, UINT* height, bool* windowed)
{
    std::string path = SettingsPath();
    if (path.empty())
        return false;
    FILE* file = fopen(path.c_str(), "rb");
    if (!file)
        return false;
    unsigned char data[1024];
    size_t got = fread(data, 1, sizeof(data), file);
    fclose(file);
    static bool dumped = false;
    if (!dumped) {
        dumped = true;
        std::string hex;
        char one[8];
        for (size_t i = 0; i < got && i < 256; i++) {
            snprintf(one, sizeof(one), "%02x", data[i]);
            hex += one;
        }
        Log("settings file %s (%zu bytes): %s", path.c_str(), got, hex.c_str());
    }
    UINT w = 0, h = 0;
    for (size_t i = 0; i + 8 <= got; i += 4) {
        DWORD key, value;
        memcpy(&key, data + i, 4);
        memcpy(&value, data + i + 4, 4);
        if (key == 0x69239f97u)
            w = value;
        else if (key == 0xe21008e6u)
            h = value;
    }
    if (w < 320 || h < 240 || w > 16384 || h > 16384)
        return false;
    *width = w;
    *height = h;
    if (windowed)
        *windowed = true; // (where the file keeps this is not known yet)
    return true;
}

// [Render] CustomWidth / CustomHeight written in the ini are the resolution the game starts with: the game takes its video mode from its settings file (the two
// dwords ReadSavedVideoSize finds), and it reads that file after this module is loaded, so the size is put into the file now.  The first time the file is copied to
// config_ss.cfg.splitsecondvr.bak next to it.  Whatever is picked in the game's options is saved as before, and replaced by the ini's size at the next start.
static void ApplyIniResolution()
{
    if (!g_cfg.customExplicit || g_cfg.customWidth < 640 || g_cfg.customHeight < 360)
        return;
    std::string path = SettingsPath();
    if (path.empty())
        return;
    FILE* file = fopen(path.c_str(), "rb");
    if (!file)
        return;
    std::vector<unsigned char> data(65536);
    size_t got = fread(data.data(), 1, data.size(), file);
    fclose(file);
    data.resize(got);
    size_t widthAt = (size_t)-1, heightAt = (size_t)-1;
    for (size_t i = 0; i + 8 <= got; i += 4) {
        DWORD key;
        memcpy(&key, data.data() + i, 4);
        if (key == 0x69239f97u)
            widthAt = i + 4;
        else if (key == 0xe21008e6u)
            heightAt = i + 4;
    }
    if (widthAt == (size_t)-1 || heightAt == (size_t)-1) {
        Log("ini resolution %dx%d: the size is not in the game's settings file (it has another layout?), so it is left as it is", g_cfg.customWidth, g_cfg.customHeight);
        return;
    }
    DWORD width, height;
    memcpy(&width, data.data() + widthAt, 4);
    memcpy(&height, data.data() + heightAt, 4);
    if (width == (DWORD)g_cfg.customWidth && height == (DWORD)g_cfg.customHeight) {
        Log("ini resolution %dx%d: the game's settings file has it already", g_cfg.customWidth, g_cfg.customHeight);
        return;
    }
    const std::string backup = path + ".splitsecondvr.bak";
    FILE* check = fopen(backup.c_str(), "rb");
    if (check)
        fclose(check);
    else if (FILE* copy = fopen(backup.c_str(), "wb")) {
        fwrite(data.data(), 1, got, copy);
        fclose(copy);
    }
    const DWORD newWidth = (DWORD)g_cfg.customWidth, newHeight = (DWORD)g_cfg.customHeight;
    memcpy(data.data() + widthAt, &newWidth, 4);
    memcpy(data.data() + heightAt, &newHeight, 4);
    FILE* out = fopen(path.c_str(), "wb");
    if (!out || fwrite(data.data(), 1, got, out) != got) {
        Log("ini resolution %dx%d: the game's settings file could not be written", g_cfg.customWidth, g_cfg.customHeight);
        if (out)
            fclose(out);
        return;
    }
    fclose(out);
    Log("ini resolution %dx%d: put into the game's settings file (was %lux%lu; a copy of the file is %s)", g_cfg.customWidth, g_cfg.customHeight, (unsigned long)width,
        (unsigned long)height, backup.c_str());
}

// ---- the hooked user32 functions: the window's size as the game reads it, and the creation of its window
static BOOL(WINAPI* g_realGetClientRect)(HWND, LPRECT);
static HWND(WINAPI* g_realCreateWindowExA)(DWORD, LPCSTR, LPCSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);
static HWND(WINAPI* g_realCreateWindowExW)(DWORD, LPCWSTR, LPCWSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);

// The work area (the monitor without the taskbar) of the monitor a window, or a point, is on.
static bool WorkAreaOfWindow(HWND window, RECT* work)
{
    MONITORINFO info;
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoA(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &info))
        return false;
    *work = info.rcWork;
    return true;
}
static bool WorkAreaOfPrimary(RECT* work)
{
    MONITORINFO info;
    info.cbSize = sizeof(info);
    POINT origin = {0, 0};
    if (!GetMonitorInfoA(MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY), &info))
        return false;
    *work = info.rcWork;
    return true;
}

// The game's window procedure, wrapped: its WM_SIZE says the window is as small as Windows made it, and the game answers with a
// Reset to that size a moment after the start.
static LRESULT CALLBACK GameProcHook(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    WrappedWindow* wrapped = FindWrapped(window);
    if (!wrapped)
        return DefWindowProcA(window, message, wParam, lParam); // (cannot happen: only wrapped windows get this procedure)
    if (message == WM_WINDOWPOSCHANGING && lParam)
        DesktopViewConstrain(window, (WINDOWPOS*)lParam);
    // The player is in the headset: the window losing the foreground (SteamVR starting, a click on the desktop) must not reach the game, which answers by minimising
    // itself and by ignoring its controller - the window then went to the taskbar and the game stayed deaf.  A minimise the user asks for (the button) still works.
    if (DesktopViewInputWindow() == window) {
        if (message == WM_ACTIVATEAPP && !wParam)
            wParam = TRUE;
        else if (message == WM_ACTIVATE && LOWORD(wParam) == WA_INACTIVE)
            wParam = MAKEWPARAM(WA_ACTIVE, HIWORD(wParam));
        else if (message == WM_NCACTIVATE && !wParam)
            wParam = TRUE;
        else if (message == WM_KILLFOCUS)
            return 0;
        else if (message == WM_SYSCOMMAND && (wParam & 0xFFF0) == SC_MINIMIZE)
            DesktopViewNoteUserMinimize();
    }
    if (message == WM_WINDOWPOSCHANGING && g_cfg.fitDesktopWindow && g_deviceWindowed && lParam) {
        // a size the game asks for (the video mode, plus the frame): never more than fits on the monitor
        WINDOWPOS* pos = (WINDOWPOS*)lParam;
        RECT work;
        if (!(pos->flags & SWP_NOSIZE) && WorkAreaOfWindow(window, &work)) {
            if (pos->cx > work.right - work.left)
                pos->cx = work.right - work.left;
            if (pos->cy > work.bottom - work.top)
                pos->cy = work.bottom - work.top;
        }
    }
    if (message == WM_SIZE && wParam != SIZE_MINIMIZED && ClampedSize(LOWORD(lParam), HIWORD(lParam)))
        lParam = MAKELPARAM(g_intendedWidth, g_intendedHeight);
    return wrapped->unicode ? CallWindowProcW(wrapped->proc, window, message, wParam, lParam) : CallWindowProcA(wrapped->proc, window, message, wParam, lParam);
}
static bool WrapWindow(HWND window)
{
    if (!window || FindWrapped(window) || g_wrappedCount >= (int)(sizeof(g_wrapped) / sizeof(g_wrapped[0])))
        return false;
    const bool unicode = IsWindowUnicode(window) != FALSE;
    WNDPROC proc = (WNDPROC)(unicode ? SetWindowLongPtrW(window, GWLP_WNDPROC, (LONG_PTR)GameProcHook) : SetWindowLongPtrA(window, GWLP_WNDPROC, (LONG_PTR)GameProcHook));
    if (proc)
        g_wrapped[g_wrappedCount++] = {window, proc, unicode};
    Log("game window %p: window procedure wrapped (%s)", (void*)window, proc ? "ok" : "FAILED");
    return proc != NULL;
}
static void WrapGameWindow(HWND window, DWORD style, int width)
{
    if (!window || g_wrappedCount || !g_cfg.startAtSavedSize || !(style & WS_CAPTION) || width < 640)
        return;
    WrapWindow(window);
}
void WindowSpoofAdopt(HWND window)
{
    if (GetCurrentThreadId() == GetWindowThreadProcessId(window, NULL)) // (a window of another thread cannot be subclassed from here)
        WrapWindow(window);
}

static BOOL WINAPI H_GetClientRect(HWND window, LPRECT rect)
{
    BOOL ok = g_realGetClientRect(window, rect);
    if (!ok || !rect)
        return ok;
    LONG width = rect->right - rect->left, height = rect->bottom - rect->top;
    static int callLogs = 0;
    if (!g_deviceCreated && width >= 320 && callLogs++ < 12 && GetParent(window) == NULL)
        Log("GetClientRect(%p) -> %ldx%ld (before the device)", (void*)window, width, height);
    if (GetParent(window) == NULL && ClampedSize(width, height)) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            Log("the game's window is %ldx%ld: it is told %ux%u (the size it asked for)", width, height, g_intendedWidth, g_intendedHeight);
        }
        rect->right = rect->left + (LONG)g_intendedWidth;
        rect->bottom = rect->top + (LONG)g_intendedHeight;
    }
    return ok;
}
// The size and place a game window is created with: the requested size, cut to the primary monitor's work area when it is bigger
// (a window with a caption that Windows would otherwise stretch over the whole desktop).
static void FitNewWindow(DWORD style, int* x, int* y, int* w, int* h)
{
    RECT work;
    if (!g_cfg.fitDesktopWindow || !g_deviceWindowed || !(style & WS_CAPTION) || *w < 640 || !WorkAreaOfPrimary(&work))
        return;
    int workW = work.right - work.left, workH = work.bottom - work.top;
    if (*w <= workW && *h <= workH)
        return;
    Log("the game's window (%dx%d requested) is made %dx%d, the work area of the monitor", *w, *h, *w > workW ? workW : *w,
        *h > workH ? workH : *h);
    if (*w > workW)
        *w = workW;
    if (*h > workH)
        *h = workH;
    *x = work.left; // (the position of a window that was too big to fit is the corner of the work area)
    *y = work.top;
}
static void LogWindowCreation(const char* api, DWORD exStyle, DWORD style, int x, int y, int w, int h, HWND parent)
{
    static int logged = 0;
    if (logged++ < 20)
        Log("%s: style 0x%x ex 0x%x at %d,%d size %dx%d parent %p", api, (unsigned)style, (unsigned)exStyle, x, y, w, h, (void*)parent);
}
static HWND WINAPI H_CreateWindowExA(DWORD exStyle, LPCSTR cls, LPCSTR title, DWORD style, int x, int y, int w, int h, HWND parent,
                                     HMENU menu, HINSTANCE inst, LPVOID param)
{
    LogWindowCreation("CreateWindowExA", exStyle, style, x, y, w, h, parent);
    if (!parent)
        FitNewWindow(style, &x, &y, &w, &h);
    HWND window = g_realCreateWindowExA(exStyle, cls, title, style, x, y, w, h, parent, menu, inst, param);
    if (!parent)
        WrapGameWindow(window, style, w);
    return window;
}
static HWND WINAPI H_CreateWindowExW(DWORD exStyle, LPCWSTR cls, LPCWSTR title, DWORD style, int x, int y, int w, int h, HWND parent,
                                     HMENU menu, HINSTANCE inst, LPVOID param)
{
    LogWindowCreation("CreateWindowExW", exStyle, style, x, y, w, h, parent);
    if (!parent)
        FitNewWindow(style, &x, &y, &w, &h);
    HWND window = g_realCreateWindowExW(exStyle, cls, title, style, x, y, w, h, parent, menu, inst, param);
    if (!parent)
        WrapGameWindow(window, style, w);
    return window;
}

// ---- input focus: the game only reads its game controller (and keys) while its window is the foreground window.  It asks GetForegroundWindow, and DirectInput
// acquires a controller with the foreground cooperative level.  In exclusive full screen that was always true; the window of a headset session (DesktopView) is
// just a window, and the player sits in the headset: when the window is not the foreground one the controller is dead - the car accelerates by itself (an axis
// that reads zero is the end of its range), the camera looks back, nothing answers.  So while the headset runs the game is told its window is the foreground one,
// and a game controller is acquired in the background.  (The keyboard keeps the foreground level: keys typed in other programs must not reach the game.)
// DirectInput cooperative levels (dinput.h is not needed for four numbers)
static const DWORD DISCL_EXCLUSIVE = 1, DISCL_NONEXCLUSIVE = 2, DISCL_FOREGROUND = 4, DISCL_BACKGROUND = 8;
static HWND(WINAPI* g_realGetForegroundWindow)(void);
static HWND WINAPI H_GetForegroundWindow(void)
{
    HWND input = DesktopViewInputWindow();
    return input ? input : g_realGetForegroundWindow();
}

// The game puts the mouse pointer back to the middle of its window every frame (it reads the mouse as a movement).  It thinks its window is the size of its video
// mode (3840x2160), so "the middle" is outside the screen of a monitor that is smaller, and the pointer is pinned to the lower right corner.  While the headset runs
// the game does not get to move the pointer (the mouse is not what drives it).
static BOOL(WINAPI* g_realSetCursorPos)(int, int);
static BOOL WINAPI H_SetCursorPos(int x, int y)
{
    if (DesktopViewInputWindow())
        return TRUE;
    return g_realSetCursorPos(x, y);
}

typedef HRESULT(WINAPI* PFN_DirectInput8Create)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
typedef HRESULT(STDMETHODCALLTYPE* PFN_DiCreateDevice)(void*, const GUID*, void**, IUnknown*);
typedef HRESULT(STDMETHODCALLTYPE* PFN_DiSetCooperativeLevel)(void*, HWND, DWORD);
static PFN_DirectInput8Create g_realDirectInput8Create;
struct SlotHook {
    void** vtable;
    void* original;
};
static SlotHook g_createDeviceHooks[4], g_coopHooks[4]; // (the A and the W flavour of the interface and of the devices have vtables of their own)
static int g_createDeviceCount = 0, g_coopCount = 0;
static CRITICAL_SECTION g_padLock;
static bool g_padLockReady = false;
static std::unordered_set<void*> g_padDevices; // devices that are game controllers (not the keyboard or the mouse)

static void* HookSlot(void** vtable, int slot, void* hook, SlotHook* table, int* count)
{
    for (int i = 0; i < *count; i++)
        if (table[i].vtable == vtable)
            return table[i].original;
    if (*count >= 4)
        return NULL;
    DWORD old;
    if (!VirtualProtect(&vtable[slot], sizeof(void*), PAGE_READWRITE, &old))
        return NULL;
    void* original = vtable[slot];
    vtable[slot] = hook;
    VirtualProtect(&vtable[slot], sizeof(void*), old, &old);
    table[*count].vtable = vtable;
    table[*count].original = original;
    (*count)++;
    return original;
}
static void* OriginalOf(void* object, SlotHook* table, int count)
{
    void** vtable = *(void***)object;
    for (int i = 0; i < count; i++)
        if (table[i].vtable == vtable)
            return table[i].original;
    return NULL;
}
// GUID_SysKeyboard / GUID_SysMouse and their emulated variants: {6F1D2B60,61,80..83 - D5A0 - 11CF - BFC7 - 444553540000}
static bool IsKeyboardOrMouse(const GUID* guid)
{
    static const BYTE tail[8] = {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00};
    if (!guid || guid->Data2 != 0xD5A0 || guid->Data3 != 0x11CF || memcmp(guid->Data4, tail, 8))
        return false;
    return guid->Data1 == 0x6F1D2B60 || guid->Data1 == 0x6F1D2B61 || (guid->Data1 >= 0x6F1D2B80 && guid->Data1 <= 0x6F1D2B83);
}
static HRESULT STDMETHODCALLTYPE H_DiSetCooperativeLevel(void* device, HWND window, DWORD flags)
{
    PFN_DiSetCooperativeLevel original = (PFN_DiSetCooperativeLevel)OriginalOf(device, g_coopHooks, g_coopCount);
    if (!original)
        return E_FAIL;
    bool pad = false;
    if (g_padLockReady && DesktopViewManaged()) {
        EnterCriticalSection(&g_padLock);
        pad = g_padDevices.count(device) != 0;
        LeaveCriticalSection(&g_padLock);
    }
    if (pad) {
        const DWORD changed = (flags & ~(DWORD)(DISCL_EXCLUSIVE | DISCL_FOREGROUND)) | DISCL_NONEXCLUSIVE | DISCL_BACKGROUND;
        static int logs = 0;
        if (logs++ < 6)
            Log("DirectInput: SetCooperativeLevel(0x%x) on a game controller -> 0x%x (read in the background: the window is not the foreground one while you are in the headset)", (unsigned)flags,
                (unsigned)changed);
        flags = changed;
    }
    return original(device, window, flags);
}
static HRESULT STDMETHODCALLTYPE H_DiCreateDevice(void* directInput, const GUID* guid, void** device, IUnknown* outer)
{
    PFN_DiCreateDevice original = (PFN_DiCreateDevice)OriginalOf(directInput, g_createDeviceHooks, g_createDeviceCount);
    if (!original)
        return E_FAIL;
    HRESULT hr = original(directInput, guid, device, outer);
    if (SUCCEEDED(hr) && device && *device && g_padLockReady) {
        const bool pad = !IsKeyboardOrMouse(guid);
        EnterCriticalSection(&g_padLock);
        if (pad)
            g_padDevices.insert(*device);
        else
            g_padDevices.erase(*device);
        LeaveCriticalSection(&g_padLock);
        HookSlot(*(void***)*device, 13, (void*)H_DiSetCooperativeLevel, g_coopHooks, &g_coopCount); // IDirectInputDevice8::SetCooperativeLevel
        static int logs = 0;
        if (logs++ < 12)
            Log("DirectInput: device %p created for {%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X} (%s)", *device, guid ? guid->Data1 : 0, guid ? guid->Data2 : 0, guid ? guid->Data3 : 0,
                guid ? guid->Data4[0] : 0, guid ? guid->Data4[1] : 0, guid ? guid->Data4[2] : 0, guid ? guid->Data4[3] : 0, guid ? guid->Data4[4] : 0, guid ? guid->Data4[5] : 0,
                guid ? guid->Data4[6] : 0, guid ? guid->Data4[7] : 0, pad ? "a game controller" : "keyboard or mouse");
    }
    return hr;
}
static HRESULT WINAPI H_DirectInput8Create(HINSTANCE instance, DWORD version, REFIID iid, LPVOID* out, LPUNKNOWN outer)
{
    HRESULT hr = g_realDirectInput8Create(instance, version, iid, out, outer);
    if (SUCCEEDED(hr) && out && *out) {
        HookSlot(*(void***)*out, 3, (void*)H_DiCreateDevice, g_createDeviceHooks, &g_createDeviceCount); // IDirectInput8::CreateDevice
        static int logs = 0;
        if (logs++ < 4)
            Log("DirectInput: DirectInput8Create -> %p", *out);
    }
    return hr;
}

struct HookEntry {
    const char* dll; // the import descriptor's name without ".dll" (compared by prefix), also the module the real function is taken from
    const char* name;
    void* hook;
    void** real;
};
static HookEntry g_hooks[] = {
    {"user32", "GetClientRect", (void*)H_GetClientRect, (void**)&g_realGetClientRect},
    {"user32", "CreateWindowExA", (void*)H_CreateWindowExA, (void**)&g_realCreateWindowExA},
    {"user32", "CreateWindowExW", (void*)H_CreateWindowExW, (void**)&g_realCreateWindowExW},
    {"user32", "GetForegroundWindow", (void*)H_GetForegroundWindow, (void**)&g_realGetForegroundWindow},
    {"user32", "SetCursorPos", (void*)H_SetCursorPos, (void**)&g_realSetCursorPos},
    {"dinput8", "DirectInput8Create", (void*)H_DirectInput8Create, (void**)&g_realDirectInput8Create},
};

static void PatchWindowImports(HMODULE mod)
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
        IMAGE_THUNK_DATA* oft = (IMAGE_THUNK_DATA*)(base + imp->OriginalFirstThunk);
        IMAGE_THUNK_DATA* ft = (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);
        for (; oft->u1.AddressOfData; oft++, ft++) {
            if (IMAGE_SNAP_BY_ORDINAL(oft->u1.Ordinal))
                continue;
            const char* name = (const char*)((IMAGE_IMPORT_BY_NAME*)(base + oft->u1.AddressOfData))->Name;
            for (const HookEntry& entry : g_hooks) {
                if (!*entry.real || _strnicmp(dllName, entry.dll, strlen(entry.dll)) || strcmp(name, entry.name) || (void*)ft->u1.Function == entry.hook)
                    continue;
                DWORD old;
                if (VirtualProtect(&ft->u1.Function, sizeof(void*), PAGE_READWRITE, &old)) {
                    ft->u1.Function = (ULONG_PTR)entry.hook;
                    VirtualProtect(&ft->u1.Function, sizeof(void*), old, &old);
                }
            }
        }
    }
}

void InstallWindowSizeSpoof(bool allModules)
{
    if (!g_cfg.enabled || !g_cfg.windowHooks || g_deviceCreated)
        return;
    static bool prepared = false;
    if (!prepared) {
        prepared = true;
        if (!GetModuleHandleA("user32.dll"))
            return;
        InitializeCriticalSection(&g_padLock);
        g_padLockReady = true;
        ApplyIniResolution();
        g_savedKnown = ReadSavedVideoSize(&g_savedWidth, &g_savedHeight, &g_deviceWindowed);
        if (g_cfg.startWidth >= 640 && g_cfg.startHeight >= 360) { // the game saves whatever size it was last reset to, clamped ones too
            g_savedKnown = true;
            g_savedWidth = (UINT)g_cfg.startWidth;
            g_savedHeight = (UINT)g_cfg.startHeight;
        }
        if (g_savedKnown) {
            g_intendedWidth = g_savedWidth;
            g_intendedHeight = g_savedHeight;
        }
        Log("window size spoof: start size %s (%ux%u)", g_savedKnown ? (g_cfg.startWidth ? "from SplitSecondVR.ini" : "from config_ss.cfg") : "not found",
            g_savedWidth, g_savedHeight);
    }
    for (const HookEntry& entry : g_hooks) { // (dinput8 may not be loaded at the first call: the hooks whose function is known are patched, the others at a later call)
        if (*entry.real)
            continue;
        char file[40];
        snprintf(file, sizeof(file), "%s.dll", entry.dll);
        HMODULE module = GetModuleHandleA(file);
        if (module)
            *entry.real = (void*)GetProcAddress(module, entry.name);
    }
    if (!allModules) {
        PatchWindowImports(GetModuleHandleA(NULL));
        return;
    }
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE)
        return;
    MODULEENTRY32 me;
    me.dwSize = sizeof(me);
    for (BOOL ok = Module32First(snap, &me); ok; ok = Module32Next(snap, &me))
        if (me.hModule != g_selfModule)
            PatchWindowImports(me.hModule);
    CloseHandle(snap);
}

void WindowSpoofIntendedSize(UINT width, UINT height)
{
    if (width < 320 || height < 240 || (width == g_intendedWidth && height == g_intendedHeight))
        return;
    g_intendedWidth = width;
    g_intendedHeight = height;
    Log("window size spoof: the game's size is now %ux%u", width, height);
}

void WindowSpoofWindowed(bool windowed)
{
    g_deviceWindowed = windowed;
}

void WindowSpoofDeviceCreated()
{
    g_deviceCreated = true;
}
