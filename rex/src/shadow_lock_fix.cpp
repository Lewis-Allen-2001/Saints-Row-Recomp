// shadow_lock_fix.cpp - no freeze when the character shadow buffer runs out (2026-12-02).
//
// Facts from Saints Reborn by Whompay (Apache 2.0, see THIRD_PARTY_NOTICES.md); our own implementation.
// Two render-instance functions enter the instance's critical section, then allocate a buffer from the 2 MB "dupe anim
// shadows" pool (0x827DD130, reset every colour pass). When the pool is full they return 0 STILL HOLDING the lock,
// so the next job that wants that instance waits forever, then the render thread, then the game: the whole game
// freezes (long, crowded fights).
//   sub_822366B8 (a character's render instance): lock at +268, buffer at +264
//   sub_822335E8 (body / clothing pieces):        lock at +364, buffer at +360
// After the call: if it returned 0, got no buffer, and this thread now holds the lock one level deeper than before,
// the lock is left. The instance just isn't drawn that frame - which is what the game's own failure means.
// Xbox 360 critical section: +20 recursion count, +24 owning thread (guest KTHREAD).
// Setting: shadow_lock_fix (default true).

#include "generated/default/saintsrow_init.h"

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/system/xthread.h>

#include <atomic>
#include <cstdint>

REXCVAR_DEFINE_BOOL(shadow_lock_fix, true, "Saints Row",
                    "Release the lock the game keeps when the character shadow buffer is full (freeze fix)");

REX_EXTERN(__imp__RtlLeaveCriticalSection);

namespace {

std::atomic<uint32_t> g_released{0};

template <auto Original>
void Guarded(PPCContext& ctx, uint8_t* base, uint32_t lock_off, uint32_t buf_off) {
  if (!REXCVAR_GET(shadow_lock_fix)) {
    Original(ctx, base);
    return;
  }
  const uint32_t inst = ctx.r3.u32, cs = inst + lock_off;
  const auto* thread = rex::system::XThread::GetCurrentThread();
  const uint32_t me = thread ? thread->guest_object() : 0;
  const uint32_t owner_before = REX_LOAD_U32(cs + 24), depth_before = REX_LOAD_U32(cs + 20);
  Original(ctx, base);
  if (ctx.r3.u32 != 0 || me == 0 || REX_LOAD_U32(inst + buf_off) != 0) return;
  const uint32_t expected_depth = owner_before == me ? depth_before + 1 : 1u;
  if (REX_LOAD_U32(cs + 24) != me || REX_LOAD_U32(cs + 20) != expected_depth) return;
  const uint64_t r3 = ctx.r3.u64;
  ctx.r3.u64 = cs;
  __imp__RtlLeaveCriticalSection(ctx, base);
  ctx.r3.u64 = r3;
  const uint32_t n = g_released.fetch_add(1, std::memory_order_relaxed) + 1;
  if (n <= 5 || n % 1000 == 0) {
    REXLOG_INFO("[saintsrow] shadow buffer full: released a held lock ({} so far) - would have frozen", n);
  }
}

}  // namespace

REX_EXTERN(__imp__sub_822366B8);
REX_EXTERN(sub_822366B8) { Guarded<__imp__sub_822366B8>(ctx, base, 268, 264); }

REX_EXTERN(__imp__sub_822335E8);
REX_EXTERN(sub_822335E8) { Guarded<__imp__sub_822335E8>(ctx, base, 364, 360); }
