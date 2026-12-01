// Effects diagnostic (2026-12-01): the particle vertex writer sub_82248360 copies each particle's size from its
// input record (32-byte records; size = float at +12, colour bytes at +8, a pointer to the particle's geometry at +0).
// The sizes come out 0. Log the first calls' inputs, and put a hardware write watch on one input size field to find
// the game code that computes it.
#include <windows.h>
#include "runtime.h"
#include <cstdint>
#include <cstring>
#include <atomic>
#include <cmath>
void WatchGuestWrite(uint32_t guest);   // kernel_threads.cpp
extern "C" PPC_FUNC(__imp__sub_82248360);
PPC_FUNC(sub_82248360)
{
    static std::atomic<int> s_logs{0};
    uint32_t type = ctx.r3.u32, arr = ctx.r4.u32, count = ctx.r5.u32;
    if (arr && count && s_logs < 12 && (type == 1 || type == 3))
    {
        s_logs++;
        Log(">> particle writer sub_82248360: type %u, records %08X, count %u\n", type, arr, count);
        for (uint32_t k = 0; k < 3 && k < count; k++)
        {
            char line[400]; int o = snprintf(line, sizeof line, ">>   record %u:", k);
            for (uint32_t d = 0; d < 8; d++)
            {
                uint32_t w = LD32(arr + k * 32 + d * 4); float f; memcpy(&f, &w, 4);
                o += snprintf(line + o, sizeof line - o, " %08X(%.4g)", w, std::isfinite(f) ? (double)f : 0.0);
            }
            Log("%s\n", line);
        }
        // (run 4 put a hardware write watch on record 0's size here - removed: every write to it then trapped)
    }
    __imp__sub_82248360(ctx, base);
}
