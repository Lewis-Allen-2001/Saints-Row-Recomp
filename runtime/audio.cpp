// Minimal XAudio render driver: keeps the audio clock running (the game's audio callback is
// called every 256 samples at 48 kHz = 5.33 ms) so audio-synced code like Bink video advances.
// Submitted sound is discarded for now.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <atomic>
#include <chrono>
#include <new>
#include <thread>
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
IMPL(XMACreateContext)  { ENTER(XMACreateContext); uint32_t c = AllocPhysical(0x40, 0x100); if (ctx.r3.u32) ST32(ctx.r3.u32, c); RET(c ? 0 : 0xC0000017); }
IMPL(XMAReleaseContext) { ENTER(XMAReleaseContext); RET(0); }
