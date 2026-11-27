// Xbox 360 kernel / XAM functions the game imports - first-pass implementations.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <atomic>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <map>
#include <algorithm>
#include "runtime.h"
#include "memory.h"

#define IMPL(name) PPC_FUNC(__imp__##name)
#define ENTER(name) g_lastImport = #name; LogImport(#name, ctx, true)

static void FillVideoMode(uint32_t p);
static const uint32_t STATUS_SUCCESS = 0, STATUS_NOT_FOUND = 0xC0000034, STATUS_UNSUCCESSFUL = 0xC0000001;

static std::mutex g_importStatsMutex;
static std::unordered_map<uint64_t, uint32_t> g_importStats;          // (thread id << 48 ^ name pointer) -> calls
static std::unordered_map<uint64_t, const char*> g_importNames;
// Watchdog: which Xbox calls each thread made since the last report (top 6 per thread)
void DumpImportCounts(int seconds)
{
    std::unordered_map<uint64_t, uint32_t> stats; std::unordered_map<uint64_t, const char*> names;
    { std::lock_guard<std::mutex> lk(g_importStatsMutex); stats.swap(g_importStats); names = g_importNames; }
    std::map<uint32_t, std::vector<std::pair<uint32_t, const char*>>> byThread;
    for (auto& [k, c] : stats)
    {
        uint32_t tid = (uint32_t)(k >> 48);
        uint64_t namePtr = k ^ ((uint64_t)tid << 48);
        auto it = names.find(namePtr);
        byThread[tid].push_back({ c, it != names.end() ? it->second : "?" });
    }
    Log("-- Xbox calls per thread in the last %d s:\n", seconds);
    for (auto& [tid, v] : byThread)
    {
        std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
        std::string line;
        for (size_t i = 0; i < v.size() && i < 6; i++) line += " " + std::string(v[i].second) + " x" + std::to_string(v[i].first);
        Log("--   thread %u:%s\n", tid, line.c_str());
    }
}

void LogImport(const char* name, PPCContext& ctx, bool implemented)
{
    static std::mutex m; static std::unordered_map<std::string, int> counts;
    int n;
    { std::lock_guard<std::mutex> lk(m); n = ++counts[name]; }
    {   // per-thread call counts for the watchdog (what is each thread busy calling?)
        extern uint32_t GuestThreadId();
        std::lock_guard<std::mutex> lk(g_importStatsMutex);
        g_importStats[((uint64_t)GuestThreadId() << 48) ^ (uint64_t)(uintptr_t)name]++;
        g_importNames[(uint64_t)(uintptr_t)name] = name;
    }
    if (n <= 3)
        Log("%s %s(r3=%08X r4=%08X r5=%08X r6=%08X)%s\n", implemented ? "  " : "??", name,
            ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, n == 3 ? "  [further calls not shown]" : "");
}

static std::string ReadAnsiString(uint32_t strPtr)      // ANSI_STRING { u16 len, u16 max, u32 buf }
{
    if (!strPtr) return "";
    uint16_t len = LD16(strPtr); uint32_t buf = LD32(strPtr + 4);
    return buf ? std::string((const char*)GPtr(buf), len) : "";
}
static std::string ObjectName(uint32_t objAttr)          // OBJECT_ATTRIBUTES { u32 root, u32 name, u32 attr }
{
    return objAttr ? ReadAnsiString(LD32(objAttr + 4)) : "";
}

// ---------- debug ----------
IMPL(DbgPrint) { ENTER(DbgPrint); Log("   [game] %s", (const char*)GPtr(ctx.r3.u32)); RET(0); }
IMPL(DbgBreakPoint) { ENTER(DbgBreakPoint); Log("!! game hit a debug breakpoint\n"); RET(0); }
IMPL(KeBugCheck)   { ENTER(KeBugCheck);   Log("!! KeBugCheck 0x%X - game crashed itself\n", ctx.r3.u32); ExitProcess(2); }
IMPL(KeBugCheckEx) { ENTER(KeBugCheckEx); Log("!! KeBugCheckEx 0x%X - game crashed itself\n", ctx.r3.u32); ExitProcess(2); }

// ---------- memory ----------
IMPL(NtAllocateVirtualMemory)   // (u32* base, u32* size, allocType, protect, ...)
{
    ENTER(NtAllocateVirtualMemory);
    uint32_t want = LD32(ctx.r3.u32), size = (LD32(ctx.r4.u32) + 0xFFF) & ~0xFFFu;
    uint32_t type = ctx.r5.u32;
    uint32_t a = 0;
    if (want)
    {
        uint32_t rb, rsize; bool used;
        if (g_virtualRegion.Query(want, rb, rsize, used) && used) a = want & ~0xFFFu;       // commit inside a reservation
        else if (g_virtualRegion.Contains(want) && (a = g_virtualRegion.AllocAt(want, size))) {}
        else a = want & ~0xFFFu;   // fixed address outside our heaps: allowed, pages are backed on first touch
    }
    else a = g_virtualRegion.Alloc(size, 0x10000);   // 64 KB allocation granularity, like the console
    if (!a)
    {
        static std::atomic<int> shown{0};
        if (shown++ < 10) Log("!! NtAllocateVirtualMemory failed: want 0x%08X size 0x%X type 0x%X\n", want, size, type);
        RET(0xC0000017);   // STATUS_NO_MEMORY
    }
    ST32(ctx.r3.u32, a); ST32(ctx.r4.u32, size);
    RET(STATUS_SUCCESS);
}
IMPL(NtFreeVirtualMemory)       // (u32* base, u32* size, freeType)
{
    ENTER(NtFreeVirtualMemory);
    uint32_t a = LD32(ctx.r3.u32);
    if (ctx.r5.u32 & 0x8000)                                     // MEM_RELEASE
    {
        uint32_t freed = g_virtualRegion.Free(a);
        if (ctx.r4.u32) ST32(ctx.r4.u32, freed);
    }
    RET(STATUS_SUCCESS);                                         // MEM_DECOMMIT: keep the reservation
}
IMPL(NtQueryVirtualMemory)      // (base, MEMORY_BASIC_INFORMATION*)
{
    ENTER(NtQueryVirtualMemory);
    uint32_t addr = ctx.r3.u32, p = ctx.r4.u32, rbase = addr & ~0xFFFu, size = 0x1000; bool used = true;
    bool known = g_virtualRegion.Query(addr, rbase, size, used) || g_physicalRegion.Query(addr, rbase, size, used);
    if (!known) used = addr >= 0x82000000 && addr < 0x82000000 + PPC_IMAGE_SIZE;
    ST32(p + 0x00, rbase); ST32(p + 0x04, rbase); ST32(p + 0x08, 4); ST32(p + 0x0C, size);
    ST32(p + 0x10, used ? 0x1000 : 0x10000); ST32(p + 0x14, used ? 4 : 1); ST32(p + 0x18, used ? 0x20000 : 0);
    RET(STATUS_SUCCESS);
}
IMPL(MmAllocatePhysicalMemoryEx)  // (flags, size, protect, minAddr, maxAddr, alignment) -> address
{
    ENTER(MmAllocatePhysicalMemoryEx);
    uint32_t align = ctx.r8.u32 ? ctx.r8.u32 : 0x1000;
    if (ctx.r5.u32 & 0x20000000 && align < 0x10000) align = 0x10000;   // large pages
    uint32_t a = g_physicalRegion.Alloc(ctx.r4.u32, align);
    if (!a)
    {
        static int s_fail = 0;
        if (s_fail++ < 20) Log("!! MmAllocatePhysicalMemoryEx: could not allocate %u KB (align 0x%X); %llu MB of physical memory in use\n",
                               ctx.r4.u32 >> 10, align, (unsigned long long)(g_physicalRegion.UsedBytes() >> 20));
    }
    RET(a);
}
IMPL(MmFreePhysicalMemory)  { ENTER(MmFreePhysicalMemory); g_physicalRegion.Free(ctx.r4.u32); RET(0); }   // (type, address)
IMPL(MmGetPhysicalAddress)  { ENTER(MmGetPhysicalAddress); RET(ctx.r3.u32 & 0x1FFFFFFF); }
IMPL(MmSetAddressProtect)   { ENTER(MmSetAddressProtect); RET(0); }
IMPL(MmQueryStatistics)     // MM_STATISTICS*: report a 512 MB console with what we have in use
{
    ENTER(MmQueryStatistics);
    uint32_t p = ctx.r3.u32;
    uint32_t used = (uint32_t)((g_virtualRegion.UsedBytes() + g_physicalRegion.UsedBytes()) >> 12);
    uint32_t total = 0x20000, avail = used < 0x1C000 ? 0x1C000 - used : 0;
    memset(GPtr(p) + 4, 0, 0x64);
    ST32(p + 0x04, total); ST32(p + 0x08, 0x2000); ST32(p + 0x0C, avail);
    ST32(p + 0x10, 0x20000000); ST32(p + 0x14, (uint32_t)g_virtualRegion.UsedBytes());
    ST32(p + 0x18, used); ST32(p + 0x3C, avail);
    RET(STATUS_SUCCESS);
}
IMPL(XamAlloc)              // (flags, size, u32* out)
{
    ENTER(XamAlloc);
    uint32_t a = g_virtualRegion.Alloc(ctx.r4.u32 ? ctx.r4.u32 : 16, 0x1000);
    ST32(ctx.r5.u32, a); RET(a ? 0 : 0x8007000E);
}
IMPL(XamFree)               { ENTER(XamFree); g_virtualRegion.Free(ctx.r3.u32); RET(0); }
IMPL(RtlFillMemoryUlong)    // (dst, length, pattern)
{
    ENTER(RtlFillMemoryUlong);
    for (uint32_t i = 0; i + 4 <= ctx.r4.u32; i += 4) ST32(ctx.r3.u32 + i, ctx.r5.u32);
    RET(0);
}
IMPL(RtlCompareMemoryUlong) // (src, length, pattern) -> bytes matching
{
    ENTER(RtlCompareMemoryUlong);
    uint32_t i = 0; while (i + 4 <= ctx.r4.u32 && LD32(ctx.r3.u32 + i) == ctx.r5.u32) i += 4;
    RET(i);
}

// ---------- thread-local storage ----------
static std::atomic<uint32_t> g_tlsNext{0};
static thread_local uint32_t t_tls[256];
IMPL(KeTlsAlloc)    { ENTER(KeTlsAlloc); uint32_t i = g_tlsNext++; RET(i < 256 ? i : 0xFFFFFFFF); }
IMPL(KeTlsFree)     { ENTER(KeTlsFree); RET(1); }
IMPL(KeTlsGetValue) { ENTER(KeTlsGetValue); RET(ctx.r3.u32 < 256 ? t_tls[ctx.r3.u32] : 0); }
IMPL(KeTlsSetValue) { ENTER(KeTlsSetValue); if (ctx.r3.u32 < 256) t_tls[ctx.r3.u32] = ctx.r4.u32; RET(1); }

// ---------- time ----------
IMPL(KeQueryPerformanceFrequency) { ENTER(KeQueryPerformanceFrequency); RET(49875000); }
IMPL(KeQuerySystemTime)
{
    ENTER(KeQuerySystemTime);
    FILETIME ft; GetSystemTimeAsFileTime(&ft);
    ST64(ctx.r3.u32, ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime); RET(0);
}
IMPL(KeDelayExecutionThread)   // (mode, alertable, i64* interval in 100ns, negative = relative)
{
    ENTER(KeDelayExecutionThread);
    if (ctx.r4.u32 && DeliverApcs(ctx)) RET(0xC0);   // alertable: run pending completion routines
    int64_t GuestTimeoutTo100ns(int64_t t);   // kernel_threads.cpp (relative or absolute, as Xenia)
    int64_t t100 = GuestTimeoutTo100ns((int64_t)LD64(ctx.r5.u32));
    Sleep((DWORD)((t100 + 9999) / 10000)); RET(STATUS_SUCCESS);   // 0 = give up the time slice
}

// ---------- strings ----------
IMPL(RtlInitAnsiString)        // (ANSI_STRING* dst, const char* src)
{
    ENTER(RtlInitAnsiString);
    uint32_t len = ctx.r4.u32 ? (uint32_t)strlen((const char*)GPtr(ctx.r4.u32)) : 0;
    ST16(ctx.r3.u32, (uint16_t)len); ST16(ctx.r3.u32 + 2, (uint16_t)(len + 1)); ST32(ctx.r3.u32 + 4, ctx.r4.u32); RET(0);
}
IMPL(RtlInitUnicodeString)
{
    ENTER(RtlInitUnicodeString);
    uint32_t n = 0; if (ctx.r4.u32) while (LD16(ctx.r4.u32 + n * 2)) n++;
    ST16(ctx.r3.u32, (uint16_t)(n * 2)); ST16(ctx.r3.u32 + 2, (uint16_t)(n * 2 + 2)); ST32(ctx.r3.u32 + 4, ctx.r4.u32); RET(0);
}

IMPL(KeGetCurrentProcessType) { ENTER(KeGetCurrentProcessType); RET(1); }
IMPL(HalReturnToFirmware)     { ENTER(HalReturnToFirmware); Log("!! game called HalReturnToFirmware(%u) - it wants to reboot/quit\n", ctx.r3.u32); RET(0); }
IMPL(XamLoaderTerminateTitle) { ENTER(XamLoaderTerminateTitle); Log("!! game called XamLoaderTerminateTitle - it wants to quit\n"); RET(0); }
IMPL(XamLoaderLaunchTitle)    { ENTER(XamLoaderLaunchTitle); Log("!! game called XamLoaderLaunchTitle - it wants to launch another title\n"); RET(0); }

// ---------- system info ----------
IMPL(XGetLanguage)   { ENTER(XGetLanguage); RET(1); }          // English
IMPL(XGetGameRegion) { ENTER(XGetGameRegion); RET(0xFF); }
IMPL(XGetAVPack)     { ENTER(XGetAVPack); RET(6); }            // HDMI
IMPL(XGetVideoMode)  // XVIDEO_MODE { u32 width, height, interlaced, widescreen, hidef, float refresh, ... }
{
    ENTER(XGetVideoMode);
    FillVideoMode(ctx.r3.u32);
    RET(0);
}
// Video-mode style structure shared by XGetVideoMode / VdQueryVideoMode
static void FillVideoMode(uint32_t p)
{
    memset(GPtr(p), 0, 0x30);
    ST32(p + 0, 1280); ST32(p + 4, 720); ST32(p + 0xC, 1); ST32(p + 0x10, 1);
    float hz = 60.0f; uint32_t hzBits; memcpy(&hzBits, &hz, 4); ST32(p + 0x14, hzBits);
    ST32(p + 0x18, 1);   // video standard: NTSC-M
}
IMPL(VdQueryVideoMode) { ENTER(VdQueryVideoMode); FillVideoMode(ctx.r3.u32); RET(0); }
IMPL(VdGetCurrentDisplayInformation)
{
    ENTER(VdGetCurrentDisplayInformation);
    uint32_t p = ctx.r3.u32; memset(GPtr(p), 0, 0x58);
    ST16(p + 0x00, 1280); ST16(p + 0x02, 720);          // front buffer size
    ST16(p + 0x40, 1280); ST16(p + 0x42, 720);          // display size
    RET(0);
}
IMPL(VdGetCurrentDisplayGamma) { ENTER(VdGetCurrentDisplayGamma); if (ctx.r3.u32) ST32(ctx.r3.u32, 1);
    float g = 2.2f; uint32_t b; memcpy(&b, &g, 4); if (ctx.r4.u32) ST32(ctx.r4.u32, b); RET(0); }
IMPL(VdQueryVideoFlags) { ENTER(VdQueryVideoFlags); RET(7); }   // widescreen | 1280 | HD
IMPL(VdGetSystemCommandBuffer) { ENTER(VdGetSystemCommandBuffer);
    if (ctx.r3.u32) memset(GPtr(ctx.r3.u32), 0, 0x94); if (ctx.r4.u32) ST32(ctx.r4.u32, 0xBEEF0000); RET(0); }
IMPL(VdPersistDisplay) { ENTER(VdPersistDisplay); if (ctx.r4.u32) ST32(ctx.r4.u32, 0); RET(0); }

// System settings (category, setting, buffer, bufferSize, u16* requiredSize)
IMPL(ExGetXConfigSetting)
{
    ENTER(ExGetXConfigSetting);
    uint32_t cat = ctx.r3.u32 & 0xFFFF, set = ctx.r4.u32 & 0xFFFF, buf = ctx.r5.u32, size = ctx.r6.u32;
    uint32_t value = 0, len = 4;
    if (cat == 3)
        switch (set)
        {
        case 0x09: value = 1; break;            // language: English
        case 0x0A: value = 0x00040000; break;   // video flags: widescreen
        case 0x0B: value = 0x00010001; break;   // audio flags: stereo / Dolby Digital off
        case 0x0C: value = 0x40; break;         // retail flags
        case 0x0E: value = 103; len = 1; break; // country: United Kingdom
        default: value = 0; break;
        }
    if (buf && size)
    {
        if (len == 1) GPtr(buf)[0] = (uint8_t)value;
        else if (size >= 4) ST32(buf, value);
    }
    if (ctx.r7.u32) ST16(ctx.r7.u32, (uint16_t)len);
    Log("   system setting %u/%u -> %u\n", cat, set, value);
    RET(0);
}

IMPL(XexCheckExecutablePrivilege) { ENTER(XexCheckExecutablePrivilege); RET(0); }
IMPL(XamUserGetSigninState)       { ENTER(XamUserGetSigninState); RET(0); }
// ---------- system notifications ----------
struct XNotification { uint32_t id, param; };
static std::mutex g_notifyMutex;
static std::vector<XNotification> g_notifyQueue;
static uint32_t g_notifyHandle = 0;
IMPL(XamNotifyCreateListener)     // (u64 areaMask, maxVersion) -> handle
{
    ENTER(XamNotifyCreateListener);
    std::lock_guard<std::mutex> lk(g_notifyMutex);
    if (!g_notifyHandle)
    {
        g_notifyHandle = NewHandle();
        // What the console sends at startup: system UI closed, sign-in state, storage devices, live connection
        g_notifyQueue.push_back({ 0x00000009, 0 });          // XN_SYS_UI (UI not showing)
        g_notifyQueue.push_back({ 0x0000000A, 1 });          // XN_SYS_SIGNINCHANGED (user mask)
        g_notifyQueue.push_back({ 0x0000000B, 0 });          // XN_SYS_STORAGEDEVICESCHANGED
        g_notifyQueue.push_back({ 0x02000001, 0x80151000 }); // XN_LIVE_CONNECTIONCHANGED (no connection)
    }
    Log("   notification listener created (mask 0x%X) -> handle 0x%08X\n", ctx.r3.u32, g_notifyHandle);
    RET(g_notifyHandle);
}
IMPL(XNotifyGetNext)              // (handle, matchId, u32* id, u32* param) -> TRUE if one was returned
{
    ENTER(XNotifyGetNext);
    std::lock_guard<std::mutex> lk(g_notifyMutex);
    for (size_t i = 0; i < g_notifyQueue.size(); i++)
    {
        auto n = g_notifyQueue[i];
        if (ctx.r4.u32 && n.id != ctx.r4.u32) continue;
        g_notifyQueue.erase(g_notifyQueue.begin() + i);
        if (ctx.r5.u32) ST32(ctx.r5.u32, n.id);
        if (ctx.r6.u32) ST32(ctx.r6.u32, n.param);
        Log("   delivered system notification 0x%08X (param 0x%X)\n", n.id, n.param);
        RET(1);
    }
    RET(0);
}
IMPL(VdIsHSIOTrainingSucceeded)    { ENTER(VdIsHSIOTrainingSucceeded); RET(1); }   // "GPU init OK"
