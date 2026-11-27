// Minimal XAudio render driver: keeps the audio clock running (the game's audio callback is
// called every 256 samples at 48 kHz = 5.33 ms) so audio-synced code like Bink video advances.
// Submitted sound is discarded for now.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <atomic>
#include <chrono>
#include <new>
#include <thread>
#include <string>
#include <algorithm>
#include "runtime.h"

#define IMPL(name) PPC_FUNC(__imp__##name)
#define ENTER(name) g_lastImport = #name; LogImport(#name, ctx, true)

static std::atomic<uint32_t> g_audioCallback{0}, g_audioArg{0}, g_audioArgPtr{0};
static std::atomic<uint64_t> g_audioCalls{0};
static std::atomic<bool> g_audioRunning{false};
static std::atomic<uint64_t> g_audioFrames{0};
static std::atomic<bool> g_audioInCallback{false};
static std::atomic<DWORD> g_audioThreadId{0};

// One audio thread for the whole run. It only calls the game while a driver is registered.
// (Starting a new thread on each register let two threads run at once after the game
// re-registered, which broke the game's audio worker and froze loading.)
static void AudioThread()
{
    void* mem = _aligned_malloc(sizeof(PPCContext), 0x40);
    auto* ctx = new (mem) PPCContext{};
    SetupGuestThread(*ctx, 0x40000);
    g_lastImport = "(audio thread)";
    RegisterThread(900, 0x826230C8);
    g_audioThreadId = GetCurrentThreadId();
    auto next = std::chrono::steady_clock::now();
    for (;;)
    {
        next += std::chrono::microseconds(5333);
        std::this_thread::sleep_until(next);
        if (std::chrono::steady_clock::now() - next > std::chrono::milliseconds(100)) next = std::chrono::steady_clock::now();
        g_audioInCallback = true;
        if (!g_audioRunning) { g_audioInCallback = false; continue; }   // no driver registered right now
        uint32_t cb = g_audioCallback;
        PPCFunc* fn = cb ? PPC_LOOKUP_FUNC(g_base, cb) : nullptr;
        if (!fn) { g_audioInCallback = false; continue; }
        // The kernel passes the callback a pointer to a word holding the client's argument.
        ctx->r3.u64 = g_audioArgPtr;
        if (g_audioCalls == 0) Log(">> audio: calling the game's audio callback for the first time\n");
        fn(*ctx, g_base);
        g_audioInCallback = false;
        uint64_t n = ++g_audioCalls;
        if (n == 1 || n == 1000) Log(">> audio: callback called %llu times, %llu frames submitted so far\n",
                                     (unsigned long long)n, (unsigned long long)g_audioFrames.load());
    }
}
static std::atomic<bool> g_audioThreadStarted{false};

IMPL(XAudioRegisterRenderDriverClient)   // (u32* {callback, arg}, u32* driverOut)
{
    ENTER(XAudioRegisterRenderDriverClient);
    uint32_t wrapped = AllocSystem(16); ST32(wrapped, LD32(ctx.r3.u32 + 4));
    g_audioArg = LD32(ctx.r3.u32 + 4); g_audioArgPtr = wrapped; g_audioCallback = LD32(ctx.r3.u32);
    if (ctx.r4.u32) ST32(ctx.r4.u32, 0x41550000);
    Log("   audio driver registered: callback 0x%08X arg 0x%08X (sound output not implemented yet)\n", g_audioCallback.load(), g_audioArg.load());
    // Saints Row's audio handshake: the callback (sub_8260D180) marks itself busy (state+300 = its thread), sets event
    // 832AD680 to wake the audio worker (thread start 8260CAD8), and waits for the worker's reply on event 832AD65C;
    // then it clears the busy mark. The worker QUITS if it wakes and finds no callback busy - that is how the game
    // stops it, and on quitting it sets 832AD65C once more. That last reply is left signalled after the first audio
    // session ends (logos -> menus). In the next session the first callback then returns at once on the stale reply
    // and clears its busy mark while the new worker is just waking up: the worker sees "not busy", quits, and every
    // later callback waits forever for it. No audio clock -> the intro cutscene (synced to audio) never starts.
    // A fresh session starts with both handshake events clear, as it would on hardware.
    {
        extern int32_t ResetGuestEvent(uint32_t addr);
        int32_t reply = ResetGuestEvent(0x832AD65C), wake = ResetGuestEvent(0x832AD680);
        Log("   audio: handshake events at register: reply 832AD65C was %d, wake 832AD680 was %d (both cleared)\n", reply, wake);
    }
    g_audioRunning = true;
    bool expected = false;
    if (g_audioThreadStarted.compare_exchange_strong(expected, true)) std::thread(AudioThread).detach();
    RET(0);
}
extern std::atomic<bool> g_traceSync;
IMPL(XAudioUnregisterRenderDriverClient)
{
    ENTER(XAudioUnregisterRenderDriverClient);
    g_audioRunning = false;                      // stop calling the game: its callback data is freed after this
    // Like the real kernel, don't return while a callback is still running: the game's audio
    // shutdown assumes the callback has finished (otherwise its audio worker thread can miss
    // the quit signal and the game hangs forever).
    if (GetCurrentThreadId() != g_audioThreadId)
    {
        auto t0 = std::chrono::steady_clock::now();
        while (g_audioInCallback && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(3)) Sleep(1);
        if (g_audioInCallback) Log("!! audio callback still running 3 s after unregister\n");
    }
    Log("   audio driver unregistered by the game - callbacks stopped\n");
    RET(0);
}
IMPL(XAudioSubmitRenderDriverFrame)      // (driver, float* samples[256 x 6 channels])
{
    ENTER(XAudioSubmitRenderDriverFrame);
    uint64_t n = ++g_audioFrames;
    if (n == 1 || n % 2000 == 0) Log(">> audio: %llu frames submitted\n", (unsigned long long)n);
    RET(0);
}
IMPL(XAudioGetVoiceCategoryVolumeChangeMask) { ENTER(XAudioGetVoiceCategoryVolumeChangeMask); if (ctx.r4.u32) ST32(ctx.r4.u32, 0); RET(0); }
IMPL(XAudioGetVoiceCategoryVolume)           // (category, float* volume)
{
    ENTER(XAudioGetVoiceCategoryVolume);
    float one = 1.0f; uint32_t b; memcpy(&b, &one, 4); if (ctx.r4.u32) ST32(ctx.r4.u32, b); RET(0);
}
// XMA hardware decoder contexts: hand out zeroed blocks so callers get valid pointers.
static std::atomic<uint32_t> g_xmaContexts[64]; static std::atomic<int> g_xmaCount{0};
IMPL(XMACreateContext)
{
    ENTER(XMACreateContext);
    uint32_t c = AllocPhysical(0x40, 0x100); if (ctx.r3.u32) ST32(ctx.r3.u32, c);
    int i = g_xmaCount.fetch_add(1); if (i < 64) g_xmaContexts[i] = c;
    RET(c ? 0 : 0xC0000017);
}
// Diagnostics (watchdog): the XMA contexts the game set up, and the XMA decoder registers it wrote (0x7FEA0000 range,
// plain memory here - nothing decodes yet). Shows whether the game is waiting on the decoder to consume or produce.
void DumpXmaState()
{
    int n = std::min(g_xmaCount.load(), 64);
    Log("-- XMA: %d contexts\n", n);
    for (int i = 0; i < n; i++)
    {
        uint32_t c = g_xmaContexts[i]; if (!c) continue;
        char b[256]; int o = snprintf(b, sizeof b, "--   ctx %08X:", c);
        bool any = false;
        for (int k = 0; k < 16; k++) { uint32_t v = LD32(c + k * 4); if (v) any = true; o += snprintf(b + o, sizeof b - o, " %08X", v); }
        if (any) Log("%s\n", b);
    }
    std::string regs;
    for (uint32_t a = 0x7FEA0000; a < 0x7FEB0000; a += 4)
    {
        uint32_t v = LD32(a); if (!v) continue;
        char b[32]; snprintf(b, sizeof b, " +%04X=%08X", a - 0x7FEA0000, v); regs += b;
        if (regs.size() > 1500) { regs += " ..."; break; }
    }
    Log("--   XMA registers (non-zero):%s\n", regs.empty() ? " none" : regs.c_str());
}
IMPL(XMAReleaseContext) { ENTER(XMAReleaseContext); RET(0); }
