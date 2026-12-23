// SPDX-License-Identifier: MIT
// Host contract test for FramePacing command-buffer lifecycle reports and Mach tick conversion.

#include "FramePacing.h"

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

struct Event {
  int kind;
  void *token;
  uint64_t a, b;
};

static std::vector<Event> events;

static void onCreate(void *token, uint64_t creationTime) { events.push_back({1, token, creationTime, 0}); }
static void onCommitted(void *token) { events.push_back({2, token, 0, 0}); }
static void onScheduled(void *token, uint64_t start, uint64_t end) { events.push_back({3, token, start, end}); }
static void onCompleted(void *token, uint64_t start, uint64_t end) { events.push_back({4, token, start, end}); }

static void testMachTicks() {
  assert(nmb_frame_pacing_mach_ticks(0.0, 125, 3) == 0);
  assert(nmb_frame_pacing_mach_ticks(-1.0, 125, 3) == 0);
  assert(nmb_frame_pacing_mach_ticks(1.0, 125, 3) == 24000000ull);
  assert(nmb_frame_pacing_mach_ticks(2.5, 125, 3) == 60000000ull);
  assert(nmb_frame_pacing_mach_ticks(0.001, 125, 3) == 24000ull);
  assert(nmb_frame_pacing_mach_ticks(0.5, 1, 1) == 500000000ull);
  const uint64_t fractional = nmb_frame_pacing_mach_ticks(1.234567, 125, 3);
  const uint64_t expected = (uint64_t)std::llround(1.234567 * 1e9 * 3.0 / 125.0);
  assert(fractional <= expected + 1 && fractional + 1 >= expected);
  const double scale = 125.0 / 3.0 * 1e-9;
  assert(std::fabs((double)fractional * scale - 1.234567) <= 125.0 / 3.0 * 1e-9 + 1e-12);
}

static void testLifecycle() {
  events.clear();
  int dummy = 0;
  void *token = &dummy;
  const NmbFramePacingHooks hooks{onCreate, onCommitted, onScheduled, onCompleted};
  NmbFramePacingCommandBuffer cb{&hooks, token, false};
  cb.created(123);
  cb.committed();
  cb.scheduled(0, 0);
  cb.complete(456, 789);
  cb.complete(1, 2);
  assert(events.size() == 4);
  assert(events[0].kind == 1 && events[0].token == token && events[0].a == 123);
  assert(events[1].kind == 2 && events[1].token == token);
  assert(events[2].kind == 3 && events[2].token == token && events[2].a == 0 && events[2].b == 0);
  assert(events[3].kind == 4 && events[3].token == token && events[3].a == 456 && events[3].b == 789);
  assert(cb.completed);

  events.clear();
  NmbFramePacingCommandBuffer uncommitted{&hooks, token, false};
  uncommitted.created(10);
  uncommitted.complete(0, 0);
  uncommitted.complete(0, 0);
  assert(events.size() == 2);
  assert(events[1].kind == 4 && events[1].token == token && events[1].a == 0 && events[1].b == 0);
  assert(uncommitted.completed);

  events.clear();
  const NmbFramePacingHooks none{nullptr, nullptr, nullptr, nullptr};
  NmbFramePacingCommandBuffer nulls{&none, token, false};
  nulls.created(1);
  nulls.committed();
  nulls.scheduled(0, 0);
  nulls.complete(2, 3);
  assert(events.empty() && !nulls.completed);

  events.clear();
  const NmbFramePacingHooks onlyCreated{onCreate, nullptr, nullptr, nullptr};
  NmbFramePacingCommandBuffer partial{&onlyCreated, token, false};
  partial.created(1);
  partial.committed();
  partial.scheduled(0, 0);
  partial.complete(2, 3);
  assert(events.size() == 1 && events[0].kind == 1 && !partial.completed);
}

int main() {
  testMachTicks();
  testLifecycle();
  std::printf("PASS: metal frame-pacing lifecycle and mach tick conversion\n");
  return 0;
}
