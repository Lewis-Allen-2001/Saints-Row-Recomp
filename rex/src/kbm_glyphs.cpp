// kbm_glyphs.cpp - button prompts that follow the input device (R61): keyboard / mouse pictures when the keyboard
// or mouse was used last, the controller's buttons when the controller was.
//
// The approach is Saints Reborn's (by Whompay, Apache 2.0, see THIRD_PARTY_NOTICES.md; project/src/glyphs.cpp); this
// code is ours. The game draws its prompts from DXT textures (HUD sprite sheets, px_btn* textures, the button
// characters of its fonts). kbm_glyphs.bin next to the exe - made on the player's PC by tools/kbm_glyphs from their
// own game files - holds, per texture, the DXT blocks covering the buttons: the original and one version per control
// context (menus, on foot, vehicle, character creator), plus the texture's first 4 KB to find it by.
// A background thread finds the loaded textures in guest physical memory (only while keyboard pictures are wanted:
// a few scans after the device or context changes, then every 10 s for textures loaded later) and writes the wanted
// version. The SDK watches the memory of loaded textures for writes, from any thread, and uploads the new picture.
// When the game closes, SDK v0.15 frees that memory while this thread still runs: SaintsrowApp::OnTitleUnload takes
// the thread out of it first (KbmGlyphsLeaveMemory).

#include "sdk.h"

#include <rex/platform/file.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// VirtualQuery declared by hand: <windows.h> clashes with names in the SDK / generated headers.
extern "C" {
struct SrMemoryInfo {
  void* BaseAddress;
  void* AllocationBase;
  unsigned long AllocationProtect;
  unsigned short PartitionId;
  size_t RegionSize;
  unsigned long State, Protect, Type;
};
__declspec(dllimport) size_t __stdcall VirtualQuery(const void*, SrMemoryInfo*, size_t);
}

namespace {
constexpr unsigned long kMemCommit = 0x1000, kPageGuard = 0x100;
constexpr uint32_t kPhysicalSize = 0x20000000;
constexpr uint32_t kViews[3] = {0xA0000000, 0xC0000000, 0xE0000000};  // the physical memory's three guest views

struct Texture {
  char label[49] = {};
  uint32_t size = 0;
  bool small = false;                       // found by its first 64 bytes (a whole 4 KB isn't unique)
  std::vector<uint32_t> offsets;            // block offsets in the texture
  std::vector<std::vector<uint8_t>> data;   // per version: 16 bytes per block
};
std::vector<Texture> g_textures;
std::unordered_multimap<uint64_t, unsigned> g_keys, g_small_keys;  // first-4 KB / first-64-byte hash -> texture
// R63: the 8 bytes at +0x40 of each first-4 KB key page. The scan reads them before hashing a page (the profiler
// showed the scan's 16 scattered reads per page costing 6-11 % of a core every 5 s).
std::unordered_set<uint64_t> g_first;
uint64_t First(const uint8_t* p) {
  uint64_t v;
  std::memcpy(&v, p + 0x40, 8);
  return v;
}

struct Found {
  uint32_t address;
  unsigned texture;
};
std::vector<Found> g_found;  // worker thread only

std::atomic<uint8_t*> g_base{nullptr};
std::atomic<int> g_want{0};  // 0 = controller pictures, 1 + context = keyboard pictures
std::mutex g_in_memory;      // held while the worker looks at or writes guest memory
std::atomic<bool> g_leave{false};  // the memory goes away: end a scan early
std::once_flag g_start;

uint64_t Key(const uint8_t* p) {  // 16 samples over the first 4 KB
  uint64_t h = 0x9E3779B97F4A7C15ull;
  for (unsigned i = 0; i < 16; ++i) {
    uint64_t v;
    std::memcpy(&v, p + 0x40 + i * 0xF8, 8);
    h = (h ^ v) * 0x100000001B3ull;
    h ^= h >> 29;
  }
  return h;
}
uint64_t KeySmall(const uint8_t* p) {
  uint64_t h = 0xCBF29CE484222325ull;
  for (int i = 0; i < 64; i += 8) {
    uint64_t v;
    std::memcpy(&v, p + i, 8);
    h = (h ^ v) * 0x100000001B3ull;
    h ^= h >> 31;
  }
  return h;
}

bool Load() {
  const auto path = rex::platform::GetExecutableFolder() / "kbm_glyphs.bin";
  std::ifstream f(path, std::ios::binary);
  const auto read = [&f](void* to, size_t bytes) { return bool(f.read(static_cast<char*>(to), std::streamsize(bytes))); };
  if (!f) {
    REXLOG_INFO("[saintsrow] button prompts: {} not found (rex_setup.ps1 makes it); controller buttons only",
                path.string());
    return false;
  }
  char magic[4];
  uint32_t version = 0, count = 0, versions = 0;
  bool ok = read(magic, 4) && !std::memcmp(magic, "SRKB", 4) && read(&version, 4) && version == 1 && read(&count, 4) &&
            read(&versions, 4) && count < 256 && versions >= 2 && versions <= 8;
  for (uint32_t i = 0; ok && i < count; ++i) {
    Texture t;
    uint32_t blocks = 0, flags = 0;
    std::vector<uint8_t> page(4096);
    ok = read(t.label, 48) && read(&t.size, 4) && read(&blocks, 4) && blocks < 100000 && read(&flags, 4) &&
         read(page.data(), 4096);
    if (!ok) break;
    t.small = flags & 1;
    t.offsets.resize(blocks);
    ok = read(t.offsets.data(), size_t(blocks) * 4);
    for (uint32_t v = 0; ok && v < versions; ++v) {
      std::vector<uint8_t> d(size_t(blocks) * 16);
      ok = read(d.data(), d.size());
      t.data.push_back(std::move(d));
    }
    for (uint32_t o : t.offsets) ok = ok && o + 16 <= t.size;
    ok = ok && (t.small || t.size >= 4096);
    if (!ok) break;
    // The first page as it looks in each version: the texture is found again after a swap.
    const unsigned index = unsigned(g_textures.size());
    for (uint32_t v = 0; v < versions; ++v) {
      std::vector<uint8_t> pv = page;
      for (size_t b = 0; b < t.offsets.size(); ++b)
        if (t.offsets[b] + 16 <= 4096) std::memcpy(pv.data() + t.offsets[b], t.data[v].data() + b * 16, 16);
      auto& keys = t.small ? g_small_keys : g_keys;
      const uint64_t k = t.small ? KeySmall(pv.data()) : Key(pv.data());
      bool dup = false;
      for (auto [it, end] = keys.equal_range(k); it != end; ++it) dup = dup || it->second == index;
      if (!dup) keys.emplace(k, index);
      if (!t.small) g_first.insert(First(pv.data()));
    }
    g_textures.push_back(std::move(t));
  }
  if (!ok) {
    g_textures.clear();
    g_keys.clear();
    g_small_keys.clear();
    g_first.clear();
    REXLOG_WARN("[saintsrow] button prompts: {} is damaged; not used", path.string());
    return false;
  }
  REXLOG_INFO("[saintsrow] button prompts: {} textures with keyboard / mouse pictures loaded", g_textures.size());
  return true;
}

using sr::Host;
uint32_t Physical(uint32_t a) { return a >= 0xE0000000 ? a - 0xE0000000 + 0x1000 : a & 0x1FFFFFFF; }

// Which version all of a texture's button blocks show now (the wanted one first, versions can be equal), or -1.
int VersionOf(const uint8_t* tex, const Texture& t, int prefer) {
  auto all = [&](size_t v) {
    for (size_t b = 0; b < t.offsets.size(); ++b)
      if (std::memcmp(tex + t.offsets[b], t.data[v].data() + b * 16, 16)) return false;
    return true;
  };
  if (prefer >= 0 && size_t(prefer) < t.data.size() && all(size_t(prefer))) return prefer;
  for (size_t v = 0; v < t.data.size(); ++v)
    if (all(v)) return int(v);
  return -1;
}

void Note(uint8_t* base, uint32_t address, unsigned texture) {
  for (const Found& f : g_found)
    if (Physical(f.address) == Physical(address)) return;
  g_found.push_back({address, texture});
  REXLOG_INFO("[saintsrow] button prompts: {} found at {:08X}", g_textures[texture].label, address);
}

void Scan(uint8_t* base) {
  for (uint32_t view : kViews) {
    uint8_t* start = Host(base, view);
    uint8_t* end = start + kPhysicalSize;
    for (uint8_t* region = start; region < end;) {
      SrMemoryInfo mbi{};
      if (!VirtualQuery(region, &mbi, sizeof(mbi))) break;
      uint8_t* rend = std::min(end, (uint8_t*)mbi.BaseAddress + mbi.RegionSize);
      if (rend <= region) break;
      const unsigned long p = mbi.Protect & 0xFF;
      const bool readable = mbi.State == kMemCommit && !(mbi.Protect & kPageGuard) &&
                            (p == 0x02 || p == 0x04 || p == 0x20 || p == 0x40 || p == 0x08);
      if (readable)
        for (uint8_t* page = region; page + 0x1000 <= rend; page += 0x1000) {
          if (g_leave.load(std::memory_order_relaxed)) return;
          if (g_first.count(First(page)))
          for (auto [it, e] = g_keys.equal_range(Key(page)); it != e; ++it) {
            const Texture& t = g_textures[it->second];
            if (page + t.size <= rend && VersionOf(page, t, -1) >= 0)
              Note(base, view + uint32_t(page - start), it->second);
          }
          for (auto [it, e] = g_small_keys.equal_range(KeySmall(page)); it != e; ++it) {
            const Texture& t = g_textures[it->second];
            if (page + t.size <= rend && VersionOf(page, t, -1) >= 0)
              Note(base, view + uint32_t(page - start), it->second);
          }
        }
      region = rend;
    }
  }
}

void Worker() {
  using namespace std::chrono;
  static constexpr int kQuickScansMs[] = {0, 300, 700, 1500, 3000};  // menus load their textures a moment late
  auto next_scan = steady_clock::now();
  int quick = 0, last_want = -1;
  size_t last_count = SIZE_MAX;
  static const char* const kNames[] = {"controller", "keyboard (menus)", "keyboard (on foot)", "keyboard (vehicle)",
                                       "keyboard (creator)"};
  for (;;) {
    std::this_thread::sleep_for(milliseconds(100));
    const std::lock_guard in_memory(g_in_memory);
    uint8_t* base = g_base.load();
    if (!base) continue;
    const int want = g_want.load();
    const auto now = steady_clock::now();
    if (want != last_want) {
      last_want = want;
      quick = 0;
      next_scan = now;
    }
    // With the controller nothing needs finding: textures load with their own pictures, and the switched ones are
    // in the list.
    if (want != 0 && now >= next_scan) {
      if (quick + 1 < int(std::size(kQuickScansMs))) {
        next_scan = now + milliseconds(kQuickScansMs[quick + 1] - kQuickScansMs[quick]);
        ++quick;
      } else {
        next_scan = now + seconds(10);
      }
      Scan(base);
      if (g_found.size() != last_count) {
        last_count = g_found.size();
        REXLOG_INFO("[saintsrow] button prompts: {} textures found", g_found.size());
      }
    }
    for (size_t i = 0; i < g_found.size();) {
      const Texture& t = g_textures[g_found[i].texture];
      uint8_t* p = Host(base, g_found[i].address);
      const int have = VersionOf(p, t, want);
      if (have < 0) {  // unloaded or reused
        g_found.erase(g_found.begin() + i);
        continue;
      }
      if (have != want && size_t(want) < t.data.size()) {
        for (size_t b = 0; b < t.offsets.size(); ++b) std::memcpy(p + t.offsets[b], t.data[want].data() + b * 16, 16);
        REXLOG_INFO("[saintsrow] button prompts: {} -> {}", t.label, kNames[std::min(want, 4)]);
      }
      ++i;
    }
  }
}
}  // namespace

// From the controller read (kbm_layout.cpp), every poll: which device was used and the control context
// (0 menus, 1 on foot, 2 vehicle, 3 character creator).
void KbmGlyphsNoteInput(uint8_t* base, bool controller_used, bool kbm_used, int context) {
  std::call_once(g_start, [] {
    if (Load()) std::thread(Worker).detach();
  });
  if (g_textures.empty()) return;
  g_base.store(base, std::memory_order_relaxed);
  static int device = 0;  // the device used last
  if (controller_used && !kbm_used) device = 0;
  if (kbm_used && !controller_used) device = 1;
  g_want.store(device ? 1 + context : 0, std::memory_order_relaxed);
}

// SaintsrowApp::OnTitleUnload (the game's threads have stopped, its memory is freed next): returns when the worker is
// out of guest memory. It stays out until a game reads the controller again.
void KbmGlyphsLeaveMemory() {
  g_leave.store(true, std::memory_order_relaxed);
  const std::lock_guard in_memory(g_in_memory);
  g_base.store(nullptr);
  g_found.clear();
  g_leave.store(false, std::memory_order_relaxed);
}
