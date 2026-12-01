// Threads and synchronisation: real host threads, events, semaphores, mutants, timers,
// critical sections and spinlocks. Guest dispatcher objects (KEVENT etc. in guest memory)
// are mapped to host objects by address; Nt* handles map to the same host objects.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <intrin.h>
#include <atomic>
#include <cstring>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <unordered_map>
#include <vector>
#include <string>
#include "runtime.h"

#define IMPL(name) PPC_FUNC(__imp__##name)
#define ENTER(name) g_lastImport = #name; LogImport(#name, ctx, true)
using Clock = std::chrono::steady_clock;

enum : uint32_t { S_SUCCESS = 0, S_TIMEOUT = 0x102, S_BAD_HANDLE = 0xC0000008 };

struct KObject
{
    enum Kind { Event, Semaphore, Mutant, Thread, Timer } kind;
    bool manual = false;          // notification event/timer (stays signalled)
    int32_t signal = 0;           // event 0/1, semaphore count, mutant 1 = free, thread 1 = exited
    int32_t limit = 0x7FFFFFFF;
    DWORD owner = 0; int recursion = 0;
    uint32_t guestObj = 0;        // guest dispatcher object, if any
    int32_t threadNum = -1;       // for thread objects: our thread number (as in the log)
    uint32_t createdBy = 0xFFFFFFFF, createdAt = 0;   // diagnostics: creating thread and game return address
    uint32_t setCount = 0, lastSetBy = 0xFFFFFFFF, lastSetAt = 0;
    bool timerActive = false; Clock::time_point due{}; std::chrono::milliseconds period{0};
    bool suspended = false;       // threads
};

static std::mutex g_km;
static std::condition_variable g_kcv;
static std::unordered_map<uint32_t, KObject*> g_byHandle, g_byGuest;

static void SyncGuest(KObject* o) { if (o->guestObj) ST32(o->guestObj + 4, (uint32_t)o->signal); }

// ---- sync trace: switched on when the intro video opens (kernel_fs.cpp), limited to 800 lines ----
std::atomic<bool> g_traceSync{false};
static std::atomic<int> g_traceLines{0};
static thread_local uint32_t t_threadId = 0;
uint32_t GuestThreadId() { return t_threadId; }
static const char* KindName(KObject* o)
{
    if (!o) return "unknown";
    switch (o->kind) { case KObject::Event: return o->manual ? "event(manual)" : "event(auto)"; case KObject::Semaphore: return "semaphore";
                       case KObject::Mutant: return "mutex"; case KObject::Thread: return "thread"; default: return "timer"; }
}
#define TRACE(...) do { if (g_traceSync && g_traceLines++ < 800) { char _b[300]; snprintf(_b, sizeof _b, __VA_ARGS__); Log("   [sync t%u] %s\n", t_threadId, _b); } } while (0)

// lock must be held
static KObject* FromGuest(uint32_t addr)
{
    if (!addr) return nullptr;
    auto it = g_byGuest.find(addr);
    if (it != g_byGuest.end()) return it->second;
    auto* o = new KObject{};
    uint8_t type = GPtr(addr)[0];
    int32_t state = (int32_t)LD32(addr + 4);
    switch (type)
    {
    case 0: o->kind = KObject::Event; o->manual = true; break;
    case 1: o->kind = KObject::Event; break;
    case 2: o->kind = KObject::Mutant; state = state > 0 ? 1 : 0; break;
    case 5: o->kind = KObject::Semaphore; o->limit = (int32_t)LD32(addr + 0x10); break;
    case 6: o->kind = KObject::Thread; break;
    case 8: o->kind = KObject::Timer; o->manual = true; break;
    case 9: o->kind = KObject::Timer; break;
    default: o->kind = KObject::Event; break;
    }
    o->signal = state; o->guestObj = addr;
    g_byGuest[addr] = o;
    return o;
}
static KObject* FromHandle(uint32_t h)
{
    auto it = g_byHandle.find(h);
    return it == g_byHandle.end() ? nullptr : it->second;
}
static uint32_t AddHandle(KObject* o) { uint32_t h = NewHandle(); g_byHandle[h] = o; return h; }

static void TickTimer(KObject* o)
{
    if (o->kind == KObject::Timer && o->timerActive && Clock::now() >= o->due)
    {
        o->signal = 1;
        if (o->period.count() > 0) o->due += o->period; else o->timerActive = false;
    }
}
static bool IsSignaled(KObject* o, DWORD tid)
{
    TickTimer(o);
    if (o->kind == KObject::Mutant) return o->signal > 0 || o->owner == tid;
    return o->signal > 0;
}
static void Acquire(KObject* o, DWORD tid)
{
    switch (o->kind)
    {
    case KObject::Event: case KObject::Timer: if (!o->manual) o->signal = 0; break;
    case KObject::Semaphore: o->signal--; break;
    case KObject::Mutant: o->owner = tid; o->recursion++; o->signal = 0; break;
    case KObject::Thread: break;
    }
    SyncGuest(o);
}

// ---------------- APCs (completion routines for async I/O) ----------------
struct Apc { uint32_t routine, a1, a2, a3; };
static thread_local std::vector<Apc> t_apcs;
void QueueApc(uint32_t routine, uint32_t a1, uint32_t a2, uint32_t a3) { t_apcs.push_back({ routine & ~1u, a1, a2, a3 }); }
bool DeliverApcs(PPCContext& ctx)
{
    if (t_apcs.empty()) return false;
    std::vector<Apc> run; run.swap(t_apcs);
    for (auto& a : run)
    {
        PPCFunc* fn = PPC_LOOKUP_FUNC(g_base, a.routine);
        if (!fn) { Log("!! APC routine 0x%08X is not a known function\n", a.routine); continue; }
        static std::atomic<int> shown{0};
        if (shown++ < 5) Log("   running completion routine 0x%08X (ctx 0x%08X)\n", a.routine, a.a1);
        PPCContext saved = ctx;
        ctx.r3.u64 = a.a1; ctx.r4.u64 = a.a2; ctx.r5.u64 = a.a3;
        fn(ctx, g_base);
        ctx = saved;
    }
    return true;
}
static constexpr uint32_t S_USER_APC = 0xC0;

static thread_local char t_waitDesc[600];          // what this thread is waiting on (for the watchdog)
static thread_local std::atomic<bool> t_inWait{false};
static void TraceWait(const char* fn, const std::vector<KObject*>& v, const std::vector<uint32_t>& ids, bool all, uint32_t timeoutPtr)
{
    std::string s;
    for (size_t i = 0; i < v.size(); i++)
    {
        char b[64];
        if (v[i] && v[i]->kind == KObject::Thread && v[i]->threadNum >= 0) snprintf(b, sizeof b, "%sthread %d (handle %08X)", i ? ", " : "", v[i]->threadNum, ids[i]);
        else
        {
            char b2[160] = "";
            if (v[i] && v[i]->kind == KObject::Event)
            {
                if (v[i]->createdBy != 0xFFFFFFFF) snprintf(b2, sizeof b2, " [made by thread %u at %08X; set %u times", v[i]->createdBy, v[i]->createdAt, v[i]->setCount);
                else snprintf(b2, sizeof b2, " [set %u times", v[i]->setCount);
                size_t l = strlen(b2);
                if (v[i]->setCount) snprintf(b2 + l, sizeof b2 - l, ", last by thread %u at %08X]", v[i]->lastSetBy, v[i]->lastSetAt);
                else snprintf(b2 + l, sizeof b2 - l, "]");
            }
            char b3[256]; snprintf(b3, sizeof b3, "%s%08X %s%s", i ? ", " : "", ids[i], KindName(v[i]), b2);
            s += b3; continue;
        }
        s += b;
    }
    {
        long long to = timeoutPtr ? (long long)(int64_t)LD64(timeoutPtr) / -10000 : -1;
        char b[64]; snprintf(b, sizeof b, " (%s, timeout %s%lld ms)", all ? "all" : "any", to < 0 ? "inf/" : "", to);
        snprintf(t_waitDesc, sizeof t_waitDesc, "%s%s", s.c_str(), b);
    }
    if (!g_traceSync || g_traceLines >= 800) return;
    s.clear();
    for (size_t i = 0; i < v.size(); i++) { char b[64]; snprintf(b, sizeof b, "%s%08X %s sig=%d", i ? ", " : "", ids[i], KindName(v[i]), v[i] ? v[i]->signal : -99); s += b; }
    long long to = timeoutPtr ? (long long)(int64_t)LD64(timeoutPtr) / -10000 : -1;
    TRACE("%s %s [%s] timeout %s%lld ms", fn, all ? "ALL" : "ANY", s.c_str(), to < 0 ? "inf/" : "", to);
}

// timeoutPtr: guest i64* in 100ns units (negative = relative), 0 = wait forever
// Xbox timeout (100 ns units): negative = relative, positive = absolute system time (FILETIME), 0 = now.
// Returns the remaining time in 100 ns units (never negative).
int64_t GuestTimeoutTo100ns(int64_t t)
{
    if (t < 0) return -t;
    if (t == 0) return 0;
    FILETIME ft; GetSystemTimeAsFileTime(&ft);
    int64_t now = ((int64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return t > now ? t - now : 0;
}
static uint32_t WaitObjects(std::vector<KObject*>& objs, bool waitAll, uint32_t timeoutPtr)
{
    struct InWait { InWait() { t_inWait = true; } ~InWait() { t_inWait = false; } } inWait;
    bool infinite = timeoutPtr == 0;
    auto deadline = Clock::now();
    if (!infinite)
    {
        int64_t t = (int64_t)LD64(timeoutPtr);   // 100 ns units: negative = relative, positive = absolute
        deadline += std::chrono::microseconds(GuestTimeoutTo100ns(t) / 10);
    }
    DWORD tid = GetCurrentThreadId();
    std::unique_lock<std::mutex> lk(g_km);
    for (;;)
    {
        if (waitAll)
        {
            bool all = true;
            for (auto* o : objs) if (o && !IsSignaled(o, tid)) { all = false; break; }
            if (all) { for (auto* o : objs) if (o) Acquire(o, tid); return S_SUCCESS; }
        }
        else
        {
            for (size_t i = 0; i < objs.size(); i++)
            {
                if (!objs[i]) return (uint32_t)i;               // unknown object: don't deadlock
                if (IsSignaled(objs[i], tid)) { Acquire(objs[i], tid); return (uint32_t)i; }
            }
        }
        if (!infinite && Clock::now() >= deadline) return S_TIMEOUT;
        g_kcv.wait_for(lk, std::chrono::milliseconds(2));       // 2 ms poll also drives timers
    }
}
static int32_t SetEventObj(KObject* o) { int32_t prev = o->signal; o->signal = 1; SyncGuest(o); g_kcv.notify_all(); return prev; }

// Used by the file system to signal a read's completion event
void SignalEventHandle(uint32_t h)
{
    std::lock_guard<std::mutex> lk(g_km);
    if (KObject* o = FromHandle(h)) SetEventObj(o);
}

// ---------------- events ----------------
IMPL(NtCreateEvent)  // (u32* handle, objAttr, type 0=manual 1=auto, initialState)
{
    ENTER(NtCreateEvent);
    std::lock_guard<std::mutex> lk(g_km);
    auto* o = new KObject{}; o->kind = KObject::Event; o->manual = ctx.r5.u32 == 0; o->signal = ctx.r6.u32 ? 1 : 0;
    o->createdBy = t_threadId; o->createdAt = (uint32_t)ctx.lr;
    uint32_t h = AddHandle(o); ST32(ctx.r3.u32, h);
    TRACE("NtCreateEvent -> %08X %s initial %d", h, KindName(o), o->signal); RET(S_SUCCESS);
}
IMPL(NtSetEvent)   { ENTER(NtSetEvent);   std::lock_guard<std::mutex> lk(g_km); KObject* o = FromHandle(ctx.r3.u32); if (!o) RET(S_BAD_HANDLE);
                     o->setCount++; o->lastSetBy = t_threadId; o->lastSetAt = (uint32_t)ctx.lr;
                     int32_t p = SetEventObj(o); if (ctx.r4.u32) ST32(ctx.r4.u32, p); TRACE("NtSetEvent %08X (was %d)", ctx.r3.u32, p); RET(S_SUCCESS); }
IMPL(NtClearEvent) { ENTER(NtClearEvent); std::lock_guard<std::mutex> lk(g_km); KObject* o = FromHandle(ctx.r3.u32); if (!o) RET(S_BAD_HANDLE);
                     o->signal = 0; SyncGuest(o); TRACE("NtClearEvent %08X", ctx.r3.u32); RET(S_SUCCESS); }
IMPL(KeSetEvent)   { ENTER(KeSetEvent);   std::lock_guard<std::mutex> lk(g_km); KObject* o = FromGuest(ctx.r3.u32);
                     if (o) { o->setCount++; o->lastSetBy = t_threadId; o->lastSetAt = (uint32_t)ctx.lr; }
                     int32_t p = o ? SetEventObj(o) : 0; TRACE("KeSetEvent %08X %s (was %d)", ctx.r3.u32, KindName(o), p); RET(p); }
// Clear a guest event's signal (used by audio.cpp); returns the previous state, -1 if the object is unknown
int32_t ResetGuestEvent(uint32_t addr) { std::lock_guard<std::mutex> lk(g_km); KObject* o = FromGuest(addr); if (!o) return -1;
                                         int32_t p = o->signal; o->signal = 0; SyncGuest(o); return p; }
IMPL(KeResetEvent) { ENTER(KeResetEvent); std::lock_guard<std::mutex> lk(g_km); KObject* o = FromGuest(ctx.r3.u32); if (!o) RET(0);
                     int32_t p = o->signal; o->signal = 0; SyncGuest(o); RET(p); }

// ---------------- semaphores / mutants ----------------
IMPL(NtCreateSemaphore)  // (u32* handle, objAttr, initial, max)
{
    ENTER(NtCreateSemaphore);
    std::lock_guard<std::mutex> lk(g_km);
    auto* o = new KObject{}; o->kind = KObject::Semaphore; o->signal = (int32_t)ctx.r5.u32; o->limit = (int32_t)ctx.r6.u32;
    uint32_t h = AddHandle(o); ST32(ctx.r3.u32, h);
    TRACE("NtCreateSemaphore -> %08X initial %d max %d", h, o->signal, o->limit); RET(S_SUCCESS);
}
IMPL(NtReleaseSemaphore) // (handle, count, prev*)
{
    ENTER(NtReleaseSemaphore);
    std::lock_guard<std::mutex> lk(g_km); KObject* o = FromHandle(ctx.r3.u32); if (!o) RET(S_BAD_HANDLE);
    if (ctx.r5.u32) ST32(ctx.r5.u32, (uint32_t)o->signal);
    o->signal += (int32_t)ctx.r4.u32; if (o->signal > o->limit) o->signal = o->limit;
    TRACE("NtReleaseSemaphore %08X +%u -> %d", ctx.r3.u32, ctx.r4.u32, o->signal);
    g_kcv.notify_all(); RET(S_SUCCESS);
}
IMPL(KeInitializeSemaphore) // (KSEMAPHORE*, count, limit)
{
    ENTER(KeInitializeSemaphore);
    uint32_t s = ctx.r3.u32;
    GPtr(s)[0] = 5; ST32(s + 4, ctx.r4.u32); ST32(s + 0x10, ctx.r5.u32);
    std::lock_guard<std::mutex> lk(g_km);
    KObject* o = FromGuest(s); o->kind = KObject::Semaphore; o->signal = (int32_t)ctx.r4.u32; o->limit = (int32_t)ctx.r5.u32;
    RET(0);
}
IMPL(KeReleaseSemaphore) // (KSEMAPHORE*, increment, adjustment, wait) -> previous count
{
    ENTER(KeReleaseSemaphore);
    std::lock_guard<std::mutex> lk(g_km); KObject* o = FromGuest(ctx.r3.u32);
    if (!o) RET(0);
    int32_t prev = o->signal; o->signal += (int32_t)ctx.r5.u32; if (o->signal > o->limit) o->signal = o->limit;
    SyncGuest(o); TRACE("KeReleaseSemaphore %08X +%d -> %d", ctx.r3.u32, (int32_t)ctx.r5.u32, o->signal); g_kcv.notify_all(); RET(prev);
}
IMPL(NtCreateMutant) // (u32* handle, objAttr, initialOwner)
{
    ENTER(NtCreateMutant);
    std::lock_guard<std::mutex> lk(g_km);
    auto* o = new KObject{}; o->kind = KObject::Mutant; o->signal = 1;
    if (ctx.r5.u32) { o->owner = GetCurrentThreadId(); o->recursion = 1; o->signal = 0; }
    uint32_t h = AddHandle(o); ST32(ctx.r3.u32, h);
    TRACE("NtCreateMutant -> %08X owned=%d", h, ctx.r5.u32 ? 1 : 0); RET(S_SUCCESS);
}
IMPL(NtReleaseMutant) // (handle, prev*)
{
    ENTER(NtReleaseMutant);
    std::lock_guard<std::mutex> lk(g_km); KObject* o = FromHandle(ctx.r3.u32); if (!o) RET(S_BAD_HANDLE);
    bool mine = o->owner == GetCurrentThreadId();
    if (mine && --o->recursion <= 0) { o->owner = 0; o->recursion = 0; o->signal = 1; g_kcv.notify_all(); }
    TRACE("NtReleaseMutant %08X %s (recursion now %d, free=%d)", ctx.r3.u32, mine ? "by owner" : "NOT OWNER", o->recursion, o->signal);
    RET(S_SUCCESS);
}

// ---------------- timers ----------------
IMPL(NtCreateTimer) // (u32* handle, objAttr, type 0=notification 1=sync)
{
    ENTER(NtCreateTimer);
    std::lock_guard<std::mutex> lk(g_km);
    auto* o = new KObject{}; o->kind = KObject::Timer; o->manual = ctx.r5.u32 == 0;
    ST32(ctx.r3.u32, AddHandle(o)); RET(S_SUCCESS);
}
IMPL(NtSetTimerEx) // (handle, i64* due, apc, apcMode, apcCtx, resume, periodMs, prev*)
{
    ENTER(NtSetTimerEx);
    std::lock_guard<std::mutex> lk(g_km); KObject* o = FromHandle(ctx.r3.u32); if (!o) RET(S_BAD_HANDLE);
    int64_t t = (int64_t)LD64(ctx.r4.u32);
    auto now = Clock::now();
    if (t < 0) o->due = now + std::chrono::microseconds(-t / 10);
    else { FILETIME ft; GetSystemTimeAsFileTime(&ft); int64_t cur = ((int64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
           o->due = now + std::chrono::microseconds(t > cur ? (t - cur) / 10 : 0); }
    o->period = std::chrono::milliseconds(ctx.r9.u32);
    o->timerActive = true; o->signal = 0; g_kcv.notify_all();
    RET(S_SUCCESS);
}
IMPL(NtCancelTimer) { ENTER(NtCancelTimer); std::lock_guard<std::mutex> lk(g_km); if (KObject* o = FromHandle(ctx.r3.u32)) o->timerActive = false; RET(S_SUCCESS); }

// ---------------- waits ----------------
IMPL(KeWaitForSingleObject) // (object*, reason, mode, alertable, i64* timeout)
{
    ENTER(KeWaitForSingleObject);
    if (ctx.r6.u32 && DeliverApcs(ctx)) RET(S_USER_APC);
    std::vector<KObject*> v; { std::lock_guard<std::mutex> lk(g_km); v.push_back(FromGuest(ctx.r3.u32)); }
    TraceWait("KeWaitForSingleObject", v, { ctx.r3.u32 }, false, ctx.r7.u32);
    uint32_t r = WaitObjects(v, false, ctx.r7.u32); TRACE("  -> 0x%X", r); RET(r);
}
IMPL(NtWaitForSingleObjectEx) // (handle, mode, alertable, i64* timeout)
{
    ENTER(NtWaitForSingleObjectEx);
    if (ctx.r5.u32 && DeliverApcs(ctx)) RET(S_USER_APC);
    std::vector<KObject*> v; { std::lock_guard<std::mutex> lk(g_km); v.push_back(FromHandle(ctx.r3.u32)); }
    TraceWait("NtWaitForSingleObjectEx", v, { ctx.r3.u32 }, false, ctx.r6.u32);
    uint32_t r = WaitObjects(v, false, ctx.r6.u32); TRACE("  -> 0x%X", r); RET(r);
}
IMPL(KeWaitForMultipleObjects) // (count, object**, type 0=all 1=any, reason, mode, alertable, i64* timeout, waitBlocks)
{
    ENTER(KeWaitForMultipleObjects);
    if (ctx.r8.u32 && DeliverApcs(ctx)) RET(S_USER_APC);
    std::vector<KObject*> v;
    std::vector<uint32_t> ids;
    { std::lock_guard<std::mutex> lk(g_km); for (uint32_t i = 0; i < ctx.r3.u32; i++) { ids.push_back(LD32(ctx.r4.u32 + i * 4)); v.push_back(FromGuest(ids.back())); } }
    TraceWait("KeWaitForMultipleObjects", v, ids, ctx.r5.u32 == 0, ctx.r9.u32);
    uint32_t r = WaitObjects(v, ctx.r5.u32 == 0, ctx.r9.u32); TRACE("  -> 0x%X", r); RET(r);
}
IMPL(NtWaitForMultipleObjectsEx) // (count, handles*, type 0=all 1=any, mode, alertable, i64* timeout)
{
    ENTER(NtWaitForMultipleObjectsEx);
    if (ctx.r7.u32 && DeliverApcs(ctx)) RET(S_USER_APC);
    std::vector<KObject*> v;
    std::vector<uint32_t> ids;
    { std::lock_guard<std::mutex> lk(g_km); for (uint32_t i = 0; i < ctx.r3.u32; i++) { ids.push_back(LD32(ctx.r4.u32 + i * 4)); v.push_back(FromHandle(ids.back())); } }
    TraceWait("NtWaitForMultipleObjectsEx", v, ids, ctx.r5.u32 == 0, ctx.r8.u32);
    uint32_t r = WaitObjects(v, ctx.r5.u32 == 0, ctx.r8.u32); TRACE("  -> 0x%X", r); RET(r);
}

// ---------------- critical sections, spin locks, IRQL (as Xenia implements them) ----------------
// X_RTL_CRITICAL_SECTION: +0 dispatcher header (type 1 = synchronization event, +1 = spin count / 256,
// +4 signal state), +0x10 lock count (-1 = free), +0x14 recursion count, +0x18 owning KTHREAD.
// The state lives in guest memory, so game code that looks at a lock sees the truth; a thread that has
// to wait sleeps on the section's own header as an auto-reset event.
extern thread_local uint32_t t_kthread;   // main.cpp: this thread's KTHREAD
static inline bool GuestCas32(uint32_t addr, uint32_t expect, uint32_t value)
{
    volatile long* p = (volatile long*)GPtr(addr);
    long e = (long)_byteswap_ulong(expect), v = (long)_byteswap_ulong(value);
    return _InterlockedCompareExchange(p, v, e) == e;
}
static int32_t CsAddLockCount(uint32_t cs, int32_t delta)
{
    for (;;)
    {
        uint32_t old = LD32(cs + 0x10);
        int32_t nv = (int32_t)old + delta;
        if (GuestCas32(cs + 0x10, old, (uint32_t)nv)) return nv;
    }
}
// Diagnostics: who initialised each critical section, and report entering one that was never initialised.
static std::mutex g_csDiagMutex;
static std::unordered_map<uint32_t, uint32_t> g_csInitBy;   // cs -> caller of RtlInitializeCriticalSection
static void CsCheckInitialised(uint32_t cs, uint32_t lr, const char* what)
{
    if (GPtr(cs)[0] == 1) return;
    std::lock_guard<std::mutex> lk(g_csDiagMutex);
    static std::unordered_map<uint32_t, int> reported;
    if (reported[cs]++) return;
    auto it = g_csInitBy.find(cs);
    char init[64]; if (it == g_csInitBy.end()) strcpy(init, "never initialised");
                   else sprintf(init, "initialised from %08X, since overwritten", it->second);
    Log("!! %s on %08X which is not a valid lock (%s), called from %08X (thread %u)\n",
            what, cs, init, lr, t_threadId);
    for (uint32_t o = 0; o < 0x40; o += 0x10)
        Log("!!   %08X: %08X %08X %08X %08X\n", cs - 0x10 + o, LD32(cs - 0x10 + o), LD32(cs - 0x10 + o + 4),
                LD32(cs - 0x10 + o + 8), LD32(cs - 0x10 + o + 12));
}
static void InitCS(uint32_t cs, uint32_t spinCount, uint32_t lr)
{
    { std::lock_guard<std::mutex> lk(g_csDiagMutex); g_csInitBy[cs] = lr; }
    memset(GPtr(cs), 0, 0x1C);
    uint32_t div256 = (spinCount + 255) >> 8; if (div256 > 255) div256 = 255;
    GPtr(cs)[0] = 1;                        // EventSynchronizationObject
    GPtr(cs)[1] = (uint8_t)div256;
    ST32(cs + 0x10, 0xFFFFFFFF);            // lock count -1 = free
    std::lock_guard<std::mutex> lk(g_km);
    g_byGuest.erase(cs);                    // a reused address must not keep an old object
}
static void CsEnter(uint32_t cs)
{
    uint32_t me = t_kthread;
    if (LD32(cs + 0x18) == me) { CsAddLockCount(cs, 1); ST32(cs + 0x14, LD32(cs + 0x14) + 1); return; }
    for (uint32_t spin = GPtr(cs)[1] * 256u; spin; spin--)
        if (GuestCas32(cs + 0x10, 0xFFFFFFFF, 0)) { ST32(cs + 0x18, me); ST32(cs + 0x14, 1); return; }
    if (CsAddLockCount(cs, 1) != 0)
    {
        std::vector<KObject*> v; { std::lock_guard<std::mutex> lk(g_km); v.push_back(FromGuest(cs)); }
        TraceWait("RtlEnterCriticalSection", v, { cs }, false, 0);
        WaitObjects(v, false, 0);
    }
    ST32(cs + 0x18, me); ST32(cs + 0x14, 1);
}
static bool CsTryEnter(uint32_t cs)
{
    uint32_t me = t_kthread;
    if (GuestCas32(cs + 0x10, 0xFFFFFFFF, 0)) { ST32(cs + 0x18, me); ST32(cs + 0x14, 1); return true; }
    if (LD32(cs + 0x18) == me) { CsAddLockCount(cs, 1); ST32(cs + 0x14, LD32(cs + 0x14) + 1); return true; }
    return false;
}
static void CsLeave(uint32_t cs)
{
    int32_t rc = (int32_t)LD32(cs + 0x14) - 1;
    ST32(cs + 0x14, (uint32_t)rc);
    if (rc != 0) { CsAddLockCount(cs, -1); return; }
    ST32(cs + 0x18, 0);
    if (CsAddLockCount(cs, -1) != -1)       // someone is waiting: wake one
    {
        std::lock_guard<std::mutex> lk(g_km);
        if (KObject* o = FromGuest(cs)) SetEventObj(o);
    }
}
// Spin lock = a guest word holding the owner's PCR address (0 = free). IRQL = byte at PCR+0x18.
static uint8_t SetIrql(PPCContext& ctx, uint8_t irql) { uint8_t* p = GPtr(ctx.r13.u32) + 0x18; uint8_t old = *p; *p = irql; return old; }
static void SpinAcquire(uint32_t lock, uint32_t pcr)
{
    for (uint32_t n = 0; !GuestCas32(lock, 0, pcr); n++)
    {
        if (n < 64) _mm_pause();
        else if (n < 256) SwitchToThread();
        else Sleep(0);
    }
}
static void SpinRelease(uint32_t lock) { _InterlockedExchange((volatile long*)GPtr(lock), 0); }

IMPL(RtlInitializeCriticalSection)             { ENTER(RtlInitializeCriticalSection); InitCS(ctx.r3.u32, 0, (uint32_t)ctx.lr); RET(0); }
IMPL(RtlInitializeCriticalSectionAndSpinCount) { ENTER(RtlInitializeCriticalSectionAndSpinCount); InitCS(ctx.r3.u32, ctx.r4.u32, (uint32_t)ctx.lr); RET(0); }
IMPL(RtlEnterCriticalSection)    { ENTER(RtlEnterCriticalSection); if (ctx.r3.u32) { CsCheckInitialised(ctx.r3.u32, (uint32_t)ctx.lr, "RtlEnterCriticalSection"); CsEnter(ctx.r3.u32); } RET(0); }
IMPL(RtlLeaveCriticalSection)    { ENTER(RtlLeaveCriticalSection); if (ctx.r3.u32) CsLeave(ctx.r3.u32); RET(0); }
IMPL(RtlTryEnterCriticalSection) { ENTER(RtlTryEnterCriticalSection); RET(!ctx.r3.u32 || CsTryEnter(ctx.r3.u32) ? 1 : 0); }
IMPL(KfAcquireSpinLock)                 { ENTER(KfAcquireSpinLock); uint8_t old = SetIrql(ctx, 2); SpinAcquire(ctx.r3.u32, ctx.r13.u32); RET(old); }
IMPL(KfReleaseSpinLock)                 { ENTER(KfReleaseSpinLock); SpinRelease(ctx.r3.u32); if (ctx.r4.u32 < 2) SetIrql(ctx, (uint8_t)ctx.r4.u32); RET(0); }
IMPL(KeAcquireSpinLockAtRaisedIrql)     { ENTER(KeAcquireSpinLockAtRaisedIrql); SpinAcquire(ctx.r3.u32, ctx.r13.u32); RET(0); }
IMPL(KeReleaseSpinLockFromRaisedIrql)   { ENTER(KeReleaseSpinLockFromRaisedIrql); SpinRelease(ctx.r3.u32); RET(0); }
IMPL(KeRaiseIrqlToDpcLevel) { ENTER(KeRaiseIrqlToDpcLevel); RET(SetIrql(ctx, 2)); }
IMPL(KfLowerIrql)           { ENTER(KfLowerIrql); SetIrql(ctx, (uint8_t)ctx.r3.u32); RET(0); }
IMPL(KeEnterCriticalRegion) { ENTER(KeEnterCriticalRegion); RET(0); }
IMPL(KeLeaveCriticalRegion) { ENTER(KeLeaveCriticalRegion); RET(0); }

// ---------------- threads ----------------
struct ThreadExit { uint32_t code; };
struct ThreadStart { KObject* obj; uint32_t xapi, start, param, stackSize, kthread, id; };
static std::atomic<uint32_t> g_threadIds{1};

// watchdog: what is every guest thread doing?
struct ThreadInfo { uint32_t id, start; const char* const* lastImport; HANDLE host = nullptr; std::atomic<bool> alive{true}; bool watchArmed = false;
                    const char* waitDesc = nullptr; const std::atomic<bool>* inWait = nullptr; const char* finalImport = nullptr; };
static std::mutex g_tiMutex;
static std::vector<ThreadInfo*> g_threads;
void RegisterThread(uint32_t id, uint32_t start)
{
    auto* ti = new ThreadInfo{ id, start, &g_lastImport };
    ti->waitDesc = t_waitDesc; ti->inWait = &t_inWait;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &ti->host,
                    THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0);
    std::lock_guard<std::mutex> lk(g_tiMutex); g_threads.push_back(ti);
}
// ---- Diagnostics: hardware watchpoint on the D3D frame-callback slot (context 0x828399E0 + 100) ----
// The callback resets the command-buffer object counter every frame. Something stops that after a game
// is started; the game reaches the slot through a TLS pointer, so the writer cannot be found statically.
// Every guest thread gets debug register DR0 = write watch on the slot; each write is logged with the
// writing game thread and its game call stack.
static const uint32_t kWatchGuestAddr = 0x828399E0 + 100;
static const uint32_t kWatchCounterAddr = 0x8370D788;   // command-buffer object hand-out counter
int GuestStackFromContext(const CONTEXT* ctx, uint32_t* out, int max);   // main.cpp
void Timeline(const char* fmt, ...);                                     // gpu.cpp
static void ArmWatch(HANDLE h)
{
    if (SuspendThread(h) == (DWORD)-1) return;
    CONTEXT c{}; c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (GetThreadContext(h, &c))
    {
        c.Dr0 = (DWORD64)(g_base + kWatchGuestAddr);
        c.Dr1 = (DWORD64)(g_base + kWatchCounterAddr);
        c.Dr7 = (c.Dr7 & ~0x00FF000Full) | 0x1ull | 0x4ull                 // L0, L1
              | (0x1ull << 16) | (0x3ull << 18)                             // DR0: write, 4 bytes
              | (0x1ull << 20) | (0x3ull << 22);                            // DR1: write, 4 bytes
        SetThreadContext(h, &c);
    }
    ResumeThread(h);
}
// Effects diagnostic (2026-12-01): the particle vertex "size" is written as 0.0. DR2 / DR3 watch one size dword of a
// particle vertex buffer through both views of physical memory (0xA0000000 and 0xC0000000 - the game may write
// through either); each write is logged with its value and the writing game function's call stack.
static std::atomic<uint32_t> g_vbWatchPhys{0};
static std::atomic<uint32_t> g_watchGuest{0};   // the guest address being watched (for reading the value back)
static void ArmVbWatch(HANDLE h, uint64_t a2, uint64_t a3)
{
    if (SuspendThread(h) == (DWORD)-1) return;
    CONTEXT c{}; c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (GetThreadContext(h, &c))
    {
        c.Dr2 = (DWORD64)(g_base + a2);
        c.Dr3 = (DWORD64)(g_base + a3);
        c.Dr7 = (c.Dr7 & ~0xFF0000F0ull) | 0x10ull | 0x40ull                 // L2, L3
              | (0x1ull << 24) | (0x3ull << 26)                             // DR2: write, 4 bytes
              | (0x1ull << 28) | (0x3ull << 30);                            // DR3: write, 4 bytes
        SetThreadContext(h, &c);
    }
    ResumeThread(h);
}
void WatchParticleWrite(uint32_t phys)   // renderer.cpp, once
{
    uint32_t expected = 0;
    if (!g_vbWatchPhys.compare_exchange_strong(expected, phys)) return;
    std::lock_guard<std::mutex> lk(g_tiMutex);
    DWORD self = GetCurrentThreadId();
    g_watchGuest = 0xA0000000u + phys;
    for (auto* ti : g_threads) if (ti->alive && ti->host && GetThreadId(ti->host) != self) ArmVbWatch(ti->host, 0xA0000000ull + phys, 0xC0000000ull + phys);
    Log(">> watching writes to particle size dword at physical %08X (both views)\n", phys);
}
// effects run 4: watch a guest address (plus its other physical view when it is in 0xA0000000-0xDFFFFFFF)
void WatchGuestWrite(uint32_t guest)
{
    uint32_t expected = 0;
    if (!g_vbWatchPhys.compare_exchange_strong(expected, 1)) return;
    uint64_t a3 = guest;
    if (guest >= 0xA0000000u && guest < 0xC0000000u) a3 = guest + 0x20000000ull;
    else if (guest >= 0xC0000000u && guest < 0xE0000000u) a3 = guest - 0x20000000ull;
    g_watchGuest = guest;
    std::lock_guard<std::mutex> lk(g_tiMutex);
    DWORD self = GetCurrentThreadId();
    for (auto* ti : g_threads) if (ti->alive && ti->host && GetThreadId(ti->host) != self) ArmVbWatch(ti->host, guest, a3);
    // the calling thread (a game thread) is armed through its own context on the next exception-free path: arm it via a helper thread
    HANDLE me = nullptr;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &me, THREAD_ALL_ACCESS, FALSE, 0);
    std::thread([me, guest, a3] { ArmVbWatch(me, guest, a3); CloseHandle(me); }).join();
    Log(">> watching writes to guest %08X (and %08llX)\n", guest, (unsigned long long)a3);
}
static LONG CALLBACK WatchHandler(EXCEPTION_POINTERS* ep)
{
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_SINGLE_STEP && (ep->ContextRecord->Dr6 & 0xC))
    {
        ep->ContextRecord->Dr6 = 0;
        static std::atomic<int> s_vlogs{0};
        uint32_t phys = g_watchGuest;
        uint32_t v = LD32(phys); float f; memcpy(&f, &v, 4);
        if (s_vlogs++ < 80)
        {
            uint32_t st[12]; int n = GuestStackFromContext(ep->ContextRecord, st, 12);
            char buf[200] = ""; for (int i = 0; i < n; i++) sprintf(buf + strlen(buf), "%s%08X", i ? " <- " : "", st[i]);
            Log(">> watched dword %08X written: %08X (%g), game thread %u, in %s\n", phys, v, (double)f, t_threadId, buf);
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !(ep->ContextRecord->Dr6 & 3))
        return EXCEPTION_CONTINUE_SEARCH;
    bool counterHit = (ep->ContextRecord->Dr6 & 2) != 0;
    ep->ContextRecord->Dr6 = 0;
    if (counterHit)
    {
        static std::atomic<int> s_clogs{0};
        uint32_t v = LD32(kWatchCounterAddr);
        Timeline("counter written: now %u (thread %u)", v, t_threadId);
        if (s_clogs++ < 150)
        {
            uint32_t st[12]; int n = GuestStackFromContext(ep->ContextRecord, st, 12);
            char buf[200] = ""; for (int i = 0; i < n; i++) sprintf(buf + strlen(buf), "%s%08X", i ? " <- " : "", st[i]);
            Log(">> object counter written at %llu ms: now %u, game thread %u, in %s\n",
                (unsigned long long)GetTickCount64(), v, t_threadId, buf);
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    static std::atomic<int> s_logs{0};
    uint32_t v = LD32(kWatchGuestAddr);
    Timeline("frame-callback slot written: now %08X (thread %u)", v, t_threadId);
    if (s_logs++ < 60)
    {
        uint32_t st[12]; int n = GuestStackFromContext(ep->ContextRecord, st, 12);
        char buf[200] = ""; for (int i = 0; i < n; i++) sprintf(buf + strlen(buf), "%s%08X", i ? " <- " : "", st[i]);
        Log(">> frame-callback slot written at %llu ms: now %08X, game thread %u, in %s\n",
            (unsigned long long)GetTickCount64(), v, t_threadId, buf);
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}
void GpuHookStatus();   // gpu.cpp: reports a constant upload that has been running for a long time
void StartWatchdog()
{
    RegisterThread(0, 0);   // main thread
    std::thread([] {
        AddVectoredExceptionHandler(1, WatchHandler);
        for (int tick = 1;; tick++)
        {
            for (int w = 0; w < 25; w++)   // arm new threads' watchpoints every 200 ms
            {
                Sleep(200);
                std::lock_guard<std::mutex> lk(g_tiMutex);
                for (auto* ti : g_threads) if (!ti->watchArmed && ti->alive && ti->host) { ArmWatch(ti->host); ti->watchArmed = true; }
            }
            std::lock_guard<std::mutex> lk(g_tiMutex);
            Log("-- watchdog %ds: %zu guest threads\n", tick * 5, g_threads.size());
            { extern void DumpImportCounts(int); if (tick % 4 == 0) DumpImportCounts(20); }
            for (auto* t : g_threads)
            {
                std::string where;
                if (t->alive && t->host && GetCurrentThreadId() != GetThreadId(t->host))
                {
                    uint32_t fns[10]; int n = CaptureGuestStack(t->host, fns, 10);
                    for (int i = 0; i < n; i++) { char b[24]; snprintf(b, sizeof b, "%ssub_%08X", i ? " <- " : "", fns[i]); where += b; }
                }
                Log("--   thread %u (start %08X) %s: last Xbox call %s%s%s\n", t->id, t->start,
                    t->alive ? "running" : "finished", *t->lastImport, where.empty() ? "" : " | in ", where.c_str());
                if (t->alive && t->inWait && *t->inWait && t->waitDesc)
                    Log("--       waiting on %s\n", t->waitDesc);
            }
            GpuHookStatus();
        }
    }).detach();
}

static void CallGuest(PPCContext& ctx, uint32_t addr)
{
    PPCFunc* fn = PPC_LOOKUP_FUNC(g_base, addr);
    if (!fn) { Log("!! no recompiled function at 0x%08X\n", addr); return; }
    fn(ctx, g_base);
}

static DWORD WINAPI HostThreadMain(LPVOID p)
{
    auto* ts = (ThreadStart*)p;
    { std::unique_lock<std::mutex> lk(g_km); g_kcv.wait(lk, [&] { return !ts->obj->suspended; }); }
    // On the Xbox a new (or just resumed) thread does not run the instant it is created: the creating thread keeps the
    // CPU until it blocks or its time slice ends. Games rely on that. Saints Row creates its audio worker, resumes it,
    // and only then registers the audio driver; the worker's first look at the driver handle must come after that.
    // Here the host thread could run first, see no handle, and quit - the audio callback then waited forever and the
    // intro cutscene never started (intermittent). A short delay restores the Xbox order.
    Sleep(2);
    RegisterThread(ts->id, ts->start);
    t_threadId = ts->id;
    void* mem = _aligned_malloc(sizeof(PPCContext), 0x40);
    auto* ctx = new (mem) PPCContext{};
    SetupGuestThread(*ctx, ts->stackSize < 0x40000 ? 0x40000 : ts->stackSize, ts->kthread);
    Log("   thread %u started at 0x%08X\n", ts->id, ts->start);
    try
    {
        if (ts->xapi) { ctx->r3.u64 = ts->start; ctx->r4.u64 = ts->param; CallGuest(*ctx, ts->xapi); }
        else { ctx->r3.u64 = ts->param; CallGuest(*ctx, ts->start); }
    }
    catch (const ThreadExit&) {}
    Log("   thread %u finished\n", ts->id);
    {
        std::lock_guard<std::mutex> lk(g_tiMutex);
        // this thread's thread_local data is freed when it exits: keep a copy of what the watchdog reads
        for (auto* t : g_threads)
            if (t->id == ts->id && t->alive)
            {
                t->finalImport = g_lastImport; t->lastImport = &t->finalImport;
                t->waitDesc = nullptr; t->inWait = nullptr; t->alive = false;
            }
    }
    { std::lock_guard<std::mutex> lk(g_km); ts->obj->signal = 1; SyncGuest(ts->obj); g_kcv.notify_all(); }
    return 0;
}

IMPL(ExCreateThread)   // (u32* handle, stackSize, u32* threadId, xapiStartup, start, param, flags)
{
    ENTER(ExCreateThread);
    auto* ts = new ThreadStart{};
    ts->xapi = ctx.r6.u32; ts->start = ctx.r7.u32; ts->param = ctx.r8.u32; ts->stackSize = ctx.r4.u32;
    ts->id = g_threadIds++;
    ts->kthread = AllocSystem(0x1000); GPtr(ts->kthread)[0] = 6;
    // KTHREAD+0x14C = thread id, +0x150 = start address (as Xenia). The game identifies threads by
    // KTHREAD+0x14C (sub_827166C0 "current thread"); with 0 everywhere every thread looked identical.
    ST32(ts->kthread + 0x14C, ts->id);
    ST32(ts->kthread + 0x150, ts->start);
    uint32_t h;
    {
        std::lock_guard<std::mutex> lk(g_km);
        auto* o = new KObject{}; o->kind = KObject::Thread; o->threadNum = (int32_t)ts->id; o->guestObj = ts->kthread; o->suspended = (ctx.r9.u32 & 1) != 0;
        g_byGuest[ts->kthread] = o; ts->obj = o; h = AddHandle(o);
    }
    if (ctx.r3.u32) ST32(ctx.r3.u32, h);
    if (ctx.r5.u32) ST32(ctx.r5.u32, ts->id);
    if (uint32_t procMask = (ctx.r9.u32 >> 24) & 0x3F) SetThreadProcessor(ts->kthread, (uint8_t)__builtin_ctz(procMask));
    Log("   creating thread %u: start 0x%08X param 0x%08X%s\n", ts->id, ts->start, ts->param, ts->obj->suspended ? " (suspended)" : "");
    HANDLE th = CreateThread(nullptr, 64 << 20, HostThreadMain, ts, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (th) CloseHandle(th);
    RET(S_SUCCESS);
}
IMPL(NtResumeThread) // (handle, prev*)
{
    ENTER(NtResumeThread);
    std::lock_guard<std::mutex> lk(g_km); KObject* o = FromHandle(ctx.r3.u32);
    if (ctx.r4.u32) ST32(ctx.r4.u32, o && o->suspended ? 1 : 0);
    if (o) { o->suspended = false; g_kcv.notify_all(); }
    TRACE("NtResumeThread %08X", ctx.r3.u32);
    RET(S_SUCCESS);
}
IMPL(KeResumeThread) // (KTHREAD*)
{
    ENTER(KeResumeThread);
    std::lock_guard<std::mutex> lk(g_km); KObject* o = FromGuest(ctx.r3.u32);
    if (o) { o->suspended = false; g_kcv.notify_all(); }
    RET(0);
}
IMPL(ExTerminateThread) // (exitCode)
{
    ENTER(ExTerminateThread);
    if (t_kthread == g_mainKThread) { Log("game asked to exit (code %u)\n", ctx.r3.u32); ExitProcess(ctx.r3.u32); }
    throw ThreadExit{ ctx.r3.u32 };
}
IMPL(ObReferenceObjectByHandle) // (handle, type, u32* object)
{
    ENTER(ObReferenceObjectByHandle);
    std::lock_guard<std::mutex> lk(g_km);
    uint32_t h = ctx.r3.u32;
    if (h == 0xFFFFFFFE) { ST32(ctx.r5.u32, t_kthread); RET(S_SUCCESS); }   // current thread
    KObject* o = FromHandle(h);
    if (!o) RET(S_BAD_HANDLE);
    if (!o->guestObj)
    {
        o->guestObj = AllocSystem(0x40);
        GPtr(o->guestObj)[0] = o->kind == KObject::Event ? (o->manual ? 0 : 1) : o->kind == KObject::Semaphore ? 5 :
                               o->kind == KObject::Mutant ? 2 : o->kind == KObject::Timer ? (o->manual ? 8 : 9) : 6;
        g_byGuest[o->guestObj] = o; SyncGuest(o);
    }
    ST32(ctx.r5.u32, o->guestObj); RET(S_SUCCESS);
}
IMPL(ObDereferenceObject) { ENTER(ObDereferenceObject); RET(0); }
IMPL(NtDuplicateObject)   { ENTER(NtDuplicateObject); if (ctx.r4.u32) ST32(ctx.r4.u32, ctx.r3.u32); RET(S_SUCCESS); }
IMPL(KeSetAffinityThread)       // (KTHREAD*, affinity mask) -> previous mask
{
    ENTER(KeSetAffinityThread);
    uint32_t mask = ctx.r4.u32 & 0x3F;
    uint8_t cpu = mask ? (uint8_t)__builtin_ctz(mask) : 0;
    uint8_t prev = SetThreadProcessor(ctx.r3.u32, cpu);
    RET(1u << prev);
}
IMPL(KeSetBasePriorityThread)   { ENTER(KeSetBasePriorityThread); RET(0); }
IMPL(KeQueryBasePriorityThread) { ENTER(KeQueryBasePriorityThread); RET(0); }
IMPL(KeSetDisableBoostThread)   { ENTER(KeSetDisableBoostThread); RET(0); }

// ---------------- kernel data imports (variables), filled the way Xenia does ----------------
// The XEX loader leaves each data-import slot holding its import record; the Xbox loader (and Xenia)
// replace it with the address of the kernel's variable. Without this, game code that reads e.g.
// VdHSIOCalibrationLock gets a garbage address.
struct XexVariableImport { uint32_t address; uint16_t ordinal; bool kernel; };
extern std::vector<XexVariableImport> g_xexVariableImports;   // patches/xex.cpp
static uint32_t g_timeStampBundle = 0;
static void StoreVersion(uint32_t a, uint16_t build) { ST16(a, 2); ST16(a + 2, 0); ST16(a + 4, build); ST16(a + 6, 0); }
void ResolveVariableImports()
{
    std::unordered_map<uint32_t, uint32_t> made;   // ordinal(+0x10000 for xam) -> variable address
    for (const auto& vi : g_xexVariableImports)
    {
        uint32_t key = vi.ordinal | (vi.kernel ? 0 : 0x10000);
        // Only these ordinals are variables (Xenia's export tables); the rest are functions, whose data
        // slot Xenia fills with a marker. Variables Xenia does not implement get 0xD000BEEF | ordinal<<16.
        static const uint16_t kKernelVars[] = { 0x00C, 0x00E, 0x012, 0x017, 0x01B, 0x01C, 0x036, 0x03A, 0x03E,
            0x059, 0x0AD, 0x0B5, 0x0CB, 0x106, 0x112, 0x156, 0x157, 0x158, 0x193, 0x1AE, 0x1AF, 0x1BE, 0x1BF,
            0x1C0, 0x1C1, 0x25C, 0x266, 0x26B, 0x26D, 0x26E, 0x2AB, 0x2DB, 0x2DC, 0x2F1, 0x345 };
        static const uint16_t kXamVars[] = { 0x3DB, 0xA29 };
        bool isVar = false;
        if (vi.kernel) { for (uint16_t o : kKernelVars) isVar |= o == vi.ordinal; }
        else           { for (uint16_t o : kXamVars) isVar |= o == vi.ordinal; }
        if (!isVar) { ST32(vi.address, 0xDEADC0DE); continue; }
        uint32_t v = made[key];
        const char* name = "unknown";
        if (!v)
        {
            v = AllocSystem(0x1000);               // zeroed
            if (vi.kernel) switch (vi.ordinal)
            {
            case 0x00C: name = "ExConsoleGameRegion"; ST16(v, 0xFFFF); break;
            case 0x00E: name = "ExEventObjectType"; break;
            case 0x012: name = "ExMutantObjectType"; break;
            case 0x017: name = "ExSemaphoreObjectType"; break;
            case 0x01B: name = "ExThreadObjectType"; break;
            case 0x01C: name = "ExTimerObjectType"; break;
            case 0x036: name = "IoCompletionObjectType"; break;
            case 0x03A: name = "IoDeviceObjectType"; break;
            case 0x03E: name = "IoFileObjectType"; break;
            case 0x059: name = "KeDebugMonitorData"; break;
            case 0x0AD: name = "KeTimeStampBundle"; g_timeStampBundle = v; break;
            case 0x106: name = "ObDirectoryObjectType"; break;
            case 0x112: name = "ObSymbolicLinkObjectType"; break;
            case 0x156: name = "XboxHardwareInfo"; ST32(v, 0x20); GPtr(v)[4] = 6; break;
            case 0x157: name = "XboxKrnlBaseVersion"; StoreVersion(v, 1888); break;
            case 0x158: name = "XboxKrnlVersion"; StoreVersion(v, 1888); break;
            case 0x193: name = "XexExecutableModuleHandle"; break;
            case 0x1AE: name = "ExLoadedCommandLine"; strcpy((char*)GPtr(v), "\"default.xex\""); break;
            case 0x1AF: name = "ExLoadedImageName"; break;
            case 0x1BE: name = "VdGlobalDevice"; break;
            case 0x1BF: name = "VdGlobalXamDevice"; break;
            case 0x1C0: name = "VdGpuClockInMHz"; ST32(v, 500); break;
            case 0x1C1: name = "VdHSIOCalibrationLock"; InitCS(v, 10000, 0); break;
            case 0x266: name = "KeCertMonitorData"; break;
            default: break;
            }
            made[key] = v;
            Log("data import %s ordinal 0x%X (%s) at slot %08X -> %08X\n", vi.kernel ? "xboxkrnl" : "xam",
                vi.ordinal, name, vi.address, v);
            if (!strcmp(name, "unknown"))
            {   // a variable Xenia does not implement either: same marker as Xenia
                v = 0xD000BEEF | ((vi.ordinal & 0xFFF) << 16); made[key] = v;
                Log("data import %s ordinal 0x%X is a variable we do not implement (like Xenia): marker %08X\n",
                    vi.kernel ? "xboxkrnl" : "xam", vi.ordinal, v);
            }
        }
        ST32(vi.address, v);
    }
    if (g_xexVariableImports.empty()) Log("!! no data imports found: the XEX loader patch is not active\n");
    if (g_timeStampBundle)
        std::thread([] {   // KeTimeStampBundle: interrupt time, system time (100 ns), tick count (ms)
            auto start = std::chrono::steady_clock::now();
            for (;;)
            {
                uint64_t up100ns = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
                                       std::chrono::steady_clock::now() - start).count() / 100;
                FILETIME ft; GetSystemTimeAsFileTime(&ft);
                ST64(g_timeStampBundle + 0, up100ns);
                ST64(g_timeStampBundle + 8, ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime);
                ST32(g_timeStampBundle + 16, (uint32_t)(up100ns / 10000));
                Sleep(1);
            }
        }).detach();
}
