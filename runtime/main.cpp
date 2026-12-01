// Saints Row (Xbox 360) native PC runtime - boot stage
// Loads the game's code into a 4 GB "Xbox memory" space and starts it.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <timeapi.h>
#pragma comment(lib, "winmm.lib")
#include <string>
#include <cstdarg>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <thread>
#include <exception>
#include <cstdlib>
#include <csignal>
#include <atomic>
#include <algorithm>
#include <vector>
#include <image.h>
#include <file.h>
#include "runtime.h"
#include "memory.h"

uint8_t* g_base = nullptr;
thread_local const char* g_lastImport = "(none yet)";
static FILE* g_logFile = nullptr;
static std::mutex g_logMutex;

void Log(const char* fmt, ...)
{
    char buf[2048];
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
    std::lock_guard<std::mutex> lk(g_logMutex);
    fputs(buf, stdout);
    if (g_logFile) { fputs(buf, g_logFile); fflush(g_logFile); }
}

// ---------------- guest memory ----------------
static std::mutex g_allocMutex;
static uint32_t g_sysTop = 0x70000000;
static uint32_t Bump(uint32_t& top, uint32_t limit, uint32_t size, uint32_t align, const char* what)
{
    std::lock_guard<std::mutex> lk(g_allocMutex);
    if (align < 16) align = 16;
    uint32_t a = (top + align - 1) & ~(align - 1);
    if ((uint64_t)a + size > limit) { Log("!! out of %s memory (asked 0x%X)\n", what, size); return 0; }
    top = a + size;
    memset(g_base + a, 0, size);
    return a;
}
// Windows APIs that write into guest memory (ReadFile etc.) fail on pages that haven't been touched yet,
// because our first-touch handler only runs for normal code. Commit those pages up front.
void EnsureCommitted(uint32_t addr, uint32_t size)
{
    if (!size) return;
    uintptr_t start = (uintptr_t)(g_base + addr) & ~(uintptr_t)0xFFF;
    uintptr_t end = ((uintptr_t)(g_base + addr) + size + 0xFFF) & ~(uintptr_t)0xFFF;
    VirtualAlloc((void*)start, end - start, MEM_COMMIT, PAGE_READWRITE);
}
uint32_t AllocVirtual(uint32_t size, uint32_t align)  { return g_virtualRegion.Alloc(size, align); }
uint32_t AllocPhysical(uint32_t size, uint32_t align) { return g_physicalRegion.Alloc(size, align); }
uint32_t AllocSystem(uint32_t size, uint32_t align)   { return Bump(g_sysTop, 0x7F000000, size, align, "system"); }
thread_local uint32_t t_kthread = 0;
uint32_t g_mainKThread = 0;
static std::atomic<uint32_t> g_nextHandle{0xF8000000};
uint32_t NewHandle() { return g_nextHandle += 4; }

// Reserve 4 GB; pages are committed on first touch by the exception handler below.
// host code address -> guest function, so crashes can name the game function they happened in
static std::vector<std::pair<uintptr_t, uint32_t>> g_hostToGuest;
static uint32_t GuestFunctionAt(uintptr_t host)
{
    auto it = std::upper_bound(g_hostToGuest.begin(), g_hostToGuest.end(), std::make_pair(host, UINT32_MAX));
    return it == g_hostToGuest.begin() ? 0 : std::prev(it)->second;
}

// Length of an x86 DIV/IDIV instruction (F6/F7 /6 or /7), or 0 if the bytes aren't one.
static size_t X86DivLength(const uint8_t* p)
{
    size_t i = 0;
    while (p[i] == 0x66 || p[i] == 0x67 || p[i] == 0xF2 || p[i] == 0xF3 || p[i] == 0x2E || p[i] == 0x3E) i++;
    if ((p[i] & 0xF0) == 0x40) i++;                                   // REX
    if (p[i] != 0xF7 && p[i] != 0xF6) return 0;
    i++;
    uint8_t modrm = p[i++], mod = modrm >> 6, reg = (modrm >> 3) & 7, rm = modrm & 7;
    if (reg != 6 && reg != 7) return 0;
    if (mod != 3)
    {
        if (rm == 4) { uint8_t sib = p[i++]; if ((sib & 7) == 5 && mod == 0) i += 4; }
        if (mod == 1) i += 1; else if (mod == 2) i += 4; else if (mod == 0 && rm == 5) i += 4;
    }
    return i;
}

// ---- stack sampler for the watchdog: where is a thread in the game code right now? ----
static uint32_t GuestFunctionAtChecked(uintptr_t host)
{
    if (g_hostToGuest.empty() || host < g_hostToGuest.front().first || host > g_hostToGuest.back().first + 0x100000) return 0;
    return GuestFunctionAt(host);
}
static thread_local bool t_inStackCapture = false;   // the fault handler leaves faults here to __except
static int UnwindHostStack(CONTEXT c, uintptr_t* rips, int maxRips)
{
    int n = 0;
    __try
    {
        for (int i = 0; i < maxRips && c.Rip; i++)
        {
            rips[n++] = (uintptr_t)c.Rip;
            DWORD64 imageBase = 0;
            PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(c.Rip, &imageBase, nullptr);
            if (!fe) { c.Rip = *(DWORD64*)c.Rsp; c.Rsp += 8; continue; }
            void* handlerData; DWORD64 establisher;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, c.Rip, fe, &c, &handlerData, &establisher, nullptr);
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { }   // the thread was mid-call; keep what we have
    return n;
}
// Game functions on the stack described by a CPU context (innermost first), e.g. inside an exception handler.
int GuestStackFromContext(const CONTEXT* ctx, uint32_t* out, int max)
{
    uintptr_t rips[48];
    t_inStackCapture = true;
    int n = UnwindHostStack(*ctx, rips, 48);
    t_inStackCapture = false;
    int k = 0; uint32_t last = 0;
    for (int i = 0; i < n && k < max; i++)
        if (uint32_t g = GuestFunctionAtChecked(rips[i])) if (g != last) { out[k++] = g; last = g; }
    return k;
}
// Suspends the thread, unwinds its host stack and returns the game functions on it (innermost first).
int CaptureGuestStack(HANDLE th, uint32_t* out, int max)
{
    uintptr_t rips[48]; int n = 0;
    if (SuspendThread(th) == (DWORD)-1) return 0;
    CONTEXT c{}; c.ContextFlags = CONTEXT_FULL;
    if (GetThreadContext(th, &c))
    {
        t_inStackCapture = true;
        n = UnwindHostStack(c, rips, 48);
        t_inStackCapture = false;
    }
    ResumeThread(th);
    int k = 0; uint32_t last = 0;
    for (int i = 0; i < n && k < max; i++)
        if (uint32_t g = GuestFunctionAtChecked(rips[i])) if (g != last) { out[k++] = g; last = g; }
    return k;
}

static LONG CALLBACK GuestFaultHandler(EXCEPTION_POINTERS* ep)
{
    if (t_inStackCapture) return EXCEPTION_CONTINUE_SEARCH;
    // PowerPC divw/divd by zero (or INT_MIN / -1) doesn't trap; x86 does. Emulate: result 0, skip the instruction.
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_INT_DIVIDE_BY_ZERO || ep->ExceptionRecord->ExceptionCode == EXCEPTION_INT_OVERFLOW)
    {
        if (size_t len = X86DivLength((const uint8_t*)ep->ContextRecord->Rip))
        {
            static std::atomic<int> n{0};
            if (n++ < 5) Log("   (integer division by zero in sub_%08X - result set to 0 like the Xbox CPU)\n",
                             GuestFunctionAt((uintptr_t)ep->ContextRecord->Rip));
            ep->ContextRecord->Rax = 0; ep->ContextRecord->Rdx = 0; ep->ContextRecord->Rip += len;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    auto* er = ep->ExceptionRecord;
    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2)
    {
        uint8_t* addr = (uint8_t*)er->ExceptionInformation[1];
        if (addr >= g_base && addr < g_base + PPC_MEMORY_SIZE)
        {
            uint8_t* page = (uint8_t*)((uintptr_t)addr & ~(uintptr_t)0xFFFF);
            if (VirtualAlloc(page, 0x10000, MEM_COMMIT, PAGE_READWRITE)) return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    // Floating-point traps: the guest FPSCR can unmask x86 FP exceptions through MXCSR. The Xbox doesn't trap
    // on these, so mask them all again, clear the sticky flags and re-run the instruction.
    switch (er->ExceptionCode)
    {
    case EXCEPTION_FLT_DENORMAL_OPERAND: case EXCEPTION_FLT_DIVIDE_BY_ZERO: case EXCEPTION_FLT_INEXACT_RESULT:
    case EXCEPTION_FLT_INVALID_OPERATION: case EXCEPTION_FLT_OVERFLOW: case EXCEPTION_FLT_STACK_CHECK:
    case EXCEPTION_FLT_UNDERFLOW: case 0xC00002B4 /*multiple faults*/: case 0xC00002B5 /*multiple traps*/:
    {
        static std::atomic<int> fpFixes{0};
        if (fpFixes++ == 0)
            Log("   (masked a floating-point trap 0x%08lX in sub_%08X - further ones handled silently)\n",
                er->ExceptionCode, GuestFunctionAt((uintptr_t)er->ExceptionAddress));
        ep->ContextRecord->MxCsr = (ep->ContextRecord->MxCsr | 0x1F80) & ~0x3Fu;
        ep->ContextRecord->FltSave.MxCsr = ep->ContextRecord->MxCsr;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    }
    if (er->ExceptionCode >= 0xC0000000 && er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION &&
        er->ExceptionCode != EXCEPTION_ILLEGAL_INSTRUCTION && er->ExceptionCode != EXCEPTION_STACK_OVERFLOW &&
        er->ExceptionCode != EXCEPTION_INT_DIVIDE_BY_ZERO)
    {
        static std::atomic<uint32_t> lastCode{0};
        if (lastCode.exchange(er->ExceptionCode) != er->ExceptionCode)
            Log("!! exception 0x%08lX at host %p (game function sub_%08X), thread %lu, last Xbox call %s\n", er->ExceptionCode,
                er->ExceptionAddress, GuestFunctionAt((uintptr_t)er->ExceptionAddress), GetCurrentThreadId(), g_lastImport);
    }
    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION || er->ExceptionCode == EXCEPTION_ILLEGAL_INSTRUCTION ||
        er->ExceptionCode == EXCEPTION_STACK_OVERFLOW || er->ExceptionCode == EXCEPTION_INT_DIVIDE_BY_ZERO)
    {
        uintptr_t fault = er->NumberParameters >= 2 ? er->ExceptionInformation[1] : 0;
        Log("\n!! CRASH: code 0x%08lX at host %p, address %p", er->ExceptionCode, er->ExceptionAddress, (void*)fault);
        if (fault >= (uintptr_t)g_base && fault < (uintptr_t)g_base + PPC_MEMORY_SIZE)
            Log(" (guest 0x%08llX)", (unsigned long long)(fault - (uintptr_t)g_base));
        if (uint32_t gf = GuestFunctionAt((uintptr_t)er->ExceptionAddress))
            Log("\n!! inside game function sub_%08X (ppc/*.cpp has its code)", gf);
        Log("\n!! on host thread %lu; last Xbox function called on this thread: %s\n", GetCurrentThreadId(), g_lastImport);
        if (g_logFile) fflush(g_logFile);
        TerminateProcess(GetCurrentProcess(), 1);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

// ---- which Xbox hardware thread (0-5) each guest thread runs on; stored in PCR+0x10C ----
static std::mutex g_cpuMutex;
static std::unordered_map<uint32_t, uint32_t> g_kthreadPcr;      // KTHREAD -> PCR
static std::unordered_map<uint32_t, uint8_t> g_kthreadCpu;       // KTHREAD -> processor number
uint8_t SetThreadProcessor(uint32_t kthread, uint8_t cpu)        // returns the previous processor
{
    std::lock_guard<std::mutex> lk(g_cpuMutex);
    uint8_t prev = g_kthreadCpu.count(kthread) ? g_kthreadCpu[kthread] : 0;
    g_kthreadCpu[kthread] = cpu;
    auto it = g_kthreadPcr.find(kthread);
    if (it != g_kthreadPcr.end()) GPtr(it->second)[0x10C] = cpu;
    return prev;
}

void SetupGuestThread(PPCContext& ctx, uint32_t stackSize, uint32_t kthread)
{
    // Start from the PC default FP state (0x1F80 = all FP exceptions masked, round to nearest).
    // A zeroed csr would unmask every FP trap the first time the game changes rounding/flush mode.
    ctx.fpscr.csr = 0x1F80;
    ctx.fpscr.setcsr(ctx.fpscr.csr);
    uint32_t stack = AllocSystem(stackSize, 0x10000);
    ctx.r1.u64 = stack + stackSize - 0x100;
    // Processor control region (r13). +0x00 = TLS block, +0x100 = current thread, +0x70/+0x74 stack bounds
    uint32_t pcr = AllocSystem(0x1000);
    // Static thread-local variables (from default.xex TLS header: 64 slots, data 0x1E44 bytes,
    // initial values at 0x840C0600). The game reads them directly at 0(r13)+offset, so the block
    // must be big enough and start with the game's initial values (a 4KB block overflowed into
    // other threads' memory and caused the garbage function pointers / crashes).
    const uint32_t kTlsData = 0x1E44, kTlsInit = 0x840C0600, kTlsSlots = 64;
    uint32_t tls = AllocSystem((kTlsData + kTlsSlots * 4 + 0xFFF) & ~0xFFFu);
    memcpy(GPtr(tls), GPtr(kTlsInit), kTlsData);
    uint32_t thread = kthread ? kthread : AllocSystem(0x1000);
    if (!kthread) GPtr(thread)[0] = 6;
    // Threads we create ourselves (main, GPU interrupt, audio) need a unique id at KTHREAD+0x14C too
    // (ExCreateThread threads already have theirs: 1, 2, 3, ...).
    static std::atomic<uint32_t> s_ownIds{0x100};
    if (!LD32(thread + 0x14C)) ST32(thread + 0x14C, s_ownIds++);
    t_kthread = thread;
    ST32(pcr + 0x00, tls);
    ST32(pcr + 0x70, stack + stackSize);
    ST32(pcr + 0x74, stack);
    ST32(pcr + 0x100, thread);
    ST32(thread + 0x5C, stack + stackSize);
    ST32(thread + 0x60, stack);
    {
        std::lock_guard<std::mutex> lk(g_cpuMutex);
        g_kthreadPcr[thread] = pcr;
        auto it = g_kthreadCpu.find(thread);
        GPtr(pcr)[0x10C] = it != g_kthreadCpu.end() ? it->second : 0;   // current processor number
    }
    ctx.r13.u64 = pcr;
}

// Xbox 360 time base (mftb): 49.875 MHz ticks derived from the PC's high-resolution counter
uint64_t GuestTimeBase()
{
    static const double scale = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return 49875000.0 / (double)f.QuadPart; }();
    LARGE_INTEGER c; QueryPerformanceCounter(&c);
    return (uint64_t)((double)c.QuadPart * scale);
}

// Out-of-range switch value in the recompiled code (ppc_overrides.h): log it once per site
void GuestBadSwitch(uint32_t address, uint64_t value)
{
    static std::mutex m; static std::vector<uint32_t> seen;
    std::lock_guard<std::mutex> lk(m);
    if (std::find(seen.begin(), seen.end(), address) == seen.end() && seen.size() < 64)
    { seen.push_back(address); Log("!! bad switch value 0x%llX at 0x%08X - skipped\n", (unsigned long long)value, address); }
}

// Checked indirect call used by the recompiled code (ppc_overrides.h)
void GuestIndirectCall(PPCContext& ctx, uint8_t* base, uint32_t target)
{
    if (target >= PPC_CODE_BASE && target < PPC_CODE_BASE + PPC_CODE_SIZE && (target & 3) == 0)
        if (PPCFunc* f = PPC_LOOKUP_FUNC(base, target)) { f(ctx, base); return; }
    static std::mutex m; static std::vector<uint32_t> seen;
    { std::lock_guard<std::mutex> lk(m);
      if (std::find(seen.begin(), seen.end(), target) == seen.end() && seen.size() < 64)
      { seen.push_back(target);
        Log("!! game called an invalid function pointer 0x%08X (return address 0x%08X) - skipped\n", target, (uint32_t)ctx.lr); } }
    ctx.r3.u64 = 0;
}

// Switch "functions" the recompiler missed: a few tail-jump tables (lwzx from a table, mtctr, bctr) sit right after
// their function, and the first case's code follows the table. The recompiler took table + code as one bogus
// function starting at the table, so the first case address had no entry and the call was skipped (logged as
// "invalid function pointer"). Found by scanning all bctr tables in ppc/ (2026-11-30); the case code is tiny.
static void Case_8241CD70(PPCContext& ctx, uint8_t* base)   // table 0x8241CD58 (from sub_8241CD40), case 0
{
    PPC_STORE_U32(ctx.r3.u32 + 0, 4);    // li r11,4 / li r10,5 / stw r11,0(r3) / stw r10,0(r4) / blr
    PPC_STORE_U32(ctx.r4.u32 + 0, 5);
    ctx.r11.s64 = 4; ctx.r10.s64 = 5;
}
static void Case_8257AE90(PPCContext& ctx, uint8_t*)        // table 0x8257AE28 (from sub_8257AE10)
{
    ctx.r3.s64 = 405;                    // li r3,405 / blr
}
static void Case_823FD698(PPCContext& ctx, uint8_t*)        // table 0x823FD680 (from sub_823FD668)
{
    ctx.r11.s64 = (int32_t)0x82830000;   // lis r11,-32125 / addi r3,r11,7192 / blr
    ctx.r3.s64 = (int32_t)0x82831C18;
}

static void FillFunctionTable()
{
    size_t n = 0;
    for (auto* m = PPCFuncMappings; m->guest != 0; ++m, ++n)
    {
        PPC_LOOKUP_FUNC(g_base, m->guest) = m->host;
        g_hostToGuest.push_back({ (uintptr_t)m->host, (uint32_t)m->guest });
    }
    const struct { uint32_t guest; PPCFunc* host; } missed[] = {
        { 0x8241CD70, Case_8241CD70 }, { 0x8257AE90, Case_8257AE90 }, { 0x823FD698, Case_823FD698 } };
    for (auto& m : missed)
    {
        if (PPC_LOOKUP_FUNC(g_base, m.guest)) continue;   // a regenerated ppc/ may have it already
        PPC_LOOKUP_FUNC(g_base, m.guest) = m.host;
        g_hostToGuest.push_back({ (uintptr_t)m.host, m.guest });
    }
    std::sort(g_hostToGuest.begin(), g_hostToGuest.end());
    Log("function table: %zu functions\n", n);
}

static LONG WINAPI LastChanceFilter(EXCEPTION_POINTERS* ep)
{
    // name the module (exe or DLL) the crash happened in
    char module[MAX_PATH] = "?"; HMODULE hm = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)ep->ExceptionRecord->ExceptionAddress, &hm) && hm)
        GetModuleFileNameA(hm, module, MAX_PATH);
    Log("!! UNHANDLED exception 0x%08lX at host %p in %s (game function sub_%08X) on thread %lu, last Xbox call %s\n",
        ep->ExceptionRecord->ExceptionCode, ep->ExceptionRecord->ExceptionAddress, module,
        GuestFunctionAt((uintptr_t)ep->ExceptionRecord->ExceptionAddress), GetCurrentThreadId(), g_lastImport);
    return EXCEPTION_EXECUTE_HANDLER;
}

// 4 GB guest address space. On the Xbox, physical RAM is visible at several addresses at once:
// 0xA0000000-0xBFFFFFFF and 0xC0000000-0xDFFFFFFF are the same 512 MB. The game writes data through one
// and reads it through the other (e.g. GPU constant blocks), so both ranges are views of one shared
// block of memory here. Everything else is plain reserved space, committed on first touch.
static uint8_t* ReserveGuestMemory()
{
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE, 0, 0x20000000, nullptr);
    if (!section) { Log("!! could not create the physical memory block (error %lu)\n", GetLastError()); return nullptr; }
    for (int attempt = 0; attempt < 20; attempt++)
    {
        uint8_t* b = (uint8_t*)VirtualAlloc(nullptr, PPC_MEMORY_SIZE, MEM_RESERVE, PAGE_READWRITE);
        if (!b) return nullptr;
        VirtualFree(b, 0, MEM_RELEASE);
        void* low  = VirtualAlloc(b, 0xA0000000ull, MEM_RESERVE, PAGE_READWRITE);
        void* physA = MapViewOfFileEx(section, FILE_MAP_ALL_ACCESS, 0, 0, 0x20000000, b + 0xA0000000ull);
        void* physC = MapViewOfFileEx(section, FILE_MAP_ALL_ACCESS, 0, 0, 0x20000000, b + 0xC0000000ull);
        void* high = VirtualAlloc(b + 0xE0000000ull, 0x20000000ull, MEM_RESERVE, PAGE_READWRITE);
        if (low && physA && physC && high)
        {
            Log("guest memory: physical RAM shared between 0xA0000000 and 0xC0000000\n");
            return b;
        }
        if (low) VirtualFree(low, 0, MEM_RELEASE);
        if (physA) UnmapViewOfFile(physA);
        if (physC) UnmapViewOfFile(physC);
        if (high) VirtualFree(high, 0, MEM_RELEASE);
    }
    Log("!! could not set up guest memory with the physical mirror\n");
    return nullptr;
}

bool g_noWorkarounds = false;   // --no-workarounds: disable game-specific workarounds (see FINDINGS.md)
int RunShaderCheck();   // shader_check.cpp
int main(int argc, char** argv)
{
    // keep the previous runs: saintsrow_log_1.txt = last run, _2 = the one before
    DeleteFileA("saintsrow_log_2.txt");
    MoveFileA("saintsrow_log_1.txt", "saintsrow_log_2.txt");
    MoveFileA("saintsrow_log.txt", "saintsrow_log_1.txt");
    g_logFile = fopen("saintsrow_log.txt", "w");
    SetUnhandledExceptionFilter(LastChanceFilter);
    std::set_terminate([] { Log("!! C++ terminate() called on thread %lu, last Xbox call %s\n", GetCurrentThreadId(), g_lastImport); abort(); });
    atexit([] { Log("-- process exiting normally (exit/ExitProcess)\n"); });
    signal(SIGABRT, [](int) { Log("!! abort() called on thread %lu, last Xbox call %s\n", GetCurrentThreadId(), g_lastImport); });
    Log("Saints Row PC runtime - boot test\n");

    extern bool g_skipVideos;
    extern std::vector<double> g_autoPressSeconds;
    int autotestSeconds = 0;
    std::string xexPath = std::string(SR_GAME_DIR) + "/default.xex";
    for (int i = 1; i < argc; i++)
    {
        std::string a = argv[i];
        if (a == "--skip-videos") { g_skipVideos = true; Log("skip-videos mode: .bik files are hidden from the game\n"); }
        else if (a == "--no-workarounds") { g_noWorkarounds = true; Log("workarounds OFF: running the game exactly as recompiled\n"); }
        else if (a == "--autotest" && i + 1 < argc) autotestSeconds = atoi(argv[++i]);
        else if (a == "--dump-draws" && i + 1 < argc) { extern uint32_t g_dumpFrame; g_dumpFrame = (uint32_t)atoi(argv[++i]); Log("dumping the draws of frame %u\n", g_dumpFrame); }
        else if (a == "--pixel-log" && i + 1 < argc)
        {
            extern uint32_t g_pixFrame; extern int g_pixX, g_pixY, g_pixX2, g_pixY2;
            unsigned f = 0; int x = 0, y = 0, x2 = -1, y2 = -1;
            int n = sscanf(argv[++i], "%u,%d,%d,%d,%d", &f, &x, &y, &x2, &y2);
            if (n >= 3) { g_pixFrame = f; g_pixX = x; g_pixY = y; if (n == 5) { g_pixX2 = x2; g_pixY2 = y2; } Log("pixel log: frame %u pixel (%d, %d)%s\n", f, x, y, n == 5 ? " and a second pixel" : ""); }
        }
        else if (a == "--sync-shaders") { extern bool g_asyncShaders; g_asyncShaders = false; Log("sync-shaders: new shaders compile on the GPU thread (freezes instead of pop-in)\n"); }
        else if (a == "--gpu-lag") { extern bool g_gpuLag; g_gpuLag = true; Log("gpu-lag: the GPU thread starts a frame only after the game has finished it\n"); }
        else if (a == "--query-override") { extern bool g_queryOriginal; g_queryOriginal = false; Log("query-override: occlusion queries all report fully visible\n"); }
        else if (a == "--keep-tiling") { extern bool g_keepTiling; g_keepTiling = true; Log("keep-tiling: the game's own tiled (strip) render configs\n"); }
        else if (a == "--gpu-sync") { extern bool g_gpuSync; g_gpuSync = true; Log("gpu-sync: each swap waits until the GPU thread has caught up\n"); }
        else if (a == "--no-depth-clear-workaround") { extern bool g_depthClearWorkaround; g_depthClearWorkaround = false; Log("renderer: depth-clear workaround off\n"); }
        else if (a == "--pixel-frames" && i + 1 < argc) { extern uint32_t g_pixFrames; g_pixFrames = (uint32_t)atoi(argv[++i]); if (g_pixFrames < 1) g_pixFrames = 1; Log("pixel log: %u consecutive frames\n", g_pixFrames); }
        else if (a == "--probe-shader" && i + 1 < argc)
        {
            extern std::vector<std::pair<uint64_t, uint32_t>> g_probeShaders;
            std::string list = argv[++i];
            for (size_t p = 0; p < list.size();)
            {
                size_t q = list.find(',', p); if (q == std::string::npos) q = list.size();
                std::string item = list.substr(p, q - p);
                size_t c = item.find(':');
                if (c != std::string::npos)
                    g_probeShaders.push_back({ strtoull(item.substr(0, c).c_str(), nullptr, 16),
                                               item[c + 1] == 'r' ? 1000u + (uint32_t)atoi(item.c_str() + c + 2) : (uint32_t)atoi(item.c_str() + c + 1) });
                p = q + 1;
            }
        }
        else if (a == "--highlight-shader" && i + 1 < argc)
        {
            extern std::vector<uint64_t> g_highlightShaders;
            std::string list = argv[++i];
            for (size_t p = 0; p < list.size();)
            {
                size_t q = list.find(',', p); if (q == std::string::npos) q = list.size();
                g_highlightShaders.push_back(strtoull(list.substr(p, q - p).c_str(), nullptr, 16)); p = q + 1;
            }
        }
        else if (a == "--log-textures" && i + 1 < argc)
        {
            extern std::vector<uint64_t> g_logTexShaders;
            std::string list = argv[++i];
            for (size_t p = 0; p < list.size();)
            {
                size_t q = list.find(',', p); if (q == std::string::npos) q = list.size();
                g_logTexShaders.push_back(strtoull(list.substr(p, q - p).c_str(), nullptr, 16)); p = q + 1;
            }
        }
        else if (a == "--skip-shader" && i + 1 < argc)
        {
            extern std::vector<uint64_t> g_skipShaders;
            std::string list = argv[++i];
            for (size_t p = 0; p < list.size();)
            {
                size_t q = list.find(',', p); if (q == std::string::npos) q = list.size();
                g_skipShaders.push_back(strtoull(list.substr(p, q - p).c_str(), nullptr, 16)); p = q + 1;
            }
            Log("not drawing %zu shader(s) (diagnostics)\n", g_skipShaders.size());
        }
        else if (a == "--no-depth-bias") { extern bool g_noDepthBias; g_noDepthBias = true; Log("polygon offset off (diagnostics)\n"); }
        else if (a == "--trace-shader" && i + 1 < argc) { extern uint64_t g_traceShader; g_traceShader = strtoull(argv[++i], nullptr, 16); }
        else if (a == "--no-cull") { extern bool g_noCull; g_noCull = true; Log("culling off (diagnostics)\n"); }
        else if (a == "--no-renderer") { void RendererSetDisabled(); RendererSetDisabled(); Log("renderer off: showing textures only\n"); }
        else if (a == "--shader-check") { int r = RunShaderCheck(); fflush(nullptr); return r; }
        else if (a == "--press" && i + 1 < argc)
        {
            // comma-separated seconds, e.g. 10,14,18
            std::string list = argv[++i];
            for (size_t p = 0; p < list.size();)
            {
                size_t q = list.find(',', p); if (q == std::string::npos) q = list.size();
                std::string item = list.substr(p, q - p);   // "25" presses A; "25Y" presses Y (A B X Y S=Start)
                extern std::vector<char> g_autoPressButtons;
                char btn = 'A'; if (!item.empty() && isalpha((unsigned char)item.back())) btn = (char)toupper((unsigned char)item.back());
                g_autoPressSeconds.push_back(atof(item.c_str())); g_autoPressButtons.push_back(btn); p = q + 1;
            }
        }
        else xexPath = argv[i];
    }
    auto file = LoadFile(xexPath);
    if (file.empty()) { Log("ERROR: could not open %s\n", xexPath.c_str()); return 1; }

    // Windows sleeps/timeouts default to ~15.6 ms steps; the Xbox's are ~1 ms. Ask for 1 ms so a 1 ms
    // game sleep or a 2 ms wait poll does not take 15 ms.
    { UINT r = timeBeginPeriod(1); Log("timer resolution 1 ms: %s\n", r == 0 ? "ok" : "FAILED"); }
    g_base = ReserveGuestMemory();
    if (!g_base) { Log("ERROR: could not reserve 4 GB of address space\n"); return 1; }
    AddVectoredExceptionHandler(1, GuestFaultHandler);
    Log("guest memory at %p\n", g_base);

    Image img = Image::ParseImage(file.data(), file.size());
    if (!img.data) { Log("ERROR: could not decrypt/load default.xex\n"); return 1; }
    VirtualAlloc(g_base + img.base, img.size, MEM_COMMIT, PAGE_READWRITE);
    memcpy(g_base + img.base, img.data.get(), img.size);
    Log("loaded image: base 0x%zX size 0x%X entry 0x%zX\n", img.base, img.size, img.entry_point);
    void ResolveVariableImports(); ResolveVariableImports();   // kernel_threads.cpp

    VirtualAlloc(g_base + PPC_IMAGE_BASE + PPC_IMAGE_SIZE, PPC_CODE_SIZE * 2, MEM_COMMIT, PAGE_READWRITE);
    FillFunctionTable();

    static PPCContext ctx{};
    SetupGuestThread(ctx, 0x100000);
    g_mainKThread = t_kthread;
    StartWatchdog();
    if (autotestSeconds > 0)
    {
        std::string presses;
        for (double p : g_autoPressSeconds) presses += std::to_string((int)p) + "s ";
        Log("autotest: will stop after %d s; pressing A at: %s\n", autotestSeconds, presses.empty() ? "(none)" : presses.c_str());
        std::thread([autotestSeconds] {
            Sleep(autotestSeconds * 1000);
            Log("-- autotest finished: game still running after %d s\n", autotestSeconds);
            ExitProcess(0);
        }).detach();
    }
    Log("starting game at 0x%zX ...\n\n", img.entry_point);

    PPCFunc* entry = PPC_LOOKUP_FUNC(g_base, img.entry_point);
    if (!entry) { Log("ERROR: no function at entry point\n"); return 1; }
    entry(ctx, g_base);

    Log("\ngame entry point returned (r3 = 0x%llX)\n", (unsigned long long)ctx.r3.u64);
    return 0;
}
