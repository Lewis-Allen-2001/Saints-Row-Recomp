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

// MMIO stores (stores the recompiler marked as going to hardware registers): plain store as before, plus the XMA
// audio decoder sees its register writes (kick / lock / clear) the moment they happen, as on the real chip.
void GuestMmioStore32(uint8_t* base, uint32_t addr, uint32_t value);
#define PPC_MM_STORE_U32(x, y) GuestMmioStore32(base, (uint32_t)(x), (uint32_t)(y))
