// null_page.cpp - guest addresses 0x00000000-0x00FFFFFF read as zeros instead of crashing (roadmap step 2).
//
// Nothing is mapped at address 0 on the Xbox 360 either, but this port changes things the game never had to cope
// with (the wider frame in aspect_ratio.cpp, for one), and a read through a null pointer then ends the game - R39
// crashed reading guest 0xA8. Saints Reborn by Whompay (Apache 2.0, see THIRD_PARTY_NOTICES.md) commits this range
// as zero-filled memory; our implementation uses the SDK's own heap:
//  - the first 64 KB: the SDK commits it with no access when it sets up guest memory (runtime.protect_zero); that
//    setting is turned off, so it is readable / writable zeros;
//  - 0x00010000-0x00FFFFFF: allocated (reserve + commit, read / write) in the 4 KB-page heap before the game starts,
//    64 KB at a time. Only the game's own 4 KB-page allocations come from the bottom of that heap (the SDK's system
//    heap uses the top), and they now start above this range.
// A near-null WRITE doesn't crash either; it leaves non-zero bytes that later near-null reads would see. So the range
// is checked, 64 KB per frame, and the first non-zero byte found in each 64 KB is logged (evidence for the tests).

#include "sdk.h"

#include <rex/kernel/heap.h>
#include <rex/kernel/title_runtime.h>

#include <cstdint>
#include <cstring>

SR_SETTING(bool, null_page_zeros, true,
           "Guest addresses 0x00000000-0x00FFFFFF read as zeros instead of crashing (after a restart)");

namespace {
constexpr uint32_t kEnd = 0x01000000, kChunk = 0x10000, kChunks = kEnd / kChunk;
bool g_readable[kChunks] = {};  // chunks we can look at
bool g_reported[kChunks] = {};
bool g_active = false;
uint32_t g_next = 0;
int g_reports = 0;
}  // namespace

// SaintsrowApp::OnInit: before the SDK sets up guest memory.
void NullPageAtStartup() {
  if (SR_GET(null_page_zeros)) sr::Default("runtime.protect_zero", "false");
}

// SaintsrowApp::OnTitleLaunch: guest memory exists, no game code has run yet.
void NullPageCommit(rex::kernel::TitleRuntime& title) {
  if (!SR_GET(null_page_zeros)) return;
  g_readable[0] = sr::Get("runtime.protect_zero") == "false";
  // The runtime hands out its guest address space through the smaller ISystemHeap interface.
  auto& memory = static_cast<rex::kernel::GuestAddressSpace&>(title.GetGuestHeap());
  rex::kernel::BaseHeap* heap = memory.LookupHeap(kChunk);
  uint32_t committed = 0;
  for (uint32_t i = 1; i < kChunks; ++i) {
    g_readable[i] =
        heap && heap->AllocFixed(i * kChunk, kChunk, kChunk,
                                 rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
                                 rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite);
    committed += g_readable[i] ? 1 : 0;
  }
  g_active = true;
  REXLOG_INFO("[saintsrow] null page: guest 00000000-0000FFFF {}, 00010000-00FFFFFF {} of {} x 64 KB read as zeros",
              g_readable[0] ? "reads as zeros" : "still PROTECTED", committed, kChunks - 1);
}

// Every frame (game thread, frame_rate.cpp): look through one 64 KB of the range for bytes something wrote.
void NullPagePerFrame(uint8_t* base) {
  if (!g_active || g_reports >= 16) return;
  const uint32_t i = g_next;
  g_next = (g_next + 1) % kChunks;
  if (!g_readable[i] || g_reported[i]) return;
  const uint8_t* p = base + i * kChunk;
  for (uint32_t o = 0; o < kChunk; o += 8) {
    uint64_t v;
    std::memcpy(&v, p + o, 8);
    if (!v) continue;
    while (p[o] == 0) ++o;
    g_reported[i] = true;
    ++g_reports;
    REXLOG_WARN("[saintsrow] null page: guest {:08X} = {:02X} - something wrote near address 0", i * kChunk + o,
                p[o]);
    return;
  }
}
