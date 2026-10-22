// The observation layer of the Phase 0 build.  See probe.h.
#include "probe.h"
#include <algorithm>
#include <map>
#include <set>
#include "config.h"
#include "core.h"
#include "d3d_hooks.h"

bool g_probeCapturing = false;
unsigned g_probeDraws[4];

// ----------------------------------------------------------------------------------------------------------------------------
// plumbing
// ----------------------------------------------------------------------------------------------------------------------------
static CRITICAL_SECTION g_lock;
static bool g_lockReady = false;
struct Guard {
    Guard() { EnterCriticalSection(&g_lock); }
    ~Guard() { LeaveCriticalSection(&g_lock); }
};

static DWORD g_deviceThread = 0;
static unsigned long long g_frame = 0;
static std::string g_context = "start";

static const char* FmtName(D3DFORMAT f, char* tmp /*>= 12*/)
{
    switch ((unsigned)f) {
        case D3DFMT_A8R8G8B8: return "A8R8G8B8";
        case D3DFMT_X8R8G8B8: return "X8R8G8B8";
        case D3DFMT_A8B8G8R8: return "A8B8G8R8";
        case D3DFMT_X8B8G8R8: return "X8B8G8R8";
        case D3DFMT_A16B16G16R16F: return "A16F4";
        case D3DFMT_A32B32G32R32F: return "A32F4";
        case D3DFMT_A16B16G16R16: return "A16U4";
        case D3DFMT_G16R16F: return "G16F2";
        case D3DFMT_G32R32F: return "G32F2";
        case D3DFMT_G16R16: return "G16U2";
        case D3DFMT_R16F: return "R16F";
        case D3DFMT_R32F: return "R32F";
        case D3DFMT_A2R10G10B10: return "A2R10G10B10";
        case D3DFMT_A2B10G10R10: return "A2B10G10R10";
        case D3DFMT_A1R5G5B5: return "A1R5G5B5";
        case D3DFMT_R5G6B5: return "R5G6B5";
        case D3DFMT_A4R4G4B4: return "A4R4G4B4";
        case D3DFMT_A8: return "A8";
        case D3DFMT_L8: return "L8";
        case D3DFMT_L16: return "L16";
        case D3DFMT_A8L8: return "A8L8";
        case D3DFMT_V8U8: return "V8U8";
        case D3DFMT_Q8W8V8U8: return "Q8W8V8U8";
        case D3DFMT_D16: return "D16";
        case D3DFMT_D16_LOCKABLE: return "D16L";
        case D3DFMT_D24S8: return "D24S8";
        case D3DFMT_D24X8: return "D24X8";
        case D3DFMT_D24FS8: return "D24FS8";
        case D3DFMT_D32: return "D32";
        case D3DFMT_D32F_LOCKABLE: return "D32FL";
        case D3DFMT_INDEX16: return "I16";
        case D3DFMT_INDEX32: return "I32";
        case D3DFMT_UNKNOWN: return "?";
    }
    if ((unsigned)f > 0xFFFF) { // a FOURCC: DXT1, INTZ, RAWZ, DF24, NULL ...
        tmp[0] = (char)((unsigned)f & 0xFF);
        tmp[1] = (char)(((unsigned)f >> 8) & 0xFF);
        tmp[2] = (char)(((unsigned)f >> 16) & 0xFF);
        tmp[3] = (char)(((unsigned)f >> 24) & 0xFF);
        tmp[4] = 0;
        return tmp;
    }
    snprintf(tmp, 12, "F%u", (unsigned)f);
    return tmp;
}
static unsigned BitsPerPixel(D3DFORMAT f)
{
    switch ((unsigned)f) {
        case D3DFMT_A32B32G32R32F: return 128;
        case D3DFMT_A16B16G16R16F:
        case D3DFMT_A16B16G16R16:
        case D3DFMT_G32R32F: return 64;
        case D3DFMT_A8R8G8B8:
        case D3DFMT_X8R8G8B8:
        case D3DFMT_A8B8G8R8:
        case D3DFMT_X8B8G8R8:
        case D3DFMT_A2R10G10B10:
        case D3DFMT_A2B10G10R10:
        case D3DFMT_G16R16:
        case D3DFMT_G16R16F:
        case D3DFMT_R32F:
        case D3DFMT_D24S8:
        case D3DFMT_D24X8:
        case D3DFMT_D24FS8:
        case D3DFMT_D32:
        case D3DFMT_Q8W8V8U8: return 32;
        case D3DFMT_R5G6B5:
        case D3DFMT_A1R5G5B5:
        case D3DFMT_A4R4G4B4:
        case D3DFMT_A8L8:
        case D3DFMT_V8U8:
        case D3DFMT_L16:
        case D3DFMT_R16F:
        case D3DFMT_D16:
        case D3DFMT_D16_LOCKABLE: return 16;
        case D3DFMT_A8:
        case D3DFMT_L8: return 8;
        case D3DFMT_DXT1: return 4;
        case D3DFMT_DXT2:
        case D3DFMT_DXT3:
        case D3DFMT_DXT4:
        case D3DFMT_DXT5: return 8;
    }
    if ((unsigned)f == MAKEFOURCC('I', 'N', 'T', 'Z') || (unsigned)f == MAKEFOURCC('D', 'F', '2', '4'))
        return 32;
    return 0;
}
static const char* PoolName(D3DPOOL p)
{
    switch (p) {
        case D3DPOOL_DEFAULT: return "default";
        case D3DPOOL_MANAGED: return "managed";
        case D3DPOOL_SYSTEMMEM: return "sysmem";
        case D3DPOOL_SCRATCH: return "scratch";
        default: break;
    }
    return "pool?";
}

// ----------------------------------------------------------------------------------------------------------------------------
// registries
// ----------------------------------------------------------------------------------------------------------------------------
struct TexInfo {
    UINT w, h, levels;
    DWORD usage;
    D3DFORMAT fmt;
    D3DPOOL pool;
};
struct SurfInfo {
    UINT w, h;
    D3DFORMAT fmt;
    D3DMULTISAMPLE_TYPE ms;
};
static std::unordered_map<void*, TexInfo> g_tex;
static std::unordered_map<void*, SurfInfo> g_surf;
struct ResStat {
    unsigned count = 0;
    double megabytes = 0;
};
static std::map<std::string, ResStat> g_resStats;
static unsigned g_rtLogged = 0, g_surfLogged = 0, g_declLogged = 0, g_queryLogged = 0, g_formatLogged = 0;

static std::unordered_map<void*, ShaderInfo*> g_vs, g_ps;
static std::vector<ShaderInfo*> g_shaders;
struct NameStat {
    unsigned vs = 0, ps = 0;
    std::map<std::string, unsigned> regs;
};
static std::map<std::string, NameStat> g_names;
struct FamilyStat {
    unsigned count = 0;
    DWORD example = 0;
    bool pixel = false;
    std::string signature;
};
static std::map<std::string, FamilyStat> g_families;
static unsigned g_sceneShaders = 0;

// resolved without a lock on the hot path: shader infos are never freed
static struct {
    void* handle[64];
    ShaderInfo* info[64];
} g_vsCache, g_psCache;
static ShaderInfo* g_curVs = NULL;
static ShaderInfo* g_curPs = NULL;

// shadow state
static float g_vsConst[256 * 4], g_psConst[256 * 4];
static DWORD g_rs[256];
static IDirect3DBaseTexture9* g_boundTex[16];
struct RtSlot {
    IDirect3DSurface9* ptr = NULL;
    UINT w = 0, h = 0;
    D3DFORMAT fmt = D3DFMT_UNKNOWN;
};
static RtSlot g_rt[4], g_depth;
static IDirect3DSurface9* g_backBuffer = NULL;
static D3DVIEWPORT9 g_vp;
static RECT g_scissor;
static UINT g_streamDivider[8];

// counters (per second)
static struct {
    unsigned scene, setRt, clears, stretch, colorFill, presents, instanced, toBackBuffer;
} g_cnt;

// ----------------------------------------------------------------------------------------------------------------------------
// capture engine
// ----------------------------------------------------------------------------------------------------------------------------
struct PassRec {
    unsigned index = 0, draws = 0, prims = 0, scene = 0, firstDraw = 0;
    std::string bindings, clears;
    std::set<DWORD> vs, ps;
    D3DVIEWPORT9 vp;
};
static struct {
    bool on = false;
    int framesLeft = 0;
    int seq = 0;
    std::string detail;
    std::vector<PassRec> passes;
    PassRec cur;
    bool curOpen = false;
    unsigned drawIndex = 0, lines = 0;
    std::map<std::string, DWORD> lastConst;
    std::set<DWORD> described; // shaders whose constants have been written to this capture
    std::string label;
    unsigned long long startFrame = 0;
    bool truncated = false;
} g_cap;

static int g_manualCaptures = 0;
static const unsigned kMaxCaptureLines = 40000;

static std::string DescribeSurface(const RtSlot& s)
{
    char buf[96], tmp[12];
    if (!s.ptr)
        return "-";
    snprintf(buf, sizeof(buf), "%ux%u %s%s", s.w, s.h, FmtName(s.fmt, tmp), s.ptr == g_backBuffer ? " [BB]" : "");
    return buf;
}
static std::string DescribeBindings()
{
    std::string s;
    for (int i = 0; i < 4; i++) {
        if (!g_rt[i].ptr)
            continue;
        char head[16];
        snprintf(head, sizeof(head), "rt%d=", i);
        s += head;
        s += DescribeSurface(g_rt[i]);
        s += " ";
    }
    s += "zs=";
    s += DescribeSurface(g_depth);
    return s;
}
static void CapLine(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void CapLine(const char* fmt, ...)
{
    if (!g_cap.on)
        return;
    if (g_cap.lines >= kMaxCaptureLines) {
        g_cap.truncated = true;
        return;
    }
    char line[1400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line) - 2, fmt, ap);
    va_end(ap);
    g_cap.detail += line;
    g_cap.detail += '\n';
    g_cap.lines++;
}
static void PassClose()
{
    if (!g_cap.curOpen)
        return;
    g_cap.curOpen = false;
    g_cap.cur.index = (unsigned)g_cap.passes.size();
    g_cap.passes.push_back(g_cap.cur);
}
static void PassOpen()
{
    if (g_cap.curOpen)
        return;
    g_cap.curOpen = true;
    g_cap.cur = PassRec();
    g_cap.cur.firstDraw = g_cap.drawIndex;
    g_cap.cur.bindings = DescribeBindings();
    g_cap.cur.vp = g_vp;
    CapLine("== pass %u: %s vp=%lux%lu@%lu,%lu", (unsigned)g_cap.passes.size(), g_cap.cur.bindings.c_str(), g_vp.Width, g_vp.Height,
            g_vp.X, g_vp.Y);
}

void ProbeSetContext(const char* what)
{
    if (!what)
        return;
    Guard guard;
    g_context = what;
}
void ProbeCaptureNote(const char* fmt, ...)
{
    if (!g_cap.on)
        return;
    char line[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    CapLine("-- %s", line);
}

static bool Watched(const std::string& name)
{
    static const char* const kSubstrings[] = {"ViewProj", "InvVP",     "CameraPos",    "CameraFront", "CameraRight",   "CameraUp",
                                              "Frustum",  "ViewOffsets", "uvOffsetAndScale", "viewportParams", "PPViewPort", "cameraVelocity",
                                              "paraboloidBasis", "reflectedCameraPos", "DepthConst", "SplitDists", "LocalViewProj",
                                              "NearClip",  "FarClip"};
    if (_stricmp(name.c_str(), "View") == 0)
        return true;
    for (const char* needle : kSubstrings)
        if (NameContains(name, needle))
            return true;
    return false;
}
static void DumpWatched(bool pixel, const ShaderInfo* info)
{
    if (!info)
        return;
    const float* regs = pixel ? g_psConst : g_vsConst;
    for (const ShaderConstant& c : info->constants) {
        if (c.regSet != 2 || c.reg >= 256 || !Watched(c.name))
            continue;
        unsigned n = c.count > 8 ? 8 : c.count;
        if (c.reg + n > 256)
            continue;
        const float* v = regs + c.reg * 4;
        DWORD hash = 2166136261u;
        for (unsigned i = 0; i < n * 4; i++) {
            DWORD bits;
            memcpy(&bits, &v[i], 4);
            hash = (hash ^ bits) * 16777619u;
        }
        char key[160];
        snprintf(key, sizeof(key), "%c%s@%u", pixel ? 'p' : 'v', c.name.c_str(), c.reg);
        auto it = g_cap.lastConst.find(key);
        if (it != g_cap.lastConst.end() && it->second == hash)
            continue;
        g_cap.lastConst[key] = hash;
        std::string values;
        for (unsigned i = 0; i < n * 4; i++) {
            char one[24];
            snprintf(one, sizeof(one), "%.5g ", v[i]);
            values += one;
        }
        CapLine("      %s c%u x%u %s = %s", pixel ? "ps" : "vs", c.reg, c.count, c.name.c_str(), values.c_str());
    }
}

static const char* PrimName(D3DPRIMITIVETYPE t)
{
    switch (t) {
        case D3DPT_POINTLIST: return "pts";
        case D3DPT_LINELIST: return "lines";
        case D3DPT_LINESTRIP: return "lstrip";
        case D3DPT_TRIANGLELIST: return "tris";
        case D3DPT_TRIANGLESTRIP: return "tstrip";
        case D3DPT_TRIANGLEFAN: return "tfan";
        default: break;
    }
    return "prim?";
}
static const char* KindName(int k)
{
    static const char* const names[4] = {"DP", "DIP", "DPUP", "DIPUP"};
    return names[k & 3];
}


// The first time a shader is drawn with in a capture: its constant table (name, register set, register, count) and the values the game has in those
// registers right now.  This is what turns "vs=8922faed" into something readable, and shows what the matrices of a pass really are.
static void DescribeShader(bool pixel, const ShaderInfo* info)
{
    if (!info || !g_cap.described.insert(info->hash).second)
        return;
    CapLine("   %s %08x %s, %u tokens:", pixel ? "pixel shader" : "vertex shader", (unsigned)info->hash, info->target.c_str(), (unsigned)info->tokenCount);
    const float* regs = pixel ? g_psConst : g_vsConst;
    for (const ShaderConstant& c : info->constants) {
        if (c.regSet != 2 || c.reg >= 256) {
            CapLine("      %s %s s/c%u x%u", RegSetName(c.regSet), c.name.c_str(), c.reg, c.count);
            continue;
        }
        unsigned n = c.count > 4 ? 4 : c.count;
        std::string values;
        for (unsigned i = 0; i < n * 4 && c.reg * 4 + i < 256 * 4; i++) {
            char one[24];
            snprintf(one, sizeof(one), "%.5g ", regs[c.reg * 4 + i]);
            values += one;
        }
        CapLine("      c%u x%u %s = %s%s", c.reg, c.count, c.name.c_str(), values.c_str(), c.count > 4 ? "..." : "");
    }
}

static void DrawSlow(int kind, D3DPRIMITIVETYPE type, UINT primCount, UINT vertexCount)
{
    if (!g_cap.on)
        return;
    PassOpen();
    g_cap.cur.draws++;
    g_cap.cur.prims += primCount;
    if (g_curVs) {
        g_cap.cur.vs.insert(g_curVs->hash);
        if (g_curVs->hasViewProj)
            g_cap.cur.scene++;
    }
    if (g_curPs)
        g_cap.cur.ps.insert(g_curPs->hash);
    unsigned index = g_cap.drawIndex++;
    if (g_cap.lines >= kMaxCaptureLines) {
        g_cap.truncated = true;
        return;
    }
    DescribeShader(false, g_curVs);
    DescribeShader(true, g_curPs);
    DumpWatched(false, g_curVs);
    DumpWatched(true, g_curPs);
    // textures: size and format of what is bound to the samplers that are in use
    std::string tex;
    {
        Guard guard;
        for (int s = 0; s < 16; s++) {
            if (!g_boundTex[s])
                continue;
            auto it = g_tex.find((void*)g_boundTex[s]);
            char one[96], tmp[12];
            if (it == g_tex.end())
                snprintf(one, sizeof(one), " s%d:?", s);
            else
                snprintf(one, sizeof(one), " s%d:%s%ux%u/%s", s, (it->second.usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)) ? "RT " : "",
                         it->second.w, it->second.h, FmtName(it->second.fmt, tmp));
            tex += one;
        }
    }
    char blend[48];
    snprintf(blend, sizeof(blend), "ab%u:%u/%u", (unsigned)g_rs[D3DRS_ALPHABLENDENABLE], (unsigned)g_rs[D3DRS_SRCBLEND], (unsigned)g_rs[D3DRS_DESTBLEND]);
    CapLine("D%u %s %s x%u v%u vs=%08x%s ps=%08x z%u/%u f%u %s cull%u stc%u cw%x sc%u at%u%s", index, KindName(kind), PrimName(type), primCount,
            vertexCount, g_curVs ? (unsigned)g_curVs->hash : 0u, g_curVs && g_curVs->hasViewProj ? "*" : "", g_curPs ? (unsigned)g_curPs->hash : 0u,
            (unsigned)g_rs[D3DRS_ZENABLE], (unsigned)g_rs[D3DRS_ZWRITEENABLE], (unsigned)g_rs[D3DRS_ZFUNC], blend, (unsigned)g_rs[D3DRS_CULLMODE],
            (unsigned)g_rs[D3DRS_STENCILENABLE], (unsigned)g_rs[D3DRS_COLORWRITEENABLE], (unsigned)g_rs[D3DRS_SCISSORTESTENABLE],
            (unsigned)g_rs[D3DRS_ALPHATESTENABLE], tex.c_str());
}

static unsigned g_frameScene = 0; // draws this frame whose vertex shader has TransViewProj
static double g_presentMs = 0, g_presentMsMax = 0;
void ProbePresentTimed(double milliseconds)
{
    g_presentMs += milliseconds;
    if (milliseconds > g_presentMsMax)
        g_presentMsMax = milliseconds;
}
static void CaptureBegin(const char* why, int frames);
void ProbeDraw(int kind, D3DPRIMITIVETYPE type, UINT primCount, UINT vertexCount)
{
    g_probeDraws[kind & 3]++;
    if (g_logEnabled && g_curPs && g_curPs->isShaftBright) { // diagnostics (Log=1): the first light shafts the game draws start a capture (pass list and draw commands of the frame and the next one)
        static int shaftCaptures = 0;
        if (shaftCaptures < 3 && !g_cap.on && g_cfg.capture) {
            shaftCaptures++;
            Log("light shafts: the bright pass is drawn (frame %llu, context \"%s\"): capturing", g_frame, g_context.c_str());
            CaptureBegin("shafts", 2);
        }
    }
    if (g_curVs && g_curVs->hasViewProj) {
        g_cnt.scene++;
        g_frameScene++;
    }
    if (g_cap.on)
        DrawSlow(kind, type, primCount, vertexCount);
}

static void WriteTextFile(const std::string& path, const std::string& text)
{
    HANDLE file = CreateFileA(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
        return;
    const char* p = text.data();
    size_t left = text.size();
    while (left) {
        DWORD chunk = left > (1u << 24) ? (1u << 24) : (DWORD)left, written = 0;
        if (!WriteFile(file, p, chunk, &written, NULL) || !written)
            break;
        p += written;
        left -= written;
    }
    CloseHandle(file);
}

static void CaptureBegin(const char* why, int frames)
{
    if (g_cap.on || !g_cfg.capture)
        return;
    g_cap = decltype(g_cap)(); // (all fields to their defaults; the counters below are kept)
    static int seq = 0;
    g_cap.seq = ++seq;
    g_cap.on = true;
    g_probeCapturing = true;
    g_cap.framesLeft = frames > 0 ? frames : 1;
    g_cap.label = why;
    g_cap.startFrame = g_frame;
    char buf[200];
    snprintf(buf, sizeof(buf), "capture #%d (%s) from frame %llu, context \"%s\"", g_cap.seq, why, g_frame, g_context.c_str());
    CapLine("%s", buf);
    Log("%s", buf);
    // the state the capture starts in
    CapLine("state at start: %s vp=%lux%lu", DescribeBindings().c_str(), g_vp.Width, g_vp.Height);
}
static void CaptureEnd()
{
    if (!g_cap.on)
        return;
    PassClose();
    g_cap.on = false;
    g_probeCapturing = false;
    std::string out;
    char buf[400];
    snprintf(buf, sizeof(buf), "SplitSecondVR capture #%d: %s\nframes %llu..%llu, context \"%s\", %zu passes, %u draws, %u lines%s\n\n",
             g_cap.seq, g_cap.label.c_str(), g_cap.startFrame, g_frame, g_context.c_str(), g_cap.passes.size(), g_cap.drawIndex, g_cap.lines,
             g_cap.truncated ? " (TRUNCATED)" : "");
    out += buf;
    out += "PASS LIST (a pass = draws between render target changes; scene = draws whose vertex shader has TransViewProj)\n";
    for (const PassRec& p : g_cap.passes) {
        snprintf(buf, sizeof(buf), "  #%-3u draws=%-5u prims=%-7u scene=%-5u vs=%-3zu ps=%-3zu vp=%lux%lu  %s\n", p.index, p.draws, p.prims, p.scene,
                 p.vs.size(), p.ps.size(), p.vp.Width, p.vp.Height, p.bindings.c_str());
        out += buf;
    }
    out += "\nCOMMANDS\n";
    out += g_cap.detail;
    char name[MAX_PATH + 64];
    snprintf(name, sizeof(name), "%sSplitSecondVR_capture_%02d.txt", g_modDir, g_cap.seq);
    WriteTextFile(name, out);
    Log("capture #%d written: %s (%zu passes, %u draws)", g_cap.seq, name, g_cap.passes.size(), g_cap.drawIndex);
}

// ----------------------------------------------------------------------------------------------------------------------------
// shader summary file
// ----------------------------------------------------------------------------------------------------------------------------
static void WriteShaderSummary(const char* why)
{
    Guard guard;
    std::string out;
    char buf[1200];
    unsigned vs = 0, ps = 0;
    for (const ShaderInfo* s : g_shaders)
        (s->pixel ? ps : vs)++;
    snprintf(buf, sizeof(buf), "SplitSecondVR shader summary (%s) at frame %llu: %u vertex shaders, %u pixel shaders created so far; %zu textures tracked\n\n", why,
             g_frame, vs, ps, g_tex.size());
    out += buf;
    out += "== resources created (kind: count, approximate megabytes) ==\n";
    for (const auto& e : g_resStats) {
        snprintf(buf, sizeof(buf), "  %-48s %7u  %9.1f MB\n", e.first.c_str(), e.second.count, e.second.megabytes);
        out += buf;
    }
    out += "\n== constants by name: number of vertex / pixel shaders, then register sets (stage regset cREG xCOUNT = shaders) ==\n";
    std::vector<std::pair<std::string, const NameStat*>> names;
    for (const auto& e : g_names)
        names.push_back({e.first, &e.second});
    std::sort(names.begin(), names.end(), [](const auto& a, const auto& b) { return a.second->vs + a.second->ps > b.second->vs + b.second->ps; });
    for (const auto& e : names) {
        snprintf(buf, sizeof(buf), "%-6u %-6u %s :", e.second->vs, e.second->ps, e.first.c_str());
        out += buf;
        int shown = 0;
        for (const auto& r : e.second->regs) {
            if (shown++ >= 6)
                break;
            snprintf(buf, sizeof(buf), " [%s = %u]", r.first.c_str(), r.second);
            out += buf;
        }
        out += "\n";
    }
    out += "\n== shader families (same stage and same set of constant names): count, example hash, names ==\n";
    std::vector<const FamilyStat*> fam;
    for (const auto& e : g_families)
        fam.push_back(&e.second);
    std::sort(fam.begin(), fam.end(), [](const FamilyStat* a, const FamilyStat* b) { return a->count > b->count; });
    int shown = 0;
    for (const FamilyStat* f : fam) {
        if (shown++ >= 400)
            break;
        snprintf(buf, sizeof(buf), "%-6u %s %08x  %.700s\n", f->count, f->pixel ? "ps" : "vs", (unsigned)f->example, f->signature.c_str());
        out += buf;
    }
    char path[MAX_PATH + 64];
    snprintf(path, sizeof(path), "%sSplitSecondVR_shaders.txt", g_modDir);
    WriteTextFile(path, out);
    Log("shader summary written (%s): %u vs, %u ps, %zu constant names, %zu families", why, vs, ps, g_names.size(), g_families.size());
}

// ----------------------------------------------------------------------------------------------------------------------------
// init, device
// ----------------------------------------------------------------------------------------------------------------------------
void ProbeInit()
{
    if (g_lockReady)
        return;
    InitializeCriticalSection(&g_lock);
    g_lockReady = true;
    for (int i = 0; i < 256; i++)
        g_rs[i] = 0xFFFFFFFF;
}

void ProbeNoteThread(const char* op)
{
    if (!g_deviceThread)
        return;
    DWORD thread = GetCurrentThreadId();
    if (thread == g_deviceThread)
        return;
    Guard guard;
    static std::map<std::string, unsigned> seen;
    unsigned n = ++seen[op];
    if (n <= 2)
        Log("thread note: %s called from thread 0x%x (the device was created on 0x%x)", op, (unsigned)thread, (unsigned)g_deviceThread);
}

void ProbeDeviceCreated(IDirect3DDevice9* device, DWORD flags, const D3DPRESENT_PARAMETERS* pp, bool isEx)
{
    g_deviceThread = GetCurrentThreadId();
    Log("device thread 0x%x; %s device; behavior flags 0x%x:%s%s%s%s%s%s%s%s", (unsigned)g_deviceThread, isEx ? "Ex" : "plain", (unsigned)flags,
        (flags & D3DCREATE_MULTITHREADED) ? " MULTITHREADED" : "", (flags & D3DCREATE_PUREDEVICE) ? " PUREDEVICE" : "",
        (flags & D3DCREATE_HARDWARE_VERTEXPROCESSING) ? " HW_VP" : "", (flags & D3DCREATE_SOFTWARE_VERTEXPROCESSING) ? " SW_VP" : "",
        (flags & D3DCREATE_MIXED_VERTEXPROCESSING) ? " MIXED_VP" : "", (flags & D3DCREATE_FPU_PRESERVE) ? " FPU_PRESERVE" : "",
        (flags & D3DCREATE_DISABLE_DRIVER_MANAGEMENT) ? " NO_DRIVER_MGMT" : "", (flags & D3DCREATE_NOWINDOWCHANGES) ? " NOWINDOWCHANGES" : "");
    if (pp) {
        char tmp[12], tmp2[12];
        Log("present parameters: %ux%u bb fmt %s x%u, swap %d, windowed %d, depth %s (auto %d), interval 0x%x, flags 0x%x, refresh %u", pp->BackBufferWidth,
            pp->BackBufferHeight, FmtName(pp->BackBufferFormat, tmp), (unsigned)pp->BackBufferCount, (int)pp->SwapEffect, (int)pp->Windowed,
            FmtName(pp->AutoDepthStencilFormat, tmp2), (int)pp->EnableAutoDepthStencil, (unsigned)pp->PresentationInterval, (unsigned)pp->Flags,
            (unsigned)pp->FullScreen_RefreshRateInHz);
    }
    D3DCAPS9 caps;
    if (SUCCEEDED(device->GetDeviceCaps(&caps))) {
        Log("caps: vs 0x%x ps 0x%x, %u simultaneous RTs, max texture %ux%u, vertex texture filter caps 0x%x, max vs consts %u, max vertex index 0x%x, devcaps 0x%x",
            (unsigned)caps.VertexShaderVersion, (unsigned)caps.PixelShaderVersion, (unsigned)caps.NumSimultaneousRTs, (unsigned)caps.MaxTextureWidth,
            (unsigned)caps.MaxTextureHeight, (unsigned)caps.VertexTextureFilterCaps, (unsigned)caps.MaxVertexShaderConst, (unsigned)caps.MaxVertexIndex,
            (unsigned)caps.DevCaps);
        Log("caps: stream offset %d, separate alpha blend %d, scissor %d, two-sided stencil %d, misc 0x%x, dest blend caps 0x%x",
            (caps.DevCaps2 & D3DDEVCAPS2_STREAMOFFSET) != 0, (caps.PrimitiveMiscCaps & D3DPMISCCAPS_SEPARATEALPHABLEND) != 0,
            (caps.RasterCaps & D3DPRASTERCAPS_SCISSORTEST) != 0, (caps.StencilCaps & D3DSTENCILCAPS_TWOSIDED) != 0, (unsigned)caps.PrimitiveMiscCaps,
            (unsigned)caps.DestBlendCaps);
    }
    Log("texture memory the driver reports: %u MB", device->GetAvailableTextureMem() / (1024 * 1024));
    g_backBuffer = NULL;
    if (SUCCEEDED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &g_backBuffer)) && g_backBuffer)
        g_backBuffer->Release(); // (the device keeps it; only its identity is kept here)
    // the state a new device starts with: render target 0 is the back buffer, the automatic depth buffer (if any) is bound, and the render
    // states the capture prints have their defaults (read from the device when it allows it, a pure device does not)
    IDirect3DSurface9* surface = NULL;
    if (SUCCEEDED(device->GetRenderTarget(0, &surface)) && surface) {
        D3DSURFACE_DESC d;
        if (SUCCEEDED(surface->GetDesc(&d))) {
            g_rt[0].ptr = surface;
            g_rt[0].w = d.Width;
            g_rt[0].h = d.Height;
            g_rt[0].fmt = d.Format;
        }
        surface->Release();
    }
    surface = NULL;
    if (SUCCEEDED(device->GetDepthStencilSurface(&surface)) && surface) {
        D3DSURFACE_DESC d;
        if (SUCCEEDED(surface->GetDesc(&d))) {
            g_depth.ptr = surface;
            g_depth.w = d.Width;
            g_depth.h = d.Height;
            g_depth.fmt = d.Format;
        }
        surface->Release();
    }
    g_vp.X = g_vp.Y = 0;
    g_vp.Width = g_rt[0].w;
    g_vp.Height = g_rt[0].h;
    g_vp.MinZ = 0;
    g_vp.MaxZ = 1;
    static const struct {
        D3DRENDERSTATETYPE state;
        DWORD value;
    } kDefaults[] = {{D3DRS_ZENABLE, 1},          {D3DRS_ZWRITEENABLE, 1},       {D3DRS_ZFUNC, 4},         {D3DRS_ALPHABLENDENABLE, 0},
                     {D3DRS_SRCBLEND, 1},         {D3DRS_DESTBLEND, 0},          {D3DRS_CULLMODE, 3},      {D3DRS_STENCILENABLE, 0},
                     {D3DRS_COLORWRITEENABLE, 0xF}, {D3DRS_SCISSORTESTENABLE, 0}, {D3DRS_ALPHATESTENABLE, 0}};
    for (const auto& d : kDefaults) {
        DWORD value = 0;
        g_rs[d.state] = SUCCEEDED(device->GetRenderState(d.state, &value)) ? value : d.value;
    }
}

void ProbeReset(IDirect3DDevice9* device, bool before)
{
    if (before) {
        PassClose();
        g_backBuffer = NULL; // (a new back buffer after the Reset)
        return;
    }
    if (SUCCEEDED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &g_backBuffer)) && g_backBuffer)
        g_backBuffer->Release();
    for (int i = 0; i < 4; i++)
        g_rt[i] = RtSlot();
    g_depth = RtSlot();
    Log("Reset done (frame %llu)", g_frame);
}

// ----------------------------------------------------------------------------------------------------------------------------
// resources
// ----------------------------------------------------------------------------------------------------------------------------
static double TextureMegabytes(UINT w, UINT h, UINT levels, D3DFORMAT f)
{
    unsigned bpp = BitsPerPixel(f);
    if (!bpp)
        return 0;
    double bytes = (double)w * h * bpp / 8.0;
    if (levels != 1)
        bytes *= 1.34;
    return bytes / (1024.0 * 1024.0);
}
static void CountResource(const char* kind, const char* pool, const char* fmt, double megabytes)
{
    char key[120];
    snprintf(key, sizeof(key), "%s %s %s", kind, pool, fmt);
    ResStat& s = g_resStats[key];
    s.count++;
    s.megabytes += megabytes;
}

void ProbeTextureCreated(void* texture, UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT format, D3DPOOL pool, bool remapped)
{
    char tmp[12];
    Guard guard;
    TexInfo info = {w, h, levels, usage, format, pool};
    g_tex[texture] = info;
    const char* kind = (usage & D3DUSAGE_RENDERTARGET) ? "RT-texture" : (usage & D3DUSAGE_DEPTHSTENCIL) ? "DS-texture" : "texture";
    CountResource(kind, remapped ? "managed->default" : PoolName(pool), FmtName(format, tmp), TextureMegabytes(w, h, levels, format));
    if ((usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)) && g_rtLogged++ < 400)
        Log("create %s %p %ux%u %s levels %u usage 0x%x pool %s", kind, texture, w, h, FmtName(format, tmp), levels, (unsigned)usage, PoolName(pool));
}
void ProbeVolumeCreated(UINT w, UINT h, UINT depth, UINT levels, DWORD usage, D3DFORMAT format, D3DPOOL pool)
{
    char tmp[12];
    Guard guard;
    CountResource("volume", PoolName(pool), FmtName(format, tmp), TextureMegabytes(w, h, levels, format) * depth);
    (void)usage;
}
void ProbeCubeCreated(UINT edge, UINT levels, DWORD usage, D3DFORMAT format, D3DPOOL pool)
{
    char tmp[12];
    Guard guard;
    CountResource("cube", PoolName(pool), FmtName(format, tmp), TextureMegabytes(edge, edge, levels, format) * 6);
    (void)usage;
}
void ProbeBufferCreated(bool index, UINT length, DWORD usage, D3DPOOL pool)
{
    Guard guard;
    char kind[40];
    snprintf(kind, sizeof(kind), "%s%s", index ? "index-buffer" : "vertex-buffer", (usage & D3DUSAGE_DYNAMIC) ? "-dynamic" : "");
    CountResource(kind, PoolName(pool), "-", length / (1024.0 * 1024.0));
}
void ProbeSurfaceCreated(void* surface, const char* kind, UINT w, UINT h, D3DFORMAT format, D3DMULTISAMPLE_TYPE ms)
{
    char tmp[12];
    Guard guard;
    SurfInfo info = {w, h, format, ms};
    g_surf[surface] = info;
    CountResource(kind, "default", FmtName(format, tmp), TextureMegabytes(w, h, 1, format));
    if (g_surfLogged++ < 200)
        Log("create %s %p %ux%u %s multisample %d", kind, surface, w, h, FmtName(format, tmp), (int)ms);
}
void ProbeVertexDeclaration(const D3DVERTEXELEMENT9* e)
{
    if (!e)
        return;
    Guard guard;
    static std::set<std::string> seen;
    std::string text;
    char one[96];
    for (int i = 0; i < 24 && e[i].Stream != 0xFF; i++) {
        snprintf(one, sizeof(one), "s%u+%u:t%u/u%u/%u ", e[i].Stream, e[i].Offset, e[i].Type, e[i].Usage, e[i].UsageIndex);
        text += one;
    }
    if (seen.insert(text).second && g_declLogged++ < 120)
        Log("vertex declaration (stream+offset:type/usage/index): %s", text.c_str());
}
void ProbeQueryCreated(D3DQUERYTYPE type)
{
    Guard guard;
    static unsigned perType[32];
    if ((unsigned)type < 32 && perType[(unsigned)type]++ == 0 && g_queryLogged++ < 40)
        Log("first CreateQuery of type %d", (int)type);
}
void ProbeFormatCheck(D3DDEVTYPE type, D3DFORMAT adapterFormat, DWORD usage, D3DRESOURCETYPE rtype, D3DFORMAT format, HRESULT hr)
{
    if (g_formatLogged >= 160)
        return;
    Guard guard;
    char a[12], b[12];
    g_formatLogged++;
    Log("CheckDeviceFormat(adapter %s, usage 0x%x, type %d, %s) -> 0x%08x", FmtName(adapterFormat, a), (unsigned)usage, (int)rtype, FmtName(format, b), (unsigned)hr);
    (void)type;
}

// ----------------------------------------------------------------------------------------------------------------------------
// shaders and state
// ----------------------------------------------------------------------------------------------------------------------------
void ProbeShaderCreated(void* handle, bool pixel, const DWORD* function)
{
    ShaderInfo* info = new ShaderInfo();
    if (!ParseShader(function, pixel, info)) {
        delete info;
        return;
    }
    Guard guard;
    info->id = (int)g_shaders.size();
    g_shaders.push_back(info);
    (pixel ? g_ps : g_vs)[handle] = info;
    for (int i = 0; i < 64; i++) {
        if (g_vsCache.handle[i] == handle)
            g_vsCache.handle[i] = NULL;
        if (g_psCache.handle[i] == handle)
            g_psCache.handle[i] = NULL;
    }
    for (const ShaderConstant& c : info->constants) {
        NameStat& n = g_names[c.name];
        (pixel ? n.ps : n.vs)++;
        char reg[64];
        snprintf(reg, sizeof(reg), "%s %s c%u x%u", pixel ? "ps" : "vs", RegSetName(c.regSet), c.reg, c.count);
        n.regs[reg]++;
    }
    FamilyStat& fam = g_families[std::string(pixel ? "p:" : "v:") + info->signature];
    if (!fam.count) {
        fam.example = info->hash;
        fam.pixel = pixel;
        fam.signature = info->signature;
    }
    fam.count++;
    if (!pixel && info->hasViewProj)
        g_sceneShaders++;
    if (g_shaders.size() % 2000 == 0)
        Log("%zu shaders created so far (%u vertex shaders with TransViewProj)", g_shaders.size(), g_sceneShaders);
}

static ShaderInfo* LookupShader(bool pixel, void* handle)
{
    if (!handle)
        return NULL;
    auto& cache = pixel ? g_psCache : g_vsCache;
    unsigned slot = (unsigned)(((uintptr_t)handle >> 4) & 63);
    if (cache.handle[slot] == handle)
        return cache.info[slot];
    Guard guard;
    auto& map = pixel ? g_ps : g_vs;
    auto it = map.find(handle);
    ShaderInfo* info = it == map.end() ? NULL : it->second;
    cache.info[slot] = info;
    cache.handle[slot] = handle;
    return info;
}
void ProbeSetShader(bool pixel, void* handle)
{
    (pixel ? g_curPs : g_curVs) = LookupShader(pixel, handle);
}
void ProbeSetShaderConstants(bool pixel, UINT start, const float* data, UINT count)
{
    if (!data || start >= 256)
        return;
    UINT n = count;
    if (start + n > 256)
        n = 256 - start;
    memcpy((pixel ? g_psConst : g_vsConst) + start * 4, data, n * 16);
}
void ProbeSetTexture(DWORD stage, IDirect3DBaseTexture9* texture)
{
    if (stage < 16)
        g_boundTex[stage] = texture;
}
void ProbeSetRenderState(D3DRENDERSTATETYPE state, DWORD value)
{
    if ((unsigned)state < 256)
        g_rs[state] = value;
}
void ProbeSetRenderTarget(IDirect3DDevice9* device, DWORD index, IDirect3DSurface9* surface)
{
    (void)device;
    if (index >= 4)
        return;
    g_cnt.setRt++;
    if (g_cap.on)
        PassClose();
    RtSlot slot;
    if (surface) {
        D3DSURFACE_DESC d;
        if (SUCCEEDED(surface->GetDesc(&d))) {
            slot.ptr = surface;
            slot.w = d.Width;
            slot.h = d.Height;
            slot.fmt = d.Format;
        }
    }
    g_rt[index] = slot;
    // render target 0 is set to the viewport-sized default by the device
    if (index == 0 && slot.ptr) {
        g_scissor.left = g_scissor.top = 0;
        g_scissor.right = (LONG)slot.w;
        g_scissor.bottom = (LONG)slot.h;
        g_vp.X = g_vp.Y = 0;
        g_vp.Width = slot.w;
        g_vp.Height = slot.h;
        g_vp.MinZ = 0;
        g_vp.MaxZ = 1;
    }
    if (g_cap.on)
        CapLine("RT%lu <- %s %p", (unsigned long)index, surface ? DescribeSurface(slot).c_str() : "(none)", (void*)surface);
    if (index == 0 && slot.ptr == g_backBuffer)
        g_cnt.toBackBuffer++;
}
void ProbeSetDepthStencil(IDirect3DSurface9* surface)
{
    if (g_cap.on)
        PassClose();
    RtSlot slot;
    if (surface) {
        D3DSURFACE_DESC d;
        if (SUCCEEDED(surface->GetDesc(&d))) {
            slot.ptr = surface;
            slot.w = d.Width;
            slot.h = d.Height;
            slot.fmt = d.Format;
        }
    }
    g_depth = slot;
    if (g_cap.on)
        CapLine("ZS <- %s %p", surface ? DescribeSurface(slot).c_str() : "(none)", (void*)surface);
}
void ProbeSetViewport(const D3DVIEWPORT9* vp)
{
    if (!vp)
        return;
    if (g_cap.on && (vp->X != g_vp.X || vp->Y != g_vp.Y || vp->Width != g_vp.Width || vp->Height != g_vp.Height))
        CapLine("VIEWPORT %lux%lu @%lu,%lu z %g..%g", vp->Width, vp->Height, vp->X, vp->Y, vp->MinZ, vp->MaxZ);
    g_vp = *vp;
}
void ProbeSetScissor(const RECT* rect)
{
    if (!rect)
        return;
    if (g_cap.on && (rect->left != g_scissor.left || rect->top != g_scissor.top || rect->right != g_scissor.right || rect->bottom != g_scissor.bottom))
        CapLine("SCISSOR %ld,%ld..%ld,%ld", rect->left, rect->top, rect->right, rect->bottom);
    g_scissor = *rect;
}
void ProbeSetStreamFreq(UINT stream, UINT divider)
{
    if (stream < 8)
        g_streamDivider[stream] = divider;
    if (divider != 1 && g_cnt.instanced++ == 0)
        Log("SetStreamSourceFreq(%u, 0x%x): hardware instancing is in use", stream, divider);
}
void ProbeClear(DWORD count, DWORD flags, D3DCOLOR color, float z, DWORD stencil)
{
    g_cnt.clears++;
    if (g_cap.on) {
        PassOpen();
        char one[200];
        snprintf(one, sizeof(one), "%s%s%s rects=%lu color=%08lx z=%g s=%lu ", (flags & D3DCLEAR_TARGET) ? "C" : "", (flags & D3DCLEAR_ZBUFFER) ? "Z" : "",
                 (flags & D3DCLEAR_STENCIL) ? "S" : "", count, (unsigned long)color, z, stencil);
        g_cap.cur.clears += one;
        CapLine("CLEAR %s", one);
    }
}
void ProbeStretchRect(IDirect3DSurface9* source, const RECT* sourceRect, IDirect3DSurface9* dest, const RECT* destRect)
{
    g_cnt.stretch++;
    if (!g_cap.on)
        return;
    D3DSURFACE_DESC s, d;
    bool haveS = source && SUCCEEDED(source->GetDesc(&s)), haveD = dest && SUCCEEDED(dest->GetDesc(&d));
    char tmp[12], tmp2[12];
    CapLine("STRETCHRECT %ux%u %s%s%s -> %ux%u %s%s%s", haveS ? s.Width : 0, haveS ? s.Height : 0, haveS ? FmtName(s.Format, tmp) : "?",
            source == g_backBuffer ? " [BB]" : "", sourceRect ? " (rect)" : "", haveD ? d.Width : 0, haveD ? d.Height : 0, haveD ? FmtName(d.Format, tmp2) : "?",
            dest == g_backBuffer ? " [BB]" : "", destRect ? " (rect)" : "");
}
void ProbeColorFill(IDirect3DSurface9* surface, D3DCOLOR color)
{
    g_cnt.colorFill++;
    if (g_cap.on)
        CapLine("COLORFILL %p %08lx", (void*)surface, (unsigned long)color);
}

// ----------------------------------------------------------------------------------------------------------------------------
// frame boundary: statistics, hot keys, scheduled captures
// ----------------------------------------------------------------------------------------------------------------------------
static bool KeyPressedEdge(int vk, bool* wasDown)
{
    if (!vk)
        return false;
    bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
    bool edge = down && !*wasDown;
    *wasDown = down;
    return edge;
}

void ProbePresent(IDirect3DDevice9* device)
{
    ProbeNoteThread("Present");
    if (g_cap.on) {
        PassClose();
        CapLine("---- end of frame %llu (%u draws so far)", g_frame, g_cap.drawIndex);
        if (--g_cap.framesLeft <= 0)
            CaptureEnd();
        else
            CapLine("---- frame %llu", g_frame + 1);
    }
    g_frame++;
    g_cnt.presents++;

    // once a second
    static LARGE_INTEGER freq = {}, last = {};
    static unsigned long long lastFrame = 0;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!freq.QuadPart) {
        QueryPerformanceFrequency(&freq);
        last = now;
    }
    double seconds = (double)(now.QuadPart - last.QuadPart) / (double)freq.QuadPart;
    static unsigned statLines = 0;
    if (seconds >= 1.0) {
        double fps = (double)(g_frame - lastFrame) / seconds;
        unsigned frames = (unsigned)(g_frame - lastFrame);
        if (frames == 0)
            frames = 1;
        MEMORYSTATUSEX ms;
        ms.dwLength = sizeof(ms);
        GlobalMemoryStatusEx(&ms);
        statLines++;
        if (statLines <= 900 || statLines % 10 == 0) {
            Log("timing: Present call %.2f ms average, %.2f ms worst; frame interval %.2f ms", g_presentMs / frames, g_presentMsMax, 1000.0 / (fps > 0 ? fps : 1));
            unsigned total = g_probeDraws[0] + g_probeDraws[1] + g_probeDraws[2] + g_probeDraws[3];
            Log("stats: %.1f fps | draws/frame %u (DP %u DIP %u UP %u IUP %u, with TransViewProj %u) | per frame: SetRT %u (to backbuffer %u) clears %u stretch %u fill %u | free VA %llu MB | ctx %s",
                fps, total / frames, g_probeDraws[0] / frames, g_probeDraws[1] / frames, g_probeDraws[2] / frames, g_probeDraws[3] / frames,
                g_cnt.scene / frames, g_cnt.setRt / frames, g_cnt.toBackBuffer / frames, g_cnt.clears / frames, g_cnt.stretch / frames, g_cnt.colorFill / frames,
                (unsigned long long)(ms.ullAvailVirtual / (1024 * 1024)), g_context.c_str());
        }
        memset(g_probeDraws, 0, sizeof(g_probeDraws));
        memset(&g_cnt, 0, sizeof(g_cnt));
        g_presentMs = g_presentMsMax = 0;
        last = now;
        lastFrame = g_frame;
    }

    // keys
    static bool capDown = false, dumpDown = false;
    if (g_cfg.capture && KeyPressedEdge(g_cfg.keyCapture, &capDown) && g_manualCaptures < 24) {
        g_manualCaptures++;
        CaptureBegin("key", g_cfg.captureFrames);
    }
    if (KeyPressedEdge(g_cfg.keyShaderDump, &dumpDown))
        WriteShaderSummary("key");

    g_frameScene = 0;
    if (g_logEnabled && (g_frame == 300 || g_frame == 3000 || g_frame == 18000 || g_frame == 90000)) // (diagnostics: only with the log on)
        WriteShaderSummary("scheduled");
    (void)device;
}


// ---- state the stereo renderer reads (the game's values, as the hooks saw them)
ProbeSurfaceView ProbeGetRt(int index)
{
    ProbeSurfaceView v = {NULL, 0, 0, D3DFMT_UNKNOWN};
    if (index >= 0 && index < 4) {
        v.ptr = g_rt[index].ptr;
        v.w = g_rt[index].w;
        v.h = g_rt[index].h;
        v.fmt = g_rt[index].fmt;
    }
    return v;
}
ProbeSurfaceView ProbeGetDepth()
{
    ProbeSurfaceView v = {g_depth.ptr, g_depth.w, g_depth.h, g_depth.fmt};
    return v;
}
const ShaderInfo* ProbeCurrentVs()
{
    return g_curVs;
}
const ShaderInfo* ProbeCurrentPs()
{
    return g_curPs;
}
const float* ProbePsConstants()
{
    return g_psConst;
}
const float* ProbeVsConstants()
{
    return g_vsConst;
}
RECT ProbeGameScissor()
{
    return g_scissor;
}
DWORD ProbeGameRenderState(D3DRENDERSTATETYPE state)
{
    return (unsigned)state < 256 ? g_rs[state] : 0xFFFFFFFF;
}
unsigned long long ProbeFrameIndex()
{
    return g_frame;
}
