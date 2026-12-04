// profiler.cpp - the game side of the sampling profiler (profiler_win.cpp, R63): the profile_log setting, the
// game's function table and the log.

#include "generated/default/saintsrow_init.h"

#include <rex/cvar.h>
#include <rex/logging.h>

#include <cstdint>
#include <string>
#include <vector>

REXCVAR_DEFINE_BOOL(profile_log, false, "Saints Row",
                    "Sample all threads every 4 ms and log the busiest game functions every 10 s");

struct SrProfFn {
  uintptr_t host;
  uint32_t guest;
};
void SrProfilerStart(std::vector<SrProfFn> fns, void (*log)(const std::string&));  // profiler_win.cpp

namespace {
void Log(const std::string& line) { REXLOG_INFO("[saintsrow] {}", line); }
}  // namespace

// Called every frame (frame_rate.cpp): starts the sampler the first time profile_log is on.
void ProfilerPoll() {
  static bool started = false;
  if (started || !REXCVAR_GET(profile_log)) return;
  started = true;
  std::vector<SrProfFn> fns;
  for (const PPCFuncMapping* m = PPCFuncMappings;; ++m) {
    const auto& [addr, host] = *m;
    if (addr == 0) break;
    if (host) fns.push_back({reinterpret_cast<uintptr_t>(host), uint32_t(addr)});
  }
  SrProfilerStart(std::move(fns), Log);
}
