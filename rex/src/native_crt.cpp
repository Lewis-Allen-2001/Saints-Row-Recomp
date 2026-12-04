// native_crt.cpp - the game's C library memset / memcpy run as host code (R63, optimisation).
//
// Idea and addresses from Saints Reborn by Whompay (Apache 2.0, see THIRD_PARTY_NOTICES.md); our implementation.
// Checked in our generated code:
//   sub_82702DD0  memset(dst r3, byte r4, len r5): byte stores up to a 4-byte boundary, 16-byte stw blocks, tail
//   sub_82702900  memcpy(dst r3, src r4, len r5): forward copy with ld / std blocks, returns dst (reloaded from -8(r1))
// Recompiled, each guest byte / word store is a separate host store with byte swaps; a block copy or fill gives the
// same bytes in guest memory (a fill writes the same byte everywhere; a copy moves bytes as they are). Both keep
// r3 = dst, as the originals return. Ranges we don't handle natively go to the original:
//   - crossing 0xE0000000 (the E physical view sits 0x1000 further on in host memory) or the end of the address space
//   - touching 0x7F000000-0x7FFFFFFF (GPU registers: those accesses are emulated one instruction at a time)
// memcpy uses memmove, which matches a forward copy whenever the ranges don't overlap.
// native_crt = false restores the recompiled functions (A/B).

#include "generated/default/saintsrow_init.h"

#include <rex/cvar.h>

#include <cstdint>
#include <cstring>

REXCVAR_DEFINE_BOOL(native_crt, true, "Saints Row",
                    "Run the game's memset / memcpy as native host code (false = the recompiled originals)");

namespace {
inline bool Plain(uint32_t a, uint32_t len) {
  const uint64_t end = uint64_t(a) + len;  // one past the last byte
  if (end > 0x100000000ull) return false;
  if (a < 0xE0000000u && end > 0xE0000000u) return false;
  if (a < 0x80000000u && end > 0x7F000000u) return false;
  return true;
}
inline uint8_t* Host(uint8_t* base, uint32_t a) { return base + a + (a >= 0xE0000000u ? 0x1000u : 0u); }
}  // namespace

REX_EXTERN(__imp__sub_82702DD0);
REX_EXTERN(sub_82702DD0) {  // memset(dst r3, byte r4, len r5)
  const uint32_t dst = ctx.r3.u32, len = ctx.r5.u32;
  if (!REXCVAR_GET(native_crt) || !Plain(dst, len)) {
    __imp__sub_82702DD0(ctx, base);
    return;
  }
  if (len) std::memset(Host(base, dst), int(ctx.r4.u32 & 0xFF), len);
}

REX_EXTERN(__imp__sub_82702900);
REX_EXTERN(sub_82702900) {  // memcpy(dst r3, src r4, len r5) -> dst
  const uint32_t dst = ctx.r3.u32, src = ctx.r4.u32, len = ctx.r5.u32;
  if (!REXCVAR_GET(native_crt) || !Plain(dst, len) || !Plain(src, len)) {
    __imp__sub_82702900(ctx, base);
    return;
  }
  if (len && dst != src) std::memmove(Host(base, dst), Host(base, src), len);
}
