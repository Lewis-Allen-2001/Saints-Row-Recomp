// C runtime functions the kernel exports to the game: sprintf, _vsnprintf, __C_specific_handler
#include <string>
#include <functional>
#include "runtime.h"

// Formats a printf-style string using guest arguments. next() returns each argument as a 64-bit value.
static std::string GuestFormat(uint32_t fmtPtr, const std::function<uint64_t()>& next)
{
    std::string out;
    const char* f = (const char*)GPtr(fmtPtr);
    while (*f)
    {
        if (*f != '%') { out += *f++; continue; }
        const char* start = f++;
        if (*f == '%') { out += '%'; f++; continue; }
        while (*f && strchr("-+ #0", *f)) f++;
        if (*f == '*') { (void)next(); f++; } else while (isdigit((unsigned char)*f)) f++;
        if (*f == '.') { f++; if (*f == '*') { (void)next(); f++; } else while (isdigit((unsigned char)*f)) f++; }
        bool wide = false, ll = false;
        while (*f && strchr("hlLqjztI", *f))
        {
            if (*f == 'l') { if (f[1] == 'l') { ll = true; f++; } else wide = true; }
            if (*f == 'I' && f[1] == '6' && f[2] == '4') { ll = true; f += 2; }
            f++;
        }
        char conv = *f ? *f++ : 0;
        std::string spec(start, f - start), base;
        for (char c : spec) if (!strchr("hlLqjztI", c) && !(c == '6' || c == '4') ) base += c;
        // rebuild a host format without length modifiers (except ll for 64-bit ints)
        std::string h = std::string(start, f - start - 1);
        std::string clean; for (size_t i = 0; i < h.size(); i++) { char c = h[i]; if (strchr("hlLqjztI", c)) { if (c=='I') i += 2; continue; } clean += c; }
        char buf[512];
        uint64_t v = conv ? next() : 0;
        switch (conv)
        {
        case 'd': case 'i':
            snprintf(buf, sizeof buf, (clean + "lld").c_str(), ll ? (long long)v : (long long)(int32_t)v); break;
        case 'u': case 'x': case 'X': case 'o':
            snprintf(buf, sizeof buf, (clean + "ll" + conv).c_str(), ll ? (unsigned long long)v : (unsigned long long)(uint32_t)v); break;
        case 'c': snprintf(buf, sizeof buf, (clean + "c").c_str(), (int)(v & 0xFF)); break;
        case 'p': snprintf(buf, sizeof buf, "%08X", (uint32_t)v); break;
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A':
        { double d; memcpy(&d, &v, 8); snprintf(buf, sizeof buf, (clean + conv).c_str(), d); break; }
        case 's': case 'S':
        {
            uint32_t p = (uint32_t)v; std::string s;
            if (!p) s = "(null)";
            else if (wide || conv == 'S') { for (uint32_t i = 0; LD16(p + i * 2); i++) { uint16_t c = LD16(p + i * 2); s += c < 128 ? (char)c : '?'; } }
            else s = (const char*)GPtr(p);
            snprintf(buf, sizeof buf, (clean + "s").c_str(), s.c_str()); break;
        }
        case 'n': buf[0] = 0; break;
        default: buf[0] = 0; break;
        }
        out += buf;
    }
    return out;
}

// sprintf(char* buf, const char* fmt, ...) - varargs in r5..r10, then the caller's stack
PPC_FUNC(__imp__sprintf)
{
    g_lastImport = "sprintf"; LogImport("sprintf", ctx, true);
    uint64_t regs[6] = { ctx.r5.u64, ctx.r6.u64, ctx.r7.u64, ctx.r8.u64, ctx.r9.u64, ctx.r10.u64 };
    int i = 0; uint32_t sp = ctx.r1.u32;
    std::string s = GuestFormat(ctx.r4.u32, [&]() -> uint64_t {
        int k = i++; return k < 6 ? regs[k] : LD64(sp + 0x54 + (k - 6) * 8 - 4); });
    memcpy(GPtr(ctx.r3.u32), s.c_str(), s.size() + 1);
    ctx.r3.u64 = s.size();
}

// _vsnprintf(char* buf, size_t count, const char* fmt, va_list args) - va_list = 8-byte slots
PPC_FUNC(__imp___vsnprintf)
{
    g_lastImport = "_vsnprintf"; LogImport("_vsnprintf", ctx, true);
    uint32_t va = ctx.r6.u32; int i = 0;
    std::string s = GuestFormat(ctx.r5.u32, [&]() -> uint64_t { return LD64(va + 8 * i++); });
    uint32_t count = ctx.r4.u32;
    if (s.size() < count) { memcpy(GPtr(ctx.r3.u32), s.c_str(), s.size() + 1); ctx.r3.u64 = s.size(); }
    else { if (count) memcpy(GPtr(ctx.r3.u32), s.c_str(), count); ctx.r3.u64 = (uint64_t)(int64_t)-1; }
}

// Structured exception handling isn't emulated; tell the game to keep searching.
PPC_FUNC(__imp____C_specific_handler)
{
    g_lastImport = "__C_specific_handler"; LogImport("__C_specific_handler", ctx, false);
    ctx.r3.u64 = 1;   // ExceptionContinueSearch
}
