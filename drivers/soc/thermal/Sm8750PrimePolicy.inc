// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included inside governor after Tracker. Experiment only, in absolute ticks.
// Sample the busiest core's existing PELT wall estimate at most once per ms.
// Reserve the entire burst up front. An early exit never refunds credit.
struct PrimeFeedback {
  uint64_t last = 0, until = 0, credit = 0;
  uint32_t fast = 0, slow = 0;
  bool armed = true;
  unsigned target(uint64_t now, uint64_t ms, uint32_t wall)
  {
    if (!ms) return 800;
    if (!last) {
      last = now;
      fast = slow = wall;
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

// Never wait on a peer in a scheduler callback. A contested sample uses
// the original governor. The work loop snapshots counters under the same gate.
struct PrimePolicy {
  uint32_t busy = 0;
  PrimeFeedback feedback{};
  // Published by the thermal work loop. Never query the GPU from scheduler callbacks.
  unsigned joint = 0;
  static unsigned jointTarget(unsigned normal, unsigned flags, unsigned slow, const PrimeSample &s)
  {
    if (!(flags & 1)) return normal;
    // Cool, sustained work gets 20% headroom. An input floor cannot qualify by itself.
    if ((flags & 2) && slow >= kSlotOne * 4 / 5 && s.wall >= kSlotOne * 4 / 5)
      return 800;
    // Release burst headroom as soon as actual work falls away.
    if (!s.input && !s.interactive && s.wall < kSlotOne / 4) return 920;
    return normal;
  }
  uint64_t samples = 0, lower = 0, bursts = 0, top = 0;
  uint32_t suggested = 0, original = 0, target = 0;
  PrimeSample snapshot{};
  int run = 0;

  // One atomic word for the mode and its generation, including 0 -> same mode.
  static int select(int &control, int profile)
  {
    int old = __atomic_load_n(&control, __ATOMIC_RELAXED);
    int next;
    do {
      next = ((old & 0x7ffffff8) == 0x7ffffff8 ? 0 : (old & 0x7ffffff8) + 8) | profile;
    } while (!__atomic_compare_exchange_n(&control, &old, next, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
    return next;
  }
  bool matches(int control) const { return samples && run == control && (control & 7); }

  bool enter() { return !__atomic_exchange_n(&busy, 1u, __ATOMIC_ACQUIRE); }
  void leave() { __atomic_store_n(&busy, 0u, __ATOMIC_RELEASE); }

  uint32_t demand(const Tracker &tr, uint64_t mask, uint64_t now, uint32_t cur,
                  uint32_t maxKhz, uint32_t cap, int token, const int *control = nullptr,
                  PrimeSample *decision = nullptr)
  {
    PrimeSample sample{};
    const uint32_t base = tr.domainDemandKhz(mask, now, cur, maxKhz, cap, 1, &sample);
    if (decision) *decision = sample;
    if (!enter()) return base;
    if (control && __atomic_load_n(control, __ATOMIC_ACQUIRE) != token) {
      leave();
      return base;
    }
    const int profile = token & 7;
    if (run != token) {
      feedback = {};
      run = token;
      samples = lower = bursts = top = 0;
    }
    if (now < feedback.last) {
      leave();
      return base;
    }
    target = profile == 1 ? 880 : profile == 2 ? 920 : feedback.target(now, tr.halfLife / 32, sample.wall);
    if (profile == 4)
      target = jointTarget(target, __atomic_load_n(&joint, __ATOMIC_ACQUIRE), feedback.slow, sample);
    const unsigned jump = target == 920 ? 980 : target == 880 ? 950 : 900;
    if (decision && profile != 3) {
      decision->jumpPermille = jump;
      decision->targetPermille = target;
    }
    original = base;
    snapshot = sample;
    const uint32_t load = sample.wall * 1000u >= jump * kSlotOne ? maxKhz :
        uint32_t(sample.work * 1000 / (uint64_t(target) * kSlotOne));
    const uint32_t floor = sample.input > sample.interactive ? sample.input : sample.interactive;
    suggested = effectiveTargetKhz(cap ? cap : maxKhz, load, floor);
    ++samples;
    lower += suggested < base;
    bursts += now < feedback.until;
    top += suggested >= maxKhz;
    const uint32_t result = profile == 3 ? base : suggested;
    leave();
    return result;
  }
};

// Existing board hysteresis owns trip crossings. Only delay relaxation
// of an already imposed ceiling, one OPP per second of lighter cooling.
struct CoolingRelease {
  unsigned held = 0;
  uint64_t since = 0;
  unsigned update(unsigned requested, uint64_t nowMs, bool enabled)
  {
    if (!enabled || requested >= held) {
      held = requested;
      since = 0;
    } else if (!since) {
      since = nowMs;
    } else if (nowMs - since >= 1000) {
      --held;
      since = held > requested ? nowMs : 0;
    }
    return held;
  }
};

// Personal preset 3 experiment. Two sampled top levels are a proxy for
// residency. The thermal worker owns this state, including release timing.
struct PrimeCeiling {
  CoolingRelease release{};
  uint64_t lastMs = 0, hotSince = 0;
  bool previousTop = false;

  unsigned update(bool enabled, uint64_t nowMs, bool top, int deciC, const scmi::Domain &dom,
                  uint32_t loadKhz)
  {
    const unsigned maxLevel = dom.count ? dom.count - 1u : 0u;
    if (!enabled || nowMs <= lastMs) *this = {};
    if (nowMs - lastMs > 250) {
      previousTop = false;
      release.since = 0;
    }
    if (!enabled) return maxLevel;
    lastMs = nowMs;
    unsigned steps = top && previousTop ? 1u : 0u;
    previousTop = top;
    // Personal ab5d574 trial: two steps still left 4089600 kHz at 102.7 C.
    if (deciC >= 1000) steps = 5;
    else if (deciC >= 950) steps = 4;
    else if (deciC >= 900) steps = 2;
    if (steps > maxLevel) steps = maxLevel;
    if (deciC >= 900 && !hotSince) hotSince = nowMs;
    if (deciC != -2049 && deciC <= 820) hotSince = 0;
    // Protect real compute demand for two nominal polls per hot episode.
    // Never relax an existing limit to grant a burst.
    if (deciC != -2049 && steps > release.held && loadKhz > dom.levels[maxLevel - steps].khz &&
        deciC < 1000 && (deciC < 900 || nowMs - hotSince < 200))
      steps = release.held;
    // A missing reading cannot establish that the cluster cooled.
    if ((deciC == -2049 || deciC > 820) && steps < release.held)
      steps = release.held;
    const unsigned held = release.update(steps, nowMs, true);
    return held < maxLevel ? maxLevel - held : 0;
  }
};

// Personal mode 3 trial. The PM8550 skin channel is a board NTC, not
// a surface measurement. It can only narrow the existing CPU ceiling.
struct SkinFeedback {
  unsigned samples = 0, band = 0;
  uint64_t lastMs = 0;

  unsigned update(bool enabled, uint64_t nowMs, const PrimeSample &demand, uint32_t maxKhz,
                  bool fresh, int milliC, unsigned domain)
  {
    if (!enabled) {
      *this = {};
      return 0;
    }
    if (nowMs <= lastMs || nowMs - lastMs > 250) samples = 0;
    lastMs = nowMs;
    // Neither the input floor nor a saturation jump counts as work.
    if (demand.wall * 1000u >= kBoostPermille * kSlotOne ||
        uint64_t(demand.computeKhz()) * 1000 >= uint64_t(maxKhz) * kBoostPermille) {
      if (samples < 3) ++samples;
    } else {
      samples = 0;
    }
    if (fresh) {
      if (milliC <= 57000) band = 0;
      else if (band == 2 && milliC <= 62000) band = 1;
      if (samples == 3) {
        if (milliC >= 65000) band = 2;
        else if (milliC >= 60000 && !band) band = 1;
      }
    }
    // ab5d574 Clang/Ray Tracer paired high requests: ~2.6/3.0 GHz
    // readback. Round up to a device OPP, with one extra OPP below 65 C.
    if (band == 2) return domain ? 3072000u : 2745600u;
    if (band == 1) return domain ? 3283200u : 2918400u;
    return 0;
  }
};
