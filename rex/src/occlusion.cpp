// occlusion.cpp - lights, lens flares and car lights hidden behind buildings again.
//
// The game draws a light's glow / flare only when an occlusion query says some of it is visible. Two things made
// every query answer "visible":
//  1. The SDK gave up on real GPU queries early in the session and answered "visible" from then on
//     (SDK patch 0008 fixes that: results are written when the GPU has finished, without waiting).
//  2. The game's own IDirect3DQuery::GetData (sub_825D4748) returns "1 sample visible" without reading the result
//     whenever bit 0x02 of the device byte at +10809 is set (a "direct" mode). We run it with that bit clear for
//     occlusion queries (type 9), so it reads the real counts: the sum over the query's tiles of end - begin, or
//     "not ready yet" while the GPU hasn't written the result (the game then keeps its previous answer).
// Found by Saints Reborn by Whompay (Apache 2.0, see THIRD_PARTY_NOTICES.md); our implementation.
// real_occlusion = false restores the game's original GetData.

#include "generated/default/saintsrow_init.h"

#include <rex/cvar.h>
#include <rex/logging.h>

#include <cstdint>

REXCVAR_DEFINE_BOOL(real_occlusion, true, "Saints Row",
                    "Lights and flares behind buildings stay hidden (use the real occlusion query results)");

namespace {
uint32_t g_calls = 0, g_shortcut = 0, g_not_ready = 0, g_hidden = 0;
}  // namespace

REX_EXTERN(__imp__sub_825D4748);
REX_EXTERN(sub_825D4748) {  // IDirect3DQuery::GetData(query r3, out r4, ...)
  const uint32_t query = ctx.r3.u32;
  const uint32_t out = ctx.r4.u32;
  if (!REXCVAR_GET(real_occlusion) || !query || REX_LOAD_U32(query + 4) != 9) {
    __imp__sub_825D4748(ctx, base);
    return;
  }
  const uint32_t flags_addr = REX_LOAD_U32(query + 0) + 10809;
  const uint8_t flags = base[flags_addr];
  const bool shortcut = (flags & 0x02) != 0;
  if (shortcut) base[flags_addr] = uint8_t(flags & ~0x02);
  __imp__sub_825D4748(ctx, base);
  if (shortcut) base[flags_addr] = uint8_t(base[flags_addr] | 0x02);

  ++g_calls;
  if (shortcut) ++g_shortcut;
  if (ctx.r3.u32 == 1)
    ++g_not_ready;
  else if (out && REX_LOAD_U32(out) == 0)
    ++g_hidden;
  if (g_calls % 1000000 == 0) {  // the game asks ~17,000 times a second
    REXLOG_INFO("[saintsrow] occlusion: {} results - {} hidden, {} not ready yet; direct-mode shortcut was on for {}",
                g_calls, g_hidden, g_not_ready, g_shortcut);
  }
}
