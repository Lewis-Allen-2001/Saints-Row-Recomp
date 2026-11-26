#pragma once
#include <cstdint>
#include <cstdio>
#include "ppc_recomp_shared.h"

extern uint8_t* g_base;

inline uint8_t*  GPtr(uint32_t a) { return g_base + a; }
inline uint16_t  LD16(uint32_t a) { return __builtin_bswap16(*(uint16_t*)(g_base + a)); }
inline uint32_t  LD32(uint32_t a) { return __builtin_bswap32(*(uint32_t*)(g_base + a)); }
inline uint64_t  LD64(uint32_t a) { return __builtin_bswap64(*(uint64_t*)(g_base + a)); }
inline void ST16(uint32_t a, uint16_t v) { *(uint16_t*)(g_base + a) = __builtin_bswap16(v); }
inline void ST32(uint32_t a, uint32_t v) { *(uint32_t*)(g_base + a) = __builtin_bswap32(v); }
inline void ST64(uint32_t a, uint64_t v) { *(uint64_t*)(g_base + a) = __builtin_bswap64(v); }

void Log(const char* fmt, ...);
void LogImport(const char* name, PPCContext& ctx, bool implemented);
extern thread_local const char* g_lastImport;

// Guest memory regions
uint32_t AllocVirtual(uint32_t size, uint32_t align = 0x10000);   // 0x40000000 .. 0x70000000
uint32_t AllocPhysical(uint32_t size, uint32_t align = 0x1000);   // 0xA0000000 .. 0xC0000000
uint32_t AllocSystem(uint32_t size, uint32_t align = 0x1000);     // 0x70000000 .. 0x7F000000 (stacks, PCR, TLS)
uint32_t NewHandle();
void EnsureCommitted(uint32_t addr, uint32_t size);   // make guest pages usable by Windows APIs

// Sets up r1 (stack) and r13 (PCR/TLS) for a guest thread
void SetupGuestThread(PPCContext& ctx, uint32_t stackSize, uint32_t kthread = 0);
extern thread_local uint32_t t_kthread;     // this thread's guest KTHREAD
extern uint32_t g_mainKThread;
void SignalEventHandle(uint32_t handle);    // kernel_threads.cpp
uint8_t SetThreadProcessor(uint32_t kthread, uint8_t cpu);   // main.cpp: Xbox hardware thread 0-5
void StartWatchdog();                        // kernel_threads.cpp
void RegisterThread(uint32_t id, uint32_t start);   // add the calling thread to the watchdog
int CaptureGuestStack(void* hostThread, uint32_t* out, int max);   // main.cpp
void QueueApc(uint32_t routine, uint32_t arg1, uint32_t arg2, uint32_t arg3);   // to the calling thread
bool DeliverApcs(PPCContext& ctx);           // runs queued APCs; true if any ran

#define RET(x) do { ctx.r3.u64 = (uint64_t)(x); return; } while (0)
