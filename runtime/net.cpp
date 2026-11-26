// Networking: behave like an Xbox 360 that is offline (no Xbox Live). Sockets exist, sends "succeed",
// nothing is ever received. Most NetDll_* functions take a "caller" argument first (r3).
#include <atomic>
#include <cstring>
#include <initializer_list>
#include "runtime.h"

#define IMPL(name) PPC_FUNC(__imp__##name)
#define ENTER(name) g_lastImport = #name; LogImport(#name, ctx, true)

static constexpr uint32_t WSAEWOULDBLOCK = 10035, SOCKET_ERROR_ = 0xFFFFFFFF;
static thread_local uint32_t t_wsaError = 0;
static std::atomic<uint32_t> g_nextSocket{0x100};

IMPL(NetDll_XNetGetTitleXnAddr)   // (caller, XNADDR*) -> address status flags
{
    ENTER(NetDll_XNetGetTitleXnAddr);
    uint32_t a = ctx.r4.u32;
    if (a)
    {
        memset(GPtr(a), 0, 0x24);
        ST32(a + 0, 0x7F000001);                         // ina: 127.0.0.1
        static const uint8_t mac[6] = { 0x00, 0x22, 0x48, 0x01, 0x02, 0x03 };
        memcpy(GPtr(a + 0x0A), mac, 6);                  // abEnet
    }
    static bool once = false;
    if (!once) { once = true; Log("   network: reporting an offline console (local address only, no Xbox Live)\n"); }
    RET(0x66);   // XNET_GET_XNADDR_STATIC | GATEWAY | DNS | ETHERNET
}
IMPL(NetDll_XNetGetEthernetLinkStatus) { ENTER(NetDll_XNetGetEthernetLinkStatus); RET(0); }   // no cable
IMPL(NetDll_XNetGetConnectStatus)      { ENTER(NetDll_XNetGetConnectStatus); RET(3); }         // XNET_CONNECT_STATUS_LOST

IMPL(NetDll_socket)      { ENTER(NetDll_socket); RET(g_nextSocket++); }                    // (caller, af, type, protocol)
IMPL(NetDll_closesocket) { ENTER(NetDll_closesocket); RET(0); }
IMPL(NetDll_connect)     { ENTER(NetDll_connect); t_wsaError = WSAEWOULDBLOCK; RET(SOCKET_ERROR_); }
IMPL(NetDll_send)        { ENTER(NetDll_send); RET(ctx.r6.u32); }                           // (caller, s, buf, len, flags)
IMPL(NetDll_sendto)      { ENTER(NetDll_sendto); RET(ctx.r6.u32); }                         // (caller, s, buf, len, flags, to, tolen)
IMPL(NetDll_recv)        { ENTER(NetDll_recv); t_wsaError = WSAEWOULDBLOCK; RET(SOCKET_ERROR_); }
IMPL(NetDll_recvfrom)    { ENTER(NetDll_recvfrom); t_wsaError = WSAEWOULDBLOCK; RET(SOCKET_ERROR_); }
IMPL(NetDll_select)      // (caller, nfds, readfds, writefds, exceptfds, timeout): nothing is ever ready
{
    ENTER(NetDll_select);
    for (uint32_t s : { ctx.r5.u32, ctx.r6.u32, ctx.r7.u32 }) if (s) ST32(s, 0);   // fd_set.fd_count = 0
    RET(0);
}
IMPL(NetDll___WSAFDIsSet)     { ENTER(NetDll___WSAFDIsSet); RET(0); }
IMPL(NetDll_WSAGetLastError)  { ENTER(NetDll_WSAGetLastError); RET(t_wsaError ? t_wsaError : WSAEWOULDBLOCK); }
IMPL(NetDll_WSASetLastError)  { ENTER(NetDll_WSASetLastError); t_wsaError = ctx.r3.u32; RET(0); }
IMPL(NetDll_WSAWaitForMultipleEvents) { ENTER(NetDll_WSAWaitForMultipleEvents); RET(0x102); }   // WSA_WAIT_TIMEOUT
IMPL(NetDll_WSACreateEvent)   { ENTER(NetDll_WSACreateEvent); RET(NewHandle()); }
IMPL(NetDll_inet_addr)        // (const char*) -> IPv4 in network byte order (big-endian, as the Xbox stores it)
{
    ENTER(NetDll_inet_addr);
    const char* s = ctx.r3.u32 ? (const char*)GPtr(ctx.r3.u32) : "";
    uint32_t parts[4] = {}, n = 0, v = 0; bool digit = false;
    for (const char* p = s;; p++)
    {
        if (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); digit = true; }
        else if ((*p == '.' || *p == 0) && digit && n < 4 && v < 256) { parts[n++] = v; v = 0; digit = false; if (!*p) break; }
        else { n = 0; break; }
    }
    RET(n == 4 ? (parts[0] << 24 | parts[1] << 16 | parts[2] << 8 | parts[3]) : 0xFFFFFFFF);
}
