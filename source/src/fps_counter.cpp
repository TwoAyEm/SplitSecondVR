// Frame rate gauge in the headset.  See fps_counter.h.  The counting, the figure, the graph and the font follow BlurVR's fps_counter.cpp; the drawing follows DrawFadeQuad
// (stereo.cpp): straight into the side-by-side back buffer of a stereo frame, with the game's device state saved and restored around it.
#include "fps_counter.h"
#include "config.h"
#include "core.h"
#include "d3d_hooks.h"
#include "vr_runtime.h"

// ---- the font: 5 x 7 pixels, one byte per row, the leftmost pixel in bit 4 -------------------------------------------------------------------------------
static const char kGlyphChars[] = "0123456789FPS";
static const unsigned char kGlyphs[13][7] = {
    {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, // 0
    {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}, // 1
    {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}, // 2
    {0x1E, 0x01, 0x01, 0x0E, 0x01, 0x01, 0x1E}, // 3
    {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, // 4
    {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}, // 5
    {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, // 6
    {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}, // 7
    {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, // 8
    {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}, // 9
    {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}, // F
    {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}, // P
    {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}, // S
};
static bool Glyph(char c, unsigned char rows[7])
{
    const char* at = c ? strchr(kGlyphChars, c) : NULL;
    if (!at)
        return false;
    memcpy(rows, kGlyphs[at - kGlyphChars], 7);
    return true;
}

// ---- the figure -------------------------------------------------------------------------------------------------------------------------------------------
static bool g_enabled = false, g_enabledInit = false;
static long long g_windowStart = 0; // the Present that opened the window being counted
static long long g_lastFrame = 0;
static int g_windowFrames = 0;      // frames since then
static int g_shown = 0;             // frames a second, as the last window measured them (0 = none yet)
static long long g_graphStart = 0;  // the same for the graph's samples, which come four times a second
static int g_graphFrames = 0;
static float g_graph[kFpsGraphColumns]; // frames a second, the oldest first
static int g_graphCount = 0;

static void CountFrameAt(long long ticks, long long perSecond)
{
    // The first frame, or one after a gap of two seconds (the gauge was off, a level was loading): not a frame rate, so start over and show nothing until a window is full.
    if (!g_lastFrame || ticks - g_lastFrame >= 2 * perSecond) {
        g_windowStart = g_lastFrame = ticks;
        g_windowFrames = 0;
        g_shown = 0;
        g_graphStart = ticks;
        g_graphFrames = 0;
        g_graphCount = 0;
        return;
    }
    g_lastFrame = ticks;
    g_windowFrames++;
    const long long elapsed = ticks - g_windowStart;
    if (elapsed >= perSecond / 2) { // (the window is a number of whole frame intervals: from the frame that opened it to this one)
        const int fps = (int)((double)g_windowFrames * (double)perSecond / (double)elapsed + 0.5);
        g_shown = fps < 999 ? fps : 999;
        g_windowStart = ticks;
        g_windowFrames = 0;
    }
    g_graphFrames++;
    const long long graphElapsed = ticks - g_graphStart;
    if (graphElapsed >= (long long)(perSecond * kFpsGraphSampleSeconds)) { // (a sample of its own, over a shorter time than the figure so that a hitch shows)
        const double rate = (double)g_graphFrames * (double)perSecond / (double)graphElapsed;
        if (g_graphCount == kFpsGraphColumns) {
            memmove(g_graph, g_graph + 1, (kFpsGraphColumns - 1) * sizeof(float));
            g_graphCount--;
        }
        g_graph[g_graphCount++] = (float)(rate < 999.0 ? rate : 999.0);
        g_graphStart = ticks;
        g_graphFrames = 0;
    }
}

void FpsCounterFrame()
{
    if (!g_enabledInit) {
        g_enabledInit = true;
        g_enabled = g_cfg.stereo && g_cfg.fpsCounter;
    }
    static bool keyDown = false;
    const bool key = g_cfg.stereo && g_cfg.fpsKey && (GetAsyncKeyState(g_cfg.fpsKey) & 0x8000) != 0;
    if (key && !keyDown) {
        g_enabled = !g_enabled;
        g_lastFrame = 0; // (a fresh count)
        Log("FPS gauge %s", g_enabled ? "on" : "off");
    }
    keyDown = key;
    if (!g_enabled)
        return;
    LARGE_INTEGER now, frequency;
    if (!QueryPerformanceCounter(&now) || !QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0)
        return;
    CountFrameAt(now.QuadPart, frequency.QuadPart);
}

D3DCOLOR FpsCounterColor(int fps)
{
    const double target = g_cfg.use60Fps ? 60.0 : 30.0;
    if (fps >= target * 0.95)
        return D3DCOLOR_ARGB(255, 90, 235, 110);
    if (fps >= target * 0.7)
        return D3DCOLOR_ARGB(255, 255, 215, 60);
    return D3DCOLOR_ARGB(255, 255, 85, 70);
}

// ---- the panel --------------------------------------------------------------------------------------------------------------------------------------------
struct PanelVertex {
    float x, y, z, rhw;
    DWORD color;
};
struct FontRect { // font pixels, from the plate's top left corner
    int x0, y0, x1, y1;
};
struct GraphRect { // cells of the graph, from the top left corner of its plate
    int x0, y0, x1, y1;
    DWORD color;
};
static const int kMaxTextRects = 6 * kFpsGlyphHeight * 3; // (a row of a glyph has at most 3 runs of lit pixels)
static FontRect g_textRects[kMaxTextRects];
static GraphRect g_graphRects[kFpsGraphColumns];
static PanelVertex g_vertices[(1 + kMaxTextRects + kFpsGraphColumns) * 6];
static IDirect3DStateBlock9* g_stateBlock = NULL;
static bool g_failed = false, g_announced = false, g_drawFailureLogged = false;

// The lit pixels of the digits and the label as rectangles, each a run of lit pixels in a row.
static int BuildTextRects(int fps, FontRect* out)
{
    int count = 0;
    auto addGlyph = [&](char c, int left) {
        unsigned char rows[7];
        if (!Glyph(c, rows))
            return;
        for (int y = 0; y < kFpsGlyphHeight; y++) {
            int x = 0;
            while (x < kFpsGlyphWidth) {
                if (!(rows[y] & (1 << (kFpsGlyphWidth - 1 - x)))) {
                    x++;
                    continue;
                }
                const int start = x;
                while (x < kFpsGlyphWidth && (rows[y] & (1 << (kFpsGlyphWidth - 1 - x))))
                    x++;
                out[count++] = {left + start, kFpsMargin + y, left + x, kFpsMargin + y + 1};
            }
        }
    };
    char digits[16];
    const int length = snprintf(digits, sizeof(digits), "%d", fps < 0 ? 0 : fps > 999 ? 999 : fps);
    for (int i = 0; i < length; i++) // (right-aligned: the label stays where it is)
        addGlyph(digits[i], kFpsMargin + (kFpsDigits - length + i) * kFpsAdvance);
    const int labelLeft = kFpsMargin + kFpsDigits * kFpsAdvance + kFpsLabelGap;
    addGlyph('F', labelLeft);
    addGlyph('P', labelLeft + kFpsAdvance);
    addGlyph('S', labelLeft + 2 * kFpsAdvance);
    return count;
}

// The line as rectangles: a column of cells for each sample, from the height of the sample to the height of the next one so that the line is joined up.  The scale runs from the
// lowest sample to the highest (a span of at least kFpsGraphMinSpan of the highest, centred on the samples).  Neighbouring columns that look alike are one rectangle.
static int BuildGraphRects(GraphRect* out)
{
    const int count = g_graphCount;
    if (count <= 0)
        return 0;
    double low = g_graph[0], high = g_graph[0];
    for (int i = 1; i < count; i++) {
        low = fmin(low, g_graph[i]);
        high = fmax(high, g_graph[i]);
    }
    const double minSpan = fmax(high * kFpsGraphMinSpan, 1.0);
    if (high - low < minSpan) {
        const double middle = (low + high) / 2.0;
        low = middle - minSpan / 2.0;
        high = middle + minSpan / 2.0;
    }
    int levels[kFpsGraphColumns];
    for (int i = 0; i < count; i++) {
        const int level = (int)floor((g_graph[i] - low) / (high - low) * (kFpsGraphLevels - 1) + 0.5);
        levels[i] = level < 0 ? 0 : level > kFpsGraphLevels - 1 ? kFpsGraphLevels - 1 : level;
    }
    int rects = 0;
    for (int i = 0; i < count; i++) {
        const int next = i + 1 < count ? i + 1 : i;
        const int topOfThis = kFpsGraphLevels - 1 - levels[i], topOfNext = kFpsGraphLevels - 1 - levels[next]; // (cells from the top of the plot to the top of the line)
        GraphRect r;
        r.x0 = kFpsGraphMarginX * kFpsGraphCell + (kFpsGraphColumns - count + i);
        r.x1 = r.x0 + 1;
        r.y0 = kFpsGraphMarginY * kFpsGraphCell + (topOfThis < topOfNext ? topOfThis : topOfNext);
        r.y1 = kFpsGraphMarginY * kFpsGraphCell + (topOfThis > topOfNext ? topOfThis : topOfNext) + kFpsGraphThickness;
        r.color = FpsCounterColor((int)(fmin(g_graph[i], g_graph[next]) + 0.5));
        if (rects && out[rects - 1].x1 == r.x0 && out[rects - 1].y0 == r.y0 && out[rects - 1].y1 == r.y1 && out[rects - 1].color == r.color)
            out[rects - 1].x1 = r.x1;
        else
            out[rects++] = r;
    }
    return rects;
}

void ReleaseFpsCounter()
{
    if (g_stateBlock) {
        g_stateBlock->Release();
        g_stateBlock = NULL;
    }
    g_failed = false;
}

void FpsCounterDraw(IDirect3DDevice9* device)
{
    if (!g_enabled || g_failed || !g_shown)
        return;
    VrEyeInfo eyes[2] = {VrGetEyeInfo(0), VrGetEyeInfo(1)};
    if (!eyes[0].valid || !eyes[1].valid)
        return;
    if (!g_stateBlock && (FAILED(device->CreateStateBlock(D3DSBT_ALL, &g_stateBlock)) || !g_stateBlock)) {
        g_stateBlock = NULL;
        g_failed = true;
        Log("FPS gauge: no state block (the gauge stays off until the next Reset)");
        return;
    }
    IDirect3DSurface9* backBuffer = NULL;
    if (FAILED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer)) || !backBuffer)
        return;
    D3DSURFACE_DESC desc;
    backBuffer->GetDesc(&desc);
    IDirect3DSurface9* oldTarget = NULL;
    ORIG(PFN_GetRenderTarget, VT_GetRenderTarget)(device, 0, &oldTarget);
    auto setRenderTarget = ORIG(PFN_SetRenderTarget, VT_SetRenderTarget);
    auto rs = ORIG(PFN_SetRenderState, VT_SetRenderState);
    auto draw = ORIG(PFN_DrawPrimitiveUP, VT_DrawPrimitiveUP);
    auto setScissor = ORIG(PFN_SetScissorRect, VT_SetScissorRect);

    // (only the original, unhooked entry points are used, so the proxy's own view of the game's state stays what the game set; the state block puts the rest back)
    g_stateBlock->Capture();
    setRenderTarget(device, 0, backBuffer);
    D3DVIEWPORT9 vp = {0, 0, desc.Width, desc.Height, 0.0f, 1.0f};
    ORIG(PFN_SetViewport, VT_SetViewport)(device, &vp);
    ORIG(PFN_SetVertexShader, VT_SetVertexShader)(device, NULL);
    ORIG(PFN_SetPixelShader, VT_SetPixelShader)(device, NULL);
    ORIG(PFN_SetTexture, VT_SetTexture)(device, 0, NULL);
    device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    device->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
    device->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    device->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
    device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    device->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    rs(device, D3DRS_ZENABLE, FALSE);
    rs(device, D3DRS_ZWRITEENABLE, FALSE);
    rs(device, D3DRS_STENCILENABLE, FALSE);
    rs(device, D3DRS_CULLMODE, D3DCULL_NONE);
    rs(device, D3DRS_FILLMODE, D3DFILL_SOLID);
    rs(device, D3DRS_ALPHATESTENABLE, FALSE);
    rs(device, D3DRS_FOGENABLE, FALSE);
    rs(device, D3DRS_LIGHTING, FALSE);
    rs(device, D3DRS_SRGBWRITEENABLE, FALSE);
    rs(device, D3DRS_COLORWRITEENABLE, 0xF);
    rs(device, D3DRS_ALPHABLENDENABLE, TRUE);
    rs(device, D3DRS_BLENDOP, D3DBLENDOP_ADD);
    rs(device, D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    rs(device, D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    rs(device, D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
    rs(device, D3DRS_SCISSORTESTENABLE, TRUE);

    const int textCount = BuildTextRects(g_shown, g_textRects);
    const int graphCount = BuildGraphRects(g_graphRects);
    const DWORD plateColor = D3DCOLOR_ARGB(150, 0, 0, 0), textColor = FpsCounterColor(g_shown);
    const double halfW = desc.Width / 2.0, bh = desc.Height;
    int drawnEyes = 0;
    bool ownScene = false;
    for (int eye = 0; eye < 2; eye++) {
        const VrEyeInfo& box = eyes[eye];
        const double tanWidth = fmax(1e-3, box.right - box.left), tanHeight = fmax(1e-3, box.up + box.down);
        bool visible = true;
        // a font pixel corner -> a pixel of this eye's half of the picture: the point is fixed in head space, the eye sees it from its own place (eyeToHead = eye -> head)
        auto place = [&](double cellX, double cellY, PanelVertex& v, DWORD color) {
            const double z = kFpsDistance;
            const double px = (kFpsCentreX + (cellX - kFpsPlateWidth / 2.0) * kFpsPixelTan) * z - box.eyeToHead[0][3];
            const double py = (kFpsCentreY - (cellY - kFpsPlateHeight / 2.0) * kFpsPixelTan) * z - box.eyeToHead[1][3];
            const double pz = -z - box.eyeToHead[2][3];
            const double ex = px * box.eyeToHead[0][0] + py * box.eyeToHead[1][0] + pz * box.eyeToHead[2][0]; // (R transposed: head -> eye)
            const double ey = px * box.eyeToHead[0][1] + py * box.eyeToHead[1][1] + pz * box.eyeToHead[2][1];
            const double ez = px * box.eyeToHead[0][2] + py * box.eyeToHead[1][2] + pz * box.eyeToHead[2][2];
            if (ez > -0.08)
                visible = false;
            v.x = (float)(eye * halfW + ((ex / -ez) - box.left) / tanWidth * halfW - 0.5);
            v.y = (float)((box.up - ey / -ez) / tanHeight * bh - 0.5);
            v.z = 0.0f;
            v.rhw = 1.0f;
            v.color = color;
        };
        int vertexCount = 0;
        auto addRect = [&](double x0, double y0, double x1, double y1, DWORD color) { // (in font pixels from the top left corner of the panel)
            PanelVertex a, b, c, d; // top left, top right, bottom left, bottom right
            place(x0, y0, a, color);
            place(x1, y0, b, color);
            place(x0, y1, c, color);
            place(x1, y1, d, color);
            g_vertices[vertexCount++] = a;
            g_vertices[vertexCount++] = b;
            g_vertices[vertexCount++] = c;
            g_vertices[vertexCount++] = b;
            g_vertices[vertexCount++] = d;
            g_vertices[vertexCount++] = c;
        };
        addRect(0, 0, kFpsPlateWidth, 2 * kFpsPlateHeight, plateColor); // (one plate behind the figure and the graph under it)
        for (int i = 0; i < textCount; i++)
            addRect(g_textRects[i].x0, g_textRects[i].y0, g_textRects[i].x1, g_textRects[i].y1, textColor);
        for (int i = 0; i < graphCount; i++) {
            const GraphRect& r = g_graphRects[i];
            addRect((double)r.x0 / kFpsGraphCell, kFpsPlateHeight + (double)r.y0 / kFpsGraphCell, (double)r.x1 / kFpsGraphCell, kFpsPlateHeight + (double)r.y1 / kFpsGraphCell, r.color);
        }
        if (!visible)
            continue;
        RECT clip = {(LONG)(eye * halfW), 0, (LONG)((eye + 1) * halfW), (LONG)bh};
        setScissor(device, &clip);
        HRESULT hr = draw(device, D3DPT_TRIANGLELIST, (UINT)vertexCount / 3, g_vertices, sizeof(PanelVertex));
        if (FAILED(hr) && SUCCEEDED(device->BeginScene())) { // (Present can come after the game's EndScene: the draw then needs a scene of its own)
            hr = draw(device, D3DPT_TRIANGLELIST, (UINT)vertexCount / 3, g_vertices, sizeof(PanelVertex));
            device->EndScene();
            ownScene = true;
        }
        if (SUCCEEDED(hr))
            drawnEyes++;
        else if (!g_drawFailureLogged) {
            g_drawFailureLogged = true;
            Log("FPS gauge: drawing the panel failed 0x%08x (eye %d)", (unsigned)hr, eye);
        }
    }

    g_stateBlock->Apply();
    if (oldTarget) {
        setRenderTarget(device, 0, oldTarget);
        oldTarget->Release();
    }
    backBuffer->Release();
    if (!g_announced) {
        g_announced = true;
        Log("FPS gauge: first panel drawn (%d fps, drawn in %d eye(s)%s)", g_shown, drawnEyes, ownScene ? ", in a scene of its own" : "");
    }
}
