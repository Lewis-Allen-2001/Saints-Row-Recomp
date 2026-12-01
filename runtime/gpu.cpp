// Minimal virtual Xenos GPU: no rendering yet. It consumes the game's PM4 command stream so that
// Direct3D's waits complete (read pointer, fences, scratch registers), and delivers VBlank/swap
// interrupts to the game's graphics interrupt callback.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <new>
#include <thread>
#include "runtime.h"
#include "video.h"
#include "renderer.h"
#include "memory.h"
#include <vector>
#include <map>
#include <cstdarg>
#include <algorithm>
#include <string>

#define IMPL(name) PPC_FUNC(__imp__##name)
#define ENTER(name) g_lastImport = #name; LogImport(#name, ctx, true)

static constexpr uint32_t MMIO = 0x7FC80000;                 // GPU registers as seen by the CPU
static constexpr uint32_t REG_CP_RB_RPTR = 0x01C4, REG_CP_RB_WPTR = 0x01C5;
static constexpr uint32_t kRegisterCount = 0x5003, REG_COHER_STATUS_HOST = 0x0A31, REG_RB_SAMPLE_COUNT_ADDR = 0x2325;
// Recent packets the command processor read (CP thread only), dumped once at the first sign of misreading.
struct PacketRec { uint32_t list, index, header; int depth; };
static PacketRec g_hist[32]; static uint32_t g_histPos = 0;
static uint32_t g_curList = 0, g_curListLen = 0; static int g_curDepth = 0;
static void DumpPacketHistory(const char* why, uint32_t list, uint32_t index);
static constexpr uint32_t REG_SCRATCH_UMSK = 0x01DC, REG_SCRATCH_ADDR = 0x01DD, REG_SCRATCH_REG0 = 0x0578;

static inline uint32_t Phys(uint32_t p) { return 0xA0000000u + (p & 0x1FFFFFFFu); }   // physical -> our guest view

static uint32_t g_regs[0x8000];
// Timeline of loading events (object hand-outs, slot resets, frames, presents): the last 250 are kept
// and written to the log when the game first runs out of command-buffer objects.
static std::mutex g_tlMutex; static std::deque<std::string> g_tl;
void Timeline(const char* fmt, ...)
{
    static auto t0 = std::chrono::steady_clock::now();
    long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    char b[200]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    char line[260]; snprintf(line, sizeof line, "%7lld ms  host thread %-6lu %s", ms, GetCurrentThreadId(), b);
    std::lock_guard<std::mutex> lk(g_tlMutex);
    g_tl.push_back(line); if (g_tl.size() > 250) g_tl.pop_front();
}
static void DumpTimeline(const char* why)
{
    static std::atomic<int> s_dumps{0}; if (s_dumps++ >= 1) return;
    std::lock_guard<std::mutex> lk(g_tlMutex);
    Log("-- loading timeline (last %zu events) - %s:\n", g_tl.size(), why);
    for (auto& l : g_tl) Log("TL %s\n", l.c_str());
}

// Short history of GPU <-> CPU interrupt handshake events, dumped when a GPU wait times out.
static std::mutex g_trMutex; static std::deque<std::string> g_trace;
static void GpuTrace(const char* fmt, ...)
{
    char b[200]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    static auto t0 = std::chrono::steady_clock::now();
    long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    char line[240]; snprintf(line, sizeof line, "%7lld ms  %s", ms, b);
    std::lock_guard<std::mutex> lk(g_trMutex);
    g_trace.push_back(line); if (g_trace.size() > 60) g_trace.pop_front();
}
static void GpuTraceDump()
{
    static int s_dumps = 0; if (s_dumps++ >= 3) return;
    std::lock_guard<std::mutex> lk(g_trMutex);
    Log("-- last GPU/interrupt handshake events:\n");
    for (auto& l : g_trace) Log("--   %s\n", l.c_str());
}
static uint64_t g_binMask = ~0ull, g_binSelect = ~0ull;   // predicated tiling state (CP thread only)
static std::atomic<uint64_t> g_predSkipped{0};
static std::atomic<uint32_t> g_ewsCount{0}, g_ewsLastAddr{0}, g_ewsLastVal{0};   // EVENT_WRITE_SHD diagnostics
static std::atomic<uint32_t> g_opCount[128], g_regBlock[0x80], g_type[4];   // diagnostics
static std::atomic<uint32_t> g_ringBase{0}, g_ringDwords{0}, g_rptrWriteback{0};
static std::atomic<uint32_t> g_intCallback{0}, g_intUser{0};
static std::atomic<uint32_t> g_swapCount{0};
static std::atomic<bool> g_gpuStarted{false};

// ---------------- shaders (step 6): IM_LOAD / IM_LOAD_IMMEDIATE ----------------
// The game uploads Xenos shader microcode with IM_LOAD (from memory) or IM_LOAD_IMMEDIATE (inline).
// We keep the active vertex/pixel shader for each draw and save every unique shader once to
// shaders\vs_<hash>.bin / ps_<hash>.bin (raw big-endian dwords, as in guest memory) so the shader
// translator can be built and tested against the game's real shaders.
static uint64_t g_activeShader[2];                       // [0] vertex, [1] pixel (hash)
static std::map<uint64_t, uint32_t> g_shaderSizes[2];    // hash -> size in dwords
static std::map<std::pair<uint64_t, uint64_t>, uint64_t> g_shaderPairs;   // (vs, ps) -> draws
static std::map<uint64_t, std::vector<uint32_t>> g_shaderWords[2];          // hash -> microcode (for the renderer)
static uint64_t HashDwords(const uint32_t* w, uint32_t n)
{
    uint64_t h = 1469598103934665603ull;                 // FNV-1a over the dword values
    for (uint32_t i = 0; i < n; i++) { h ^= w[i]; h *= 1099511628211ull; }
    return h ^ n;
}
static void LoadShader(uint32_t type, const std::vector<uint32_t>& words)
{
    if (type > 1) return;
    uint64_t h = HashDwords(words.data(), (uint32_t)words.size());
    g_activeShader[type] = h;
    if (g_shaderSizes[type].count(h)) return;
    g_shaderSizes[type][h] = (uint32_t)words.size();
    g_shaderWords[type][h] = words;
    CreateDirectoryA("shaders", nullptr);
    char name[64]; sprintf(name, "shaders\\%s_%016llX.bin", type ? "ps" : "vs", (unsigned long long)h);
    if (FILE* f = fopen(name, "wb"))
    {
        for (uint32_t w : words) { uint32_t be = _byteswap_ulong(w); fwrite(&be, 4, 1, f); }
        fclose(f);
    }
    if (g_shaderSizes[0].size() + g_shaderSizes[1].size() <= 30)
        Log(">> new %s shader %016llX (%zu dwords) saved\n", type ? "pixel" : "vertex", (unsigned long long)h, words.size());
}

// ---------------- interrupts (run on their own guest thread) ----------------
// Each queued entry is (source | cpu << 8). Source 0 = vblank, 1 = CPU interrupt from the command stream.
static std::mutex g_intMutex; static std::condition_variable g_intCv; static std::deque<uint32_t> g_intQueue;
static void QueueInterrupt(uint32_t source, uint32_t cpu = 2)
{
    if (!g_intCallback) return;
    {
        std::lock_guard<std::mutex> lk(g_intMutex);
        // vblanks may be dropped when the game is busy; command-stream interrupts never are
        if (source != 0 || g_intQueue.size() < 16) g_intQueue.push_back(source | (cpu << 8));
    }
    g_intCv.notify_one();
}
static void InterruptThread()
{
    void* mem = _aligned_malloc(sizeof(PPCContext), 0x40);
    auto* ctx = new (mem) PPCContext{};
    SetupGuestThread(*ctx, 0x40000);
    g_lastImport = "(gpu interrupt thread)";
    RegisterThread(901, 0);
    for (;;)
    {
        uint32_t src;
        { std::unique_lock<std::mutex> lk(g_intMutex); g_intCv.wait(lk, [] { return !g_intQueue.empty(); }); src = g_intQueue.front(); g_intQueue.pop_front(); }
        uint32_t cb = g_intCallback;
        PPCFunc* fn = cb ? PPC_LOOKUP_FUNC(g_base, cb) : nullptr;
        if (!fn) continue;
        // The handler acknowledges the interrupt for "the current CPU" (processor number at PCR+0x10C),
        // so run it as the CPU the interrupt was sent to.
        GPtr(ctx->r13.u32)[0x10C] = (uint8_t)(src >> 8);
        ctx->r3.u64 = src & 0xFF; ctx->r4.u64 = g_intUser;
        uint32_t sb = g_regs[REG_SCRATCH_ADDR];
        if ((src & 0xFF) == 1) GpuTrace("CPU: interrupt handler start (cpu %u), word %08X, callback %08X", src >> 8, LD32(Phys(sb)), LD32(Phys(sb + 16)));
        // As Xenia (EmulateCPInterruptDPC): the real callback runs inside a DPC, so raise IRQL to
        // DISPATCH_LEVEL (PCR+0x18) and set prcb.dpc_active (PCR+0x150) while it runs.
        uint8_t* pcr = GPtr(ctx->r13.u32);
        uint8_t oldIrql = pcr[0x18];
        pcr[0x18] = 2; ST32(ctx->r13.u32 + 0x150, 1);
        fn(*ctx, g_base);
        ST32(ctx->r13.u32 + 0x150, 0); pcr[0x18] = oldIrql;
        if ((src & 0xFF) == 1) GpuTrace("CPU: interrupt handler done, word %08X", LD32(Phys(sb)));
    }
}
// Frame-rate diagnostics (2026-12-01): vblanks generated, GPU-thread idle time, and the VdSwap pacing switch (F12)
static std::atomic<uint64_t> g_vblankCount{0}, g_gpuIdleUs{0}, g_gpuWaitUs{0};
static std::chrono::steady_clock::time_point g_lastGpuWork{};   // command-processor thread only
std::atomic<bool> g_swapPacing{true};
void ToggleSwapPacing()
{
    g_swapPacing = !g_swapPacing;
    Log(">> F12: VdSwap 60 Hz pacing sleep is now %s\n", g_swapPacing ? "ON (old behaviour)" : "OFF (test)");
}
static void VBlankThread()
{
    auto next = std::chrono::steady_clock::now();
    for (;;)
    {
        next += std::chrono::microseconds(16667);
        std::this_thread::sleep_until(next);
        QueueInterrupt(0);                                   // source 0 = vertical blank
        g_vblankCount++;
    }
}

// ---------------- PM4 command processor ----------------
static inline uint32_t GpuSwap(uint32_t v, uint32_t endian)
{
    switch (endian & 3)
    {
    case 1: return ((v >> 8) & 0x00FF00FF) | ((v << 8) & 0xFF00FF00);   // 8in16
    case 2: return __builtin_bswap32(v);                                 // 8in32
    case 3: return (v >> 16) | (v << 16);                                // 16in32
    default: return v;
    }
}
static inline void GpuWrite32(uint32_t physAddrWithEndian, uint32_t value)
{
    uint32_t a = Phys(physAddrWithEndian & ~3u);
    *(uint32_t*)GPtr(a) = GpuSwap(value, physAddrWithEndian & 3);
}
static void WriteRegister(uint32_t index, uint32_t value)
{
    if (index >= kRegisterCount)
    {
        static int s_bad = 0;
        if (s_bad++ < 5) Log("!! GPU: write to register 0x%X past the end - ignored\n", index);
        if (s_bad == 1) { const PacketRec& r = g_hist[(g_histPos + 31) % 32]; DumpPacketHistory("write past the last register", r.list, r.index); }
        return;
    }
    if (index == REG_COHER_STATUS_HOST) value |= 0x80000000u;   // a coherency request is pending (Xenia)
    g_regs[index] = value; g_regBlock[index >> 8]++;
    if (index >= 0x4800 && index < 0x4800 + 32 * 6 && (index - 0x4800) % 6 == 0 && (value & 3) == 2)
    {
        static std::atomic<int> shown{0};
        if (shown++ < 12) Log(">> texture bound: slot %u fetch dword0 %08X\n", (index - 0x4800) / 6, value);
    }
    if (index >= REG_SCRATCH_REG0 && index < REG_SCRATCH_REG0 + 8)
    {
        uint32_t i = index - REG_SCRATCH_REG0;
        bool wb = (g_regs[REG_SCRATCH_UMSK] >> i) & 1;
        if (wb) ST32(Phys(g_regs[REG_SCRATCH_ADDR] + i * 4), value);
        if (i == 0 || i == 4) GpuTrace("GPU: scratch %u = %08X (%s to %08X)", i, value, wb ? "written" : "NOT written", g_regs[REG_SCRATCH_ADDR] + i * 4);
    }
}

static std::atomic<uint64_t> g_packets{0}, g_draws{0};
static constexpr uint32_t SWAP_MAGIC = 0x53574150;   // 'SWAP' marker placed in the NOP written by VdSwap
static std::vector<TexInfo> g_frameTextures;
static uint32_t g_presented = 0;
bool g_gpuLag = false;   // --gpu-lag
// ---- diagnostics: what does the game actually send? ----
static std::atomic<int> g_drawDumps{0};
static void DumpDiagnostics()
{
    std::string ops, regs;
    for (int i = 0; i < 128; i++) if (g_opCount[i]) { char b[32]; snprintf(b, sizeof b, " %02X:%u", i, g_opCount[i].load()); ops += b; }
    for (int i = 0; i < 0x80; i++) if (g_regBlock[i]) { char b[32]; snprintf(b, sizeof b, " %04X:%u", i << 8, g_regBlock[i].load()); regs += b; }
    Log(">> GPU diag: packet types t0=%u t1=%u t2=%u t3=%u, frames presented=%u\n", g_type[0].load(), g_type[1].load(), g_type[2].load(), g_type[3].load(), g_presented);
    Log(">> GPU diag: type-3 opcodes (hex:count):%s\n", ops.c_str());
    Log(">> GPU diag: registers written per 0x100 block:%s\n", regs.c_str());
}
static void DumpDraw(uint32_t op, auto&& d, uint32_t count)
{
    std::string pk; for (uint32_t k = 0; k < count && k < 6; k++) { char b[16]; snprintf(b, sizeof b, " %08X", d(k)); pk += b; }
    Log(">> draw %d: op %02X data%s\n", g_drawDumps.load(), op, pk.c_str());
    for (uint32_t slot = 0; slot < 32; slot++)
    {
        const uint32_t* f = &g_regs[0x4800 + slot * 6];
        if (!(f[0] | f[1] | f[2] | f[3] | f[4] | f[5])) continue;
        Log("     fetch slot %2u: %08X %08X %08X %08X %08X %08X\n", slot, f[0], f[1], f[2], f[3], f[4], f[5]);
    }
}

// Texture fetch constants live at register 0x4800 (32 slots x 6 dwords). Record the 2D textures bound at a draw.
static void CollectTextures()
{
    for (uint32_t slot = 0; slot < 32; slot++)
    {
        const uint32_t* f = &g_regs[0x4800 + slot * 6];
        if ((f[0] & 3) != 2) continue;                                   // not a texture fetch
        TexInfo t{};
        t.slot = slot; t.tiled = (f[0] >> 31) != 0; t.pitch = ((f[0] >> 22) & 0x1FF) * 32;
        t.format = f[1] & 0x3F; t.endian = (f[1] >> 6) & 3; t.address = f[1] & 0xFFFFF000u;
        t.width = (f[2] & 0x1FFF) + 1; t.height = ((f[2] >> 13) & 0x1FFF) + 1;
        if (!t.address || t.width < 8 || t.height < 8 || t.width > 4096 || t.height > 4096) continue;
        bool dup = false;
        for (auto& e : g_frameTextures) if (e.address == t.address && e.format == t.format) { dup = true; break; }
        if (!dup && g_frameTextures.size() < 64) g_frameTextures.push_back(t);
    }
}
static void ExecuteBuffer(uint32_t physStart, uint32_t dwords, int depth);

// Executes one packet at dword index i of a buffer; returns the number of dwords it used.
// Recent packets: see the declarations near the top of the file.
static void DumpPacketHistory(const char* why, uint32_t list, uint32_t index)
{
    static int s_dumps = 0; if (s_dumps++ >= 2) return;
    Log("-- GPU misread? %s. Last %u packets read (oldest first):\n", why, 32u);
    for (uint32_t k = 0; k < 32; k++)
    {
        const PacketRec& r = g_hist[(g_histPos + k) % 32];
        if (!r.header && !r.list) continue;
        uint32_t h = r.header, t = h >> 30;
        char what[64];
        if (t == 3) snprintf(what, sizeof what, "type3 op %02X, %u data", (h >> 8) & 0x7F, ((h >> 16) & 0x3FFF) + 1);
        else if (t == 0) snprintf(what, sizeof what, "type0 reg %04X x%u%s", h & 0x7FFF, ((h >> 16) & 0x3FFF) + 1, (h & 0x8000) ? " (one reg)" : "");
        else snprintf(what, sizeof what, "type%u", t);
        Log("--   list %08X +%-7u depth %d  %08X  %s\n", r.list, r.index, r.depth, h, what);
    }
    // the raw words around the bad spot
    if (list)
    {
        uint32_t base = (list == 0xFFFFFFFF) ? 0 : Phys(list);
        if (base)
        {
            uint32_t from = index > 24 ? index - 24 : 0;
            for (uint32_t k = from; k < index + 8; k += 8)
            {
                char line[160]; int n = snprintf(line, sizeof line, "--   +%-7u", k);
                for (uint32_t j = 0; j < 8; j++) n += snprintf(line + n, sizeof line - n, " %08X", LD32(base + (k + j) * 4));
                Log("%s\n", line);
            }
        }
    }
}

// Length in dwords of the packet starting with header h (as Xenia reads it).
static inline uint32_t PacketLength(uint32_t h)
{
    if (h == 0 || h == 0x0BADF00D) return 1;          // filler: Xenia skips these one dword at a time
    switch (h >> 30)
    {
    case 0: case 3: return ((h >> 16) & 0x3FFF) + 2;
    case 1: return 3;
    default: return 1;
    }
}
// Compare used by WAIT_REG_MEM / COND_WRITE: function 0 = never, 1 <, 2 <=, 3 ==, 4 !=, 5 >=, 6 >, 7 always
// (Xenia MatchValueAndRef).
static inline bool MatchValueAndRef(uint32_t value, uint32_t ref, uint32_t waitInfo)
{
    return ((((value < ref) << 1) | ((value <= ref) << 2) | ((value == ref) << 3) | ((value != ref) << 4) |
             ((value >= ref) << 5) | ((value > ref) << 6) | (1 << 7)) >> (waitInfo & 7)) & 1;
}
static uint32_t ExecutePacket(auto&& read, uint32_t i, int depth)
{
    uint32_t h = read(i);
    g_hist[g_histPos] = { g_curList, i, h, depth }; g_histPos = (g_histPos + 1) % 32;
    if (h == 0 || h == 0x0BADF00D) return 1;
    uint64_t pn = ++g_packets;
    g_type[h >> 30]++;
    if (h >> 30 == 3) g_opCount[(h >> 8) & 0x7F]++;
    if (pn == 20000 || pn == 200000) DumpDiagnostics();
    switch (h >> 30)
    {
    case 0:
    {
        uint32_t count = ((h >> 16) & 0x3FFF) + 1, reg = h & 0x7FFF; bool one = (h & 0x8000) != 0;
        for (uint32_t k = 0; k < count; k++) WriteRegister(one ? reg : reg + k, read(i + 1 + k));
        return 1 + count;
    }
    case 1: WriteRegister(h & 0x7FF, read(i + 1)); WriteRegister((h >> 11) & 0x7FF, read(i + 2)); return 3;
    case 2: return 1;
    default:
    {
        uint32_t op = (h >> 8) & 0x7F, count = ((h >> 16) & 0x3FFF) + 1;
        auto d = [&](uint32_t k) { return read(i + 1 + k); };
        // Predicated tiling: the frame is replayed once per screen tile ("bin"). A packet with bit 0 set in
        // its header only runs if the current bin is in its mask; otherwise it is skipped.
        if ((h & 1) && (g_binSelect & g_binMask) == 0)
        {
            g_predSkipped++;
            if (op == 0x3C || op == 0x54) GpuTrace("GPU: tile-skipped packet op %02X", op);
            return 1 + count;
        }
        switch (op)
        {
        case 0x50: g_binMask   = ((uint64_t)d(0) << 32) | d(1); break;                        // SET_BIN_MASK
        case 0x51: g_binSelect = ((uint64_t)d(0) << 32) | d(1); break;                        // SET_BIN_SELECT
        case 0x60: g_binMask   = (g_binMask   & 0xFFFFFFFF00000000ull) | d(0); break;         // SET_BIN_MASK_LO
        case 0x61: g_binMask   = (g_binMask   & 0x00000000FFFFFFFFull) | ((uint64_t)d(0) << 32); break;   // _HI
        case 0x62: g_binSelect = (g_binSelect & 0xFFFFFFFF00000000ull) | d(0); break;         // SET_BIN_SELECT_LO
        case 0x63: g_binSelect = (g_binSelect & 0x00000000FFFFFFFFull) | ((uint64_t)d(0) << 32); break;   // _HI
        case 0x3F: case 0x37:                                        // INDIRECT_BUFFER(_PFD)
            if (depth < 4) ExecuteBuffer(d(0), d(1) & 0xFFFFF, depth + 1); break;
        case 0x3D:                                                   // MEM_WRITE
            for (uint32_t k = 1; k < count; k++) GpuWrite32(d(0) + (k - 1) * 4, d(k)); break;
        case 0x58: case 0x59:                                        // EVENT_WRITE_SHD / _CFL (same layout)
        {
            uint32_t init = d(0), addr = d(1), val = d(2);
            g_ewsCount++; g_ewsLastAddr = addr; g_ewsLastVal = val;
            GpuWrite32(addr, (init >> 31) & 1 ? g_swapCount.load() : val); break;
        }
        case 0x45:                                                   // COND_WRITE (Xenia)
        {
            if (count < 6) break;
            uint32_t info = d(0), poll = d(1), ref = d(2), mask = d(3), dst = d(4), val = d(5);
            uint32_t v = (info & 0x10) ? GpuSwap(*(volatile uint32_t*)GPtr(Phys(poll & ~3u)), poll & 3)
                                       : (poll < kRegisterCount ? g_regs[poll] : 0);
            if (MatchValueAndRef(v & mask, ref, info)) { if (info & 0x100) GpuWrite32(dst, val); else WriteRegister(dst, val); }
            break;
        }
        case 0x21:                                                   // REG_RMW (Xenia)
        {
            uint32_t info = d(0), andm = d(1), orm = d(2), r = info & 0x1FFF;
            uint32_t v = g_regs[r];
            v &= (info >> 31) & 1 ? g_regs[andm & 0x1FFF] : andm;
            v |= (info >> 30) & 1 ? g_regs[orm & 0x1FFF] : orm;
            WriteRegister(r, v);
            break;
        }
        case 0x3E:                                                   // REG_TO_MEM (Xenia)
            if (d(0) < kRegisterCount) GpuWrite32(d(1), g_regs[d(0)]);
            break;
        case 0x5A:                                                   // EVENT_WRITE_EXT: screen extents (Xenia's fixed values)
        {
            uint32_t a = Phys(d(1) & ~3u);
            const uint16_t ext[6] = { 0, 8192 >> 3, 0, 8192 >> 3, 0, 1 };   // min x, max x, min y, max y, min z, max z
            for (int k = 0; k < 6; k++) { uint8_t* p = GPtr(a) + k * 2; p[0] = (uint8_t)(ext[k] >> 8); p[1] = (uint8_t)ext[k]; }
            break;
        }
        case 0x5B:                                                   // EVENT_WRITE_ZPD: occlusion query report (Xenia's fake)
        {
            uint32_t report = g_regs[REG_RB_SAMPLE_COUNT_ADDR];
            if (!report) break;
            static uint32_t s_fake = 0; static uint64_t s_pass = 0;
            s_fake = s_fake <= 80 ? 100 : s_fake - 1;                // Xenia's default thresholds
            s_pass += s_fake;
            uint32_t a = Phys(report & ~3u);
            auto lanes = [&](uint32_t off, uint64_t n) {             // little-endian A/B lanes, summed by D3D
                uint32_t lo = (uint32_t)n - ((uint32_t)n >> 1), hi = (uint32_t)n >> 1;
                memcpy(GPtr(a + off), &lo, 4); memcpy(GPtr(a + off + 4), &hi, 4);
            };
            lanes(0, s_pass); lanes(8, 0); lanes(16, s_pass); lanes(24, 0);   // total, z-fail, z-pass, stencil-fail
            break;
        }
        case 0x3C:                                                   // WAIT_REG_MEM: stall until a value matches
        {
            // d(0): bits 0-2 compare function, bit 4 = poll memory (else a register); d(1) address,
            // d(2) reference, d(3) mask. Used e.g. to wait until the CPUs have handled an interrupt.
            if (count < 4) break;
            uint32_t fn = d(0) & 7, addr = d(1), ref = d(2), mask = d(3);
            bool mem = (d(0) & 0x10) != 0;
            auto cur = [&]() -> uint32_t {
                if (!mem)
                {
                    if (addr == REG_COHER_STATUS_HOST) g_regs[addr] = 0;   // MakeCoherent: nothing to flush here
                    return addr < kRegisterCount ? g_regs[addr] : 0;
                }
                uint32_t raw = *(volatile uint32_t*)GPtr(Phys(addr & ~3u));
                return GpuSwap(raw, addr & 3);
            };
            auto ok = [&](uint32_t v) { return MatchValueAndRef(v & mask, ref, fn); };
            auto t0 = std::chrono::steady_clock::now();
            GpuTrace("GPU: wait start: %s %08X = %08X, want fn %u ref %08X", mem ? "memory" : "register", addr, cur(), fn, ref);
            while (!ok(cur()))
            {
                if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(5))
                {
                    static std::atomic<int> s_to{0};
                    GpuTrace("GPU: wait TIMED OUT");
                    GpuTraceDump();
                    if (s_to++ < 10) Log("!! GPU: WAIT_REG_MEM timed out (%s 0x%08X = 0x%08X, want fn %u ref 0x%08X mask 0x%08X) - continuing\n",
                                         mem ? "memory" : "register", addr, cur(), fn, ref, mask);
                    break;
                }
                // Frame-rate fix (2026-12-01): with a 1 ms timer, every sleep here took >= 1 ms however short the wait
                // really was. Yield for the first 2 ms (the CPU usually answers within microseconds), sleep after that.
                if (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(2)) { _mm_pause(); SwitchToThread(); }
                else std::this_thread::sleep_for(std::chrono::microseconds(50));
            }
            g_gpuWaitUs += (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
            GpuTrace("GPU: wait over after %lld ms (value %08X)",
                     (long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count(), cur());
            break;
        }
        case 0x54:                                                   // INTERRUPT: d(0) = mask of CPUs to interrupt
        {
            uint32_t mask = count >= 1 ? d(0) : 1;
            static std::atomic<int> s_logged{0};
            if (s_logged++ < 5) Log(">> GPU: CPU interrupt packet, cpu mask 0x%X\n", mask);
            GpuTrace("GPU: interrupt packet, cpu mask %X", mask);
            for (uint32_t cpu = 0; cpu < 6; cpu++) if (mask & (1u << cpu)) QueueInterrupt(1, cpu);
            break;
        }
        case 0x27:                                                   // IM_LOAD: shader microcode from memory
        {
            uint32_t type = d(0) & 3, addr = d(0) & ~3u, size = d(1) & 0xFFFF;
            std::vector<uint32_t> w(size);
            for (uint32_t k = 0; k < size; k++) w[k] = LD32(Phys(addr) + k * 4);
            LoadShader(type, w);
            break;
        }
        case 0x2B:                                                   // IM_LOAD_IMMEDIATE: shader microcode inline
        {
            uint32_t type = d(0), size = d(1) & 0xFFFF;
            if (size + 2 > count) size = count >= 2 ? count - 2 : 0;
            std::vector<uint32_t> w(size);
            for (uint32_t k = 0; k < size; k++) w[k] = d(2 + k);
            LoadShader(type, w);
            break;
        }
        case 0x22: case 0x36:                                        // DRAW_INDX(_2)
        {
            g_shaderPairs[{ g_activeShader[0], g_activeShader[1] }]++;
            // DRAW_INDX: d0 = visibility query, d1 = VGT_DRAW_INITIATOR, [d2 = index base, d3 = index size]
            // DRAW_INDX_2: d0 = VGT_DRAW_INITIATOR, then immediate indices
            uint32_t k = op == 0x22 ? 1 : 0;
            if (count > k)
            {
                uint32_t init = d(k);
                WriteRegister(0x21FC, init);
                XeDraw dr;
                dr.primType = init & 0x3F; dr.sourceSelect = (init >> 6) & 3; dr.index32 = (init >> 11) & 1; dr.indexCount = init >> 16;
                if (dr.sourceSelect == 0 && count >= k + 3)
                {
                    dr.indexAddress = d(k + 1); uint32_t sz = d(k + 2);
                    dr.indexEndian = sz >> 30; dr.indexBufferBytes = (sz & 0xFFFFFF) * (dr.index32 ? 4 : 2);
                    uint32_t maxCount = dr.indexBufferBytes / (dr.index32 ? 4 : 2);
                    if (maxCount && dr.indexCount > maxCount) dr.indexCount = maxCount;
                }
                auto vsIt = g_shaderWords[0].find(g_activeShader[0]);
                auto psIt = g_shaderWords[1].find(g_activeShader[1]);
                if (vsIt != g_shaderWords[0].end() && psIt != g_shaderWords[1].end())
                    RendererDraw(g_regs, dr, { g_activeShader[0], &vsIt->second }, { g_activeShader[1], &psIt->second });
            }
        }
            g_draws++; CollectTextures();
            if ((g_drawDumps < 3 && g_draws > 200) || (g_drawDumps >= 3 && g_drawDumps < 6 && g_draws > 2000)) { DumpDraw(op, d, count); g_drawDumps++; }
            break;
        case 0x10:                                                   // NOP - VdSwap's end-of-frame marker
            if (count >= 4 && d(0) == SWAP_MAGIC) { RendererSwap(d(1), d(2), d(3)); PresentFrame(g_frameTextures, ++g_presented, g_draws); g_frameTextures.clear(); }
            break;
        case 0x2D:                                                   // SET_CONSTANT
        {
            uint32_t ot = d(0), index = ot & 0x7FF, type = (ot >> 16) & 0xFF;
            if (type > 4) break;                                     // unknown type: skipped (Xenia)
            uint32_t base = type == 0 ? 0x4000 : type == 1 ? 0x4800 : type == 2 ? 0x4900 : type == 3 ? 0x4908 : 0x2000;
            for (uint32_t k = 1; k < count; k++) WriteRegister(base + index + k - 1, d(k));
            break;
        }
        case 0x55: case 0x56:                                        // SET_CONSTANT2 / SET_SHADER_CONSTANTS
            for (uint32_t k = 1; k < count; k++) WriteRegister((d(0) & 0xFFFF) + k - 1, d(k));
            break;
        case 0x2F:                                                   // LOAD_ALU_CONSTANT (from memory)
        {
            uint32_t addr = Phys(d(0) & 0x3FFFFFFF), ot = d(1), size = d(2) & 0xFFF;
            uint32_t index = ot & 0x7FF, type = (ot >> 16) & 0xFF;
            if (type > 4) break;                                     // unknown type: skipped (Xenia)
            uint32_t base = type == 0 ? 0x4000 : type == 1 ? 0x4800 : type == 2 ? 0x4900 : type == 3 ? 0x4908 : 0x2000;
            for (uint32_t k = 0; k < size; k++) WriteRegister(base + index + k, LD32(addr + k * 4));
            break;
        }
        default: break;                                              // state/constant packets: ignored for now
        }
        return 1 + count;
    }
    }
}
static std::map<uint32_t, std::pair<uint32_t, uint32_t>> g_ibStats;   // buffer address -> (times run, size); CP thread only
static uint32_t g_wptrMoves = 0;
static void ExecuteBuffer(uint32_t physStart, uint32_t dwords, int depth)
{
    { auto& e = g_ibStats[physStart]; e.first++; e.second = dwords; }
    uint32_t base = Phys(physStart);
    static int s_ibDumps = 0;
    if (dwords > 4000 && s_ibDumps < 6 && g_swapCount > 900)
    {
        // summarize a big command list: nested buffers, progress writes, and its last packets
        s_ibDumps++;
        std::string nested, ews, tail;
        uint32_t draws = 0, n = 0;
        for (uint32_t k = 0; k < dwords && n < 100000; n++)
        {
            uint32_t h = LD32(base + k * 4), len = 1;
            if (h >> 30 == 3)
            {
                uint32_t op = (h >> 8) & 0x7F; len = ((h >> 16) & 0x3FFF) + 2;
                char b[48];
                if ((op == 0x3F || op == 0x37) && nested.size() < 400) { snprintf(b, sizeof b, " %08X(%u)", LD32(base + (k + 1) * 4), LD32(base + (k + 2) * 4) & 0xFFFFF); nested += b; }
                if (op == 0x58 && ews.size() < 300) { snprintf(b, sizeof b, " %08X=%08X", LD32(base + (k + 2) * 4), LD32(base + (k + 3) * 4)); ews += b; }
                if (op == 0x22 || op == 0x36) draws++;
                if (k + len >= dwords - 12) { snprintf(b, sizeof b, " op%02X", op); tail += b; }
            }
            else if (h >> 30 == 0) len = ((h >> 16) & 0x3FFF) + 2;
            else if (h >> 30 == 1) len = 3;
            k += len;
        }
        Log(">>   big buffer %08X (%u dwords): %u draws; nested buffers:%s; progress writes:%s; last packets:%s\n",
            physStart, dwords, draws, nested.empty() ? " none" : nested.c_str(), ews.empty() ? " none" : ews.c_str(), tail.c_str());
    }
    auto read = [&](uint32_t k) { return LD32(base + k * 4); };
    uint32_t savedList = g_curList, savedLen = g_curListLen; int savedDepth = g_curDepth;
    g_curList = physStart; g_curListLen = dwords; g_curDepth = depth;
    struct Restore { uint32_t& l; uint32_t& n; int& d; uint32_t a, b; int c; ~Restore() { l = a; n = b; d = c; } } restore{ g_curList, g_curListLen, g_curDepth, savedList, savedLen, savedDepth };
    for (uint32_t i = 0; i < dwords;)
    {
        uint32_t len = PacketLength(read(i));
        if (i + len > dwords)
        {
            static int s_over = 0;
            if (s_over++ < 10) Log("!! GPU: packet %08X at %u in list %08X needs %u dwords, only %u left - list stopped\n",
                                   read(i), i, physStart, len, dwords - i);
            if (s_over == 1) DumpPacketHistory("packet runs past the end of its list", physStart, i);
            break;
        }
        i += ExecutePacket(read, i, depth);
    }
}

static void CommandProcessorThread()
{
    uint32_t rptr = 0;
    uint64_t lastReport = 0;
    for (;;)
    {
        uint32_t base = g_ringBase, size = g_ringDwords;
        uint32_t wptr = LD32(MMIO + REG_CP_RB_WPTR * 4);
        static bool firstWork = true;
        if (firstWork && base && wptr) { firstWork = false; Log("   GPU: first commands arrived (write pointer %u)\n", wptr); }
        if (!base || !size || wptr == rptr || wptr >= size)
        {
            auto i0 = std::chrono::steady_clock::now();
            // Frame-rate fix (2026-12-01): a sleep is >= 1 ms, so new commands waited up to ~1-2 ms each time the ring
            // ran dry (many times a frame). Within 4 ms of the last work, only yield; sleep once the game is quiet.
            if (i0 - g_lastGpuWork < std::chrono::milliseconds(4)) { _mm_pause(); SwitchToThread(); }
            else { Sleep(0); std::this_thread::sleep_for(std::chrono::microseconds(200)); }
            g_gpuIdleUs += (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - i0).count();
            continue;
        }
        if (g_gpuLag)
        {   // --gpu-lag (experiment): only start on a frame's commands once the game has finished that frame (called
            // VdSwap for it), like real hardware running behind the CPU; give up waiting after 30 ms (the game may be
            // waiting on the GPU itself mid-frame)
            static auto pendingSince = std::chrono::steady_clock::time_point{};
            if (g_presented >= g_swapCount.load())
            {
                auto now = std::chrono::steady_clock::now();
                if (pendingSince == std::chrono::steady_clock::time_point{}) pendingSince = now;
                if (now - pendingSince < std::chrono::milliseconds(30)) { std::this_thread::sleep_for(std::chrono::microseconds(200)); continue; }
            }
            pendingSince = std::chrono::steady_clock::time_point{};
        }
        g_lastGpuWork = std::chrono::steady_clock::now();
        uint32_t ring = Phys(base);
        auto read = [&](uint32_t k) { return LD32(ring + ((k % size) * 4)); };
        g_wptrMoves++;
        {
            // Every 300th time the game adds work, log what it put in the ring (packet types and buffers).
            static uint32_t s_kicks = 0; static int s_dumps = 0;
            if (++s_kicks % 300 == 0 && s_dumps < 25)
            {
                s_dumps++;
                std::string t;
                uint32_t k = rptr, n = 0;
                while (k != wptr && n < 40)
                {
                    uint32_t h = read(k), len;
                    char b[64];
                    if (h >> 30 == 3)
                    {
                        uint32_t op = (h >> 8) & 0x7F; len = ((h >> 16) & 0x3FFF) + 2;
                        if (op == 0x3F || op == 0x37) snprintf(b, sizeof b, " IB(%08X,%u)", read(k + 1), read(k + 2) & 0xFFFFF);
                        else if (op == 0x58) snprintf(b, sizeof b, " EWS(%08X=%08X)", read(k + 2), read(k + 3));
                        else snprintf(b, sizeof b, " op%02X", op);
                    }
                    else if (h >> 30 == 0) { len = ((h >> 16) & 0x3FFF) + 2; snprintf(b, sizeof b, " reg%04X", h & 0x7FFF); }
                    else if (h >> 30 == 1) { len = 3; snprintf(b, sizeof b, " t1"); }
                    else { len = 1; snprintf(b, sizeof b, " nop"); }
                    t += b; k = (k + len) % size; n++;
                }
                Log(">>   kick #%u ring %u..%u:%s\n", s_kicks, rptr, wptr, t.c_str());
            }
        }
        while (rptr != wptr)
        {
            uint32_t remaining = (wptr + size - rptr) % size;
            uint32_t header = read(rptr);
            g_curList = 0xFFFFFFFF; g_curDepth = 0;                // 'list' FFFFFFFF = the ring itself
            uint32_t used = ExecutePacket(read, rptr, 0);
            if (used > remaining)
            {
                // A packet ran past the write pointer (bad length or half-written packet). Without this the
                // read pointer never meets the write pointer again and the GPU replays the whole ring forever.
                static std::atomic<int> s_over{0};
                if (s_over++ < 10) Log("!! GPU: packet 0x%08X at %u is %u dwords but only %u were written - stopping at the write pointer\n",
                                       header, rptr, used, remaining);
                rptr = wptr;
                break;
            }
            rptr = (rptr + used) % size;
        }
        ST32(MMIO + REG_CP_RB_RPTR * 4, rptr);
        if (uint32_t wb = g_rptrWriteback) ST32(Phys(wb), rptr);
        uint64_t p = g_packets;
        if (p - lastReport > 50000)
        {
            lastReport = p;
            Log(">> GPU: %llu packets processed, %llu draw calls (not rendered yet), %u swaps\n",
                (unsigned long long)p, (unsigned long long)g_draws.load(), g_swapCount.load());
            Log(">> shaders: %zu vertex, %zu pixel, %zu vertex+pixel pairs used by draws\n",
                g_shaderSizes[0].size(), g_shaderSizes[1].size(), g_shaderPairs.size());
            static int s_detail = 0;
            if (s_detail++ < 400)
            {
                // which command buffers were run since the last report, and how far the ring moved
                std::vector<std::pair<uint32_t, std::pair<uint32_t, uint32_t>>> v(g_ibStats.begin(), g_ibStats.end());
                std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second.first > b.second.first; });
                std::string top;
                for (size_t k = 0; k < v.size() && k < 4; k++) { char b[64]; snprintf(b, sizeof b, " %08X(%u dw)x%u", v[k].first, v[k].second.second, v[k].second.first); top += b; }
                Log(">>   ring: read %u write %u size %u, game added commands %u times, %zu different buffers run:%s\n",
                    rptr, wptr, size, g_wptrMoves, v.size(), top.c_str());
                g_ibStats.clear(); g_wptrMoves = 0;
            }
        }
    }
}

static void StartGpu()
{
    bool expected = false;
    if (!g_gpuStarted.compare_exchange_strong(expected, true)) return;
    std::thread(CommandProcessorThread).detach();
    std::thread(InterruptThread).detach();
    std::thread(VBlankThread).detach();
    StartWindow();
    Log("   virtual GPU started (command processor + 60 Hz vblank)\n");
}

// ---------------- Vd* kernel functions ----------------
IMPL(VdInitializeRingBuffer)          // (physical ptr, size_log2 in qwords)
{
    ENTER(VdInitializeRingBuffer);
    g_ringBase = ctx.r3.u32; g_ringDwords = (1u << (ctx.r4.u32 + 3)) / 4;
    Log("   GPU ring buffer at phys 0x%08X, %u dwords\n", ctx.r3.u32, g_ringDwords.load());
    StartGpu(); RET(0);
}
IMPL(VdEnableRingBufferRPtrWriteBack) { ENTER(VdEnableRingBufferRPtrWriteBack); g_rptrWriteback = ctx.r3.u32; RET(0); }
IMPL(VdSetGraphicsInterruptCallback)  { ENTER(VdSetGraphicsInterruptCallback); g_intCallback = ctx.r3.u32; g_intUser = ctx.r4.u32; RET(0); }
bool g_gpuSync = false;   // --gpu-sync
IMPL(VdSwap)   // (u32* buffer[64 dwords reserved for the swap packet], ...)
{
    ENTER(VdSwap);
    // The kernel fills the reserved space with its swap packet; we place a 64-dword NOP there.
    // r4 = the front buffer's texture fetch constant (6 dwords): its base address is the finished frame.
    // The NOP carries: SWAP_MAGIC, front buffer physical address, width, height (for the renderer).
    uint32_t fbAddr = 0, fbW = 0, fbH = 0;
    if (ctx.r4.u32)
    {
        uint32_t d1 = LD32(ctx.r4.u32 + 4), d2 = LD32(ctx.r4.u32 + 8);
        fbAddr = (d1 & 0xFFFFF000u) & 0x1FFFFFFFu; fbW = (d2 & 0x1FFF) + 1; fbH = ((d2 >> 13) & 0x1FFF) + 1;
    }
    if (ctx.r3.u32)
    {
        ST32(ctx.r3.u32, 0xC03E1000); ST32(ctx.r3.u32 + 4, SWAP_MAGIC);
        ST32(ctx.r3.u32 + 8, fbAddr); ST32(ctx.r3.u32 + 12, fbW); ST32(ctx.r3.u32 + 16, fbH);
        for (int k = 5; k < 64; k++) ST32(ctx.r3.u32 + k * 4, 0);
    }
    uint32_t f = ++g_swapCount;
    if (f == 1 || f % 300 == 0) Log(">> VdSwap: game presented frame %u\n", f);
    if (g_gpuSync)
    {   // --gpu-sync (experiment): don't let the game run ahead - wait until the GPU thread has run every command
        // submitted so far, so it never reads constants / vertices the CPU has already rewritten for a later frame
        auto t0 = std::chrono::steady_clock::now();
        while (LD32(MMIO + REG_CP_RB_RPTR * 4) != LD32(MMIO + REG_CP_RB_WPTR * 4) &&
               std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(200))
            std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    // Present at TV rate: wait for the next 60 Hz slot (the real kernel syncs swaps to vblank).
    // Frame-rate run 1: F12 turns this sleep off. Theory: the game already waits for vblanks itself, and this second,
    // unsynchronised 60 Hz clock can make it miss every other vblank (30 fps instead of up to 60).
    static std::mutex paceMutex; static auto nextSlot = std::chrono::steady_clock::now();
    auto paceStart = std::chrono::steady_clock::now();
    if (g_swapPacing)
    {
        std::lock_guard<std::mutex> lk(paceMutex);
        auto now = std::chrono::steady_clock::now();
        if (nextSlot < now - std::chrono::milliseconds(50)) nextSlot = now;   // don't try to catch up after a stall
        nextSlot += std::chrono::microseconds(16667);
        std::this_thread::sleep_until(nextSlot);
    }
    {   // stats, one line per 5 seconds: frame times, vblanks per frame, time in this sleep, GPU thread idle share
        using namespace std::chrono;
        static auto lastSwap = steady_clock::now(), winStart = steady_clock::now();
        static uint64_t lastVb = g_vblankCount.load(), winVb = 0, winIdle0 = g_gpuIdleUs.load();
        static uint32_t n = 0, hist[5] = {}; static double sumMs = 0, maxMs = 0, paceMs = 0;
        auto now = steady_clock::now();
        double ms = duration<double, std::milli>(now - lastSwap).count(); lastSwap = now;
        uint64_t vb = g_vblankCount.load(); winVb += vb - lastVb; lastVb = vb;
        n++; sumMs += ms; maxMs = ms > maxMs ? ms : maxMs; paceMs += duration<double, std::milli>(now - paceStart).count();
        hist[ms < 20 ? 0 : ms < 36 ? 1 : ms < 52 ? 2 : ms < 100 ? 3 : 4]++;
        double win = duration<double>(now - winStart).count();
        if (win >= 5.0)
        {
            uint64_t idle = g_gpuIdleUs.load();
            extern void RendererProfileTake(uint64_t out[8]); uint64_t pr[8]; RendererProfileTake(pr);
            double per = n ? 1000.0 * n : 1.0;   // -> ms per frame
            static uint64_t s_wait0 = 0; uint64_t wait = g_gpuWaitUs.load();
            Log(">> gpu-thread ms per frame: draws %.1f (shader/pipeline builds %.1f [pipelines %.1f], constants+vertices %.1f), resolves %.1f, swap %.1f (waiting for the graphics card %.1f, Present %.1f), idle %.1f, waiting for the game (WAIT_REG_MEM) %.1f, other (command parsing etc.) %.1f\n",
                pr[0] / per, pr[4] / per, pr[7] / per, pr[6] / per, pr[1] / per, pr[2] / per, pr[3] / per, pr[5] / per, (idle - winIdle0) / per, (wait - s_wait0) / per,
                win * 1000.0 / n - (pr[0] + pr[1] + pr[2] + (idle - winIdle0) + (wait - s_wait0)) / per);
            s_wait0 = wait;
            Log(">> fps [%s pacing] frame %u: %.1f fps, frame avg %.1f ms max %.1f ms | <20ms %u, 20-36 %u, 36-52 %u, 52-100 %u, >100 %u | vblanks per frame %.2f | VdSwap sleep avg %.1f ms | GPU thread idle %.0f%%\n",
                g_swapPacing ? "ON" : "OFF", f, n / win, sumMs / n, maxMs, hist[0], hist[1], hist[2], hist[3], hist[4],
                n ? (double)winVb / n : 0.0, paceMs / n, (idle - winIdle0) / 1e4 / win);
            winStart = now; n = 0; sumMs = maxMs = paceMs = 0; winVb = 0; winIdle0 = idle; for (auto& h : hist) h = 0;
        }
    }
    RET(0);
}
IMPL(VdInitializeEngines)  { ENTER(VdInitializeEngines); RET(1); }
IMPL(VdShutdownEngines)    { ENTER(VdShutdownEngines); RET(0); }
IMPL(VdSetSystemCommandBufferGpuIdentifierAddress) { ENTER(VdSetSystemCommandBufferGpuIdentifierAddress); RET(0); }
IMPL(VdRetrainEDRAM)       { ENTER(VdRetrainEDRAM); RET(0); }
IMPL(VdRetrainEDRAMWorker) { ENTER(VdRetrainEDRAMWorker); RET(0); }
IMPL(VdSetDisplayMode)     { ENTER(VdSetDisplayMode); RET(0); }
IMPL(VdCallGraphicsNotificationRoutines) { ENTER(VdCallGraphicsNotificationRoutines); RET(0); }
IMPL(VdEnableDisableClockGating)         { ENTER(VdEnableDisableClockGating); RET(0); }

// ---------------------------------------------------------------------------------------------
// Guard for the game's shader-constant upload (sub_825DA380). It walks a linked list of constant
// blocks at +116 of its 2nd argument (node: +0 next, +4 count, +8 pairs of dwords) and only stops
// at a null "next". During city loading this list came back looping forever, so the loader thread
// spun here and the game froze. Detect a loop / garbage node, log it once, and cut the list there.
extern "C" PPC_FUNC(__imp__sub_825DA380);
static std::atomic<uint32_t> g_cuObj{0}, g_cuDev{0};
static std::atomic<uint64_t> g_cuStart{0}, g_cuCalls{0};
static std::atomic<uint32_t> g_cuN116{0}, g_cuC116{0}, g_cuN112{0}, g_cuC112{0};
void GpuHookStatus()
{
    uint64_t t0 = g_cuStart;
    Log("-- constant upload: %llu calls so far, %s\n", (unsigned long long)g_cuCalls.load(),
        t0 ? "one is running now" : "none running now");
    if (uint32_t dev = g_cuDev)
    {
        uint32_t blk = LD32(dev + 10768);
        Log("-- GPU progress block 0x%08X: [+0] fence %08X  [+4] position %08X | device next fence %08X, write pos %08X, +13520 %08X\n",
            blk, blk ? LD32(blk) : 0, blk ? LD32(blk + 4) : 0, LD32(dev + 10780), LD32(dev + 40), LD32(dev + 13520));
        Log("-- GPU progress writes (EVENT_WRITE_SHD) run: %u, last to %08X value %08X; tile-skipped packets: %llu\n",
            g_ewsCount.load(), g_ewsLastAddr.load(), g_ewsLastVal.load(), (unsigned long long)g_predSkipped.load());
    }
    if (!t0 || GetTickCount64() - t0 < 3000) return;
    uint32_t obj = g_cuObj, dev = g_cuDev;
    Log("-- constant upload stuck for %llu ms: device 0x%08X object 0x%08X\n", (unsigned long long)(GetTickCount64() - t0), dev, obj);
    std::string d;
    for (uint32_t i = 0; i < 128; i += 4) { char b[16]; snprintf(b, sizeof b, "%08X ", LD32(obj + i)); d += b; if ((i & 31) == 28) { Log("--   obj+%02X: %s\n", i - 28, d.c_str()); d.clear(); } }
    Log("--   device +40 %08X +44 %08X +48 %08X  +10808 %08X  +12960 %08X  +13160 %08X\n",
        LD32(dev + 40), LD32(dev + 44), LD32(dev + 48), LD32(dev + 10808), LD32(dev + 12960), LD32(dev + 13160));
}
PPC_FUNC(sub_825DA380)
{
    static std::atomic<int> s_reports{0};
    static std::atomic<uint64_t> s_calls{0};
    uint64_t calls = ++s_calls;
    g_cuCalls = calls;
    if (calls <= 3) Log(">> constant upload #%llu starting (thread %lu, device 0x%08X, object 0x%08X)\n",
                         (unsigned long long)calls, GetCurrentThreadId(), ctx.r3.u32, ctx.r4.u32);
    if ((calls & (calls - 1)) == 0 && calls >= 1024)   // 1024, 2048, 4096, ... calls
        Log(">> constant upload (sub_825DA380) called %llu times so far (thread %lu, object 0x%08X)\n",
            (unsigned long long)calls, GetCurrentThreadId(), ctx.r4.u32);
    uint32_t obj = ctx.r4.u32;
    if (obj >= 0x10000 && obj < 0xF0000000)
    {
        // +116: constant blocks (count at +4); +112: register-fixup blocks (count = low 31 bits of +4)
        static const uint32_t kLists[2] = { 116, 112 };
        for (uint32_t listOff : kLists)
        {
            uint64_t total = 0;
            uint32_t prevField = obj + listOff, node = LD32(prevField);
            std::vector<uint32_t> seen;
            while (node)
            {
                const char* why = nullptr;
                if (node < 0x10000 || node >= 0xF0000000 || (node & 3)) why = "bad node address";
                else if ((LD32(node + 4) & 0x7FFFFFFF) > 0x10000) why = "garbage count";
                else if (seen.size() > 4096) why = "list too long";
                else for (uint32_t s : seen) if (s == node) { why = "list loops back on itself"; break; }
                if (why)
                {
                    if (s_reports++ < 10)
                        Log("!! list at +%u of object 0x%08X: %s at node 0x%08X after %zu nodes - cut it (sub_825DA380, thread %lu)\n",
                            listOff, obj, why, node, seen.size(), GetCurrentThreadId());
                    ST32(prevField, 0);
                    break;
                }
                if (listOff == 116 && LD32(node + 4) == 0)
                {
                    // An empty block makes the game's loop run ~4 billion times. This happened when the
                    // 0xC0000000 mirror of physical memory wasn't shared; report it if it ever comes back.
                    static std::atomic<int> s_empty{0};
                    if (s_empty++ < 10)
                        Log("!! empty constant block 0x%08X in object 0x%08X (the game will loop here)\n", node, obj);
                }
                total += LD32(node + 4) & 0x7FFFFFFF;
                seen.push_back(node);
                prevField = node;               // node+0 is its "next" field
                node = LD32(node);
            }
            if (listOff == 116) { g_cuN116 = (uint32_t)seen.size(); g_cuC116 = (uint32_t)total; }
            else                { g_cuN112 = (uint32_t)seen.size(); g_cuC112 = (uint32_t)total; }
        }
    }
    g_cuObj = obj; g_cuDev = ctx.r3.u32; g_cuStart = GetTickCount64();
    auto t0 = std::chrono::steady_clock::now();
    __imp__sub_825DA380(ctx, base);
    g_cuStart = 0;
    long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    static std::atomic<int> s_slow{0};
    if (calls <= 3 || (ms > 200 && s_slow++ < 50))
        Log(">> constant upload #%llu: object 0x%08X, list+116 %u nodes/%u items, list+112 %u nodes/%u items, took %lld ms\n",
            (unsigned long long)calls, obj, g_cuN116.load(), g_cuC116.load(), g_cuN112.load(), g_cuC112.load(), ms);
}

// ---------------------------------------------------------------------------------------------
// Diagnostics for the D3D "wait for GPU to pass a command-buffer position" helper (sub_825D2B10).
// r3 = device, r4 = address the GPU must get past, r5 = position (address | 2-bit generation).
extern "C" PPC_FUNC(__imp__sub_825D2B10);
PPC_FUNC(sub_825D2B10)
{
    uint32_t dev = ctx.r3.u32, need = ctx.r4.u32, target = ctx.r5.u32;
    uint32_t blk = LD32(dev + 10768), pos = blk ? LD32(blk + 4) : 0;
    uint32_t gen = (target - pos) & 3;
    bool waits = !(gen == 0 || (gen == 1 && need <= (pos & ~3u)));
    static std::atomic<int> s_logs{0};
    auto t0 = GetTickCount64();
    if (waits && s_logs++ < 30)
        Log(">> D3D wait for GPU: thread %lu device %08X needs GPU past %08X (target %08X), GPU position %08X, fence %08X/%08X, device write %08X, ring owner %08X\n",
            GetCurrentThreadId(), dev, need, target, pos, blk ? LD32(blk) : 0, LD32(dev + 10780), LD32(dev + 40), LD32(dev + 10760));
    __imp__sub_825D2B10(ctx, base);
    auto ms = GetTickCount64() - t0;
    if (waits && ms > 100 && s_logs++ < 60)
        Log(">> D3D wait for GPU finished after %llu ms (thread %lu, GPU position now %08X)\n",
            (unsigned long long)ms, GetCurrentThreadId(), blk ? LD32(blk + 4) : 0);
}

// Diagnostics: the game's setup of its command-buffer object table (sub_82196500). Each object gets a
// big physical buffer at +152; if that is missing, recording later calls an empty callback and hangs.
extern "C" PPC_FUNC(__imp__sub_82196500);
PPC_FUNC(sub_82196500)
{
    __imp__sub_82196500(ctx, base);
    Log(">> command-buffer table set up (result %08X):\n", ctx.r3.u32);
    for (uint32_t i = 0; i < 16; i++)
    {
        uint32_t obj = LD32(0x82B23A90 + i * 4);
        if (obj >= 0x10000 && obj < 0xF0000000)
            Log(">>   table[%u] = %08X: +0 %08X +4 %08X +152 (buffer) %08X +164 %08X +176 (callback) %08X\n",
                i, obj, LD32(obj), LD32(obj + 4), LD32(obj + 152), LD32(obj + 164), LD32(obj + 176));
        else Log(">>   table[%u] = %08X\n", i, obj);
    }
}

// Diagnostics: start of command-buffer recording (sub_825D9C40). r3 = per-thread device, r4 = object.
extern "C" PPC_FUNC(__imp__sub_825D9C40);
PPC_FUNC(sub_825D9C40)
{
    uint32_t obj = ctx.r4.u32;
    static std::atomic<int> s_logs{0};
    if (s_logs++ < 20)
        Log(">> start recording: thread %lu device %08X object %08X: +0 %08X +8 %08X +108 %08X +152 (buffer) %08X +164 %08X +176 (callback) %08X\n",
            GetCurrentThreadId(), ctx.r3.u32, obj, LD32(obj), LD32(obj + 8), LD32(obj + 108), LD32(obj + 152), LD32(obj + 164), LD32(obj + 176));
    __imp__sub_825D9C40(ctx, base);
}

// Diagnostics: command-buffer object hand-out (sub_82196600; the caller keeps its slot in r31) and
// slot reset (sub_82196738, r3 = slot).
extern "C" PPC_FUNC(__imp__sub_82196600);
PPC_FUNC(sub_82196600)
{
    uint32_t slot = ctx.r31.u32, lr = (uint32_t)ctx.lr;
    // The game allows 3 of these per frame; the per-frame callback (sub_8223C6D0, run when a frame is
    // presented) sets the counter back to 1 and flips to the other set of 4 objects. During loading the
    // counter runs out and recording hangs. (An earlier workaround handed out extra objects of our own;
    // A/B runs showed it causes a crash at ~18 s, so it was removed. See FINDINGS.md.)
    const uint32_t kCounter = 0x8370D788;
    uint32_t before = LD32(kCounter);
    if ((int32_t)before >= 4)
    {
        static std::atomic<int> s_out{0};
        if (s_out++ < 5) Log("!! command-buffer objects ran out before the next frame: game gets no object\n");
    }
    __imp__sub_82196600(ctx, base);
    Timeline("hand out object %08X to slot %08X (counter %u -> %u, set %u)", ctx.r3.u32, slot, before, LD32(kCounter), LD32(0x8370D78C));
    if ((int32_t)before >= 4) DumpTimeline("objects ran out");
    static std::atomic<int> s_logs{0};
    if (s_logs++ < 40)
        Log(">> hand out command-buffer object %08X to slot %08X (counter now %u, frame set %u, thread %lu, called from %08X)\n",
            ctx.r3.u32, slot, LD32(0x8370D788), LD32(0x8370D78C), GetCurrentThreadId(), lr);
}
extern "C" PPC_FUNC(__imp__sub_82196738);
PPC_FUNC(sub_82196738)
{
    static std::atomic<int> s_logs{0};
    if (s_logs++ < 40)
        Log(">> reset slot %08X (had object %08X, busy %u) thread %lu, called from %08X\n",
            ctx.r3.u32, LD32(ctx.r3.u32 + 5436), GPtr(ctx.r3.u32)[5449], GetCurrentThreadId(), (uint32_t)ctx.lr);
    Timeline("reset slot %08X (had object %08X), from %08X", ctx.r3.u32, LD32(ctx.r3.u32 + 5436), (uint32_t)ctx.lr);
    __imp__sub_82196738(ctx, base);
}
extern "C" PPC_FUNC(__imp__sub_8223CF30);
PPC_FUNC(sub_8223CF30)
{
    static std::atomic<int> s_logs{0};
    if (s_logs++ < 10) Log(">> frame start (sub_8223CF30): object counter reset (thread %lu)\n", GetCurrentThreadId());
    __imp__sub_8223CF30(ctx, base);
}

// Diagnostics: per-frame callback that resets the object counter (sub_8223C6D0, called from the present
// path sub_8263DE08 via context+100), and the present path itself.
extern "C" PPC_FUNC(__imp__sub_8223C6D0);
PPC_FUNC(sub_8223C6D0)
{
    static std::atomic<int> s_logs{0};
    if (s_logs++ < 15) Log(">> frame callback (sub_8223C6D0): object counter reset (thread %lu)\n", GetCurrentThreadId());
    uint32_t before = LD32(0x8370D788);
    __imp__sub_8223C6D0(ctx, base);
    Timeline("frame callback: counter %u -> %u, set now %u", before, LD32(0x8370D788), LD32(0x8370D78C));
}
extern "C" PPC_FUNC(__imp__sub_8263DE08);
PPC_FUNC(sub_8263DE08)
{
    static std::atomic<int> s_logs{0};
    static thread_local int t_calls = 0;
    if (++t_calls <= 3 && s_logs++ < 30)
    {
        uint32_t tls = LD32(ctx.r13.u32);
        uint32_t c = tls ? LD32(tls + 7720) : 0;
        Log(">> present (sub_8263DE08) on thread %lu: context %08X, frame callback (+100) %08X\n",
            GetCurrentThreadId(), c, c ? LD32(c + 100) : 0);
    }
    Timeline("present start (loader-done flag %u)", GPtr(0x829D4F4C)[0]);
    __imp__sub_8263DE08(ctx, base);
    Timeline("present end");
}

// Diagnostics: the front-end/menu loop (sub_82185498, called once from the game's top level sub_82186F08).
// The object counter can only be reset while it runs; when it returns, the in-game loop (sub_82186C10) starts.
extern "C" PPC_FUNC(__imp__sub_82185498);
PPC_FUNC(sub_82185498)
{
    Log(">> menu loop (sub_82185498) started at %llu ms\n", (unsigned long long)GetTickCount64());
    Timeline("menu loop start");
    __imp__sub_82185498(ctx, base);
    Log(">> menu loop (sub_82185498) returned at %llu ms: the game now runs the in-game loop\n", (unsigned long long)GetTickCount64());
    Timeline("menu loop end");
}

// Main thread's frame during loading (sub_821887D0, called from the loading loop sub_821888C0).
extern "C" PPC_FUNC(__imp__sub_821887D0);
PPC_FUNC(sub_821887D0)
{
    Timeline("main frame start (loader-done flag %u)", GPtr(0x829D4F4C)[0]);
    __imp__sub_821887D0(ctx, base);
    Timeline("main frame end");
}

// Diagnostics: the only path (besides start-up) that installs the D3D frame callback is
// sub_82240558 -> sub_8223CDA8, reached from sub_82232598 / sub_82234628 (virtual methods).
// Log whether and when the game calls them after starting a game.
#define LOG_ENTRY_HOOK(addr)                                                                          \
    extern "C" PPC_FUNC(__imp__sub_##addr);                                                         \
    PPC_FUNC(sub_##addr)                                                                            \
    {                                                                                               \
        static std::atomic<int> s_logs{0};                                                          \
        uint32_t tlsCtx = LD32(LD32(ctx.r13.u32) + 7720);                                           \
        if (s_logs++ < 20)                                                                          \
            Log(">> sub_" #addr " called at %llu ms (host thread %lu, r3 %08X r4 %08X, frame context %08X, callback slot %08X)\n", \
                (unsigned long long)GetTickCount64(), GetCurrentThreadId(), ctx.r3.u32, ctx.r4.u32, tlsCtx, LD32(0x828399E0 + 100)); \
        Timeline("sub_" #addr " called (frame context %08X)", tlsCtx);                             \
        __imp__sub_##addr(ctx, base);                                                               \
    }
LOG_ENTRY_HOOK(82240558)
LOG_ENTRY_HOOK(82232598)
LOG_ENTRY_HOOK(82234628)
