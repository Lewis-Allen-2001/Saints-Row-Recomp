// XMA: the Xbox 360's hardware audio decoder, emulated.
//
// How the hardware is used (behaviour documented by Xenia's apu/ code, BSD licence; this is our own implementation):
//  - The kernel keeps an array of 64-byte decoder "contexts"; XMACreateContext hands one out. The decoder registers
//    (MMIO at 0x7FEA0000, register index * 4) hold the array's physical address (register 0x600), and the game
//    computes a context's number from its position in that array.
//  - The game fills a context (two input buffers of 2 KB XMA packets, an output ring of 256-byte blocks, offsets and
//    valid bits) and then writes a bit mask to a "kick" register (0x650 + n, contexts 32n..32n+31) to make the chip
//    decode it. "Lock" (0x690 + n) stops contexts, "Clear" (0x6A0 + n) resets them.
//  - The chip decodes packets into 16-bit big-endian PCM (stereo interleaved) in the output ring, moves the write
//    offset, drops the valid bit of each input buffer it has used up, and clears "output valid" when the ring is full.
// Our registers are plain memory, so a worker thread polls the kick/lock/clear registers every millisecond.
// The actual decoding uses FFmpeg's XMA2 decoder on whole 2 KB packets (build_exe.ps1 downloads FFmpeg).
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>
#include <string>
#include <cstdio>
#include "runtime.h"
#ifdef SR_HAVE_FFMPEG
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/log.h>
}
#endif

#define IMPL(name) PPC_FUNC(__imp__##name)
#define ENTER(name) g_lastImport = #name; LogImport(#name, ctx, true)

namespace {
constexpr uint32_t kRegs = 0x7FEA0000;                  // decoder registers (guest view)
constexpr uint32_t kRegContextArray = 0x600, kRegKick = 0x650, kRegLock = 0x690, kRegClear = 0x6A0;
constexpr int kContexts = 320;                          // 10 groups of 32
constexpr uint32_t kPacketBytes = 2048, kPacketBits = kPacketBytes * 8, kHeaderBits = 32;
constexpr uint32_t kBlockBytes = 256, kFrameSamples = 128;   // written in subframes of 128 samples: one 256-byte block per channel, so the ring fills exactly
constexpr int kRates[4] = { 24000, 32000, 44100, 48000 };

uint32_t RegAddr(uint32_t r) { return kRegs + r * 4; }
uint32_t Phys(uint32_t p) { return 0xA0000000u + (p & 0x1FFFFFFFu); }   // physical address -> our guest view

struct Context
{
    bool used = false, enabled = false, flushed = true, fedAny = false;
    int rate = 0, channels = 0;
    std::vector<int16_t> pending;                       // decoded, not yet written (host order, interleaved)
    uint64_t kicks = 0, framesOut = 0, packetsFed = 0, noOutput = 0, loops = 0;
    uint64_t decoderFail = 0, ringFull = 0, noInput = 0, passes = 0;
    bool stereo = false;
#ifdef SR_HAVE_FFMPEG
    AVCodecContext* av = nullptr;
    AVPacket* pkt = nullptr;
    AVFrame* frame = nullptr;
#endif
};

std::mutex g_xmaMutex;
Context g_ctx[kContexts];
uint32_t g_array = 0;                                   // guest address of the context array
std::atomic<bool> g_threadStarted{false};
int g_errors = 0;

// ---- context data (16 big-endian dwords) ----
struct Data
{
    uint32_t d[16];
    void Load(uint32_t a) { for (int i = 0; i < 16; i++) d[i] = LD32(a + i * 4); }
    void Store(uint32_t a) const { for (int i = 0; i < 16; i++) ST32(a + i * 4, d[i]); }
    uint32_t Get(int w, int bit, int n) const { return (d[w] >> bit) & ((1u << n) - 1); }
    void Set(int w, int bit, int n, uint32_t v) { uint32_t m = ((1u << n) - 1) << bit; d[w] = (d[w] & ~m) | ((v << bit) & m); }
    uint32_t PacketCount(int b) const { return b ? Get(1, 0, 12) : Get(0, 0, 12); }
    bool InputValid(int b) const { return Get(0, 20 + b, 1) != 0; }
    void SetInputValid(int b, bool v) { Set(0, 20 + b, 1, v); }
    uint32_t OutBlocks() const { return Get(0, 22, 5); }
    uint32_t OutWrite() const { return Get(0, 27, 5); }
    void SetOutWrite(uint32_t v) { Set(0, 27, 5, v); }
    uint32_t RateIndex() const { return Get(1, 27, 2); }
    bool Stereo() const { return Get(1, 29, 1) != 0; }
    bool OutValid() const { return Get(1, 31, 1) != 0; }
    void SetOutValid(bool v) { Set(1, 31, 1, v); }
    uint32_t ReadOffset() const { return Get(2, 0, 26); }
    void SetReadOffset(uint32_t v) { Set(2, 0, 26, v); }
    int Current() const { return (int)Get(4, 31, 1); }
    void SetCurrent(int b) { Set(4, 31, 1, (uint32_t)b); }
    uint32_t InputPtr(int b) const { return d[5 + b]; }
    uint32_t OutPtr() const { return d[7]; }
    uint32_t OutRead() const { return Get(9, 0, 5); }
    uint32_t LoopCount() const { return Get(0, 12, 8); }
    void SetLoopCount(uint32_t v) { Set(0, 12, 8, v); }
    uint32_t LoopStart() const { return Get(3, 0, 26); }   // bit offsets in the input buffer
    uint32_t LoopEnd() const { return Get(4, 0, 26); }
};

void SwapInput(Data& x)
{
    x.SetInputValid(x.Current(), false);
    x.SetCurrent(x.Current() ^ 1);
    x.SetReadOffset(kHeaderBits);
}

#ifdef SR_HAVE_FFMPEG
void FreeDecoder(Context& c)
{
    if (c.av) avcodec_free_context(&c.av);
    if (c.pkt) av_packet_free(&c.pkt);
    if (c.frame) av_frame_free(&c.frame);
    c.rate = c.channels = 0;
}
bool OpenDecoder(Context& c, int id, int rate, int channels)
{
    if (c.av && c.rate == rate && c.channels == channels) return true;
    FreeDecoder(c);
    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_XMA2);
    if (!codec) { if (g_errors++ < 5) Log("!! XMA: this FFmpeg has no XMA2 decoder\n"); return false; }
    c.av = avcodec_alloc_context3(codec);
    c.pkt = av_packet_alloc(); c.frame = av_frame_alloc();
    if (!c.av || !c.pkt || !c.frame) { FreeDecoder(c); return false; }
    c.av->sample_rate = rate;
    av_channel_layout_default(&c.av->ch_layout, channels);
    // XMA2WAVEFORMATEX extension (34 bytes): number of streams (one 1- or 2-channel stream per context), channel mask 0
    c.av->extradata = (uint8_t*)av_mallocz(34 + AV_INPUT_BUFFER_PADDING_SIZE);
    c.av->extradata_size = 34;
    c.av->extradata[0] = 1;
    if (int e = avcodec_open2(c.av, codec, nullptr); e < 0) { if (g_errors++ < 30) Log("!! XMA: context %d: decoder would not open for %d Hz, %d channels (error %d)\n", id, rate, channels, e); FreeDecoder(c); return false; }
    c.rate = rate; c.channels = channels; c.flushed = true;
    return true;
}
// Take every frame the decoder has ready and append it to pending (16-bit, interleaved)
void Drain(Context& c)
{
    while (avcodec_receive_frame(c.av, c.frame) == 0)
    {
        int n = c.frame->nb_samples, ch = std::min(c.channels, c.frame->ch_layout.nb_channels);
        size_t base = c.pending.size();
        c.pending.resize(base + (size_t)n * c.channels, 0);
        for (int k = 0; k < ch; k++)
        {
            const float* src = (const float*)c.frame->extended_data[k];   // FFmpeg's XMA decoder gives planar float
            for (int i = 0; i < n; i++)
            {
                float v = src[i] * 32767.0f;
                c.pending[base + (size_t)i * c.channels + k] = (int16_t)std::clamp(v, -32768.0f, 32767.0f);
            }
        }
        av_frame_unref(c.frame);
    }
}
#endif

// One pass of the decoder over a kicked context: fill its output ring as far as possible.
void Work(int id)
{
    Context& c = g_ctx[id];
    uint32_t addr = g_array + id * 64;
    Data x; x.Load(addr);
    if (!x.OutValid() || !x.OutBlocks()) { c.noOutput++; return; }
    int channels = x.Stereo() ? 2 : 1;
    c.passes++; c.stereo = channels == 2;
#ifdef SR_HAVE_FFMPEG
    if (!OpenDecoder(c, id, kRates[x.RateIndex()], channels)) { c.decoderFail++; return; }
#endif
    const uint32_t cap = x.OutBlocks() * kBlockBytes, frameBytes = kFrameSamples * 2 * channels;
    uint32_t w = x.OutWrite() * kBlockBytes, r = x.OutRead() * kBlockBytes;
    uint32_t used = (w + cap - r) % cap;                // write == read with "output valid" set means empty
    uint32_t space = cap - used;
    bool wrote = false;
    const bool streaming = x.PacketCount(0) == 1 && x.PacketCount(1) == 1;
    for (int guard = 0; guard < 4096; guard++)
    {
        // write one 128-sample subframe if we have it and there is room
        if (c.pending.size() >= (size_t)kFrameSamples * channels && space >= frameBytes)
        {
            uint8_t* out = GPtr(Phys(x.OutPtr()));
            for (uint32_t i = 0; i < kFrameSamples * channels; i++)
            {
                uint16_t v = (uint16_t)c.pending[i];
                out[(w + i * 2) % cap] = (uint8_t)(v >> 8); out[(w + i * 2 + 1) % cap] = (uint8_t)v;   // big-endian
            }
            c.pending.erase(c.pending.begin(), c.pending.begin() + kFrameSamples * channels);
            w = (w + frameBytes) % cap; space -= frameBytes; wrote = true; c.framesOut++;
            if (c.framesOut == 1) Log(">> XMA: context %d produced its first sound (%d Hz, %s)\n", id, kRates[x.RateIndex()], channels == 2 ? "stereo" : "mono");
            continue;
        }
        if (space < frameBytes) { c.ringFull++; break; }
        // need more samples: feed the next packet of the current input buffer
        int b = x.Current();
        if (!x.InputValid(b)) { if (x.InputValid(b ^ 1)) { x.SetCurrent(b ^ 1); x.SetReadOffset(kHeaderBits); continue; } }
        if (!x.InputValid(0) && !x.InputValid(1))
        {
#ifdef SR_HAVE_FFMPEG
            // input ran out: for a one-shot sound, flush the decoder's delay so its tail plays, then pad the last frame
            if (!streaming && c.fedAny && !c.flushed)
            {
                avcodec_send_packet(c.av, nullptr); Drain(c);
                avcodec_flush_buffers(c.av);
                c.flushed = true; c.fedAny = false;
                size_t rem = c.pending.size() % ((size_t)kFrameSamples * channels);
                if (rem) c.pending.resize(c.pending.size() + (size_t)kFrameSamples * channels - rem, 0);
                continue;
            }
#endif
            c.noInput++;
            break;
        }
        uint32_t packets = x.PacketCount(b), idx = x.ReadOffset() / kPacketBits;
        if (!packets || idx >= packets) { SwapInput(x); continue; }
        uint32_t ptr = x.InputPtr(b);
        if (!ptr) { SwapInput(x); continue; }
#ifdef SR_HAVE_FFMPEG
        if (av_new_packet(c.pkt, kPacketBytes) == 0)
        {
            memcpy(c.pkt->data, GPtr(Phys(ptr + idx * kPacketBytes)), kPacketBytes);
            int e = avcodec_send_packet(c.av, c.pkt);
            av_packet_unref(c.pkt);
            if (e < 0 && g_errors++ < 20) Log("!! XMA: context %d: packet %u rejected (%d)\n", id, idx, e);
            c.flushed = false; c.fedAny = true;
            Drain(c);
        }
#endif
        c.packetsFed++;
        // looping sound (XMASetLoopData): when the packet holding the loop end has been fed, go back to the packet
        // holding the loop start. Count 255 = loop forever. (Packet-accurate only: the hardware loops on exact
        // frames; FFmpeg resyncs on the packet jump, which may cost one frame.)
        uint32_t ls = x.LoopStart(), le = x.LoopEnd(), lc = x.LoopCount();
        if (lc && le > ls && le / kPacketBits == idx && ls / kPacketBits < packets)
        {
            if (lc != 255) x.SetLoopCount(lc - 1);
            x.SetReadOffset(ls / kPacketBits * kPacketBits + kHeaderBits);
            if (c.loops++ == 0) Log("   XMA: context %d loops (packets %u..%u, count %u)\n", id, ls / kPacketBits, idx, lc);
        }
        else if (idx + 1 >= packets) SwapInput(x);
        else x.SetReadOffset((idx + 1) * kPacketBits + kHeaderBits);
    }
    x.SetOutWrite(w / kBlockBytes);
    if (wrote && w == r) x.SetOutValid(false);           // ring full: the game hands it back later
    x.Store(addr);
}

void ClearContext(int id)
{
    uint32_t addr = g_array + id * 64;
    Data x; x.Load(addr);
    x.SetInputValid(0, false); x.SetInputValid(1, false); x.SetOutValid(false);
    x.SetReadOffset(0); x.Set(9, 0, 5, 0); x.SetOutWrite(0);
    x.Store(addr);
    Context& c = g_ctx[id];
    c.pending.clear();
#ifdef SR_HAVE_FFMPEG
    if (c.av) avcodec_flush_buffers(c.av);
#endif
    c.flushed = true; c.fedAny = false;
}

void XmaThread()
{
    timeBeginPeriod(1);
    for (;;)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        std::lock_guard<std::mutex> lk(g_xmaMutex);
        for (uint32_t g = 0; g < kContexts / 32; g++)
        {
            if (uint32_t v = __builtin_bswap32(LD32(RegAddr(kRegLock + g)))) { ST32(RegAddr(kRegLock + g), 0); for (; v; v &= v - 1) g_ctx[g * 32 + __builtin_ctz(v)].enabled = false; }
            if (uint32_t v = __builtin_bswap32(LD32(RegAddr(kRegClear + g)))) { ST32(RegAddr(kRegClear + g), 0); for (; v; v &= v - 1) ClearContext(g * 32 + __builtin_ctz(v)); }
            if (uint32_t v = __builtin_bswap32(LD32(RegAddr(kRegKick + g))))
            {
                ST32(RegAddr(kRegKick + g), 0);
                for (; v; v &= v - 1)
                {
                    int id = g * 32 + __builtin_ctz(v);
                    g_ctx[id].enabled = true;
                    if (g_ctx[id].kicks++ == 0) Log("   XMA: context %d kicked for the first time\n", id);
                }
            }
        }
        for (int id = 0; id < kContexts; id++)
            if (g_ctx[id].used && g_ctx[id].enabled) { g_ctx[id].enabled = false; Work(id); }   // one pass per kick
        // diagnostics: every 10 s, the non-zero decoder registers and the contexts in use (what the game wrote)
        static int s_tick = 0, s_dumps = 0;
        if (++s_tick % 10000 == 0 && s_dumps++ < 18)
        {
            std::string regs;
            for (uint32_t r = 0; r < 0x4000; r++)
            {
                uint32_t v = LD32(RegAddr(r)); if (!v) continue;
                char b[32]; snprintf(b, sizeof b, " %03X=%08X", r, v); regs += b;
                if (regs.size() > 1200) { regs += " ..."; break; }
            }
            Log("-- XMA registers (non-zero):%s\n", regs.c_str());
            int shown = 0, silent = 0, sounding = 0;
            for (int id = 0; id < kContexts; id++)
                if (g_ctx[id].used && g_ctx[id].kicks) (g_ctx[id].framesOut ? sounding : silent)++;
            Log("-- XMA: %d kicked contexts in use produce sound, %d kicked ones have not yet\n", sounding, silent);
            for (int id = 0; id < kContexts && shown < 12; id++)
            {
                if (!g_ctx[id].used || !g_ctx[id].kicks || (g_ctx[id].framesOut && !g_ctx[id].stereo)) continue;   // silent or stereo
                shown++;
                char b[600]; int o = snprintf(b, sizeof b, "--   XMA context %d %s: kicks %llu passes %llu | stopped: no output buffer %llu, decoder failed %llu, ring full %llu, no input %llu | packets fed %llu, frames out %llu |", id,
                                              g_ctx[id].stereo ? "stereo" : "mono", (unsigned long long)g_ctx[id].kicks, (unsigned long long)g_ctx[id].passes,
                                              (unsigned long long)g_ctx[id].noOutput, (unsigned long long)g_ctx[id].decoderFail,
                                              (unsigned long long)g_ctx[id].ringFull, (unsigned long long)g_ctx[id].noInput,
                                              (unsigned long long)g_ctx[id].packetsFed, (unsigned long long)g_ctx[id].framesOut);
                for (int k = 0; k < 10; k++) o += snprintf(b + o, sizeof b - o, " %08X", LD32(g_array + id * 64 + k * 4));
                Log("%s\n", b);
            }
        }
    }
}
} // namespace

// A write to an XMA register, seen the moment the game makes it (through PPC_MM_STORE_U32). Like the hardware (and
// Xenia), a kick is finished before the game's next instruction: the game reads the updated context right after.
static void XmaRegisterWrite(uint32_t reg, uint32_t value)
{
    // The game builds the mask as 1 << (context & 31) and writes it with stwbrx (byte-reversed store), so the
    // register holds the mask little-endian: what a guest load reads back is the mask byte-swapped.
    value = __builtin_bswap32(value);
    if (!value || !g_array) return;
    std::lock_guard<std::mutex> lk(g_xmaMutex);
    if (reg >= kRegKick && reg < kRegKick + kContexts / 32)
    {
        for (uint32_t v = value; v; v &= v - 1)
        {
            int id = (reg - kRegKick) * 32 + __builtin_ctz(v);
            if (g_ctx[id].kicks++ == 0) Log("   XMA: context %d kicked for the first time\n", id);
            if (g_ctx[id].used) Work(id);
        }
        ST32(RegAddr(reg), 0);
    }
    else if (reg >= kRegLock && reg < kRegLock + kContexts / 32)
    {
        for (uint32_t v = value; v; v &= v - 1) g_ctx[(reg - kRegLock) * 32 + __builtin_ctz(v)].enabled = false;
        ST32(RegAddr(reg), 0);
    }
    else if (reg >= kRegClear && reg < kRegClear + kContexts / 32)
    {
        for (uint32_t v = value; v; v &= v - 1) ClearContext((reg - kRegClear) * 32 + __builtin_ctz(v));
        ST32(RegAddr(reg), 0);
    }
}

void GuestMmioStore32(uint8_t* base, uint32_t addr, uint32_t value)
{
    // exactly what the default PPC_MM_STORE_U32 (= PPC_STORE_U32) does: store the value big-endian, so a guest load
    // (and our LD32) reads back `value`
    *(volatile uint32_t*)(base + addr) = __builtin_bswap32(value);
    static std::atomic<uint32_t> s_seen{0};
    if (addr >= kRegs && addr < kRegs + 0x10000)
    {
        if (s_seen++ == 0) Log("   XMA: register writes are now seen directly (first: %08X = %08X)\n", addr, value);
        XmaRegisterWrite((addr - kRegs) / 4, value);
    }
}

IMPL(XMACreateContext)   // (u32* contextOut) -> 0
{
    ENTER(XMACreateContext);
    std::lock_guard<std::mutex> lk(g_xmaMutex);
    if (!g_array)
    {
        // The game turns a context pointer into its number as (physical address / 64) & 0xFFFF - it does not
        // subtract the array base - so the array must start on a 4 MB boundary (64 bytes x 65536), as the real
        // kernel's is. (With it at 0x163D1000 the game kicked "context 62528+n" at register 0xDF2 instead of 0x650.)
        g_array = AllocPhysical(kContexts * 64, 0x400000);
        ST32(RegAddr(kRegContextArray), g_array & 0x1FFFFFFFu);   // physical address of the array
#ifdef SR_HAVE_FFMPEG
        av_log_set_level(AV_LOG_ERROR);
        Log("   XMA: decoder ready (FFmpeg %s), %d contexts at %08X\n", av_version_info(), kContexts, g_array);
#else
        Log("   XMA: built without FFmpeg - compressed sound stays silent\n");
#endif
    }
    int id = 0;
    while (id < kContexts && g_ctx[id].used) id++;
    if (id == kContexts) { Log("!! XMA: out of decoder contexts\n"); RET(0xC0000017); }
    g_ctx[id].used = true; g_ctx[id].enabled = false;
    uint32_t addr = g_array + id * 64;
    memset(GPtr(addr), 0, 64);
    if (ctx.r3.u32) ST32(ctx.r3.u32, addr);
    bool expected = false;
    if (g_threadStarted.compare_exchange_strong(expected, true)) std::thread(XmaThread).detach();
    RET(0);
}

IMPL(XMAReleaseContext)  // (context)
{
    ENTER(XMAReleaseContext);
    std::lock_guard<std::mutex> lk(g_xmaMutex);
    uint32_t a = ctx.r3.u32;
    if (g_array && a >= g_array && a < g_array + kContexts * 64)
    {
        Context& c = g_ctx[(a - g_array) / 64];
#ifdef SR_HAVE_FFMPEG
        FreeDecoder(c);
#endif
        c = Context{};
    }
    RET(0);
}
