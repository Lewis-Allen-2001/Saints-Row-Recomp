// profiler.cpp - the game side of the sampling profiler (profiler_win.cpp, R63): the profile_log setting, the
// game's function table and the log. profile_log also turns on the SDK's slow-frame log (sdk-patches/0017), and the
// profiler adds what the threads did in each slow frame (R74).

#include "sdk.h"

#include <rex/platform/perf.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

SR_SETTING(bool, profile_log, false,
           "Sample all threads every 4 ms and log the busiest game functions every 10 s, and what took the time in "
           "every slow frame");

struct SrProfFn {
  uintptr_t host;
  uint32_t guest;
};
// profiler_win.cpp
void SrProfilerStart(std::vector<SrProfFn> fns, void (*log)(const std::string&), double (*slow_frame)());
void SrProfilerStop();

namespace {
void Log(const std::string& line) { REXLOG_INFO("[saintsrow] {}", line); }

// The slow frame that ended since the last call, in ms, or 0. The SDK counts them and gives the time of the last one.
double SlowFrame() {
  static std::optional<rex::platform::CounterID> count, time;  // there after the first slow frame
  static int64_t seen = 0;
  if (!count) count = rex::platform::FindCounter("slow_frames");
  if (!time) time = rex::platform::FindCounter("slow_frame_us");
  if (!count || !time) return 0.0;
  const int64_t now = rex::platform::GetCounter(*count);
  if (now == seen) return 0.0;
  seen = now;
  return double(rex::platform::GetCounter(*time)) / 1000.0;
}
}  // namespace

// Called every frame (frame_rate.cpp): starts the sampler the first time profile_log is on.
void ProfilerPoll() {
  static bool started = false;
  if (started || !SR_GET(profile_log)) return;
  started = true;
  std::vector<SrProfFn> fns;
  for (const PPCFuncMapping* m = kPPCFuncMappings;; ++m) {
    const auto& [addr, host] = *m;
    if (addr == 0) break;
    if (host) fns.push_back({reinterpret_cast<uintptr_t>(host), uint32_t(addr)});
  }
  if (sr::Get("gpu.xenos.log_slow_frames_ms") == "0") sr::Set("gpu.xenos.log_slow_frames_ms", "20");
  SrProfilerStart(std::move(fns), Log, SlowFrame);
}

// The game closes (SaintsrowApp::OnTitleUnload): no more thread stops while the SDK shuts down.
void ProfilerStop() { SrProfilerStop(); }
