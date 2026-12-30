// SPDX-License-Identifier: BSD-2-Clause-Patent
// CPU demand of an SCMI performance domain.
//
// The cores of a domain share one clock, so the domain must run fast enough
// for the most demanding task on any of its cores. Busy time per core over a
// sampling window loses a task that moves between cores: a thread that never
// stops running but hops between two cores leaves each of them partly idle,
// and the window says neither core needs the clock. The demand has to follow
// the task. The scheduler reports every context switch to the performance
// controller (sched_perfcontrol csw), with the thread's own controller state;
// from those on-core intervals each thread keeps a utilisation that travels
// with it, as Linux PELT does (kernel/sched/pelt.c): geometric decay with a
// 32 ms half-life, running time adds, waiting and sleeping time decays.
// In addition, each core maintains decaying per-CPU runqueue busy utilisation
// across multi-thread handoffs (effective_util = max(cpu_rq_util, thread_util))
// so rapid WindowServer / Metal / worker context switches do not reset core
// demand, plus a decaying ~1.69 GHz interactive activity floor subordinate to
// Sm8750Thermal's thermal ceiling.
#pragma once
#include <stdint.h>
#include "Scmi.h"

namespace sm8750thermal::governor {

constexpr unsigned kFracBits = 30;
constexpr uint64_t kOneFrac = uint64_t(1) << kFracBits;
constexpr uint32_t kUtilOne = 1u << 20;   // thread utilisation 1.0
constexpr uint32_t kSlotOne = 1u << 10;   // per-core snapshot 1.0

// Interactive burst activity floor (~1.69 GHz Oryon Prime OPP 3 / 1.79 GHz Perf OPP 7),
// score decays with halfLife/4 (8 ms). Idle releases the floor immediately.
constexpr uint32_t kInteractiveFloorKhz = 1689600;
constexpr uint32_t kInteractiveThreshold = 512;
constexpr uint32_t kInteractiveMax = 1024;
constexpr uint32_t kHandoffBoost = 384;
constexpr uint32_t kRapidWakeBoost = 256;
// Per-domain touch/keyboard/trackpad input boost for 200 ms (Linux cpu-boost's window), strictly subordinate to
// thermalCapKhz via effectiveTargetKhz. Every touch frame renews it, so it holds both clusters through a whole gesture:
// the lowest OPPs at or above 2.4 GHz, where the firmware's energy model prices a unit of work 25 % (Perf) and 41 %
// (Prime) below 3.072 / 3.8016 GHz; demand above it still raises the clock.
constexpr uint32_t kInputBoostFloorPerfKhz = 2400000;
constexpr uint32_t kInputBoostFloorPrimeKhz = 2438400;
constexpr uint32_t kInputBoostDurationMs = 200;

// Storage commands in flight ask for the same floor: a thread that waits for the disk loads its core too little for the clock to
// follow, and each wait then costs more CPU time (Linux: schedutil's iowait boost).
constexpr uint32_t boostTargetKhz(unsigned domain)
{
  return domain ? kInputBoostFloorPrimeKhz : kInputBoostFloorPerfKhz;
}

// macOS Low Power Mode's ceiling on both clusters, rounded down to each domain's SCMI levels (Perf 2.4, Prime 2.2464 GHz):
// the efficiency knee of the firmware's energy model, the same one the input boost floor above stops at.
constexpr uint32_t kLowPowerCapKhz = 2400000;

// The ceiling in force: the user's cap*_khz (0 none) and Low Power Mode's, whichever is lower.
constexpr uint32_t effectiveCapKhz(uint32_t userCapKhz, bool lowPower)
{
  return lowPower && (!userCapKhz || userCapKhz > kLowPowerCapKhz) ? kLowPowerCapKhz : userCapKhz;
}

constexpr uint32_t effectiveTargetKhz(uint32_t thermalCapKhz, uint32_t utilFreqKhz, uint32_t interactiveFloorKhz)
{
  const uint32_t demand = utilFreqKhz > interactiveFloorKhz ? utilFreqKhz : interactiveFloorKhz;
  return (thermalCapKhz && demand > thermalCapKhz) ? thermalCapKhz : demand;
}

// 2^(-k/32), 2^(-k/1024) and 2^(-k/32768) in Q30, k = 0..31.
constexpr uint32_t kHalf32[32] = {
  1073741824, 1050733751, 1028218693, 1006186087, 984625594, 963527098, 942880699, 922676710,
  902905651, 883558244, 864625413, 846098274, 827968132, 810226483, 792865000, 775875538,
  759250125, 742980960, 727060411, 711481005, 696235434, 681316545, 666717336, 652430958,
  638450708, 624770026, 611382493, 598281827, 585461881, 572916640, 560640218, 548626854};
constexpr uint32_t kHalf1024[32] = {
  1073741824, 1073015252, 1072289173, 1071563584, 1070838486, 1070113879, 1069389763, 1068666136,
  1067942999, 1067220351, 1066498193, 1065776523, 1065055341, 1064334647, 1063614442, 1062894723,
  1062175491, 1061456746, 1060738488, 1060020715, 1059303428, 1058586627, 1057870310, 1057154479,
  1056439131, 1055724268, 1055009888, 1054295992, 1053582579, 1052869649, 1052157201, 1051445235};
constexpr uint32_t kHalf32768[32] = {
  1073741824, 1073719111, 1073696399, 1073673687, 1073650976, 1073628265, 1073605554, 1073582844,
  1073560135, 1073537426, 1073514718, 1073492010, 1073469302, 1073446595, 1073423888, 1073401182,
  1073378477, 1073355772, 1073333067, 1073310363, 1073287659, 1073264956, 1073242253, 1073219551,
  1073196849, 1073174148, 1073151447, 1073128747, 1073106047, 1073083348, 1073060649, 1073037950};

// What remains after dt of something that halves every halfLife (same units), in Q30.
inline uint64_t remains(uint64_t dt, uint64_t halfLife)
{
  if (!halfLife) return 0;
  uint64_t halvings = dt / halfLife;
  if (halvings >= kFracBits) return 0;
  uint64_t step = ((dt - halvings * halfLife) * 32768 + halfLife / 2) / halfLife;
  if (step >= 32768) { step = 0; ++halvings; }
  uint64_t f = kHalf32[step >> 10];
  f = (f * kHalf1024[(step >> 5) & 31] + kOneFrac / 2) >> kFracBits;
  f = (f * kHalf32768[step & 31] + kOneFrac / 2) >> kFracBits;
  return f >> halvings;
}

inline uint32_t grow(uint32_t util, uint32_t one, uint64_t f)
{
  return one - uint32_t((uint64_t(one - util) * f + kOneFrac / 2) >> kFracBits);
}
inline uint32_t fade(uint32_t util, uint64_t f)
{
  return uint32_t((uint64_t(util) * f + kOneFrac / 2) >> kFracBits);
}
inline uint32_t moveToward(uint32_t util, uint32_t target, uint64_t f)
{
  const uint64_t num = uint64_t(util) * f + uint64_t(target) * (kOneFrac - f) + kOneFrac / 2;
  return uint32_t(num >> kFracBits);
}

// Hardware rate limit matching Linux drivers/cpufreq/scmi-cpufreq.c + drivers/cpufreq/cpufreq.c
// cpufreq_policy_transition_delay_us(): FC rate_limit if nonzero, else SCMI domain rate_limit_us
// if nonzero, else 1.5x max-OPP transition latency (defaulting to CPUFREQ_DEFAULT_TRANSITION_LATENCY_NS = 1000 us).
// It holds for rising and falling alike (kernel/sched/cpufreq_schedutil.c sugov_should_update_freq).
constexpr uint32_t kDefaultLatencyUs = 1000;
inline uint32_t rateLimitUs(const scmi::Domain &dom, uint32_t fcRateLimitUs = 0)
{
  if (fcRateLimitUs) return fcRateLimitUs;
  if (dom.rateLimitUs) return dom.rateLimitUs;
  const uint32_t latUs = (dom.count && dom.levels[dom.count - 1].latencyUs)
                             ? dom.levels[dom.count - 1].latencyUs
                             : kDefaultLatencyUs;
  const uint32_t delayUs = latUs + (latUs >> 1);
  return delayUs ? delayUs : kDefaultLatencyUs;
}

// Kept in the thread's perfcontrol state (<= 64 B); only the core switching the thread touches it.
struct ThreadLoad {
  uint64_t stamp;    // last update; 0 before the first switch seen
  uint32_t util;     // wall-clock PELT, kUtilOne = always running
  uint32_t fiUtil;   // frequency-invariant PELT (kernel/sched/pelt.c), kUtilOne = 100% at max OPP
  uint32_t fiEst;    // UTIL_EST EWMA of fiUtil (kernel/sched/fair.c util_est_update)
  uint32_t lastCore;  // CPU + 1, zero before first dispatch
};

// One core. slot/fiSlot = (stamp - base) << 12 | running << 11 | utilisation in kSlotOne units.
struct CoreLoad {
  uint64_t slot;
  uint64_t fiSlot;
  uint64_t burstSlot;      // (stamp - base) << 14 | last increment << 12 | eligible << 11 | score
  uint64_t rqSlot;        // runqueue only, no migrating thread estimate
  uint64_t origin;        // same switch stamp, both utilization seed masks and migration flags
  uint64_t shortSlot;     // switch ms, window clock, flags and load (one atomic snapshot)
  uint32_t windowEpoch;  // publish a new epoch only after its first snapshot
  uint64_t windowStart, runningTime;
  uint64_t rqStamp;        // single-writer (core csw): last runqueue busy update
  uint64_t lastIdleStamp;  // single-writer (core csw): timestamp when core entered idle
  uint32_t rqUtil;         // single-writer (core csw): decaying per-CPU busy wall util (kUtilOne)
  uint32_t rqFiUtil;       // single-writer (core csw): decaying per-CPU busy freq-invariant util (kUtilOne)
  uint32_t peak;           // kSlotOne units
  bool rqRunning;          // single-writer (core csw): whether a non-idle thread was running
  bool enteredMoved;       // single-writer: previous dispatch on this core
};

constexpr unsigned kTargetPermille = 800, kBoostPermille = 900;
constexpr uint32_t PriorFull = 1u<<10, Rising = 1u<<11, Running = 1u<<12,
                   Moved = 1u<<13, Critical = 1u<<14, Gap = 1u<<15;
// Both SCMI tables use multiples of 19.2 MHz (tests/envelope_governor.cpp).
// A byte per window preserves both bases in one snapshot. Round unknown rates down.
constexpr uint32_t kWindowUnitKhz = 19200;
constexpr uint32_t windowCode(uint32_t khz)
{
  return khz / kWindowUnitKhz > UINT8_MAX ? UINT8_MAX : khz / kWindowUnitKhz;
}

struct PrimeFeedback {
  uint64_t last = 0, until = 0, credit = 0;
  uint32_t fast = 0, slow = 0;
  bool armed = true;
  unsigned target(uint64_t now, uint64_t ms, uint32_t wall)
  {
    if (!ms) return 800;
    if (!last) {
      last = now;
      // A single sample at profile entry cannot confirm sustained demand.
      fast = 0;
      slow = wall;
      credit = 48 * ms;
    }
    if (now > last && now - last >= ms) {
      const uint64_t dt = now - last;
      last = now;
      fast = moveToward(fast, wall, remains(dt, 8 * ms));
      slow = moveToward(slow, wall, remains(dt, 64 * ms));
      credit += dt / 25 * 3;
      if (credit > 48 * ms) credit = 48 * ms;
      if (fast <= slow + kSlotOne / 20) {
        armed = true;
        until = 0;
      } else if (armed && fast >= slow + kSlotOne / 5 && now >= until) {
        armed = false;
        if (credit >= 16 * ms) {
          credit -= 16 * ms;
          until = now + 16 * ms;
        }
      }
    }
    if (now < until || slow >= kSlotOne * 95 / 100) return 800;
    return slow < kSlotOne / 2 ? 920 : 880;
  }
};

enum Cause : unsigned { Load, Saturated, Interactive, Input, Ceiling, Prediction, Sustained, Causes };

struct Demand {
  enum { Jump = 1, Wall, Invariant, Equal };
  static constexpr unsigned Queue = 1, Leaving = 2, Entering = 4, Estimate = 8, MovedIn = 256, MovedOutSeed = 512;
  uint64_t cores = 0, slot = 0;
  unsigned path = 0, projected = 0;
};

class Tracker {
 public:
  static constexpr unsigned kCores = 64;
  uint64_t halfLife = 0;   // timestamp units
  uint64_t base = 0;       // a timestamp before the first switch
  uint64_t inputBoostUntilAbs = 0, lastInputAbs = 0;
  bool storageBusy = false;
  CoreLoad cores[kCores]{};
  unsigned adaptive = 0;
  mutable unsigned gate = 0, generation = 0;
  mutable PrimeFeedback feedback{};
  mutable uint64_t reasons[5]{}; // normal, saturated, interactive, input, cap

  uint32_t peakWall(uint64_t mask, uint64_t now) const
  {
    uint32_t peak = 0;
    for (; mask; mask &= mask - 1) {
      const uint64_t slot = __atomic_load_n(&cores[__builtin_ctzll(mask)].slot, __ATOMIC_RELAXED);
      const uint64_t stamp = base + (slot >> 12);
      const uint64_t f = now > stamp ? remains(now - stamp, halfLife) : kOneFrac;
      const uint32_t u = slot & 2047;
      const uint32_t wall = slot & 2048 ? grow(u, kSlotOne, f) : fade(u, f);
      if (wall > peak) peak = wall;
    }
    return peak;
  }

  // Equal weight within one clock domain. Never charge a migrated thread
  // to both the old core and the new one via its traveling utilization.
  unsigned occupancy(uint64_t mask, uint64_t now, uint64_t *peaks = nullptr) const
  {
    unsigned sum = 0, count = 0;
    if (peaks) peaks[0] = peaks[1] = 0;
    for (; mask; mask &= mask-1) {
      const auto &core = cores[__builtin_ctzll(mask)];
      const auto slot = __atomic_load_n(&core.rqSlot, __ATOMIC_RELAXED);
      const uint64_t stamp = base + (slot >> 12);
      const uint64_t f = now > stamp ? remains(now-stamp, halfLife) : kOneFrac;
      const unsigned u = slot & 2047;
      const unsigned busy = slot & 2048 ? grow(u, kSlotOne, f) : fade(u, f);
      sum += busy;
      if (peaks && (slot & 2048)) {
        const unsigned load = busy*1000/kSlotOne;
        if (load > peaks[0]) peaks[0] = load;
        const uint64_t hint = __atomic_load_n(&core.shortSlot, __ATOMIC_RELAXED);
        if ((hint & (Running | Critical)) == (Running | Critical) && load > peaks[1]) peaks[1] = load;
      }
      ++count;
    }
    return count ? sum*1000/(count*kSlotOne) : 0;
  }

  bool boostInput(uint64_t now, uint64_t durationAbs)
  {
    if (!durationAbs) return false;
    if (__atomic_load_n(&adaptive, __ATOMIC_ACQUIRE) && halfLife) {
      // Overlapping stock holds form one stream. Give its leading edge
      // one utilization half-life, then let runnable work set both clocks.
      uint64_t last = __atomic_load_n(&lastInputAbs, __ATOMIC_RELAXED);
      do {
        if (now <= last) return false;
      } while (!__atomic_compare_exchange_n(&lastInputAbs, &last, now, true,
                                             __ATOMIC_RELAXED, __ATOMIC_RELAXED));
      if (last && now - last < durationAbs) return false;
      if (durationAbs > halfLife) durationAbs = halfLife;
    }
    const uint64_t until = now + durationAbs;
    uint64_t prev = __atomic_load_n(&inputBoostUntilAbs, __ATOMIC_RELAXED);
    while (until > prev &&
           !__atomic_compare_exchange_n(&inputBoostUntilAbs, &prev, until, true, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
    }
    return true;
  }

  uint32_t boostFloorKhz(unsigned domain, uint64_t now) const
  {
    if (__atomic_load_n(&storageBusy, __ATOMIC_ACQUIRE)) return boostTargetKhz(domain);
    const uint64_t until = __atomic_load_n(&inputBoostUntilAbs, __ATOMIC_ACQUIRE);
    return (until && now < until) ? boostTargetKhz(domain) : 0u;
  }

  // A switch on core `cpu` at `now`; nullptr for the idle thread. `on` had been runnable for `onWait`.
  void contextSwitch(unsigned cpu, uint64_t now, ThreadLoad *off, ThreadLoad *on,
                     uint32_t curKhz = 0, uint32_t maxKhz = 0, bool floorEligible = true, uint64_t onWait = 0,
                     bool criticalTask = false, bool nonUI = false, bool prime = false)
  {
    if (cpu >= kCores) return;
    CoreLoad &core = cores[cpu];
    const uint32_t scale =
        (maxKhz && curKhz) ? (curKhz >= maxKhz ? kUtilOne : uint32_t(uint64_t(kUtilOne) * curKhz / maxKhz))
                           : kUtilOne;

    // Update decaying per-CPU runqueue busy utilisation before switching threads so multi-thread
    // handoffs (WindowServer -> Metal -> worker) preserve core busy demand instead of resetting.
    if (core.rqStamp && now > core.rqStamp) {
      const uint64_t rf = remains(now - core.rqStamp, halfLife);
      if (off != nullptr || core.rqRunning) {
        core.rqUtil = grow(core.rqUtil, kUtilOne, rf);
        core.rqFiUtil = moveToward(core.rqFiUtil, scale, rf);
      } else {
        core.rqUtil = fade(core.rqUtil, rf);
        core.rqFiUtil = fade(core.rqFiUtil, rf);
      }
    }
    const bool sameCore = on && on->lastCore == cpu+1;
    const bool moved = on && on->lastCore && !sameCore;
    const bool runnable = on && on->stamp && now > on->stamp && now - on->stamp <= onWait;
    if (on) on->lastCore = cpu+1;
    const uint64_t ms = halfLife / 32;
    const unsigned epoch = __atomic_load_n(&adaptive, __ATOMIC_RELAXED);
    bool carryMigration = false;
    if (ms && epoch) {
      // The core owns the integrator. Readers only see a single packed
      // snapshot. Split long runs at the last two 8 ms boundaries in O(1).
      const uint64_t width = 8*ms;
      const uint64_t old = __atomic_load_n(&core.shortSlot, __ATOMIC_RELAXED);
      // Readers need the previous load only for these two comparisons.
      unsigned history = old & (Running-1u);
      uint64_t completed = uint8_t(old >> 16), open = uint8_t(old >> 24);
      const bool changed = __atomic_load_n(&core.windowEpoch, __ATOMIC_RELAXED) != epoch;
      const bool reset = !core.windowStart || now < core.rqStamp || changed;
      if (reset) {
        completed = 0;
        open = windowCode(curKhz);
        core.windowStart = now;
        core.runningTime = history = 0;
      }
      const uint64_t n = (now-core.windowStart)/width;
      if (n) {
        const uint64_t boundary = core.windowStart+width;
        if (core.rqRunning) core.runningTime += boundary-core.rqStamp;
        const unsigned load = unsigned(core.runningTime*1000/width);
        const unsigned full = core.rqRunning ? 1000 : 0;
        const unsigned recent = n == 1 ? load : full;
        const unsigned prior = n == 1 ? history & 1023 : n == 2 ? load : full;
        history = recent | (prior >= kBoostPermille ? PriorFull : 0u) | (recent > prior ? Rising : 0u);
        // Commit the same basis used when another core projected this
        // window before the switch. Never compound a projected request.
        completed = open;
        open = windowCode(curKhz);
        core.windowStart += n*width;
        core.runningTime = core.rqRunning ? now-core.windowStart : 0;
      } else if (core.rqRunning && core.rqStamp && core.rqStamp >= core.windowStart) {
        core.runningTime += now-core.rqStamp;
      }
      // Do not bridge two old hot windows across a mostly idle partial one.
      const uint64_t idle = now-core.windowStart-core.runningTime;
      const bool gap = idle*1000 > width*(1000-kBoostPermille);
      const unsigned flags = (on ? Running : 0u) | (moved ? Moved : 0u) |
                             (criticalTask ? Critical : 0u) | (gap ? Gap : 0u);
      // Round start up, observation down. Never credit a partial ms.
      const uint64_t startMs = now/ms + (now%ms != 0);
      const uint64_t snapshot = (startMs<<32) | (open<<24) | (completed<<16) | flags | history;
      __atomic_store_n(&core.shortSlot, snapshot, __ATOMIC_RELAXED);
      if (changed) __atomic_store_n(&core.windowEpoch, epoch, __ATOMIC_RELEASE);
      if (moved) {
        // Migration contributes no burst credit. A continuous Prime handoff can
        // still use the destination's own decaying floor at the current request.
        carryMigration = prime && off && floorEligible && !reset && curKhz == kInteractiveFloorKhz;
        floorEligible = false;
      }
    } else if (core.windowStart) {
      core.windowStart = 0;
      __atomic_store_n(&core.shortSlot, 0ULL, __ATOMIC_RELAXED);
    }
    core.rqStamp = now;
    core.rqRunning = (on != nullptr);
    const uint32_t rqWallSlot = core.rqUtil >> 10;
    const uint32_t rqFiSlot = core.rqFiUtil >> 10;

    uint32_t leftWall = 0, leftFi = 0;
    if (off) {
      if (off->stamp && now > off->stamp) {
        const uint64_t f = remains(now - off->stamp, halfLife);
        off->util = grow(off->util, kUtilOne, f);
        off->fiUtil = moveToward(off->fiUtil, scale, f);
      }
      off->stamp = now;
      if (off->fiUtil > off->fiEst) off->fiEst = off->fiUtil;
      leftWall = off->util >> 10;
      leftFi = off->fiUtil >> 10;
      const uint32_t peakWall = leftWall > rqWallSlot ? leftWall : rqWallSlot;
      uint32_t seen = __atomic_load_n(&core.peak, __ATOMIC_RELAXED);
      while (peakWall > seen &&
             !__atomic_compare_exchange_n(&core.peak, &seen, peakWall, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
      }
    }

    const uint64_t since = now > base ? now - base : 0;
    const uint64_t prevBurstSlot = __atomic_load_n(&core.burstSlot, __ATOMIC_RELAXED);
    const uint64_t bStamp = base + (prevBurstSlot >> 14);
    uint32_t burst = uint32_t(prevBurstSlot & 2047u);
    if (!off && on && halfLife && core.lastIdleStamp && now >= core.lastIdleStamp &&
        (now - core.lastIdleStamp) >= (halfLife >> 4)) {
      // Clear stale burst history when waking from >= 2 ms idle so periodic background timers
      // across the 6-core cluster cannot accumulate into a permanent 1.69 GHz cluster floor.
      burst = 0;
    } else if (halfLife && now > bStamp) {
      burst = fade(burst, remains(now - bStamp, halfLife >> 2));
    }
    uint64_t source = 0;
    if (on && floorEligible) {
      if (off) {
        // A runnable NONUI worker resuming on the same Prime core has
        // contributed queue load. Let prior credit decay across preemption.
        if (!(epoch && prime && nonUI && sameCore && runnable)) {
          burst += kHandoffBoost;
          source = 1;
        }
      } else if (halfLife && core.lastIdleStamp && now >= core.lastIdleStamp &&
                 (now - core.lastIdleStamp) < (halfLife >> 5)) {
        burst += kRapidWakeBoost;
        source = 2;
      }
    }
    if (burst > kInteractiveMax) burst = kInteractiveMax;
    const uint64_t burstActive = (on && floorEligible) ? (1u << 11) : 0u;
    uint64_t nextBurstSlot = (since << 14) | (source << 12) | burstActive | burst;
    if (carryMigration && (prevBurstSlot & (1u << 11)) && burst >= kInteractiveThreshold) {
      // Clear the increment tag but keep the decay origin. Repeated short
      // migrations must not round the same few microseconds away each time.
      nextBurstSlot = prevBurstSlot & ~(uint64_t(3) << 12);
    }
    __atomic_store_n(&core.burstSlot, nextBurstSlot, __ATOMIC_RELAXED);

    const uint32_t idleWall = rqWallSlot > leftWall ? rqWallSlot : leftWall;
    const uint32_t idleFi = rqFiSlot > leftFi ? rqFiSlot : leftFi;
    uint64_t slot = since << 12 | idleWall;
    uint64_t fiSlot = since << 12 | idleFi;
    if (on) {
      core.lastIdleStamp = 0;
      if (!on->stamp) {
        // Linux post_init_entity_util_avg (kernel/sched/fair.c): new thread starts at half capacity.
        on->util = kUtilOne / 2;
        on->fiUtil = kUtilOne / 2;
      } else if (now > on->stamp) {
        // The estimate follows a lower load once per sleep, not per preemption (kernel/sched/fair.c dequeue_entity,
        // util_est_update): a thread runnable all the time it was off the core did not sleep.
        if (!runnable && on->fiEst > on->fiUtil) {
          const uint32_t diff = on->fiEst - on->fiUtil;
          if (diff >= kUtilOne / 100) on->fiEst -= diff >> 2;
        }
        const uint64_t f = remains(now - on->stamp, halfLife);
        on->util = fade(on->util, f);
        on->fiUtil = fade(on->fiUtil, f);
      }
      on->stamp = now;
      const uint32_t activeFi = on->fiEst > on->fiUtil ? on->fiEst : on->fiUtil;
      const uint32_t inWallSlot = on->util >> 10;
      const uint32_t inFiSlot = activeFi >> 10;
      const uint32_t effWall = idleWall > inWallSlot ? idleWall : inWallSlot;
      const uint32_t effFi = idleFi > inFiSlot ? idleFi : inFiSlot;
      slot = since << 12 | 1u << 11 | effWall;
      fiSlot = since << 12 | 1u << 11 | effFi;
    } else {
      core.lastIdleStamp = now;
    }
    // Preserve ties in the switch seeds. Subsequent live projection can change
    // utilization without any further thread handoff.
    const unsigned w = slot & 2047, f = fiSlot & 2047;
    const unsigned wallSeed = (w == rqWallSlot ? Demand::Queue : 0) | (off && w == leftWall ? Demand::Leaving : 0) |
                              (on && w == (on->util >> 10) ? Demand::Entering : 0);
    const unsigned fiSeed = (f == rqFiSlot ? Demand::Queue : 0) | (off && f == leftFi ? Demand::Leaving : 0) |
                            (on && on->fiUtil >= on->fiEst && f == (on->fiUtil >> 10) ? Demand::Entering : 0) |
                            (on && on->fiEst >= on->fiUtil && f == (on->fiEst >> 10) ? Demand::Estimate : 0);
    const unsigned travel = (moved ? Demand::MovedIn : 0) | (off && core.enteredMoved ? Demand::MovedOutSeed : 0);
    core.enteredMoved = moved;
    __atomic_store_n(&core.origin, (since << 12) | travel | (fiSeed << 4) | wallSeed, __ATOMIC_RELAXED);
    __atomic_store_n(&core.rqSlot, (since << 12) | (uint64_t(on != nullptr)<<11) | rqWallSlot, __ATOMIC_RELAXED);
    __atomic_store_n(&core.slot, slot, __ATOMIC_RELAXED);
    __atomic_store_n(&core.fiSlot, fiSlot, __ATOMIC_RELAXED);
  }

  // The core's task demand at `now`, kSlotOne units; starts the next peak window.
  uint32_t sample(unsigned cpu, uint64_t now)
  {
    if (cpu >= kCores) return 0;
    CoreLoad &core = cores[cpu];
    const uint64_t slot = __atomic_load_n(&core.slot, __ATOMIC_RELAXED);
    const uint32_t peak = __atomic_exchange_n(&core.peak, 0, __ATOMIC_RELAXED);
    const uint64_t stamp = base + (slot >> 12);
    const uint32_t util = uint32_t(slot & 2047);
    const uint64_t f = now > stamp ? remains(now - stamp, halfLife) : kOneFrac;
    const uint32_t current = (slot >> 11 & 1) ? grow(util, kSlotOne, f) : fade(util, f);
    return current > peak ? current : peak;
  }

  // Non-destructive per-core frequency request at `now` matching schedutil's max(util_avg, util_est)
  // with 25% headroom (get_next_freq) and saturation jump. Project idle time with the
  // same decay as contextSwitch(), or a wake can restore demand without any new work.
  uint32_t liveKhz(unsigned cpu, uint64_t now, uint32_t curKhz, uint32_t maxKhz,
                   unsigned target = kTargetPermille, unsigned jump = kBoostPermille, Demand *vote = nullptr) const
  {
    if (cpu >= kCores || !maxKhz) return 0;
    const CoreLoad &core = cores[cpu];
    const uint64_t slot = __atomic_load_n(&core.slot, __ATOMIC_RELAXED);
    const uint64_t fiSlot = __atomic_load_n(&core.fiSlot, __ATOMIC_RELAXED);

    const uint64_t wStamp = base + (slot >> 12);
    const uint32_t wUtil0 = uint32_t(slot & 2047);
    const uint64_t wf = now > wStamp ? remains(now - wStamp, halfLife) : kOneFrac;
    const uint32_t wall = (slot >> 11 & 1) ? grow(wUtil0, kSlotOne, wf) : fade(wUtil0, wf);
    if (wall * 1000u >= jump * kSlotOne) {
      if (vote) *vote = {1ULL << cpu, slot, Demand::Jump, wall};
      return maxKhz;
    }

    const uint32_t effCur = curKhz ? curKhz : maxKhz;
    const uint32_t wallKhz = uint32_t(uint64_t(effCur) * wall * 1000u / (uint64_t(target) * kSlotOne));

    const uint64_t fStamp = base + (fiSlot >> 12);
    const uint32_t fUtil0 = uint32_t(fiSlot & 2047);
    const uint64_t ff = now > fStamp ? remains(now - fStamp, halfLife) : kOneFrac;
    uint32_t fi = 0;
    if (fiSlot >> 11 & 1) {
      const uint32_t scaleSlot =
          curKhz ? (curKhz >= maxKhz ? kSlotOne : uint32_t(uint64_t(kSlotOne) * curKhz / maxKhz)) : kSlotOne;
      const uint32_t moved = moveToward(fUtil0, scaleSlot, ff);
      fi = moved > fUtil0 ? moved : fUtil0;
    } else {
      fi = fade(fUtil0, ff);
    }
    const uint32_t fiKhz = uint32_t(uint64_t(maxKhz) * fi * 1000u / (uint64_t(target) * kSlotOne));
    const uint32_t req = wallKhz > fiKhz ? wallKhz : fiKhz;
    if (vote) {
      // The slots are independent atomic reads. A tie across two switches has no common seed.
      const bool tie = wallKhz == fiKhz, invariant = fiKhz > wallKhz;
      const uint64_t used = tie && ((slot ^ fiSlot) >> 11) ? 0 : invariant ? fiSlot : slot;
      *vote = {1ULL << cpu, used, tie ? Demand::Equal : invariant ? Demand::Invariant : Demand::Wall,
               invariant ? fi : wall};
    }
    return req > maxKhz ? maxKhz : req;
  }

  uint32_t coreInteractiveFloorKhz(unsigned cpu, uint64_t now, unsigned *sources = nullptr) const
  {
    if (cpu >= kCores || !halfLife) return 0;
    // Only actively running cores may request the interactive floor; entering idle releases the
    // domain immediately to 384 MHz / 1.018 GHz instead of holding 1.69 GHz across quiet gaps.
    const uint64_t slot = __atomic_load_n(&cores[cpu].slot, __ATOMIC_RELAXED);
    if (!(slot >> 11 & 1)) return 0u;
    const uint64_t bSlot = __atomic_load_n(&cores[cpu].burstSlot, __ATOMIC_RELAXED);
    if (!(bSlot >> 11 & 1)) return 0u;
    uint32_t burst = uint32_t(bSlot & 2047u);
    if (!burst) return 0;
    const uint64_t bStamp = base + (bSlot >> 14);
    if (now > bStamp) burst = fade(burst, remains(now - bStamp, halfLife >> 2));
    if (burst < kInteractiveThreshold) return 0;
    if (sources) *sources |= unsigned(bSlot >> 12) & 3u;
    return kInteractiveFloorKhz;
  }

  uint32_t domainInteractiveFloorKhz(uint64_t coreMask, uint64_t now, unsigned *sources = nullptr) const
  {
    if (sources) *sources = 0;
    uint32_t floor = 0;
    for (uint64_t m = coreMask; m; m &= m - 1) {
      const unsigned cpu = unsigned(__builtin_ctzll(m));
      if (coreInteractiveFloorKhz(cpu, now, sources)) {
        if (!sources) return kInteractiveFloorKhz;
        floor = kInteractiveFloorKhz;
      }
    }
    return floor;
  }

  // Max requested frequency across all cores in a shared-clock domain (sugov_next_freq_shared),
  // incorporating the interactive burst floor while staying strictly subordinate to thermalCapKhz.
  uint32_t domainDemandKhz(uint64_t coreMask, uint64_t now, uint32_t curKhz, uint32_t maxKhz,
                           uint32_t thermalCapKhz = 0, unsigned domain = 0, unsigned *cause = nullptr,
                           unsigned *sources = nullptr, Demand *winner = nullptr) const
  {
    uint32_t peak = 0;
    uint32_t demandLimit = maxKhz, prediction = 0;
    uint64_t predictedCores = 0;
    if (winner) *winner = {};
    const unsigned trial = halfLife >= 32 ? __atomic_load_n(&adaptive, __ATOMIC_ACQUIRE) : 0;
    bool sustained = false;
    bool usePrediction = trial != 0;
    unsigned target = kTargetPermille, jump = kBoostPermille;
    const unsigned epoch = domain == 1 ? trial : 0;
    // A racing scheduler callback uses stock demand, never spins at splsched.
    if (epoch && __atomic_exchange_n(&gate, 1u, __ATOMIC_ACQUIRE)) {
      usePrediction = false;
    } else if (epoch) {
      if (generation != epoch) {
        feedback = {};
        generation = epoch;
      }
      target = feedback.target(now, halfLife / 32, peakWall(coreMask, now));
      // Require the existing 8 ms estimate to confirm saturation, including
      // requests reaching max via invariant utilization rather than the jump.
      if (feedback.fast * 1000 < kSlotOne * kBoostPermille) {
        const uint32_t scaled = uint32_t(uint64_t(maxKhz) * feedback.fast / kSlotOne);
        // This is a ceiling on speculative demand, never a minimum vote.
        demandLimit = scaled > kInputBoostFloorPrimeKhz ? scaled : kInputBoostFloorPrimeKhz;
      }
      jump = target == 920 ? 980 : target == 880 ? 950 : kBoostPermille;
      __atomic_store_n(&gate, 0u, __ATOMIC_RELEASE);
    }
    for (uint64_t m = coreMask; m; m &= m - 1) {
      const unsigned cpu = unsigned(__builtin_ctzll(m));
      Demand vote;
      const uint32_t req = liveKhz(cpu, now, curKhz, maxKhz, target, jump, winner ? &vote : nullptr);
      if (winner && req > peak) *winner = vote;
      else if (winner && req && req == peak) winner->cores |= vote.cores;
      if (req > peak) peak = req;
      if (!usePrediction || __atomic_load_n(&cores[cpu].windowEpoch, __ATOMIC_ACQUIRE) != trial) continue;
      const uint64_t hint = __atomic_load_n(&cores[cpu].shortSlot, __ATOMIC_RELAXED);
      if (!(hint & Running)) continue;
      // Unsigned subtraction keeps short ages valid across the ms wrap.
      uint32_t age = uint32_t(now/(halfLife/32)) - uint32_t(hint>>32);
      if (age == UINT32_MAX) age = 0;  // rounded-up switch stamp
      if (age > INT32_MAX) continue;
      const bool gap = hint & Gap;
      if (age < 8 && (gap || (hint & Moved))) continue;
      const unsigned recent = age >= 8 ? 1000 : hint & 1023;
      const bool priorFull = age >= 16 ||
          (!gap && (age >= 8 ? (hint & 1023) >= kBoostPermille : (hint & PriorFull) != 0));
      if (recent >= kBoostPermille && priorFull) {
        predictedCores = (sustained ? predictedCores : 0) | (1ULL << cpu);
        prediction = maxKhz;
        sustained = true;
      } else if ((hint & Critical) && recent > kTargetPermille && (age >= 8 || (hint & Rising))) {
        const uint32_t basis = uint8_t(hint >> (age >= 8 ? 24 : 16)) * kWindowUnitKhz;
        const uint64_t scaled = uint64_t(basis)*recent/kTargetPermille;
        if (!sustained && scaled >= prediction)
          predictedCores = (scaled == prediction || prediction == maxKhz ? predictedCores : 0) | (1ULL << cpu);
        if (scaled > prediction) prediction = scaled > maxKhz ? maxKhz : uint32_t(scaled);
      }
    }
    if (peak > demandLimit) peak = demandLimit;
    const bool predicted = prediction > peak;
    if (winner && predicted) *winner = {predictedCores, 0, 0, 0};
    if (predicted) peak = prediction;
    const uint32_t boostFloor = boostFloorKhz(domain, now);
    // Load wins ties with a floor, and input wins ties with the burst.
    // Only scan the cluster again if an interactive vote can win.
    uint32_t burstFloor = 0;
    if (peak < kInteractiveFloorKhz && boostFloor < kInteractiveFloorKhz)
      burstFloor = domainInteractiveFloorKhz(coreMask, now, sources);
    else if (sources)
      *sources = 0;
    const uint32_t floorKhz = boostFloor > burstFloor ? boostFloor : burstFloor;
    const uint32_t cap = thermalCapKhz ? thermalCapKhz : maxKhz;
    if (cause) *cause = peak > cap || floorKhz > cap ? Ceiling :
        floorKhz > peak ? (boostFloor >= burstFloor ? Input : Interactive) :
        predicted ? (sustained ? Sustained : Prediction) : peak == maxKhz ? Saturated : Load;
    if (epoch) {
      const unsigned reason = peak > cap || floorKhz > cap ? 4 :
          floorKhz > peak ? (boostFloor >= burstFloor ? 3 : 2) : peak == maxKhz ? 1 : 0;
      __atomic_fetch_add(&reasons[reason], 1ULL, __ATOMIC_RELAXED);
    }
    return effectiveTargetKhz(cap, peak, floorKhz);
  }
};

// The level for a load (permille of the current level's time); 25% headroom as Linux schedutil,
// a saturated domain goes straight to its fastest level.
inline unsigned loadLevel(const scmi::Domain &dom, unsigned current, unsigned permille)
{
  if (!dom.count) return 0;
  if (permille >= kBoostPermille || current >= dom.count) return dom.count - 1;
  return scmi::slowestAtLeast(dom, uint32_t(uint64_t(dom.levels[current].khz) * permille / kTargetPermille));
}

enum class FastRequest { Demand, RiseOnly, SetUnknown, Clamp };

// The DRAM's rate that a cluster needs at a frequency, up to each entry's: sun-v2.dtsi qcom_memlat, ddr, gold and prime. There gold ends
// at 3686 MHz and the bandwidth monitor (bwmon) raises a DRAM found busy. Nothing measures it here, so gold's last step is the most.
struct MemoryStep {
  uint32_t khz, mhz;
};
constexpr MemoryStep kMemorySteps[2][7] = {
  {{748800, 547}, {960000, 1353}, {1363200, 1555}, {1785600, 2092}, {2572800, 3187}, {3072000, 3686}, {UINT32_MAX, 4761}},
  {{614400, 547}, {1017600, 1353}, {1689600, 2092}, {2246400, 3187}, {2841600, 3686}, {3513600, 4224}, {UINT32_MAX, 4761}},
};
// kB/s of each channel, which is 4 bytes wide.
constexpr uint32_t memoryKbps(unsigned domain, uint32_t khz)
{
  const MemoryStep *step = kMemorySteps[domain];
  while (step->khz < khz) ++step;
  return step->mhz * 4000;
}

// Per-domain schedutil state shared between IRQ-disabled csw fast-switch and the 100 ms poll loop.
struct SchedutilDomain {
  uint64_t rateLimitAbs = 0;
  uint64_t lastUpdate = 0;
  uint32_t nextLevel = 0;
  uint32_t maxLevel = 0;   // atomic upper OPP ceiling (thermal / cap* / fixed* / mode 0/1)

  bool shouldUpdate(uint64_t now) const
  {
    const uint64_t prev = __atomic_load_n(&lastUpdate, __ATOMIC_ACQUIRE);
    return !prev || (now >= prev && now - prev >= rateLimitAbs);
  }

  unsigned clampLevel(unsigned target) const
  {
    const uint32_t cap = __atomic_load_n(&maxLevel, __ATOMIC_ACQUIRE);
    return target > cap ? cap : target;
  }

  struct Feedback {
    uint32_t target, key;
    uint64_t changes, updated, begin, end;
  };

  // With the domain writer lock held and GET mapped, pair the raw key with
  // the completed SET. Resolve the key and publish only after unlocking.
  template <typename Clock>
  Feedback readFast(const scmi::FastChannel &get, uint64_t changes, Clock clock) const
  {
    const auto begin = clock();
    const auto key = get.readKey();
    const auto end = clock();
    return {__atomic_load_n(&nextLevel, __ATOMIC_RELAXED), key, changes,
            __atomic_load_n(&lastUpdate, __ATOMIC_RELAXED), begin, end};
  }

  // Caller holds the domain lock. Measure the firmware interval from the completed
  // register/doorbell write, even when the load sample originated much earlier.
  template <typename Clock>
  int commitFast(const scmi::FastChannel &fc, const scmi::Domain &dom, unsigned target,
                 Clock clock, FastRequest request = FastRequest::Demand)
  {
    target = clampLevel(target);
    const unsigned current = __atomic_load_n(&nextLevel, __ATOMIC_RELAXED);
    if ((request == FastRequest::RiseOnly && target <= current) ||
        (request == FastRequest::Demand && target == current) ||
        (request != FastRequest::Clamp && !shouldUpdate(clock())) ||
        !scmi::fastLevelSet(fc, dom, target)) return -1;
    __atomic_store_n(&lastUpdate, clock(), __ATOMIC_RELEASE);
    __atomic_store_n(&nextLevel, uint32_t(target), __ATOMIC_RELEASE);
    return int(target);
  }
};

}  // namespace sm8750thermal::governor
