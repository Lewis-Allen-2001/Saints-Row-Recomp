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
