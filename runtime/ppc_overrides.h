// Force-included into the recompiled game code (see CMakeLists.txt).
#pragma once
#include <cstdint>
#include <intrin.h>     // declare the real intrinsics first, so the macro below only affects the game code

struct PPCContext;

// Indirect calls (bctrl through function pointers) go through a checked helper: a bad pointer is
// logged and skipped instead of crashing on a wild function-table lookup.
void GuestIndirectCall(PPCContext& ctx, uint8_t* base, uint32_t target);
#define PPC_CALL_INDIRECT_FUNC(x) GuestIndirectCall(ctx, base, (uint32_t)(x))

// mftb (PowerPC time base) is emitted as __rdtsc(). The Xbox time base runs at 49.875 MHz,
// while the PC cycle counter runs at several GHz - return Xbox-rate ticks instead.
uint64_t GuestTimeBase();
#define __rdtsc() GuestTimeBase()

// Called by a switch statement whose value is outside its jump table (the game would crash here).
void GuestBadSwitch(uint32_t address, uint64_t value);
