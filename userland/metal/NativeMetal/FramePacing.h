// SPDX-License-Identifier: MIT
// FramePacing reports command-buffer GPU time and counts to the Metal Performance HUD.
// Metal.framework weak-imports the four FPCommandBuffer* C hooks (Mach-O symbols
// _FPCommandBuffer*) and FramePacing converts their mach_absolute_time ticks with
// FPScaleMachTimestamp: numer/denom * 1e-9 seconds per tick.
#pragma once
#include <cstdint>

#if defined(__APPLE__)
extern "C" {
void FPCommandBufferCreated(void *token, uint64_t creationTime) __attribute__((weak_import));
void FPCommandBufferCommitted(void *token) __attribute__((weak_import));
void FPCommandBufferScheduled(void *token, uint64_t kernelStartTime, uint64_t kernelEndTime) __attribute__((weak_import));
void FPCommandBufferCompleted(void *token, uint64_t gpuStartTime, uint64_t gpuEndTime) __attribute__((weak_import));
}
#endif

// The runtime's GPU times are seconds of CLOCK_UPTIME_RAW, the clock mach_absolute_time counts
// (metal2vulkan-runtime/src/gpu_time.rs:5,272,280,320,1279): convert back to Mach ticks for the
// FramePacing hooks. Non-positive times (failed, uncommitted) stay 0.
inline uint64_t nmb_frame_pacing_mach_ticks(double seconds, uint32_t numer, uint32_t denom) {
  if (!(seconds > 0.0))
    return 0;
  return (uint64_t)(seconds * 1e9 * (double)denom / (double)numer);
}

struct NmbFramePacingHooks {
  void (*created)(void *, uint64_t);
  void (*committed)(void *);
  void (*scheduled)(void *, uint64_t, uint64_t);
  void (*completed)(void *, uint64_t, uint64_t);
};

// One command buffer's four lifecycle reports: the same token in every call, null hooks ignored,
// and a single completed report (finish, or dealloc for one that never finished).
struct NmbFramePacingCommandBuffer {
  const NmbFramePacingHooks *hooks;
  void *token;
  bool completed;

  void created(uint64_t creationTime) const {
    if (hooks && hooks->created)
      hooks->created(token, creationTime);
  }
  void committed() const {
    if (hooks && hooks->committed)
      hooks->committed(token);
  }
  void scheduled(uint64_t kernelStartTime, uint64_t kernelEndTime) const {
    if (hooks && hooks->scheduled)
      hooks->scheduled(token, kernelStartTime, kernelEndTime);
  }
  void complete(uint64_t gpuStartTime, uint64_t gpuEndTime) {
    if (!hooks || !hooks->completed || completed)
      return;
    hooks->completed(token, gpuStartTime, gpuEndTime);
    completed = true;
  }
};
