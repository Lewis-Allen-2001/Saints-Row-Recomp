// Memory search for game state (diagnostics), F10 in the game window.
//
// Used to find where the game keeps "is the player in a vehicle": press F10 while on foot, again in a vehicle, again
// on foot, again in a vehicle... Snapshots alternate between the two states. After the first two, every 32-bit word of
// game memory that differs between them is a candidate; each later snapshot keeps only the candidates whose value
// matches what that word held in the same state before. A real flag survives any number of presses; noise does not.
// Results go to the log after every press (count, then the best candidates: fixed addresses in the game's data
// section first, then small values such as 0/1).
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <vector>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <string>
#include "runtime.h"

namespace {
struct Range { uint32_t addr, size; };
struct Cand { uint32_t addr, v[2]; };

std::mutex g_scanMutex;
std::atomic<bool> g_busy{false};
int g_snapshots = 0;
std::vector<Range> g_ranges;
std::vector<uint32_t> g_first;           // snapshot 1 (state 0), word by word over g_ranges
std::vector<Cand> g_cands;

// committed guest memory worth searching: the game's data section and the heaps (skips code and GPU-only memory)
std::vector<Range> CommittedRanges()
{
    std::vector<Range> out;
    const uint64_t spans[][2] = { { 0x40000000ull, 0x80000000ull }, { 0x82000000ull, 0x84000000ull }, { 0xA0000000ull, 0xC0000000ull } };
    uint64_t total = 0;
    for (auto& sp : spans)
        for (uint64_t a = sp[0]; a < sp[1];)
        {
            MEMORY_BASIC_INFORMATION mi{};
            if (!VirtualQuery(g_base + a, &mi, sizeof mi)) break;
            uint64_t start = (uint64_t)((uint8_t*)mi.BaseAddress - g_base), end = std::min<uint64_t>(start + mi.RegionSize, sp[1]);
            if (start < a) start = a;
            if (mi.State == MEM_COMMIT && (mi.Protect & (PAGE_READWRITE | PAGE_READONLY | PAGE_EXECUTE_READWRITE)) && !(mi.Protect & PAGE_GUARD))
                if (total < (1500ull << 20)) { out.push_back({ (uint32_t)start, (uint32_t)(end - start) }); total += end - start; }
            a = end > a ? end : a + 0x10000;
        }
    return out;
}

void Report()
{
    std::vector<Cand> best = g_cands;
    auto score = [](const Cand& c) {
        bool data = c.addr >= 0x82000000u && c.addr < 0x84000000u;
        bool small = c.v[0] < 256 && c.v[1] < 256;
        return (data ? 0 : 2) + (small ? 0 : 1);
    };
    std::stable_sort(best.begin(), best.end(), [&](const Cand& a, const Cand& b) { return score(a) < score(b); });
    Log(">> memory search: snapshot %d (%s) - %zu candidate words left\n", g_snapshots, (g_snapshots & 1) ? "state A: on foot" : "state B: in a vehicle", g_cands.size());
    if (g_snapshots >= 3)
        for (size_t i = 0; i < best.size() && i < 60; i++)
            Log(">>   %08X  on foot %08X  in vehicle %08X%s\n", best[i].addr, best[i].v[0], best[i].v[1],
                best[i].addr >= 0x82000000u && best[i].addr < 0x84000000u ? "  (fixed address, game data section)" : "");
}

void Snapshot()
{
    std::lock_guard<std::mutex> lk(g_scanMutex);
    int state = g_snapshots & 1;                       // 0 on foot, 1 in a vehicle
    g_snapshots++;
    if (g_snapshots == 1)
    {
        g_ranges = CommittedRanges();
        size_t words = 0; for (auto& r : g_ranges) words += r.size / 4;
        g_first.resize(words);
        size_t k = 0;
        for (auto& r : g_ranges) { memcpy(&g_first[k], g_base + r.addr, r.size & ~3u); k += r.size / 4; }
        Log(">> memory search: snapshot 1 (state A: on foot) - %zu MB of game memory saved. Now get into a vehicle and press F10 again.\n", words * 4 >> 20);
        return;
    }
    if (g_snapshots == 2)
    {
        size_t k = 0;
        g_cands.clear();
        for (auto& r : g_ranges)
        {
            const uint32_t* now = (const uint32_t*)(g_base + r.addr);
            for (uint32_t i = 0; i < r.size / 4; i++, k++)
                if (now[i] != g_first[k])
                {
                    if (g_cands.size() < 20000000) g_cands.push_back({ r.addr + i * 4, { __builtin_bswap32(g_first[k]), __builtin_bswap32(now[i]) } });
                }
        }
        std::vector<uint32_t>().swap(g_first);
        Report();
        return;
    }
    std::vector<Cand> keep;
    keep.reserve(g_cands.size() / 4);
    for (auto& c : g_cands)
    {
        MEMORY_BASIC_INFORMATION mi{};
        uint32_t v = LD32(c.addr);
        if (v == c.v[state]) keep.push_back(c);
        (void)mi;
    }
    g_cands.swap(keep);
    Report();
}
} // namespace

void MemorySearchSnapshot()   // F10 (video.cpp); runs on its own thread so the window stays responsive
{
    bool expected = false;
    if (!g_busy.compare_exchange_strong(expected, true)) return;
    std::thread([] { Snapshot(); g_busy = false; }).detach();
}

// ---- trend search (F11 camera left/right, F8 camera up/down) ----
// Press the key, turn the camera a little in ONE direction (right for F11, up for F8), press again, and so on.
// Candidates are 32-bit floats that move the same way every time (an angle, in radians or degrees, allowing for the
// wrap-around at a full turn). After a few presses only real angles - and things that follow them exactly - remain.
namespace {
struct TCand { uint32_t addr; float last; float hist[8]; int n; int sign; };
struct Trend { int snaps = 0; std::vector<Range> ranges; std::vector<uint32_t> first; std::vector<TCand> cands; };
Trend g_trend[2];

float F(uint32_t bigEndianWord) { uint32_t v = __builtin_bswap32(bigEndianWord); float f; memcpy(&f, &v, 4); return f; }
bool AngleLike(float f) { return std::isfinite(f) && std::fabs(f) <= 400.0f; }
// change from a to b as an angle: try radians and degrees wrap-around, return the smaller step
float Step(float a, float b)
{
    float d = b - a, best = d;
    for (float period : { 6.2831853f, 360.0f })
    {
        float w = d;
        while (w > period / 2) w -= period;
        while (w < -period / 2) w += period;
        if (std::fabs(w) < std::fabs(best)) best = w;
    }
    return best;
}

// The game's camera controller sits at a fixed address (0x827D9890 holds a pointer that changes between on foot and
// in a vehicle - F10 search). Dump the area as floats on every camera-search press, to see which fields move.
void DumpCameraArea(const char* why)
{
    Log(">> camera area 827D9880..827D9A00 (%s):\n", why);
    for (uint32_t a = 0x827D9880; a < 0x827D9A00; a += 32)
    {
        char b[256]; int o = snprintf(b, sizeof b, ">>   %08X:", a);
        for (uint32_t k = 0; k < 32; k += 4)
        {
            uint32_t v = LD32(a + k); float f; memcpy(&f, &v, 4);
            if (std::isfinite(f) && std::fabs(f) < 1e6f) o += snprintf(b + o, sizeof b - o, " %10.4f", (double)f);
            else o += snprintf(b + o, sizeof b - o, "   %08X", v);
        }
        Log("%s\n", b);
    }
}

void TrendReport(int which)
{
    Trend& t = g_trend[which];
    {   // every candidate, with its value at each press, to camera_candidates_<n>.txt next to the exe
        char exe[MAX_PATH]; GetModuleFileNameA(nullptr, exe, MAX_PATH);
        std::string path = exe; path = path.substr(0, path.find_last_of("\\/") + 1) + (which ? "camera_candidates_updown.txt" : "camera_candidates_leftright.txt");
        if (FILE* f = fopen(path.c_str(), "w"))
        {
            for (auto& c : t.cands)
            {
                fprintf(f, "%08X%s:", c.addr, c.addr >= 0x82000000u && c.addr < 0x84000000u ? " fixed" : " heap");
                for (int k = 0; k < c.n && k < 8; k++) fprintf(f, " %.5f", c.hist[k]);
                fprintf(f, "\n");
            }
            fclose(f);
        }
    }
    std::vector<TCand> best = t.cands;
    std::stable_sort(best.begin(), best.end(), [](const TCand& a, const TCand& b) {
        bool da = a.addr >= 0x82000000u && a.addr < 0x84000000u, db = b.addr >= 0x82000000u && b.addr < 0x84000000u;
        return da > db; });
    Log(">> camera search (%s): snapshot %d - %zu candidate floats left\n", which ? "up/down, F8" : "left/right, F11", t.snaps, t.cands.size());
    if (t.snaps >= 4)
        for (size_t i = 0; i < best.size() && i < 60; i++)
        {
            char b[256]; int o = snprintf(b, sizeof b, ">>   %08X%s:", best[i].addr, best[i].addr >= 0x82000000u && best[i].addr < 0x84000000u ? " (fixed)" : "");
            for (int k = 0; k < best[i].n && k < 8; k++) o += snprintf(b + o, sizeof b - o, " %.4f", best[i].hist[k]);
            Log("%s\n", b);
        }
}

void TrendSnapshot(int which)
{
    std::lock_guard<std::mutex> lk(g_scanMutex);
    Trend& t = g_trend[which];
    t.snaps++;
    DumpCameraArea(which ? "F8 press" : "F11 press");
    if (t.snaps == 1)
    {
        t.ranges = CommittedRanges();
        size_t words = 0; for (auto& r : t.ranges) words += r.size / 4;
        t.first.resize(words);
        size_t k = 0;
        for (auto& r : t.ranges) { memcpy(&t.first[k], g_base + r.addr, r.size & ~3u); k += r.size / 4; }
        Log(">> camera search (%s): snapshot 1 saved (%zu MB). Turn the camera a little %s and press %s again.\n",
            which ? "up/down" : "left/right", words * 4 >> 20, which ? "UP" : "RIGHT", which ? "F8" : "F11");
        return;
    }
    if (t.snaps == 2)
    {
        size_t k = 0;
        t.cands.clear();
        for (auto& r : t.ranges)
        {
            const uint32_t* now = (const uint32_t*)(g_base + r.addr);
            for (uint32_t i = 0; i < r.size / 4; i++, k++)
            {
                if (now[i] == t.first[k] || (r.addr + i * 4) % 4) continue;
                float a = F(t.first[k]), b = F(now[i]);
                if (!AngleLike(a) || !AngleLike(b)) continue;
                float st = Step(a, b);
                if (std::fabs(st) < 1e-4f) continue;
                TCand c{ r.addr + i * 4, b, {}, 2, st > 0 ? 1 : -1 };
                c.hist[0] = a; c.hist[1] = b;
                if (t.cands.size() < 20000000) t.cands.push_back(c);
            }
        }
        std::vector<uint32_t>().swap(t.first);
        TrendReport(which);
        return;
    }
    std::vector<TCand> keep;
    for (auto& c : t.cands)
    {
        float v = F(*(const uint32_t*)(g_base + c.addr));
        if (!AngleLike(v)) continue;
        float st = Step(c.last, v);
        if (std::fabs(st) < 1e-4f || (st > 0 ? 1 : -1) != c.sign) continue;
        c.last = v;
        if (c.n < 8) c.hist[c.n] = v;
        c.n++;
        keep.push_back(c);
    }
    t.cands.swap(keep);
    TrendReport(which);
}
} // namespace

void CameraSearchSnapshot(int which)   // F11 (0, left/right) and F8 (1, up/down) in video.cpp
{
    bool expected = false;
    if (!g_busy.compare_exchange_strong(expected, true)) return;
    std::thread([which] { TrendSnapshot(which); g_busy = false; }).detach();
}

// F7 / F6: test whether writing the pitch candidate 0x827D98D8 moves the camera (+0.1 / -0.1 rad), and whether the
// game keeps the new value (read back 100 ms and 1 s later)
void CameraNudge(float delta)
{
    std::thread([delta] {
        const uint32_t a = 0x827D98D8;
        auto rd = [&] { uint32_t v = LD32(a); float f; memcpy(&f, &v, 4); return f; };
        float before = rd(), want = before + delta;
        uint32_t w; memcpy(&w, &want, 4); ST32(a, w);
        Sleep(100); float after100 = rd();
        Sleep(900); float after1s = rd();
        Log(">> camera nudge %08X: %.4f -> wrote %.4f; 100 ms later %.4f, 1 s later %.4f\n", a, before, want, after100, after1s);
    }).detach();
}

// ---- heading search (F11 snapshots, F7 write test) ----
// 0x83B92CC8 follows the camera heading (radians) but is only a copy: writing it does nothing. The real heading may
// be an angle or, more likely, a rotation (cos / sin of the heading, possibly scaled). Each F11 press records all of
// memory together with the copy's value ("ref"). Words that changed between press 1 and 2 become candidates; from
// press 4 on, a candidate survives if its values fit the ref values as
//   an angle:  v = +-ref + c (radians, wrapping)  or  +-ref*57.3 + c (degrees, wrapping), or
//   a rotation: v = P*cos(ref) + Q*sin(ref)   (least squares, max error 0.5% of the size)
// F7 then writes "heading + 0.5 rad" into the candidates and watches whether the copy follows (the game turned the
// camera): first all of them at once, then halves, by 64-byte blocks so matrices stay together, down to the block
// that does it. The copy jumping by ~0.5 means that block holds the real heading.
namespace {
constexpr uint32_t kHeadingCopy = 0x83B92CC8;
struct HCand { uint32_t addr; float v[8]; int model; float p, q, r; };   // model: 0 none yet, 1 rot, 2 rad+, 3 rad-, 4 deg+, 5 deg-
struct Heading { int snaps = 0; float ref[8]; std::vector<Range> ranges; std::vector<uint32_t> first; std::vector<HCand> cands; } g_head;
float RefNow() { uint32_t v = LD32(kHeadingCopy); float f; memcpy(&f, &v, 4); return f; }
float Wrap(float x, float period) { x = std::fmod(x, period); if (x > period / 2) x -= period; if (x < -period / 2) x += period; return x; }

int FitModel(HCand& c, int n, const float* ref)
{
    // angle models
    const float units[2] = { 1.0f, 57.29578f };
    for (int u = 0; u < 2; u++)
        for (int s = 0; s < 2; s++)
        {
            float period = u ? 360.0f : 6.2831853f, tol = u ? 2.0f : 0.035f, sg = s ? -1.0f : 1.0f;
            float c0 = c.v[0] - sg * units[u] * ref[0];
            bool ok = true;
            for (int k = 1; k < n && ok; k++) ok = std::fabs(Wrap(c.v[k] - sg * units[u] * ref[k] - c0, period)) < tol;
            if (ok) { c.p = c0; return 2 + u * 2 + s; }
        }
    // rotation model v = P cos + Q sin + R (R: an orbit centre, e.g. camera position around the player); R is only
    // fitted from 5 presses on, so there is still a press left over to check it
    bool withR = n >= 5;
    int m = withR ? 3 : 2;
    double A[3][4] = {};
    for (int k = 0; k < n; k++)
    {
        double x[3] = { std::cos(ref[k]), std::sin(ref[k]), 1.0 };
        for (int i = 0; i < m; i++) { for (int j = 0; j < m; j++) A[i][j] += x[i] * x[j]; A[i][3] += x[i] * c.v[k]; }
    }
    for (int i = 0; i < m; i++)   // Gauss-Jordan
    {
        int piv = i; for (int r = i + 1; r < m; r++) if (std::fabs(A[r][i]) > std::fabs(A[piv][i])) piv = r;
        if (std::fabs(A[piv][i]) < 1e-9) return 0;
        for (int j = 0; j < 4; j++) std::swap(A[i][j], A[piv][j]);
        for (int r = 0; r < m; r++) if (r != i) { double f = A[r][i] / A[i][i]; for (int j = 0; j < 4; j++) A[r][j] -= f * A[i][j]; }
    }
    double P = A[0][3] / A[0][0], Q = A[1][3] / A[1][1], R = withR ? A[2][3] / A[2][2] : 0.0, amp = std::sqrt(P * P + Q * Q);
    if (amp < 0.05 || amp > 400) return 0;
    for (int k = 0; k < n; k++) if (std::fabs(P * std::cos(ref[k]) + Q * std::sin(ref[k]) + R - c.v[k]) > 0.03 * amp + 0.002) return 0;
    c.p = (float)P; c.q = (float)Q; c.r = (float)R; return 1;
}

void HeadingSnapshot()
{
    std::lock_guard<std::mutex> lk(g_scanMutex);
    Heading& h = g_head;
    if (h.snaps >= 8) { Log(">> heading search: already 8 presses - press F7 for the write test\n"); return; }
    // the camera eases to a stop after a turn: wait until the heading copy has been still for 300 ms
    float ref = RefNow();
    for (int still = 0, tries = 0; still < 3 && tries < 40; tries++)
    {
        Sleep(100); float r2 = RefNow();
        still = std::fabs(r2 - ref) < 0.001f ? still + 1 : 0; ref = r2;
    }
    if (h.snaps > 0 && std::fabs(Wrap(ref - h.ref[h.snaps - 1], 6.2831853f)) < 0.2f)
    { Log(">> heading search: the heading copy hardly moved (%.3f) - turn further (about a quarter turn) and press F11 again\n", ref); return; }
    h.ref[h.snaps++] = ref;
    if (h.snaps == 1)
    {
        h.ranges = CommittedRanges();
        size_t words = 0; for (auto& r : h.ranges) words += r.size / 4;
        h.first.resize(words);
        size_t k = 0;
        for (auto& r : h.ranges) { memcpy(&h.first[k], g_base + r.addr, r.size & ~3u); k += r.size / 4; }
        if (std::fabs(RefNow() - ref) > 0.005f)
        { h.snaps = 0; std::vector<uint32_t>().swap(h.first); Log(">> heading search: the camera moved during the snapshot - keep the mouse still and press F11 again\n"); return; }
        Log(">> heading search: press 1 saved (heading copy %.3f). Turn RIGHT about a quarter turn, F11 again.\n", ref);
        return;
    }
    if (h.snaps == 2)
    {
        size_t k = 0; h.cands.clear();
        for (auto& r : h.ranges)
        {
            const uint32_t* now = (const uint32_t*)(g_base + r.addr);
            for (uint32_t i = 0; i < r.size / 4; i++, k++)
            {
                if (now[i] == h.first[k]) continue;
                float a = F(h.first[k]), b = F(now[i]);
                if (!std::isfinite(a) || !std::isfinite(b) || std::fabs(a) > 400 || std::fabs(b) > 400) continue;
                HCand c{ r.addr + i * 4, {}, 0, 0, 0, 0 }; c.v[0] = a; c.v[1] = b;
                if (h.cands.size() < 20000000) h.cands.push_back(c);
            }
        }
        std::vector<uint32_t>().swap(h.first);
        if (std::fabs(RefNow() - ref) > 0.005f) Log(">> heading search: warning - the camera moved during press 2\n");
        Log(">> heading search: press 2 (heading copy %.3f) - %zu changed values. Turn RIGHT again, F11 again.\n", ref, h.cands.size());
        return;
    }
    int n = h.snaps;
    std::vector<HCand> keep; keep.reserve(h.cands.size());
    int counts[6] = {};
    for (auto& c : h.cands)
    {
        float v = F(*(const uint32_t*)(g_base + c.addr));
        if (!std::isfinite(v) || std::fabs(v) > 400) continue;
        c.v[n - 1] = v;
        int m = FitModel(c, n, h.ref);
        if (n >= 4 && !m) continue;     // from press 4 on every survivor must fit a model
        if (c.addr == kHeadingCopy) continue;   // the copy itself is the yardstick
        c.model = m; counts[m]++;
        keep.push_back(c);
    }
    if (std::fabs(RefNow() - ref) > 0.005f || (n >= 4 && keep.empty()))
    {
        h.snaps--;
        Log(">> heading search: press %d dropped (%s) - keeping the %zu candidates from before; press F11 again or F7\n", n,
            keep.empty() ? "no candidate fitted it" : "the camera moved during the snapshot", h.cands.size());
        return;
    }
    h.cands.swap(keep);
    Log(">> heading search: press %d (heading copy %.3f) - %zu candidates (rotation %d, radians %d, degrees %d)%s\n", n, ref,
        h.cands.size(), counts[1], counts[2] + counts[3], counts[4] + counts[5], n >= 4 ? " - press F7 for the write test, or F11 once more" : "");
    if (n >= 4)
    {
        char exe[MAX_PATH]; GetModuleFileNameA(nullptr, exe, MAX_PATH);
        std::string path = exe; path = path.substr(0, path.find_last_of("\\/") + 1) + "heading_candidates.txt";
        if (FILE* f = fopen(path.c_str(), "w"))
        {
            fprintf(f, "refs:"); for (int k = 0; k < n; k++) fprintf(f, " %.4f", h.ref[k]); fprintf(f, "\n");
            for (auto& c : h.cands)
            {
                fprintf(f, "%08X m%d p%.4f q%.4f r%.4f:", c.addr, c.model, c.p, c.q, c.r);
                for (int k = 0; k < n; k++) fprintf(f, " %.4f", c.v[k]);
                fprintf(f, "\n");
            }
            fclose(f);
        }
        int shown = 0;
        for (auto& c : h.cands)
        {
            if (shown++ >= 40) break;
            Log(">>   %08X model %d p %.4f q %.4f now %.4f\n", c.addr, c.model, c.p, c.q, c.v[n - 1]);
        }
    }
}

// the value candidate c should hold if the heading were ref + d
float Predict(const HCand& c, float cur, float ref, float d)
{
    switch (c.model)
    {
    case 1: return c.p * std::cos(ref + d) + c.q * std::sin(ref + d) + c.r;
    case 2: return Wrap(cur + d, 6.2831853f);
    case 3: return Wrap(cur - d, 6.2831853f);
    case 4: case 5:
    {
        float v = Wrap(cur + (c.model == 4 ? d : -d) * 57.29578f, 360.0f);
        if (v < 0 && cur >= 0 && c.v[0] >= 0) v += 360.0f;     // keep the 0..360 range if the game uses it
        return v;
    }
    }
    return cur;
}

float Rd(uint32_t a) { uint32_t raw = LD32(a); float f; memcpy(&f, &raw, 4); return f; }
bool Near(float a, float b) { return std::fabs(a - b) <= 0.02f * std::max(1.0f, std::fabs(b)); }

// write "heading + 0.5" into all candidates in these blocks. It worked if the heading copy followed, or if the
// candidates we did NOT write moved to their "+0.5" values by themselves (the game recomputed them from the source)
bool TryBlocks(const std::vector<std::vector<int>>& blocks, size_t from, size_t to, const char* what)
{
    const float d = 0.5f;
    auto& cands = g_head.cands;
    float ref = RefNow();
    std::vector<float> target(cands.size());
    std::vector<char> inSet(cands.size(), 0);
    for (size_t i = 0; i < cands.size(); i++) target[i] = Predict(cands[i], Rd(cands[i].addr), ref, d);
    int written = 0;
    for (size_t b = from; b < to; b++)
        for (int i : blocks[b]) { uint32_t w; memcpy(&w, &target[i], 4); ST32(cands[i].addr, w); inSet[i] = 1; written++; }
    Sleep(250);
    float after = RefNow(), moved = Wrap(after - ref, 6.2831853f);
    int outside = 0, followed = 0, kept = 0;
    for (size_t i = 0; i < cands.size(); i++)
    {
        bool at = Near(Rd(cands[i].addr), target[i]);
        if (inSet[i]) kept += at; else { outside++; followed += at; }
    }
    bool hit = std::fabs(moved) > 0.25f || (outside > 0 && followed >= 3 && followed * 10 >= outside * 3);
    Log(">> heading write test %s: %zu blocks, %d written (%d kept); %d of %d others followed; heading copy %.3f -> %.3f - %s\n",
        what, to - from, written, kept, followed, outside, ref, after, hit ? "TURNED" : "no");
    return hit;
}

void HeadingWriteTest()
{
    std::lock_guard<std::mutex> lk(g_scanMutex);
    Heading& h = g_head;
    if (h.snaps < 4 || h.cands.empty()) { Log(">> heading write test: needs 4+ F11 presses with candidates first\n"); return; }
    if (h.cands.size() > 50000) { Log(">> heading write test: %zu candidates is too many to write safely - press F11 again first\n", h.cands.size()); return; }
    std::vector<std::vector<int>> blocks;
    uint32_t lastBlock = 0xFFFFFFFF;
    for (int i = 0; i < (int)h.cands.size(); i++)
    {
        uint32_t b = h.cands[i].addr & ~63u;
        if (b != lastBlock) { blocks.emplace_back(); lastBlock = b; }
        blocks.back().push_back(i);
    }
    Log(">> heading write test: %zu candidates in %zu blocks. Don't touch the mouse for ~10 s.\n", h.cands.size(), blocks.size());
    size_t from = 0, to = blocks.size();
    if (!TryBlocks(blocks, from, to, "all"))
    {
        Log(">> heading write test: writing everything did not turn the camera - the heading is not among the candidates\n");
        return;
    }
    while (to - from > 1)
    {
        size_t mid = from + (to - from) / 2;
        if (TryBlocks(blocks, from, mid, "first half")) to = mid;
        else if (TryBlocks(blocks, mid, to, "second half")) from = mid;
        else { Log(">> heading write test: only both halves together turn it - stopping with %zu blocks\n", to - from); break; }
    }
    Log(">> heading write test: RESULT - %zu block(s):\n", to - from);
    for (size_t b = from; b < to && b < from + 8; b++)
        for (int i : blocks[b])
        {
            const HCand& c = h.cands[i];
            uint32_t raw = LD32(c.addr); float cur; memcpy(&cur, &raw, 4);
            Log(">>   %08X model %d p %.4f q %.4f now %.4f\n", c.addr, c.model, c.p, c.q, cur);
        }
    if (to - from == 1 && blocks[from].size() > 1)   // which single values inside the block are needed?
        for (int i : blocks[from])
        {
            std::vector<std::vector<int>> one{ { i } };
            char what[32]; snprintf(what, sizeof what, "only %08X", h.cands[i].addr);
            TryBlocks(one, 0, 1, what);
        }
}
} // namespace

void HeadingSearchSnapshot()   // F11 (video.cpp)
{
    bool expected = false;
    if (!g_busy.compare_exchange_strong(expected, true)) return;
    std::thread([] { HeadingSnapshot(); g_busy = false; }).detach();
}
void HeadingSearchWriteTest()  // F7 (video.cpp)
{
    bool expected = false;
    if (!g_busy.compare_exchange_strong(expected, true)) return;
    std::thread([] { HeadingWriteTest(); g_busy = false; }).detach();
}

// ---- camera tunables (camera_free.xtbl in misc.vpp) ----
// The stick camera is shaped by the game's table: fast_pan_horizontal_multiplier 7.5, slow_pan 0.7 / 0.6, zoom 0.25,
// fast_pan_input_threshold 0.50, accel_scale 0.75 rad/s/s (!), decel_scale 10.0, hpan_threshold 0.15, vpan 0.20.
// The 0.75 rad/s/s ramp is the "joystick feel" the mouse loop runs into: past half stick the camera only speeds up
// slowly. Once the table is loaded we find the parsed values in memory (7.5 with 0.75, 10.0, 0.70 and 4.0 within
// 64 bytes) and set accel / decel to 100 (instant) and the horizontal "plus-sign" dead zone to 0.
namespace {
std::atomic<bool> g_tunablesDone{false}, g_tunablesBusy{false};
constexpr uint32_t BE(float f) { return __builtin_bit_cast(uint32_t, f); }
void PatchTunablesScan()
{
    auto ranges = CommittedRanges();
    int hits = 0;
    for (auto& r : ranges)
    {
        const uint32_t* w = (const uint32_t*)(g_base + r.addr);
        uint32_t n = r.size / 4;
        for (uint32_t i = 0; i < n; i++)
        {
            if (__builtin_bswap32(w[i]) != BE(7.5f)) continue;
            uint32_t lo = i >= 16 ? i - 16 : 0, hi = std::min(n, i + 17);
            int accel = -1, decel = -1, slow = -1, vert = -1, hpan = -1;
            for (uint32_t j = lo; j < hi; j++)
            {
                uint32_t v = __builtin_bswap32(w[j]);
                if (v == BE(0.75f) && accel < 0) accel = j;
                else if (v == BE(10.0f)) decel = j;
                else if (v == BE(0.7f)) slow = j;
                else if (v == BE(4.0f)) vert = j;
                else if (v == BE(0.15f)) hpan = j;
            }
            if (accel < 0 || decel < 0 || slow < 0 || vert < 0) continue;
            hits++;
            uint32_t base = r.addr + lo * 4;
            Log(">> camera tunables at %08X (7.5 at %08X):", base, r.addr + i * 4);
            for (uint32_t j = lo; j < hi; j++) { uint32_t v = __builtin_bswap32(w[j]); float f; memcpy(&f, &v, 4); Log(" %g", (double)f); }
            Log("\n");
            // fast_pan_input_threshold (0.5) sits just before accel_scale: below it the stick uses the slow-pan speed,
            // above it the 7.5x fast-pan speed - a kink in the response the mouse loop kept bouncing across. 0.05 makes
            // it one smooth range.
            bool thresh = accel > 0 && __builtin_bswap32(w[accel - 1]) == BE(0.5f);
            if (thresh) ST32(r.addr + (accel - 1) * 4, BE(0.05f));
            Log(">> camera tunables: fast_pan_input_threshold %s\n", thresh ? "0.5 -> 0.05" : "not where expected - left alone");
            ST32(r.addr + accel * 4, BE(100.0f));
            ST32(r.addr + decel * 4, BE(100.0f));
            if (hpan >= 0) ST32(r.addr + hpan * 4, BE(0.0f));
            Log(">> camera tunables: accel_scale %08X and decel_scale %08X -> 100, hpan_threshold %s -> 0\n",
                r.addr + accel * 4, r.addr + decel * 4, hpan >= 0 ? "found" : "not found");
        }
    }
    if (hits) g_tunablesDone = true;
}
} // namespace

// called from the input poll while the raw camera is in use; scans in the background every 10 s until found
void PatchCameraTunables()
{
    if (g_tunablesDone) return;
    static auto s_last = std::chrono::steady_clock::time_point{};
    auto now = std::chrono::steady_clock::now();
    if (now - s_last < std::chrono::seconds(10)) return;
    s_last = now;
    bool expected = false;
    if (!g_tunablesBusy.compare_exchange_strong(expected, true)) return;
    std::thread([] {
        PatchTunablesScan();
        if (!g_tunablesDone) Log(">> camera tunables: not found yet (will retry)\n");
        g_tunablesBusy = false;
    }).detach();
}
