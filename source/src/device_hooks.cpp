// The IDirect3DDevice9 hooks of the Phase 0 build: every call is forwarded unchanged, after the probe has looked at it.
// (BlurVR's stereo hooks are in blur_reference\src\device_hooks.cpp and come back phase by phase.)
#include "device_hooks.h"
#include "config.h"
#include "core.h"
#include "d3d_hooks.h"
#include "desktop_view.h"
#include "display_modes.h"
#include "iat_hooks.h"
#include "probe.h"
#include "stereo.h"
#include "texture_pitch.h"
#include "vr_runtime.h"
#include "fps_mode.h"
#include "perf.h"
#include "watchdog.h"
#include "window_spoof.h"

// Around every draw call the game makes: the stereo dispatcher, timed when the probe is on (Num7, perf.h).
template <class F>
static HRESULT PerfRunDraw(IDirect3DDevice9* d, F fn)
{
    if (!g_perfActive)
        return StereoRunDraw(d, fn);
    PerfDrawBegin(d);
    unsigned calls = 0;
    HRESULT hr = StereoRunDraw(d, [&]() {
        long long t = PerfNow();
        HRESULT r = fn();
        PerfAddDriver(PerfNow() - t);
        calls++;
        return r;
    });
    PerfDrawEnd(calls);
    return hr;
}

static HRESULT STDMETHODCALLTYPE H_Present(IDirect3DDevice9* d, const RECT* a, const RECT* b, HWND w, const RGNDATA* r)
{
    PerfPresentStart(d);
    WatchdogPresent();
    FpsModePresent();
    ProbePresent(d);
    StereoOnPresent(d);
    VrOnPresent(d);
    PerfOnPresent(d);
    // The picture the player sees goes to the headset; the window on the desktop is only a mirror ([VR] DesktopView): a message or an eye's view painted into a corner
    // of the back buffer that is the only thing Present takes, or, between two updates of the message, no Present at all.
    RECT mirrorRect = {0, 0, 0, 0};
    bool mirrorRectUsed = false, skipPresent = false;
    DesktopViewBeforePresent(d, &mirrorRect, &mirrorRectUsed, &skipPresent);
    LARGE_INTEGER t0, t1, freq;
    QueryPerformanceCounter(&t0);
    typedef HRESULT(STDMETHODCALLTYPE * PFN_Present)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
    HRESULT hr = D3D_OK;
    if (!skipPresent) {
        hr = ORIG(PFN_Present, VT_Present)(d, mirrorRectUsed ? &mirrorRect : a, b, w, r);
        if (mirrorRectUsed && FAILED(hr)) { // the driver does not take a source rectangle: the whole back buffer from now on
            DesktopViewRectFailed();
            hr = ORIG(PFN_Present, VT_Present)(d, a, b, w, r);
        }
    }
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&freq);
    if (g_perfActive)
        PerfAddPresent(t1.QuadPart - t0.QuadPart);
    ProbePresentTimed((double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart);
    // an Ex device reports a covered or resized window with success codes a plain device never returns
    if (g_deviceIsEx && (hr == 0x08760878 /*S_PRESENT_OCCLUDED*/ || hr == 0x08760877 /*S_PRESENT_MODE_CHANGED*/))
        hr = D3D_OK;
    ImportHooksPoll(); // the game's protection may rewrite its import table late: patch again now and then
    return hr;
}

static HRESULT STDMETHODCALLTYPE H_Reset(IDirect3DDevice9* d, D3DPRESENT_PARAMETERS* pp)
{
    ProbeReset(d, true);
    StereoReleaseDeviceResources();
    VrReleaseDeviceResources();
    ReleaseTexturePitchState();
    DesktopViewReleaseResources();
    AdjustPresentParams(pp);
    if (pp) {
        Log("Reset requested: %ux%u windowed %d", pp->BackBufferWidth, pp->BackBufferHeight, (int)pp->Windowed);
        WindowSpoofWindowed(pp->Windowed != 0);
        if (pp->Windowed)
            WindowSpoofIntendedSize(pp->BackBufferWidth, pp->BackBufferHeight);
    }
    HRESULT hr = ORIG(HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*), VT_Reset)(d, pp);
    if (SUCCEEDED(hr)) {
        ProbeReset(d, false);
        DesktopViewDeviceReady(d);
    } else
        Log("Reset failed 0x%08x", (unsigned)hr);
    return hr;
}

// An Ex device has no managed pool.  The game's managed resources become default-pool ones that can be locked (dynamic usage),
// which is what the managed pool gave it: textures and buffers it fills by locking them once.  Counted and logged (the first of
// each kind, and every failure up to a limit) so a game that does something else with them shows up in the log.
static unsigned g_managedRemapped[5];
static unsigned g_remapFailures = 0;
static const char* const kManagedKinds[5] = {"texture", "volume texture", "cube texture", "vertex buffer", "index buffer"};
static void RemapManaged(int kind, DWORD& usage, D3DPOOL& pool)
{
    if (!g_deviceIsEx || pool != D3DPOOL_MANAGED)
        return;
    pool = D3DPOOL_DEFAULT;
    usage |= D3DUSAGE_DYNAMIC;
    if (g_managedRemapped[kind]++ == 0)
        Log("SharedTransport: first managed %s turned into a default-pool dynamic one", kManagedKinds[kind]);
}
static void NoteRemapResult(int kind, HRESULT hr, bool remapped, DWORD usage, UINT a, UINT b, int format)
{
    if (!remapped || SUCCEEDED(hr) || g_remapFailures++ >= 20)
        return;
    Log("SharedTransport: creating a remapped %s failed 0x%08x (usage 0x%x, %u x %u, format %d)", kManagedKinds[kind], (unsigned)hr, (unsigned)usage, a, b,
        format);
}

static HRESULT STDMETHODCALLTYPE H_CreateTexture(IDirect3DDevice9* d, UINT w, UINT h, UINT lv, DWORD usage, D3DFORMAT f, D3DPOOL pool,
                                                 IDirect3DTexture9** pp, HANDLE* sh)
{
    ProbeNoteThread("CreateTexture");
    bool remapped = g_deviceIsEx && pool == D3DPOOL_MANAGED;
    D3DPOOL originalPool = pool;
    DWORD originalUsage = usage;
    RemapManaged(0, usage, pool);
    HRESULT hr = ORIG(PFN_CreateTexture, VT_CreateTexture)(d, w, h, lv, usage, f, pool, pp, sh);
    NoteRemapResult(0, hr, remapped, usage, w, h, (int)f);
    if (SUCCEEDED(hr) && pp && *pp) {
        if (g_deviceIsEx)
            NoteTextureCreated(*pp, w, h, f, remapped);
        ProbeTextureCreated(*pp, w, h, lv, originalUsage, f, originalPool, remapped);
    }
    return hr;
}
static HRESULT STDMETHODCALLTYPE H_CreateVolumeTexture(IDirect3DDevice9* d, UINT w, UINT h, UINT depth, UINT lv, DWORD usage, D3DFORMAT f, D3DPOOL pool,
                                                       IDirect3DVolumeTexture9** pp, HANDLE* sh)
{
    ProbeNoteThread("CreateVolumeTexture");
    bool remapped = g_deviceIsEx && pool == D3DPOOL_MANAGED;
    D3DPOOL originalPool = pool;
    RemapManaged(1, usage, pool);
    HRESULT hr = ORIG(PFN_CreateVolumeTexture, VT_CreateVolumeTexture)(d, w, h, depth, lv, usage, f, pool, pp, sh);
    NoteRemapResult(1, hr, remapped, usage, w, h, (int)f);
    if (SUCCEEDED(hr) && pp && *pp) {
        NoteVolumeTextureCreated(*pp, w, h, depth, f, remapped);
        ProbeVolumeCreated(w, h, depth, lv, usage, f, originalPool);
    }
    return hr;
}
static HRESULT STDMETHODCALLTYPE H_CreateCubeTexture(IDirect3DDevice9* d, UINT edge, UINT lv, DWORD usage, D3DFORMAT f, D3DPOOL pool,
                                                     IDirect3DCubeTexture9** pp, HANDLE* sh)
{
    ProbeNoteThread("CreateCubeTexture");
    bool remapped = g_deviceIsEx && pool == D3DPOOL_MANAGED;
    D3DPOOL originalPool = pool;
    RemapManaged(2, usage, pool);
    HRESULT hr = ORIG(PFN_CreateCubeTexture, VT_CreateCubeTexture)(d, edge, lv, usage, f, pool, pp, sh);
    NoteRemapResult(2, hr, remapped, usage, edge, edge, (int)f);
    if (SUCCEEDED(hr) && pp && *pp) {
        NoteCubeTextureCreated(*pp, edge, f, remapped);
        ProbeCubeCreated(edge, lv, usage, f, originalPool);
    }
    return hr;
}
static HRESULT STDMETHODCALLTYPE H_CreateVertexBuffer(IDirect3DDevice9* d, UINT length, DWORD usage, DWORD fvf, D3DPOOL pool, IDirect3DVertexBuffer9** pp,
                                                      HANDLE* sh)
{
    ProbeNoteThread("CreateVertexBuffer");
    bool remapped = g_deviceIsEx && pool == D3DPOOL_MANAGED;
    D3DPOOL originalPool = pool;
    RemapManaged(3, usage, pool);
    HRESULT hr = ORIG(PFN_CreateVertexBuffer, VT_CreateVertexBuffer)(d, length, usage, fvf, pool, pp, sh);
    NoteRemapResult(3, hr, remapped, usage, length, 0, (int)fvf);
    if (SUCCEEDED(hr))
        ProbeBufferCreated(false, length, usage, originalPool);
    return hr;
}
static HRESULT STDMETHODCALLTYPE H_CreateIndexBuffer(IDirect3DDevice9* d, UINT length, DWORD usage, D3DFORMAT f, D3DPOOL pool, IDirect3DIndexBuffer9** pp,
                                                     HANDLE* sh)
{
    ProbeNoteThread("CreateIndexBuffer");
    bool remapped = g_deviceIsEx && pool == D3DPOOL_MANAGED;
    D3DPOOL originalPool = pool;
    RemapManaged(4, usage, pool);
    HRESULT hr = ORIG(PFN_CreateIndexBuffer, VT_CreateIndexBuffer)(d, length, usage, f, pool, pp, sh);
    NoteRemapResult(4, hr, remapped, usage, length, 0, (int)f);
    if (SUCCEEDED(hr))
        ProbeBufferCreated(true, length, usage, originalPool);
    return hr;
}

typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateRenderTarget)(IDirect3DDevice9*, UINT, UINT, D3DFORMAT, D3DMULTISAMPLE_TYPE, DWORD, BOOL, IDirect3DSurface9**, HANDLE*);
static HRESULT STDMETHODCALLTYPE H_CreateRenderTarget(IDirect3DDevice9* d, UINT w, UINT h, D3DFORMAT f, D3DMULTISAMPLE_TYPE ms, DWORD q, BOOL lockable,
                                                      IDirect3DSurface9** pp, HANDLE* sh)
{
    ProbeNoteThread("CreateRenderTarget");
    HRESULT hr = ORIG(PFN_CreateRenderTarget, VT_CreateRenderTarget)(d, w, h, f, ms, q, lockable, pp, sh);
    if (SUCCEEDED(hr) && pp && *pp)
        ProbeSurfaceCreated(*pp, "CreateRenderTarget", w, h, f, ms);
    return hr;
}
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateDepthStencilSurface)(IDirect3DDevice9*, UINT, UINT, D3DFORMAT, D3DMULTISAMPLE_TYPE, DWORD, BOOL, IDirect3DSurface9**,
                                                                  HANDLE*);
static HRESULT STDMETHODCALLTYPE H_CreateDepthStencilSurface(IDirect3DDevice9* d, UINT w, UINT h, D3DFORMAT f, D3DMULTISAMPLE_TYPE ms, DWORD q, BOOL discard,
                                                             IDirect3DSurface9** pp, HANDLE* sh)
{
    ProbeNoteThread("CreateDepthStencilSurface");
    HRESULT hr = ORIG(PFN_CreateDepthStencilSurface, VT_CreateDepthStencilSurface)(d, w, h, f, ms, q, discard, pp, sh);
    if (SUCCEEDED(hr) && pp && *pp)
        ProbeSurfaceCreated(*pp, "CreateDepthStencilSurface", w, h, f, ms);
    return hr;
}

typedef HRESULT(STDMETHODCALLTYPE* PFN_StretchRect)(IDirect3DDevice9*, IDirect3DSurface9*, const RECT*, IDirect3DSurface9*, const RECT*, D3DTEXTUREFILTERTYPE);
static HRESULT STDMETHODCALLTYPE H_StretchRect(IDirect3DDevice9* d, IDirect3DSurface9* src, const RECT* sr, IDirect3DSurface9* dst, const RECT* dr,
                                               D3DTEXTUREFILTERTYPE filter)
{
    ProbeStretchRect(src, sr, dst, dr);
    return ORIG(PFN_StretchRect, VT_StretchRect)(d, src, sr, dst, dr, filter);
}
static HRESULT STDMETHODCALLTYPE H_ColorFill(IDirect3DDevice9* d, IDirect3DSurface9* s, const RECT* r, D3DCOLOR c)
{
    ProbeColorFill(s, c);
    return ORIG(PFN_ColorFill, VT_ColorFill)(d, s, r, c);
}

static HRESULT STDMETHODCALLTYPE H_SetRenderTarget(IDirect3DDevice9* d, DWORD idx, IDirect3DSurface9* s)
{
    HRESULT hr = ORIG(PFN_SetRenderTarget, VT_SetRenderTarget)(d, idx, s);
    if (SUCCEEDED(hr)) {
        ProbeSetRenderTarget(d, idx, s);
        StereoAfterSetRenderTarget(d, idx);
    }
    return hr;
}
static HRESULT STDMETHODCALLTYPE H_GetRenderTarget(IDirect3DDevice9* d, DWORD idx, IDirect3DSurface9** out)
{
    return StereoGetRenderTarget(d, idx, out);
}
static HRESULT STDMETHODCALLTYPE H_SetDepthStencilSurface(IDirect3DDevice9* d, IDirect3DSurface9* s)
{
    HRESULT hr = ORIG(PFN_SetDepthStencilSurface, VT_SetDepthStencilSurface)(d, s);
    if (SUCCEEDED(hr)) {
        ProbeSetDepthStencil(s);
        StereoAfterSetDepthStencil(d);
    }
    return hr;
}
static HRESULT STDMETHODCALLTYPE H_Clear(IDirect3DDevice9* d, DWORD count, const D3DRECT* rects, DWORD flags, D3DCOLOR color, float z, DWORD stencil)
{
    ProbeClear(count, flags, color, z, stencil);
    return ORIG(PFN_Clear, VT_Clear)(d, count, rects, flags, color, z, stencil);
}
static HRESULT STDMETHODCALLTYPE H_SetViewport(IDirect3DDevice9* d, const D3DVIEWPORT9* vp)
{
    HRESULT hr = ORIG(PFN_SetViewport, VT_SetViewport)(d, vp);
    if (SUCCEEDED(hr))
        ProbeSetViewport(vp);
    return hr;
}
static HRESULT STDMETHODCALLTYPE H_SetRenderState(IDirect3DDevice9* d, D3DRENDERSTATETYPE st, DWORD v)
{
    ProbeSetRenderState(st, v);
    return ORIG(PFN_SetRenderState, VT_SetRenderState)(d, st, StereoFilterRenderState(st, v));
}
static HRESULT STDMETHODCALLTYPE H_SetScissorRect(IDirect3DDevice9* d, const RECT* r)
{
    HRESULT hr = ORIG(PFN_SetScissorRect, VT_SetScissorRect)(d, r);
    if (SUCCEEDED(hr))
        ProbeSetScissor(r);
    return hr;
}
static HRESULT STDMETHODCALLTYPE H_SetTexture(IDirect3DDevice9* d, DWORD stage, IDirect3DBaseTexture9* t)
{
    ProbeSetTexture(stage, t);
    return ORIG(PFN_SetTexture, VT_SetTexture)(d, stage, t);
}

typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateShader)(IDirect3DDevice9*, const DWORD*, void**);
static HRESULT STDMETHODCALLTYPE H_CreateVertexShader(IDirect3DDevice9* d, const DWORD* fn, IDirect3DVertexShader9** out)
{
    ProbeNoteThread("CreateVertexShader");
    HRESULT hr = ORIG(PFN_CreateShader, VT_CreateVertexShader)(d, fn, (void**)out);
    if (SUCCEEDED(hr) && out && *out && fn)
        ProbeShaderCreated(*out, false, fn);
    return hr;
}
static HRESULT STDMETHODCALLTYPE H_CreatePixelShader(IDirect3DDevice9* d, const DWORD* fn, IDirect3DPixelShader9** out)
{
    ProbeNoteThread("CreatePixelShader");
    HRESULT hr = ORIG(PFN_CreateShader, VT_CreatePixelShader)(d, fn, (void**)out);
    if (SUCCEEDED(hr) && out && *out && fn)
        ProbeShaderCreated(*out, true, fn);
    return hr;
}
static HRESULT STDMETHODCALLTYPE H_SetVertexShader(IDirect3DDevice9* d, IDirect3DVertexShader9* s)
{
    HRESULT hr = ORIG(PFN_SetVertexShader, VT_SetVertexShader)(d, s);
    if (SUCCEEDED(hr))
        ProbeSetShader(false, s);
    return hr;
}
static HRESULT STDMETHODCALLTYPE H_SetPixelShader(IDirect3DDevice9* d, IDirect3DPixelShader9* s)
{
    HRESULT hr = ORIG(PFN_SetPixelShader, VT_SetPixelShader)(d, s);
    if (SUCCEEDED(hr))
        ProbeSetShader(true, s);
    return hr;
}
static HRESULT STDMETHODCALLTYPE H_SetVertexShaderConstantF(IDirect3DDevice9* d, UINT start, const float* data, UINT count)
{
    ProbeSetShaderConstants(false, start, data, count);
    return ORIG(PFN_SetShaderConstantF, VT_SetVertexShaderConstantF)(d, start, data, count);
}
static HRESULT STDMETHODCALLTYPE H_SetPixelShaderConstantF(IDirect3DDevice9* d, UINT start, const float* data, UINT count)
{
    ProbeSetShaderConstants(true, start, data, count);
    return ORIG(PFN_SetShaderConstantF, VT_SetPixelShaderConstantF)(d, start, data, count);
}

typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateVertexDeclaration)(IDirect3DDevice9*, const D3DVERTEXELEMENT9*, IDirect3DVertexDeclaration9**);
static HRESULT STDMETHODCALLTYPE H_CreateVertexDeclaration(IDirect3DDevice9* d, const D3DVERTEXELEMENT9* e, IDirect3DVertexDeclaration9** out)
{
    ProbeVertexDeclaration(e);
    return ORIG(PFN_CreateVertexDeclaration, VT_CreateVertexDeclaration)(d, e, out);
}
typedef HRESULT(STDMETHODCALLTYPE* PFN_SetStreamSourceFreq)(IDirect3DDevice9*, UINT, UINT);
static HRESULT STDMETHODCALLTYPE H_SetStreamSourceFreq(IDirect3DDevice9* d, UINT stream, UINT divider)
{
    ProbeSetStreamFreq(stream, divider);
    return ORIG(PFN_SetStreamSourceFreq, VT_SetStreamSourceFreq)(d, stream, divider);
}
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateQuery)(IDirect3DDevice9*, D3DQUERYTYPE, IDirect3DQuery9**);
static HRESULT STDMETHODCALLTYPE H_CreateQuery(IDirect3DDevice9* d, D3DQUERYTYPE type, IDirect3DQuery9** out)
{
    HRESULT hr = ORIG(PFN_CreateQuery, VT_CreateQuery)(d, type, out);
    ProbeQueryCreated(type);
    return hr;
}

static HRESULT STDMETHODCALLTYPE H_DrawPrimitive(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, UINT s, UINT c)
{
    ProbeNoteThread("DrawPrimitive");
    ProbeDraw(PDK_Primitive, t, c, 0);
    auto fn = ORIG(HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT), VT_DrawPrimitive);
    return PerfRunDraw(d, [&]() { return fn(d, t, s, c); });
}
static HRESULT STDMETHODCALLTYPE H_DrawIndexedPrimitive(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, INT bv, UINT mv, UINT nv, UINT si, UINT pc)
{
    ProbeNoteThread("DrawIndexedPrimitive");
    ProbeDraw(PDK_Indexed, t, pc, nv);
    auto fn = ORIG(HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT), VT_DrawIndexedPrimitive);
    return PerfRunDraw(d, [&]() { return fn(d, t, bv, mv, nv, si, pc); });
}
static HRESULT STDMETHODCALLTYPE H_DrawPrimitiveUP(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, UINT pc, const void* v, UINT st)
{
    ProbeNoteThread("DrawPrimitiveUP");
    ProbeDraw(PDK_PrimitiveUP, t, pc, 0);
    auto fn = ORIG(HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, const void*, UINT), VT_DrawPrimitiveUP);
    return PerfRunDraw(d, [&]() { return fn(d, t, pc, v, st); });
}
static HRESULT STDMETHODCALLTYPE H_DrawIndexedPrimitiveUP(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, UINT mv, UINT nv, UINT pc, const void* id, D3DFORMAT f,
                                                          const void* vd, UINT st)
{
    ProbeNoteThread("DrawIndexedPrimitiveUP");
    ProbeDraw(PDK_IndexedUP, t, pc, nv);
    auto fn = ORIG(HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT, UINT, const void*, D3DFORMAT, const void*, UINT),
                   VT_DrawIndexedPrimitiveUP);
    return PerfRunDraw(d, [&]() { return fn(d, t, mv, nv, pc, id, f, vd, st); });
}

static bool g_deviceHooked = false;

void HookDevice(IDirect3DDevice9* dev)
{
    void** vt = *(void***)dev;
    if (g_deviceHooked)
        return;
#define HK(idx, fn) PatchVtable(vt, idx, (void*)fn, &g_deviceOriginals[idx])
    if (g_deviceIsEx) { // an Ex device has no managed pool: these keep the game's managed resources working (and they are logged)
        HK(VT_CreateTexture, H_CreateTexture);
        HK(VT_CreateVolumeTexture, H_CreateVolumeTexture);
        HK(VT_CreateCubeTexture, H_CreateCubeTexture);
        HK(VT_CreateVertexBuffer, H_CreateVertexBuffer);
        HK(VT_CreateIndexBuffer, H_CreateIndexBuffer);
        HK(VT_Present, H_Present); // (the occluded / mode-changed success codes of an Ex device)
        HK(VT_Reset, H_Reset);
    }
    if (g_cfg.deviceHooks) {
        HK(VT_Reset, H_Reset);
        HK(VT_Present, H_Present);
        HK(VT_CreateTexture, H_CreateTexture);
        HK(VT_CreateVolumeTexture, H_CreateVolumeTexture);
        HK(VT_CreateCubeTexture, H_CreateCubeTexture);
        HK(VT_CreateVertexBuffer, H_CreateVertexBuffer);
        HK(VT_CreateIndexBuffer, H_CreateIndexBuffer);
        HK(VT_CreateRenderTarget, H_CreateRenderTarget);
        HK(VT_CreateDepthStencilSurface, H_CreateDepthStencilSurface);
        HK(VT_StretchRect, H_StretchRect);
        HK(VT_ColorFill, H_ColorFill);
        HK(VT_SetRenderTarget, H_SetRenderTarget);
        HK(VT_GetRenderTarget, H_GetRenderTarget);
        HK(VT_SetDepthStencilSurface, H_SetDepthStencilSurface);
        HK(VT_Clear, H_Clear);
        HK(VT_SetViewport, H_SetViewport);
        HK(VT_SetTexture, H_SetTexture);
        HK(VT_SetRenderState, H_SetRenderState);
        HK(VT_SetScissorRect, H_SetScissorRect);
        HK(VT_CreateVertexShader, H_CreateVertexShader);
        HK(VT_SetVertexShader, H_SetVertexShader);
        HK(VT_SetVertexShaderConstantF, H_SetVertexShaderConstantF);
        HK(VT_CreatePixelShader, H_CreatePixelShader);
        HK(VT_SetPixelShader, H_SetPixelShader);
        HK(VT_SetPixelShaderConstantF, H_SetPixelShaderConstantF);
        HK(VT_DrawPrimitive, H_DrawPrimitive);
        HK(VT_DrawIndexedPrimitive, H_DrawIndexedPrimitive);
        HK(VT_DrawPrimitiveUP, H_DrawPrimitiveUP);
        HK(VT_DrawIndexedPrimitiveUP, H_DrawIndexedPrimitiveUP);
        HK(VT_CreateVertexDeclaration, H_CreateVertexDeclaration);
        HK(VT_SetStreamSourceFreq, H_SetStreamSourceFreq);
        HK(VT_CreateQuery, H_CreateQuery);
    }
#undef HK
    g_deviceHooked = true;
    Log("device vtable hooked (%s)", g_cfg.deviceHooks ? "probe hooks" : "only what an Ex device needs");
}
