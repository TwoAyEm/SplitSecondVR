// The observation layer of the Phase 0 build: what the game asks Direct3D 9 to do, summarised in the log, in the shader summary
// file and in frame captures.  Nothing here changes what the game draws.
//
//   SplitSecondVR.log             start-up facts (device, caps, modes, files, movies, windows), a stats line per second, one-off events
//   SplitSecondVR_shaders.txt     every constant name the game's shaders use with its register, and the shader families
//   SplitSecondVR_capture_N.txt   a pass list (render targets, draw counts, shaders) followed by every draw/state command of 1-2 frames
#pragma once
#include "common.h"
#include "ctab.h"

extern bool g_probeCapturing;   // a frame capture is running: the draw hook calls ProbeDrawSlow
extern unsigned g_probeDraws[4]; // draws this second by kind: DrawPrimitive, DrawIndexedPrimitive, ...UP, ...UP

void ProbeInit();
// The device exists: log its parameters and capabilities.
void ProbeDeviceCreated(IDirect3DDevice9* device, DWORD flags, const D3DPRESENT_PARAMETERS* pp, bool isEx);
// Which thread issued this call; logs the first calls from a thread other than the device's.
void ProbeNoteThread(const char* op);

// ---- resources
void ProbeTextureCreated(void* texture, UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT format, D3DPOOL pool, bool remapped);
void ProbeVolumeCreated(UINT w, UINT h, UINT depth, UINT levels, DWORD usage, D3DFORMAT format, D3DPOOL pool);
void ProbeCubeCreated(UINT edge, UINT levels, DWORD usage, D3DFORMAT format, D3DPOOL pool);
void ProbeBufferCreated(bool index, UINT length, DWORD usage, D3DPOOL pool);
void ProbeSurfaceCreated(void* surface, const char* kind, UINT w, UINT h, D3DFORMAT format, D3DMULTISAMPLE_TYPE ms);
void ProbeVertexDeclaration(const D3DVERTEXELEMENT9* elements);
void ProbeQueryCreated(D3DQUERYTYPE type);
void ProbeFormatCheck(D3DDEVTYPE type, D3DFORMAT adapterFormat, DWORD usage, D3DRESOURCETYPE rtype, D3DFORMAT format, HRESULT hr);

// ---- shaders and state
void ProbeShaderCreated(void* handle, bool pixel, const DWORD* function);
void ProbeSetShader(bool pixel, void* handle);
void ProbeSetShaderConstants(bool pixel, UINT start, const float* data, UINT count);
void ProbeSetTexture(DWORD stage, IDirect3DBaseTexture9* texture);
void ProbeSetRenderState(D3DRENDERSTATETYPE state, DWORD value);
void ProbeSetRenderTarget(IDirect3DDevice9* device, DWORD index, IDirect3DSurface9* surface);
void ProbeSetDepthStencil(IDirect3DSurface9* surface);
void ProbeSetViewport(const D3DVIEWPORT9* viewport);
void ProbeSetScissor(const RECT* rect);
void ProbeSetStreamFreq(UINT stream, UINT divider);
void ProbeClear(DWORD count, DWORD flags, D3DCOLOR color, float z, DWORD stencil);
void ProbeStretchRect(IDirect3DSurface9* source, const RECT* sourceRect, IDirect3DSurface9* dest, const RECT* destRect);
void ProbeColorFill(IDirect3DSurface9* surface, D3DCOLOR color);

// ---- draws
enum ProbeDrawKind { PDK_Primitive = 0, PDK_Indexed = 1, PDK_PrimitiveUP = 2, PDK_IndexedUP = 3 };
void ProbeDraw(int kind, D3DPRIMITIVETYPE type, UINT primCount, UINT vertexCount);

// ---- frame boundaries
void ProbePresent(IDirect3DDevice9* device);            // before the real Present
void ProbePresentTimed(double milliseconds);            // how long the real Present took
void ProbeReset(IDirect3DDevice9* device, bool before); // around the real Reset
// Free-form line that lands in the capture being written (nothing when no capture is running).
void ProbeCaptureNote(const char* fmt, ...);
// Where the game is, for naming captures and for the log: set from file opens and movies.
void ProbeSetContext(const char* what);

// ---- the game's current state, for the stereo renderer
struct ProbeSurfaceView {
    IDirect3DSurface9* ptr;
    UINT w, h;
    D3DFORMAT fmt;
};
ProbeSurfaceView ProbeGetRt(int index); // render targets 0..3 as the game last set them
ProbeSurfaceView ProbeGetDepth();
const ShaderInfo* ProbeCurrentVs();
const ShaderInfo* ProbeCurrentPs();
const float* ProbePsConstants(); // the game's pixel constants c0..c255
const float* ProbeVsConstants(); // the game's vertex constants c0..c255 (4 floats each)
RECT ProbeGameScissor();
DWORD ProbeGameRenderState(D3DRENDERSTATETYPE state);
unsigned long long ProbeFrameIndex();
