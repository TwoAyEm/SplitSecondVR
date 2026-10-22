// Frame timing probe.  See perf.h.
#include "perf.h"
#include "core.h"
#include "ctab.h"
#include "probe.h"
#include "stereo.h"
#include <algorithm>
#include <map>
#include <string>
#include <vector>

bool g_perfActive = false;

namespace {

const int kSlots = 4;      // frames in flight
const int kMarks = 700;    // timestamps per frame: one per change of phase or pixel shader (the G-buffer pass counts as one)
const char* kNames[PH_COUNT + 1] = {"other", "gbuf", "lights", "main", "reduced", "ui", "mod", "idle"}; // (idle: the GPU waiting for the CPU between the last draw and Present)

struct Slot {
    IDirect3DQuery9* disjoint = NULL;
    IDirect3DQuery9* stamps[kMarks + 1] = {NULL};
    PerfPhase phaseAfter[kMarks + 1];
    unsigned long long tagAfter[kMarks + 1];
    int marks = 0;       // timestamps issued (the last one closes the final phase)
    bool open = false;   // a frame is being recorded into this slot
    bool pending = false; // closed, waiting for the GPU
    bool race = false;
    double tailGapMs = 0; // CPU time between the end of the last draw and the Present hook: the GPU is starved for about that long at the end of the interval
};

Slot g_slots[kSlots];
IDirect3DQuery9* g_freq = NULL;
UINT64 g_frequency = 0;
int g_cur = -1;              // slot being recorded
PerfPhase g_phase = PH_COUNT; // phase of the last mark (PH_COUNT = none yet)
unsigned long long g_tag = ~0ull; // (phase, pixel shader) of the last mark
struct TagStat {
    double ms = 0;
    unsigned n = 0;
};
std::map<unsigned long long, TagStat> g_tagStat;
std::map<unsigned long long, std::string> g_tagDesc;
bool g_failed = false;
bool g_keyDown = false;
long long g_qpcFreq = 0;

// CPU side of the frame being recorded
long long g_hookTicks = 0, g_driverTicks = 0, g_presentTicks = 0, g_drawStart = 0;
unsigned g_draws[PH_COUNT + 1], g_dups[PH_COUNT + 1];
PerfPhase g_drawPhase = PH_OTHER;
long long g_lastDrawEnd = 0;
unsigned g_drawCounter = 0; // draws since the frame began
unsigned g_reducedCounter = 0; // draws of the reduced-size phase since the frame began

// accumulated for the summary (race frames only)
double g_gpuMs[PH_COUNT + 1], g_gpuTotal = 0;
double g_cpuHook = 0, g_cpuDriver = 0, g_cpuPresent = 0;
unsigned long long g_sumDraws[PH_COUNT + 1], g_sumDups[PH_COUNT + 1];
unsigned g_frames = 0, g_gpuFrames = 0, g_menuFrames = 0;
DWORD g_lastReport = 0;

bool MakeQueries(IDirect3DDevice9* device)
{
    if (g_freq)
        return true;
    if (g_failed)
        return false;
    if (FAILED(device->CreateQuery(D3DQUERYTYPE_TIMESTAMPFREQ, &g_freq)) || !g_freq) {
        Log("perf: timestamp queries are not supported");
        g_failed = true;
        return false;
    }
    g_freq->Issue(D3DISSUE_END);
    for (Slot& s : g_slots) {
        if (FAILED(device->CreateQuery(D3DQUERYTYPE_TIMESTAMPDISJOINT, &s.disjoint)) || !s.disjoint) {
            g_failed = true;
            return false;
        }
        for (int i = 0; i <= kMarks; i++)
            if (FAILED(device->CreateQuery(D3DQUERYTYPE_TIMESTAMP, &s.stamps[i])) || !s.stamps[i]) {
                g_failed = true;
                return false;
            }
    }
    return true;
}

PerfPhase Classify()
{
    if (StereoUiActive())
        return PH_UI;
    ProbeSurfaceView rt0 = ProbeGetRt(0), rt1 = ProbeGetRt(1), rt2 = ProbeGetRt(2);
    if (!rt0.ptr)
        return PH_OTHER;
    UINT mw = 0, mh = 0;
    StereoMainSize(&mw, &mh);
    if (!mw)
        return PH_OTHER;
    if (rt1.ptr && rt2.ptr && rt0.w >= 640)
        return PH_GBUFFER;
    if (rt0.w == mw && rt0.h == mh) {
        const ShaderInfo* vs = ProbeCurrentVs();
        if (vs && (vs->regLocalViewProj != 0xFFFF || vs->regFrustumCorners != 0xFFFF))
            return PH_LIGHTS;
        return PH_MAIN;
    }
    if ((rt0.w * 2 == mw && rt0.h * 2 == mh) || (rt0.w * 4 == mw && rt0.h * 4 == mh) || (rt0.w * 8 == mw && rt0.h * 8 == mh))
        return PH_REDUCED;
    return PH_OTHER;
}

void OpenFrame(IDirect3DDevice9* device)
{
    for (int i = 0; i < kSlots; i++) {
        Slot& s = g_slots[i];
        if (!s.open && !s.pending) {
            g_cur = i;
            s.open = true;
            s.marks = 0;
            s.race = StereoIsRace();
            s.disjoint->Issue(D3DISSUE_BEGIN);
            g_phase = PH_COUNT;
            g_tag = ~0ull;
            return;
        }
    }
    g_cur = -1; // all slots busy: this frame is not measured
}

void Mark(IDirect3DDevice9* device, PerfPhase next, unsigned long long tag)
{
    if (g_cur < 0)
        return;
    Slot& s = g_slots[g_cur];
    if (s.marks >= kMarks)
        return;
    s.stamps[s.marks]->Issue(D3DISSUE_END);
    s.phaseAfter[s.marks] = next;
    s.tagAfter[s.marks] = tag;
    s.marks++;
    g_phase = next;
    g_tag = tag;
}

void CloseFrame(IDirect3DDevice9* device)
{
    if (g_cur < 0)
        return;
    Slot& s = g_slots[g_cur];
    if (s.marks > 0 && s.marks <= kMarks) {
        s.stamps[s.marks]->Issue(D3DISSUE_END); // closes the last phase
        s.phaseAfter[s.marks] = PH_COUNT;
        s.tagAfter[s.marks] = ~0ull;
        s.marks++;
    }
    s.disjoint->Issue(D3DISSUE_END);
    s.open = false;
    s.pending = s.marks > 1;
    if (!s.pending)
        s.marks = 0;
    if (s.race) {
        g_frames++;
        for (int p = 0; p < PH_COUNT; p++) {
            g_sumDraws[p] += g_draws[p];
            g_sumDups[p] += g_dups[p];
        }
        g_cpuHook += (double)(g_hookTicks) * 1000.0 / (double)g_qpcFreq;
        g_cpuDriver += (double)g_driverTicks * 1000.0 / (double)g_qpcFreq;
        g_cpuPresent += (double)g_presentTicks * 1000.0 / (double)g_qpcFreq;
    } else
        g_menuFrames++;
    memset(g_draws, 0, sizeof(g_draws));
    memset(g_dups, 0, sizeof(g_dups));
    g_hookTicks = g_driverTicks = g_presentTicks = 0;
    g_cur = -1;
    g_drawCounter = 0;
    g_reducedCounter = 0;
}

void Collect()
{
    if (!g_frequency && g_freq) {
        UINT64 f = 0;
        if (g_freq->GetData(&f, sizeof(f), 0) == S_OK)
            g_frequency = f;
    }
    if (!g_frequency)
        return;
    for (Slot& s : g_slots) {
        if (!s.pending)
            continue;
        BOOL disjointHappened = TRUE;
        struct {
            BOOL disjoint;
        } dj;
        if (s.disjoint->GetData(&dj, sizeof(dj), 0) != S_OK)
            continue;
        disjointHappened = dj.disjoint;
        UINT64 ts[kMarks + 1];
        bool ready = true;
        for (int i = 0; i < s.marks && ready; i++)
            ready = s.stamps[i]->GetData(&ts[i], sizeof(UINT64), 0) == S_OK;
        if (!ready)
            continue;
        if (!disjointHappened && s.race) {
            double total = 0;
            for (int i = 0; i + 1 < s.marks; i++) {
                double ms = (double)(ts[i + 1] - ts[i]) * 1000.0 / (double)g_frequency;
                if (s.phaseAfter[i + 1] == PH_MOD && s.tailGapMs > 0 && s.phaseAfter[i] != PH_MOD) { // the interval before the Present marks ends with the GPU waiting for the CPU
                    double idle = ms < s.tailGapMs ? ms : s.tailGapMs;
                    ms -= idle;
                    g_gpuMs[PH_COUNT] += idle;
                    TagStat& ti = g_tagStat[(unsigned long long)PH_COUNT << 56];
                    ti.ms += idle;
                    ti.n++;
                    if (!g_tagDesc.count((unsigned long long)PH_COUNT << 56))
                        g_tagDesc[(unsigned long long)PH_COUNT << 56] = "GPU idle: the CPU is between the last draw and Present";
                    total += idle;
                }
                g_gpuMs[s.phaseAfter[i]] += ms;
                TagStat& ts2 = g_tagStat[s.tagAfter[i]];
                ts2.ms += ms;
                ts2.n++;
                total += ms;
            }
            g_gpuTotal += total;
            g_gpuFrames++;
        }
        s.pending = false;
        s.marks = 0;
    }
}

void Report()
{
    DWORD now = GetTickCount();
    if (now - g_lastReport < 1000)
        return;
    g_lastReport = now;
    if (g_gpuFrames && g_frames) {
        double gf = 1.0 / g_gpuFrames, cf = 1.0 / g_frames;
        char gpu[256] = {0}, cnt[256] = {0};
        int n = 0, m = 0;
        for (int p = 0; p <= PH_COUNT; p++) {
            n += snprintf(gpu + n, sizeof(gpu) - n, " %s %.2f", kNames[p], g_gpuMs[p] * gf);
            m += snprintf(cnt + m, sizeof(cnt) - m, " %s %.0f/%.0f", kNames[p], g_sumDraws[p] * cf, g_sumDups[p] * cf);
        }
        Log("perf: GPU %.2f ms/frame (%u frames):%s | draws per frame (real calls duplicated):%s | CPU per frame: proxy %.2f ms, driver draw calls %.2f ms, Present %.2f ms", g_gpuTotal * gf, g_gpuFrames, gpu, cnt,
            (g_cpuHook - g_cpuDriver) * cf, g_cpuDriver * cf, g_cpuPresent * cf);
        std::vector<std::pair<double, unsigned long long>> top;
        for (auto& kv : g_tagStat)
            top.push_back({kv.second.ms * gf, kv.first});
        std::sort(top.begin(), top.end(), [](const std::pair<double, unsigned long long>& a, const std::pair<double, unsigned long long>& b) { return a.first > b.first; });
        std::string line;
        for (size_t i = 0; i < top.size() && i < 10; i++) {
            char b[64];
            snprintf(b, sizeof(b), "%.2f ms [%s] ", top[i].first, kNames[top[i].second >> 56]);
            line += std::string(b) + g_tagDesc[top[i].second] + " | ";
        }
        Log("perf: top by shader: %s", line.c_str());
    } else if (g_frames == 0)
        Log("perf: no race frames in the last second (%u other frames)", g_menuFrames);
    g_tagStat.clear();
    memset(g_gpuMs, 0, sizeof(g_gpuMs));
    memset(g_sumDraws, 0, sizeof(g_sumDraws));
    memset(g_sumDups, 0, sizeof(g_sumDups));
    g_gpuTotal = g_cpuHook = g_cpuDriver = g_cpuPresent = 0;
    g_frames = g_gpuFrames = g_menuFrames = 0;
}

} // namespace

long long PerfNow()
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return c.QuadPart;
}

void PerfDrawBegin(IDirect3DDevice9* device)
{
    if (g_cur < 0 && g_failed)
        return;
    if (!g_qpcFreq) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        g_qpcFreq = f.QuadPart;
    }
    g_drawStart = PerfNow();
    g_drawCounter++;
    if (g_cur < 0 && !MakeQueries(device))
        return;
    if (g_cur < 0)
        OpenFrame(device);
    g_drawPhase = Classify();
    if (g_drawPhase == PH_REDUCED)
        g_reducedCounter++;
    if (g_cur >= 0) {
        const ShaderInfo* ps = ProbeCurrentPs();
        // (phase << 56 | draw number << 32 | pixel shader hash): the draws of the reduced-size passes are timed one by one, the rest per run of one shader
        unsigned long long tag = ((unsigned long long)g_drawPhase << 56) | (g_drawPhase == PH_REDUCED ? ((unsigned long long)(g_reducedCounter & 0xFFFFFF) << 32) : 0ull) | (g_drawPhase == PH_GBUFFER ? 0u : (ps ? (unsigned)ps->hash : 0u));
        if (tag != g_tag) {
            if (!g_tagDesc.count(tag)) { // what this is, once: the pixel shader's constants and the target it draws into
                ProbeSurfaceView rt0 = ProbeGetRt(0);
                std::string d = g_drawPhase == PH_GBUFFER ? std::string("all G-buffer shaders") : std::string("ps ");
                if (g_drawPhase != PH_GBUFFER && ps) {
                    char b[16];
                    snprintf(b, sizeof(b), "%08x", (unsigned)ps->hash);
                    d += b;
                    int shown = 0;
                    for (const ShaderConstant& c : ps->constants)
                        if (shown++ < 3)
                            d += (shown == 1 ? " " : ",") + c.name;
                }
                char t[96];
                snprintf(t, sizeof(t), " -> %ux%u fmt %d, reduced draw #%u, %s", rt0.w, rt0.h, (int)rt0.fmt, g_reducedCounter, ps ? "" : "no pixel shader (fixed function)");
                g_tagDesc[tag] = d + t;
            }
            Mark(device, g_drawPhase, tag);
        }
    }
}

void PerfDrawEnd(unsigned realCalls)
{
    g_lastDrawEnd = PerfNow();
    g_hookTicks += g_lastDrawEnd - g_drawStart;
    g_draws[g_drawPhase]++;
    if (realCalls > 1)
        g_dups[g_drawPhase]++;
}

void PerfAddDriver(long long ticks)
{
    g_driverTicks += ticks;
}

void PerfAddPresent(long long ticks)
{
    g_presentTicks += ticks;
}

void PerfPresentStart(IDirect3DDevice9* device)
{
    if (!g_perfActive || g_cur < 0)
        return;
    g_slots[g_cur].tailGapMs = g_lastDrawEnd ? (double)(PerfNow() - g_lastDrawEnd) * 1000.0 / (double)g_qpcFreq : 0;
    unsigned long long tag = (unsigned long long)PH_MOD << 56;
    if (tag != g_tag) {
        if (!g_tagDesc.count(tag))
            g_tagDesc[tag] = "the proxy at Present (bars, HUD composition, the copy for SteamVR)";
        Mark(device, PH_MOD, tag);
    }
}

void PerfOnPresent(IDirect3DDevice9* device)
{
    bool down = (GetAsyncKeyState(0x67) & 0x8000) != 0; // Num7
    if (down && !g_keyDown) {
        g_perfActive = !g_perfActive;
        Log("perf: timing probe %s", g_perfActive ? "on (a line a second while racing)" : "off");
        if (!g_perfActive)
            ReleasePerf();
    }
    g_keyDown = down;
    if (!g_perfActive)
        return;
    CloseFrame(device);
    Collect();
    Report();
}

void ReleasePerf()
{
    g_cur = -1;
    g_phase = PH_COUNT;
    for (Slot& s : g_slots) {
        s.open = s.pending = false;
        s.marks = 0;
    }
}
