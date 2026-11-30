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
