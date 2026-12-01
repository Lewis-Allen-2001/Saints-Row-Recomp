// Occlusion query results (2026-12-01). sub_825D4748 is IDirect3DQuery::GetData (found by Saints Reborn by Whompay,
// https://github.com/whompay/SaintsReborn, Apache License 2.0, stubs.cpp). Lights, lens flares and similar effects
// are only drawn while their occlusion query (type 9) reports samples visible.
// Query object: +0 device, +4 type, +20 batch, +24.. one report block pointer per tile, +144 tile count; per tile a
// 64-byte area: the end report, then the begin report; the GPU writes the counters little-endian; the last tile's
// block still holds 0xFFFFFEED while the GPU hasn't reached the query.
// THEORY being tested: our GPU thread runs behind the game, so when the game asks for a result it is often still
// "not ready" -> the light counts as hidden -> the scene loses its light; when the GPU thread happens to be on time
// the frame is lit (the one-frame flashes; single-pass rendering made the GPU thread faster and the lit stretches
// longer). Here a query that isn't ready yet reports "visible" (what the game's own code does in its "direct"
// mode), and a finished one reports its real (end - begin) count. Counts of both are logged every 10 s.
#include <windows.h>
#include "runtime.h"
#include <cstdint>
#include <cstring>
#include <atomic>
#include <chrono>

bool g_queryOriginal = true;    // 2026-12-01: override OFF by default again (runs T2/T3 made the lighting worse, not better); --query-override turns it on
static std::atomic<uint64_t> s_ready{0}, s_pending{0}, s_zero{0};

extern "C" PPC_FUNC(__imp__sub_825D4748);
PPC_FUNC(sub_825D4748)
{
    uint32_t query = ctx.r3.u32, out = ctx.r4.u32;
    if (g_queryOriginal || !query || LD32(query + 4) != 9) { __imp__sub_825D4748(ctx, base); return; }
    uint32_t tiles = LD32(query + 144);
    if (tiles == 0 || tiles > 16) { ST32(out, 1); ctx.r3.u64 = 0; return; }
    auto le32 = [](uint32_t a) { uint32_t v; memcpy(&v, g_base + a, 4); return v; };
    uint32_t last = LD32(query + (tiles + 5) * 4);
    bool pending = last && LD32(last) == 0xFFFFFEEDu && LD32(last + 8) == 0xFFFFFEEDu && LD32(last + 16) == 0xFFFFFEEDu && LD32(last + 24) == 0xFFFFFEEDu;
    // Run T3: run T2 answered "not ready" with 1 sample and the city went steadily grey (user: "a step back"),
    // so the game uses the COUNT, not just visible / hidden (most likely visible samples / expected samples = how much
    // of a light, e.g. the sun, can be seen, scaling its brightness). Our counts are made up anyway (no real
    // occlusion yet), so every occlusion query now reports a full screen of visible samples: lights fully visible,
    // always, the same every frame. (Lights may show through walls until we measure real visibility.)
    if (!g_queryOriginal)
    {
        if (pending) s_pending++; else s_ready++;
        ST32(out, 1280u * 720u);
        ctx.r3.u64 = 0;
        static auto s_next2 = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        if (std::chrono::steady_clock::now() > s_next2)
        {
            s_next2 = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            Log(">> occlusion queries (10 s): %llu finished, %llu not ready - all reported fully visible\n",
                (unsigned long long)s_ready.exchange(0), (unsigned long long)s_pending.exchange(0));
        }
        return;
    }
    uint32_t sum = 1;
    if (pending) s_pending++;
    else
    {
        s_ready++;
        sum = 0;
        for (uint32_t i = 0; i < tiles; i++)
        {
            uint32_t block = LD32(query + 24 + i * 4);
            if (block) sum += le32(block + 16) + le32(block + 20) - le32(block + 48) - le32(block + 52);
        }
        if (!sum) s_zero++;
    }
    ST32(out, sum);
    ctx.r3.u64 = 0;   // S_OK
    static auto s_next = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    if (std::chrono::steady_clock::now() > s_next)
    {
        s_next = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        Log(">> occlusion queries (10 s): %llu finished (%llu of them 0 samples), %llu NOT ready yet (reported visible)\n",
            (unsigned long long)s_ready.exchange(0), (unsigned long long)s_zero.exchange(0), (unsigned long long)s_pending.exchange(0));
    }
}
