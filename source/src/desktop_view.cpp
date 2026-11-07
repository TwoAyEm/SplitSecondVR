// [VR] DesktopView: see desktop_view.h.
#include "desktop_view.h"
#include "config.h"
#include "core.h"
#include "desktop_message.h"
#include "vr_runtime.h"
#include "window_spoof.h"

namespace {
bool g_usable = false;      // the device is a windowed COPY one: Present takes a source rectangle
bool g_rectFailed = false;  // the driver refused a source rectangle
HWND g_window = NULL;       // the device's focus window
bool g_engaged = false;     // the window has been given its shape (only once the headset runs)
int g_appliedMode = -1;
const int kMessageWidth = 1280, kMessageHeight = 720; // the window of DesktopView=off: its client size (smaller on a small monitor)
}

bool DesktopViewManaged()
{
    return g_cfg.enabled && g_cfg.stereo && g_cfg.sharedTransport;
}

void DesktopViewAdjustParams(D3DPRESENT_PARAMETERS* pp)
{
    if (!pp || !DesktopViewManaged())
        return;
    g_usable = false;
    if (pp->MultiSampleType != D3DMULTISAMPLE_NONE) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            Log("DesktopView: the game's device is multisampled, so it is left as it is (the window shows the game's picture)");
        }
        return;
    }
    if (!pp->Windowed) {
        Log("DesktopView: %ux%u asked for as exclusive full screen -> windowed (the window is shaped by DesktopView=%s)", pp->BackBufferWidth, pp->BackBufferHeight,
            g_cfg.desktopView == kDesktopViewOff ? "off" : g_cfg.desktopView == kDesktopViewLeft ? "left" : g_cfg.desktopView == kDesktopViewRight ? "right" : "both");
        pp->Windowed = TRUE;
        pp->FullScreen_RefreshRateInHz = 0;
    }
    if (pp->SwapEffect != D3DSWAPEFFECT_COPY || pp->BackBufferCount > 1) {
        Log("DesktopView: swap effect %d with %u back buffers -> copy with one (Present takes a piece of the back buffer)", (int)pp->SwapEffect, (unsigned)pp->BackBufferCount);
        pp->SwapEffect = D3DSWAPEFFECT_COPY;
        pp->BackBufferCount = 1;
    }
    g_usable = true;
}

// The real client size of the window (this module's own GetClientRect: the game is told the size it asked for, window_spoof.cpp).
static bool WindowClient(IDirect3DDevice9* device, UINT* width, UINT* height)
{
    D3DDEVICE_CREATION_PARAMETERS creation;
    RECT client;
    if (FAILED(device->GetCreationParameters(&creation)) || !creation.hFocusWindow || !GetClientRect(creation.hFocusWindow, &client))
        return false;
    *width = (UINT)(client.right - client.left);
    *height = (UINT)(client.bottom - client.top);
    return *width >= 64 && *height >= 64; // (smaller: minimised)
}

// ---- the window --------------------------------------------------------------------------------------------------------------------------------------------
static const DWORD kStyleMask = WS_POPUP | WS_CAPTION | WS_THICKFRAME | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_BORDER | WS_DLGFRAME;

// The style and the outer rectangle the window should have: a borderless one over the whole monitor for the eye modes, a small captioned one for the message.
static void WantedWindow(HWND window, int mode, DWORD* style, RECT* outer)
{
    MONITORINFO info;
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoA(MonitorFromWindow(window, MONITOR_DEFAULTTOPRIMARY), &info)) {
        SetRect(&info.rcMonitor, 0, 0, 1920, 1080);
        info.rcWork = info.rcMonitor;
    }
    if (mode != kDesktopViewOff) {
        *style = WS_POPUP;
        *outer = info.rcMonitor;
        return;
    }
    *style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    const int workWidth = info.rcWork.right - info.rcWork.left, workHeight = info.rcWork.bottom - info.rcWork.top;
    int width = kMessageWidth, height = kMessageHeight;
    if (width > workWidth * 3 / 4) { // a small monitor: the same shape, smaller
        width = workWidth * 3 / 4;
        height = width * kMessageHeight / kMessageWidth;
    }
    RECT rect = {0, 0, width, height};
    AdjustWindowRect(&rect, *style, FALSE);
    const int outerWidth = rect.right - rect.left, outerHeight = rect.bottom - rect.top;
    outer->left = info.rcWork.left + (workWidth - outerWidth) / 2;
    outer->top = info.rcWork.top + (workHeight - outerHeight) / 2;
    outer->right = outer->left + outerWidth;
    outer->bottom = outer->top + outerHeight;
}

static bool Intersects(const RECT& a, const RECT& b)
{
    return a.left < b.right && b.left < a.right && a.top < b.bottom && b.top < a.bottom;
}

// Called every Present while the headset runs: the window has the shape of the mode (the game, the window manager or the user may have changed it).
static volatile LONG g_userMinimized = 0;
void DesktopViewNoteUserMinimize()
{
    InterlockedExchange(&g_userMinimized, 1);
}

static void KeepWindow(HWND window, int mode)
{
    if (!window || !IsWindow(window))
        return;
    if (IsIconic(window)) {
        // minimised by the game itself (it does that when it loses the foreground) while the headset runs: brought back, without taking the focus
        if (g_userMinimized || !VrIsActive())
            return;
        static int logs = 0;
        if (logs++ < 6)
            Log("DesktopView: the game's window was minimised (not by the minimise button) - restored");
        ShowWindow(window, SW_SHOWNOACTIVATE);
        return;
    }
    InterlockedExchange(&g_userMinimized, 0);
    DWORD style = (DWORD)GetWindowLongPtrA(window, GWL_STYLE);
    DWORD wantStyle;
    RECT want, current;
    WantedWindow(window, mode, &wantStyle, &want);
    GetWindowRect(window, &current);
    const bool changedMode = g_appliedMode != mode;
    const bool styleOk = (style & kStyleMask) == (wantStyle & kStyleMask);
    bool placeOk;
    const int wantWidth = want.right - want.left, wantHeight = want.bottom - want.top;
    const bool sizeOk = current.right - current.left == wantWidth && current.bottom - current.top == wantHeight;
    if (mode == kDesktopViewOff) { // the user may move it; it only has to be on a monitor
        MONITORINFO info;
        info.cbSize = sizeof(info);
        placeOk = GetMonitorInfoA(MonitorFromWindow(window, MONITOR_DEFAULTTONULL), &info) && Intersects(current, info.rcWork);
    } else
        placeOk = current.left == want.left && current.top == want.top;
    if (styleOk && sizeOk && placeOk && !changedMode && g_engaged)
        return;
    SetWindowLongPtrA(window, GWL_STYLE, (LONG_PTR)(((style & ~kStyleMask) | (wantStyle & kStyleMask)) | WS_VISIBLE));
    LONG_PTR ex = GetWindowLongPtrA(window, GWL_EXSTYLE);
    SetWindowLongPtrA(window, GWL_EXSTYLE, ex & ~(LONG_PTR)WS_EX_TOPMOST);
    UINT flags = SWP_FRAMECHANGED | SWP_NOACTIVATE | SWP_SHOWWINDOW;
    int x = want.left, y = want.top;
    if (mode == kDesktopViewOff && placeOk && !changedMode && g_engaged) { // (somebody changed its size or style; the user's place stays)
        x = current.left;
        y = current.top;
    }
    g_engaged = true;
    g_appliedMode = mode;
    SetWindowPos(window, mode == kDesktopViewOff ? HWND_NOTOPMOST : HWND_TOP, x, y, wantWidth, wantHeight, flags);
    static int logs = 0;
    if (logs++ < 12)
        Log("DesktopView: the game's window %p is now %s: %d,%d %dx%d (style 0x%08x)", (void*)window,
            mode == kDesktopViewOff ? "a small window for the message" : "borderless over the monitor", x, y, wantWidth, wantHeight, (unsigned)(wantStyle | WS_VISIBLE));
}

// The shape of the window: that of DesktopView once the headset runs; before that (no headset yet, SteamVR starting) the game is flat, and its window covers the
// monitor so that the picture fits the screen whatever size the game asked for.
static int EffectiveMode()
{
    return VrIsActive() ? g_cfg.desktopView : kDesktopViewBoth;
}

void DesktopViewConstrain(HWND window, WINDOWPOS* pos)
{
    if (!g_engaged || window != g_window || !pos)
        return;
    const int mode = EffectiveMode();
    DWORD style;
    RECT want;
    WantedWindow(window, mode, &style, &want);
    if (!(pos->flags & SWP_NOSIZE)) {
        pos->cx = want.right - want.left;
        pos->cy = want.bottom - want.top;
    }
    if (mode != kDesktopViewOff && !(pos->flags & SWP_NOMOVE)) {
        pos->x = want.left;
        pos->y = want.top;
    }
}

void DesktopViewDeviceReady(IDirect3DDevice9* device)
{
    D3DDEVICE_CREATION_PARAMETERS creation;
    if (!device || FAILED(device->GetCreationParameters(&creation)))
        return;
    if (creation.hFocusWindow != g_window) { // (a Reset keeps the window and so the place the user gave it; KeepWindow still restores its style and size)
        g_window = creation.hFocusWindow;
        g_engaged = false;
        g_appliedMode = -1;
    }
    if (g_window && DesktopViewManaged()) {
        WindowSpoofAdopt(g_window); // (the game is told its window is the size it asked for, whatever shape this module gives it)
        RECT r = {0, 0, 0, 0};
        GetWindowRect(g_window, &r);
        Log("DesktopView: focus window %p, style 0x%08x ex 0x%08x, %ldx%ld at %ld,%ld (device %s)", (void*)g_window, (unsigned)GetWindowLongPtrA(g_window, GWL_STYLE),
            (unsigned)GetWindowLongPtrA(g_window, GWL_EXSTYLE), r.right - r.left, r.bottom - r.top, r.left, r.top, g_usable ? "windowed, copy" : "not changed");
    }
}

// ---- the eyes ------------------------------------------------------------------------------------------------------------------------------------------------
// One eye's view, or both side by side, from this frame's copy for the headset, into the top-left corner of the back buffer at the window's own size.
static bool PaintEyes(IDirect3DDevice9* device, RECT* presented)
{
    IDirect3DSurface9* source = NULL;
    UINT sourceWidth = 0, sourceHeight = 0;
    bool stereo = false;
    if (!VrDesktopSource(&source, &sourceWidth, &sourceHeight, &stereo) || !stereo || !source || !sourceWidth || !sourceHeight)
        return false; // (a flat picture - menus, loading screens - is presented whole)
    UINT windowWidth, windowHeight;
    if (!WindowClient(device, &windowWidth, &windowHeight))
        return false;
    IDirect3DSurface9* backBuffer = NULL;
    if (FAILED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer)) || !backBuffer)
        return false;
    bool ok = false;
    D3DSURFACE_DESC desc;
    if (SUCCEEDED(backBuffer->GetDesc(&desc)) && desc.MultiSampleType == D3DMULTISAMPLE_NONE) {
        // at the window's own size (no more than the back buffer: scaled down by the same factor in both directions otherwise): Present then handles only those pixels
        const double scale = fmin(1.0, fmin((double)desc.Width / windowWidth, (double)desc.Height / windowHeight));
        RECT dest = {0, 0, (LONG)(windowWidth * scale), (LONG)(windowHeight * scale)};
        if (dest.right >= 64 && dest.bottom >= 64) {
            if (g_cfg.desktopView == kDesktopViewBoth) { // the whole picture, in its own shape, black bars where the window's shape needs them
                RECT fit = dest;
                const double aspect = (double)sourceWidth / sourceHeight, destAspect = (double)dest.right / dest.bottom;
                if (aspect > destAspect) {
                    const LONG height = (LONG)(dest.right / aspect);
                    fit.top = (dest.bottom - height) / 2;
                    fit.bottom = fit.top + height;
                } else {
                    const LONG width = (LONG)(dest.bottom * aspect);
                    fit.left = (dest.right - width) / 2;
                    fit.right = fit.left + width;
                }
                ok = SUCCEEDED(device->ColorFill(backBuffer, &dest, 0xFF000000)) && SUCCEEDED(device->StretchRect(source, NULL, backBuffer, &fit, D3DTEXF_LINEAR));
            } else {
                // the eye's picture is flat (a tangent box, no lens warp): the window shows the largest piece around the view straight ahead that has the window's shape
                const int eye = g_cfg.desktopView == kDesktopViewRight ? 1 : 0;
                const VrEyeInfo box = VrGetEyeInfo(eye);
                const double tanW = box.right - box.left, tanH = box.up + box.down;
                if (tanW > 0 && tanH > 0) {
                    const double ahead = -box.left / tanW, top = box.up / tanH, aspect = (double)windowWidth / windowHeight;
                    double half = fmin(fmin(-box.left, box.right), fmin(box.up, box.down) * aspect); // half the width, as a tangent
                    const double halfHeight = half / aspect, eyeWidth = sourceWidth / 2.0, eyeHeight = sourceHeight;
                    const double centreX = eye * eyeWidth + ahead * eyeWidth, centreY = top * eyeHeight;
                    const double reachX = half / tanW * eyeWidth, reachY = halfHeight / tanH * eyeHeight;
                    RECT crop = {(LONG)(centreX - reachX), (LONG)(centreY - reachY), (LONG)(centreX + reachX), (LONG)(centreY + reachY)};
                    ok = crop.right - crop.left >= 16 && crop.bottom - crop.top >= 16 && SUCCEEDED(device->StretchRect(source, &crop, backBuffer, &dest, D3DTEXF_LINEAR));
                }
            }
            if (ok)
                *presented = dest;
        }
    }
    backBuffer->Release();
    return ok;
}

void DesktopViewBeforePresent(IDirect3DDevice9* device, RECT* source, bool* useRect, bool* skip)
{
    *useRect = false;
    *skip = false;
    if (!DesktopViewManaged() || !g_window)
        return;
    const int mode = EffectiveMode();
    KeepWindow(g_window, mode);
    if (!VrIsActive() || !g_usable || g_rectFailed)
        return; // (the whole back buffer, stretched over the window, as the game draws it)
    if (mode == kDesktopViewOff) {
        if (DesktopMessageFailed())
            return;
        *skip = !DesktopMessageDue(device);
        if (!*skip)
            *useRect = DesktopMessagePaint(device, source);
        return;
    }
    *useRect = PaintEyes(device, source);
}


void DesktopViewRectFailed()
{
    if (!g_rectFailed)
        Log("DesktopView: Present with a source rectangle failed - the whole back buffer is presented from now on");
    g_rectFailed = true;
}

HWND DesktopViewInputWindow()
{
    return DesktopViewManaged() && g_window && VrIsActive() ? g_window : NULL;
}

void DesktopViewReleaseResources()
{
    ReleaseDesktopMessage();
}
