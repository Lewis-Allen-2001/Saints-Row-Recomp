// wait_spin.cpp - spin-then-block for three per-frame thread hand-overs (R52, frame-rate dips in busy areas).
//
// Idea and wait points from Saints Reborn by Whompay (Apache 2.0, see THIRD_PARTY_NOTICES.md); our implementation.
// The game's main and render threads hand work to the job threads and then wait for it with
// WaitForSingleObject(event, INFINITE) (sub_827174E8 -> WaitForSingleObjectEx sub_8271C2E8). When the work is nearly
// done, blocking costs a thread wake-up on top. Polling the same object with a zero timeout for a short time first
// is exactly the real wait when it succeeds (the object is consumed the same way); otherwise the normal blocking wait
// follows. Saints Reborn measured: frame kick 0.2-0.4 ms / frame (their default 100 us), render-thread job joins
// ~5 % faster. Wait points (return addresses into the game):
//   0x821894DC  frame kick: the main thread hands over the frame and waits             (wait_spin_kick_us)
//   0x82637174  job join: the main / render threads wait for a job they posted          (wait_spin_join_us)
//   0x82636958  worker idle: a job worker waits for the next job (off by default)       (wait_spin_worker_us)
// 0 turns one off. Every 2^16 waits per point the log shows how often the spin won.

#include "generated/default/saintsrow_init.h"

#include <rex/cvar.h>
#include <rex/logging.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <immintrin.h>

REXCVAR_DEFINE_INT32(wait_spin_kick_us, 100, "Saints Row",
                     "Frame kick wait (0x821894DC): poll this many microseconds before blocking (0 = off)")
    .range(0, 1000);
REXCVAR_DEFINE_INT32(wait_spin_join_us, 100, "Saints Row",
                     "Job join wait (0x82637174): poll this many microseconds before blocking (0 = off)")
    .range(0, 1000);
REXCVAR_DEFINE_INT32(wait_spin_worker_us, 0, "Saints Row",
                     "Job worker idle wait (0x82636958): poll this many microseconds before blocking (0 = off)")
    .range(0, 1000);

namespace {
constexpr uint32_t kWaitTimeout = 0x102;  // WAIT_TIMEOUT / STATUS_TIMEOUT
const char* const kNames[] = {"frame kick", "job join", "worker idle"};
std::atomic<uint64_t> g_won[3], g_lost[3];

void Count(int site, bool won) {
  const uint64_t w = won ? g_won[site].fetch_add(1, std::memory_order_relaxed) + 1
                         : g_won[site].load(std::memory_order_relaxed);
  const uint64_t l = won ? g_lost[site].load(std::memory_order_relaxed)
                         : g_lost[site].fetch_add(1, std::memory_order_relaxed) + 1;
  if (((w + l) & 0xFFFF) == 0)
    REXLOG_INFO("[saintsrow] wait spin {}: done during the spin {} / blocked after it {}", kNames[site], w, l);
}
}  // namespace

REX_EXTERN(__imp__sub_827174E8);
REX_EXTERN(sub_827174E8) {  // WaitForSingleObject(handle r3, milliseconds r4)
  int site = -1;
  int32_t us = 0;
  switch (uint32_t(ctx.lr)) {
    case 0x821894DC: site = 0; us = REXCVAR_GET(wait_spin_kick_us); break;
    case 0x82637174: site = 1; us = REXCVAR_GET(wait_spin_join_us); break;
    case 0x82636958: site = 2; us = REXCVAR_GET(wait_spin_worker_us); break;
    default: break;
  }
  if (site < 0 || us <= 0) {
    __imp__sub_827174E8(ctx, base);
    return;
  }
  const uint64_t handle = ctx.r3.u64, timeout = ctx.r4.u64, lr = ctx.lr;
  const auto end = std::chrono::steady_clock::now() + std::chrono::microseconds(us);
  for (;;) {
    ctx.r3.u64 = handle;
    ctx.r4.u64 = 0;  // poll
    ctx.lr = lr;
    __imp__sub_827174E8(ctx, base);
    if (ctx.r3.u32 != kWaitTimeout) {  // signalled (or failed, as the real wait would report): done
      Count(site, true);
      return;
    }
    if (std::chrono::steady_clock::now() >= end) break;
    for (int i = 0; i < 32; ++i) _mm_pause();
  }
  Count(site, false);
  ctx.r3.u64 = handle;
  ctx.r4.u64 = timeout;
  ctx.lr = lr;
  __imp__sub_827174E8(ctx, base);
}
