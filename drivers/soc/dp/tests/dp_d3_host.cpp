// SPDX-License-Identifier: GPL-2.0-or-later
#include "DpSession.h"
#include "DpAuxEngine.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <vector>
#include <string_view>

using namespace sm8750dp;

static unsigned checks;
#define CHECK(expr) do { ++checks; if (!(expr)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); std::abort(); } } while (0)

namespace {

// Physical addresses and on-wire values are the fixture's independent register spec.
constexpr uint64_t kAhbIrq = 0xaf54020, kAhbLinkIrq = 0xaf54024;
constexpr uint64_t kAux = 0xaf54200, kFifo = kAux + 0x34, kTrans = kAux + 0x38;
constexpr uint64_t kLink = 0xaf55000, kMain = kLink, kState = kLink + 4, kConfig = kLink + 8, kLane = kLink + 0x38;
constexpr uint64_t kQmp = 0x88e8000, kPll = kQmp + 0x3000, kPhy = kQmp + 0x3c00;
constexpr uint64_t kTxA = kQmp + 0x3400, kTxB = kQmp + 0x3800;
constexpr uint64_t kPipe = 0xa6f8808;
constexpr uint32_t kDone = 0x8, kWrongAddr = 0x40, kTimeout = 0x200, kNackDefer = 0x1000;
constexpr uint32_t kWrongCount = 0x8000, kI2cNack = 0x40000, kI2cDefer = 0x200000, kPhyErr = 0x8000000;
constexpr uint32_t kI2c = 0x100, kGo = 0x200, kNoAddr = 0x400, kMot = 0x800;
constexpr uint32_t kIrqMasks = 0x24924924;

enum class Fault { None, Nack, Defer, WrongAddress, Timeout, NoIrq, Short, WrongCount, Phy,
                   I2cNack, I2cDefer, I2cDeferDone };

struct Transfer {
  uint32_t address;
  unsigned size;
  bool read;
  uint32_t control;
  std::vector<uint8_t> payload;
  uint64_t started;
  bool i2c() const { return control & kI2c; }
  bool mot() const { return control & kMot; }
  bool noAddress() const { return control & kNoAddr; }
};

struct Fake {
  std::map<uint64_t, uint32_t> regs{
    {kQmp + 0, 0x101}, {kQmp + 0x10, 0x4}, {kQmp + 0x1c, 0x30},
    {kPhy + 0x18, 2}, {kPipe, 0x4020}, {kAux + 0x30, 0x40},
    {kAux + 0x3c, 0x31}, {kAux + 0x40, 0xa5}, {kAhbIrq, 0x1000005}, {kAhbLinkIrq, 0x5},
  };
  std::map<uint32_t, uint8_t> dpcd;
  std::array<uint8_t, 512> edid{};
  std::deque<Fault> faults;
  std::deque<Fault> statusFaults;
  std::deque<std::array<uint8_t, 6>> trainingStatus;
  std::vector<Transfer> requests;
  std::vector<std::pair<uint64_t, uint32_t>> stores;
  std::vector<std::pair<uint8_t, uint8_t>> dioStores;
  std::vector<DpResource> gets, puts;
  std::vector<std::pair<uint32_t, unsigned>> links;
  std::vector<uint32_t> states, pipeWrites;
  std::array<unsigned, unsigned(DpResource::Count)> votes{};
  std::array<unsigned, unsigned(DpResource::Count)> inherited{};
  std::array<uint64_t, unsigned(DpResource::Count)> readyAt{};
  DpResource failAcquire = DpResource::Count, failReady = DpResource::Count;
  uint64_t failRegister = 0, us = 0, irqAt = 0, sbuOffAt = 0, sbuOnAt = 0, pipeAt = 0;
  uint64_t pllAt = 0, phyAt = 0, glueDropsAt = UINT64_MAX;
  uint32_t failRegisterValue = 0;
  unsigned claimAttempts = 0, claimCount = 0, unclaimCount = 0;
  unsigned reads = 0, resets = 0, dioAttempts = 0, failDioAt = 0;
  unsigned statusReads = 0, dropHpdAt = 0, capsDelays = 0, dropCapsAt = 0;
  size_t storesAtDrop = 0, requestsAtDrop = 0;
  DpTrainingHpd *trainingHpd = nullptr;
  void (*replug)(Fake &) = nullptr;
  PortEvent unplug{};
  bool claimed = false, allowClaim = true, failDio = false, failDioRead = false;
  bool txStarted = false, rxReading = false, ddcOpen = false, readingDdc = false;
  bool forceFallback = false, requireAdjust = false, phyIrqSampled = false;
  bool dropDuringPllWait = false;
  bool ignoreIdleAck = false;
  bool usb3Running = true;
  uint8_t dioEnable = 0x98, dioSelect = 0x18, originalDioEnable = 0x98, originalDioSelect = 0x18;
  uint8_t segment = 0, offset = 0;
  uint32_t pendingIrq = 0, statusWord = 0, activeHz = 0;
  unsigned irqClearStep = 0, rxPosition = 0;
  std::vector<uint8_t> tx, rx;
  DpAuxEngine *other = nullptr;
  PortEvent reenter{};

  Fake()
  {
    dpcd[0] = 0x14;
    dpcd[1] = 0x1e; // Sink asks for HBR3. The source starts at HBR2.
    dpcd[2] = 0xc4;
    const uint8_t header[] = {0, 255, 255, 255, 255, 255, 255, 0};
    std::copy(std::begin(header), std::end(header), edid.begin());
    edid[126] = 3;
    for (unsigned b = 1; b < 4; ++b) {
      for (unsigned i = 0; i < 127; ++i) edid[128 * b + i] = uint8_t(3 * i + b);
    }
    for (unsigned b = 0; b < 4; ++b) {
      uint8_t sum = 0;
      for (unsigned i = 0; i < 127; ++i) sum += edid[128 * b + i];
      edid[128 * b + 127] = uint8_t(-sum);
    }
  }

  static Fake &self(void *ctx) { return *static_cast<Fake *>(ctx); }
  DpComboOps ops()
  {
    return {
      {this, [](void *ctx, uint64_t reg) { return self(ctx).read(reg); },
             [](void *ctx, uint64_t reg, uint32_t value) { self(ctx).write(reg, value); },
             [](void *ctx, unsigned delay) { self(ctx).delay(delay); }},
      [](void *ctx, DpComboMode mode, bool) { return self(ctx).claim(mode); },
      [](void *ctx) { self(ctx).unclaim(); },
      [](void *ctx, DpResource resource, uint32_t hz) { return self(ctx).acquire(resource, hz); },
      [](void *ctx, DpResource resource) { return self(ctx).ready(resource); },
      [](void *ctx, DpResource resource) {
        if (self(ctx).votes[unsigned(resource)]) self(ctx).release(resource);
        return true;
      },
      [](void *ctx, uint8_t address, uint8_t reg, uint8_t &value) {
        CHECK(self(ctx).claimed && address == 0x42 && (reg == 4 || reg == 5));
        if (self(ctx).failDioRead) return false;
        value = reg == 4 ? self(ctx).dioEnable : self(ctx).dioSelect;
        return true;
      },
      [](void *ctx, uint8_t address, uint8_t reg, uint8_t value) { return self(ctx).dio(address, reg, value); },
    };
  }

  void delay(unsigned interval)
  {
    us += interval;
    // The receiver-caps window: HPD (the route) is lost during the Nth wait between two caps reads.
    if (interval == kSinkCapsRetryUs && ++capsDelays == dropCapsAt) {
      trainingHpd->observe(unplug);
      dropCapsAt = 0;
    }
    if (dropDuringPllWait && pllAt) {
      CHECK(regs[kPhy + 0x10] == 0x09);
      if (replug) replug(*this);
      else trainingHpd->observe(unplug);
      dropDuringPllWait = false;
    }
    if (!dropHpdAt || statusReads != dropHpdAt) return;
    CHECK(regs[kTrans] & kGo);
    CHECK(regs[kTxA + 0x14] != 0 && (dpcd[0x103] & 3) != 0);
    if (replug) replug(*this);
    else trainingHpd->observe(unplug);
    storesAtDrop = stores.size();
    requestsAtDrop = requests.size();
    dropHpdAt = 0;
  }

  bool claim(DpComboMode mode)
  {
    CHECK(!claimed);
    ++claimAttempts;
    if (!allowClaim) return false;
    ++claimCount;
    claimed = true;
    if (mode == DpComboMode::Dp4LaneOnly) usb3Running = false;
    if (other) CHECK(!other->hpd(reenter));
    return true;
  }

  void unclaim()
  {
    CHECK(claimed && regs[kQmp] == 0x101 && regs[kQmp + 0x10] == 4 && regs[kQmp + 0x1c] == 0x30);
    CHECK(regs[kPhy + 0x18] == 2 && dioEnable == originalDioEnable && dioSelect == originalDioSelect);
    CHECK((regs[kPipe] & 0x109) == originalPipe);
    CHECK(std::none_of(votes.begin(), votes.end(), [](unsigned v) { return v; }));
    usb3Running = true;
    claimed = false;
    ++unclaimCount;
  }

  uint32_t originalPipe = 0;

  bool acquire(DpResource resource, uint32_t hz)
  {
    CHECK(claimed);
    if (resource == failAcquire) return false;
    const auto i = unsigned(resource);
    CHECK(votes[i]++ == 0);
    gets.push_back(resource);
    readyAt[i] = us + 500;
    if (resource == DpResource::LinkClocks) {
      CHECK(hz == 162000000 || hz == 270000000 || hz == 540000000);
      CHECK(regs[kPhy + 0x18] != 2 && us >= phyAt);
      activeHz = hz;
    } else CHECK(!hz);
    return true;
  }

  bool ready(DpResource resource) const
  {
    const auto i = unsigned(resource);
    return resource != failReady && !(resource == DpResource::UsbGlue && us >= glueDropsAt) &&
           (votes[i] || inherited[i]) && us >= readyAt[i];
  }

  void release(DpResource resource)
  {
    const auto i = unsigned(resource);
    CHECK(claimed && votes[i]-- == 1);
    if (resource == DpResource::AuxClocks || resource == DpResource::QmpClocks) {
      CHECK(regs[kPhy + 0x18] == 2);
      CHECK(!(regs[kMain] & 1));
    }
    if (resource == DpResource::LinkClocks) CHECK(!(regs[kMain] & 1));
    if (resource == DpResource::AuxClocks) CHECK(regs[kAux + 0x30] == 0x40);
    puts.push_back(resource);
  }

  bool dio(uint8_t address, uint8_t reg, uint8_t value)
  {
    CHECK(claimed && address == 0x42);
    ++dioAttempts;
    if (failDio || dioAttempts == failDioAt) return false;
    dioStores.emplace_back(reg, value);
    if (reg == 4) {
      if (!(value & 0x60)) sbuOffAt = us;
      else sbuOnAt = us;
      dioEnable = value;
    } else {
      CHECK(reg == 5 && !(dioEnable & 0x60) && us - sbuOffAt >= 35);
      dioSelect = value;
    }
    return true;
  }

  void checkGate(uint64_t reg) const
  {
    if (reg >= kAux && reg < kLink)
      CHECK(ready(DpResource::AuxClocks));
    else if (reg == kAhbIrq || reg == kAhbLinkIrq)
      CHECK(ready(DpResource::AuxClocks));
    else if (reg >= kLink && reg < kLink + 0x1000)
      CHECK(ready(DpResource::LinkClocks));
    else if (reg == kPipe)
      CHECK(ready(DpResource::UsbGlue) && !usb3Running);
    else
      CHECK(reg >= kQmp && reg < kQmp + 0x4000 && ready(DpResource::QmpClocks) && ready(DpResource::QmpDomain));
  }

  uint32_t read(uint64_t reg)
  {
    checkGate(reg);
    ++reads;
    if (reg == kAhbIrq && pendingIrq && us >= irqAt) {
      regs[reg] |= pendingIrq;
      pendingIrq = 0;
    }
    if (reg == kAux + 0x44) return statusWord;
    if (reg == kAux + 0xbc) {
      phyIrqSampled = true;
      irqClearStep = 0;
    }
    if (reg == kFifo) {
      CHECK(rxReading && !(regs[kTrans] & kGo));
      if (rxPosition >= rx.size()) return 0x00ff0000;
      const unsigned pos = rxPosition++;
      return (uint32_t(rx[pos]) << 8) | (pos ? (pos - 1) << 16 : 0);
    }
    if (reg == failRegister) return failRegisterValue;
    if (reg == kPll + 0x2f0) return pllAt && us >= pllAt ? 1 : 0;
    if (reg == kPll + 0x2c8) return pllAt && us >= pllAt + 500 ? 3 : 0;
    if (reg == kPhy + 0xe4) return phyAt && us >= phyAt ? 3 : 0;
    if (reg == kLink + 0x40) {
      const uint32_t state = regs[kState];
      return state == 0x80 ? 1 : (state & 0xf) << 3;
    }
    return regs[reg];
  }

  void write(uint64_t reg, uint32_t value)
  {
    checkGate(reg);
    stores.emplace_back(reg, value);
    if (reg == kAhbIrq || reg == kAhbLinkIrq) {
      const uint32_t acks = (value & (kIrqMasks >> 1)) >> 1;
      if (reg == kAhbLinkIrq && ignoreIdleAck) return;
      CHECK(reg == kAhbIrq ? !(acks & 0x1000001) : !(acks & 1));
      regs[reg] = (regs[reg] & ~(kIrqMasks | acks)) | (value & kIrqMasks);
      return;
    }
    if (reg == kFifo) {
      if (value == 0x80000001) {
        CHECK(!(regs[kTrans] & kGo) && !rx.empty());
        rxReading = true;
        rxPosition = 0;
        return;
      }
      CHECK(!(value & ~0x8000ff00u));
      if (value >> 31) {
        tx.clear();
        txStarted = true;
      }
      CHECK(txStarted);
      tx.push_back(uint8_t(value >> 8));
      return;
    }
    if (reg == kAux + 0x4c) {
      constexpr uint32_t clear[] = {0x1f, 0x9f, 0};
      CHECK(phyIrqSampled && irqClearStep < 3 && value == clear[irqClearStep++]);
      if (irqClearStep == 3) phyIrqSampled = false;
    }
    if (reg == kAux + 0x30 && (value & 2)) {
      ++resets;
      pendingIrq = 0;
    }
    if (reg == kPhy + 0x18 && value == 2) pllAt = phyAt = 0;
    if (reg == kPll + 0x118) {
      CHECK(value == 0x20 && regs[kPhy + 0x10] == 0x09);
      pllAt = us + 500;
    }
    if (reg == kPhy + 0x10 && value == 0x19) {
      CHECK(pllAt && us >= pllAt);
      phyAt = us + 500;
    }
    if (reg == kQmp + 0) {
      CHECK(regs[kQmp + 0x1c] & 1);
      if ((value & 3) == 2) CHECK((regs[kPipe] & 0x109) == 9);
      if ((value & 3) == 3) CHECK(usb3Running);
    }
    if (reg == kPipe) {
      CHECK((value & ~0x109) == (regs[kPipe] & ~0x109));
      if (!pipeWrites.empty()) CHECK(us - pipeAt >= 100 || (value & 0x100));
      pipeAt = us;
      pipeWrites.push_back(value & 0x109);
    }
    if (reg == kState && value) {
      CHECK(regs[kMain] & 1);
      states.push_back(value);
      if (value == 0x100) regs[kAhbLinkIrq] |= 8;
    }
    if (reg == kTrans && (value & kGo)) {
      CHECK(regs[kTrans] == 0 && irqClearStep == 3 && (regs[kAux + 0x30] & 1));
      CHECK((dioEnable & 0x60) && us - sbuOnAt >= 15);
      irqClearStep = 0;
      complete(value);
    }
    regs[reg] = value;
  }

  void complete(uint32_t control)
  {
    CHECK(txStarted && !pendingIrq && tx.size() >= 4 && tx.size() <= 20 && !(tx[0] & 0xe0));
    txStarted = rxReading = false;
    Transfer req{(uint32_t(tx[0] & 0xf) << 16) | (uint32_t(tx[1]) << 8) | tx[2],
                 unsigned(tx[3]) + 1, bool(tx[0] & 0x10), control, {tx.begin() + 4, tx.end()}, us};
    CHECK(req.size <= 16 && req.payload.size() == (req.read ? 0 : req.size));
    requests.push_back(req);
    rx.clear();
    rx.push_back(0);
    const bool statusRead = !req.i2c() && req.read && req.address == 0x202;
    if (statusRead) ++statusReads;
    auto &script = statusRead && !statusFaults.empty() ? statusFaults : faults;
    Fault fault = script.empty() ? Fault::None : script.front();
    if (!script.empty()) script.pop_front();
    if (statusRead && statusReads == dropHpdAt) fault = Fault::NoIrq;
    pendingIrq = kDone;
    irqAt = us + 100;
    statusWord = 0xba000000 | unsigned(fault);
    switch (fault) {
      case Fault::Nack: pendingIrq = kNackDefer; rx[0] = 0x10; return;
      case Fault::Defer: pendingIrq = kNackDefer; rx[0] = 0x20; return;
      case Fault::WrongAddress: pendingIrq = kWrongAddr; return;
      case Fault::Timeout: pendingIrq = kTimeout; return;
      case Fault::NoIrq: pendingIrq = 0; return;
      case Fault::WrongCount: pendingIrq = kWrongCount | kDone; return;
      case Fault::Phy: pendingIrq = kPhyErr | kDone; return;
      case Fault::I2cNack: pendingIrq = kI2cNack; return;
      case Fault::I2cDefer: pendingIrq = kI2cDefer; return;
      case Fault::I2cDeferDone: pendingIrq = kI2cDefer | kDone; return;
      case Fault::Short:
      case Fault::None: break;
    }
    if (req.i2c()) ddc(req);
    else native(req);
    if (fault == Fault::Short) {
      CHECK(req.read && rx.size() > 1);
      rx.pop_back();
    }
  }

  void ddc(const Transfer &req)
  {
    if (req.read) {
      CHECK(req.address == 0x50 && req.size == 16 && ddcOpen);
      CHECK(req.noAddress() == readingDdc);
      const unsigned base = 256 * segment + offset;
      CHECK(base + req.size <= edid.size());
      rx.insert(rx.end(), edid.begin() + base, edid.begin() + base + req.size);
      offset = uint8_t(offset + req.size);
      readingDdc = true;
    } else {
      CHECK(!req.noAddress() && req.size == 1);
      if (req.address == 0x30) {
        CHECK(req.mot() && !ddcOpen);
        segment = req.payload[0];
      } else {
        CHECK(req.address == 0x50);
        offset = req.payload[0];
      }
      readingDdc = false;
    }
    ddcOpen = req.mot();
    if (!ddcOpen) segment = 0;
  }

  void native(const Transfer &req)
  {
    CHECK(!req.noAddress() && !req.mot());
    if (!req.read) {
      for (unsigned i = 0; i < req.size; ++i) dpcd[req.address + i] = req.payload[i];
      if (req.address == 0x100) {
        CHECK(req.size == 2 && (regs[kMain] & 1));
        const unsigned lanes = req.payload[1] & 0x1f;
        CHECK(activeHz == req.payload[0] * 27000000u);
        CHECK(((regs[kConfig] >> 4) & 3) + 1 == lanes);
        links.emplace_back(activeHz, lanes);
      }
      if (req.address == 0x102 && req.payload[0]) {
        const unsigned pattern = req.payload[0] & 0xf;
        CHECK(regs[kState] == (1u << (pattern == 7 ? 3 : pattern - 1)));
      }
      return;
    }
    if (req.address == 0x202 && req.size == 6) {
      if (!trainingStatus.empty()) {
        const auto &status = trainingStatus.front();
        rx.insert(rx.end(), status.begin(), status.end());
        trainingStatus.pop_front();
        return;
      }
      const unsigned pattern = dpcd[0x102] & 0xf;
      const unsigned lanes = dpcd[0x101] & 0x1f;
      const bool cr = pattern == 1;
      const bool recovery = !(forceFallback && activeHz == 540000000) &&
                            (!requireAdjust || (dpcd[0x103] & 3));
      const bool eq = !cr && (!forceFallback || (activeHz == 162000000 && lanes == 2));
      const uint8_t lane = recovery ? (eq ? 7 : 1) : 0;
      dpcd[0x202] = uint8_t(lane | (lanes > 1 ? lane << 4 : 0));
      dpcd[0x203] = lanes == 4 ? uint8_t(lane | (lane << 4)) : 0;
      dpcd[0x204] = eq ? 1 : 0;
      dpcd[0x206] = requireAdjust ? 0x5 : 0; // swing 1 and pre-emphasis 1
    }
    for (unsigned i = 0; i < req.size; ++i) rx.push_back(dpcd[req.address + i]);
  }
};

PortEvent event(unsigned pin, bool reversed, bool hpd = true)
{
  // Build the production PAN message so the event goes through the D2 decoder.
  uint8_t pan[32]{};
  pan[0] = 0x0c;
  pan[1] = 0x80;
  pan[8] = 0x16;
  pan[10] = 1;
  pan[11] = 0xff;
  pan[13] = reversed;
  pan[14] = (pin == 3 || pin == 5) ? 2 : 3;
  pan[20] = uint8_t(pin | (hpd ? 0x40 : 0));
  return decodePortEvent(pan, sizeof pan);
}

void checkUsbRestored(const Fake &f, const DpComboPhy &combo)
{
  CHECK(!f.claimed && f.usb3Running && combo.mode() == DpComboMode::UsbOnly);
  CHECK(f.claimCount == f.unclaimCount);
  CHECK(f.gets.size() == f.puts.size());
  CHECK(f.regs.at(kPhy + 0x18) == 0x02 && f.regs.at(kAux + 0x30) == 0x40);
  CHECK(f.regs.at(kAhbIrq) == 0x1000005 && f.regs.at(kAhbLinkIrq) == 5);
  CHECK(f.regs.at(kAux + 0x3c) == 0x31 && f.regs.at(kAux + 0x40) == 0xa5);
  CHECK(f.dioEnable == f.originalDioEnable && f.dioSelect == f.originalDioSelect);
}

void testRoutes()
{
  for (unsigned pin : {3u, 4u, 5u, 6u}) {
    for (bool reversed : {false, true}) {
      Fake f;
      const bool four = pin == 3 || pin == 5;
      if (!four) {
        f.inherited[unsigned(DpResource::QmpDomain)] = 1;
        f.inherited[unsigned(DpResource::QmpClocks)] = 1;
        f.inherited[unsigned(DpResource::UsbGlue)] = 1;
      }
      f.requireAdjust = true;
      if (pin == 5) f.dpcd[3] = 0x80; // TPS4.
      if (pin == 6) f.dpcd[2] &= ~0x40; // TPS2.
      DpComboPhy combo(f.ops());
      DpAuxEngine engine(2, combo), second(2, combo);
      f.other = &second;
      f.reenter = event(pin, reversed);
      CHECK(engine.hpd(f.reenter));
      CHECK(combo.mode() == (four ? DpComboMode::Dp4LaneOnly : DpComboMode::Usb3PlusDp2Lane));
      CHECK(f.regs[kQmp] == (four ? 0x102 : 0x103));
      CHECK(f.regs[kQmp + 0x10] == (reversed ? 7u : 6u));
      CHECK(f.regs[kQmp + 0x1c] == (four ? 0x3c : 0x30));
      CHECK(f.regs[kPhy + 0x1c] == (reversed ? 0x4cu : 0x5cu));
      CHECK(f.dioEnable == (four ? 0xe0 : 0xf8));
      CHECK(f.dioSelect == ((four ? 0 : 0x18) | (reversed ? 0x60 : 0)));
      CHECK(f.dioStores.front() == (std::pair<uint8_t, uint8_t>{4, 0x98}));
      CHECK(f.regs[kPipe] == (four ? 0x4029u : 0x4020u));
      CHECK(f.usb3Running == !four);
      const size_t stores = f.stores.size();
      CHECK(engine.hpd(f.reenter) && !second.hpd(f.reenter) && f.stores.size() == stores);

      const auto trained = engine.train();
      CHECK(trained.status == DpTrainStatus::Trained && trained.attempts == 1);
      CHECK(trained.link.rateKhz == 540000 && trained.link.lanes == (four ? 4u : 2u));
      CHECK(f.regs[kPhy + 0x18] == (four ? 0x7du : reversed ? 0x6du : 0x75u));
      CHECK(f.regs[kPhy + 0x70] == 2 && f.regs[kLane] == 0xe4);
      CHECK(f.regs[kConfig] == (four ? 0x4177u : 0x4157u));
      CHECK(f.regs[kMain] == 0x2000001 && f.regs[kState] == 0 && f.dpcd[0x102] == 0);
      CHECK(f.states == (std::vector<uint32_t>{1, pin == 5 ? 8u : pin == 6 ? 2u : 4u}));
      DpQmpPhySettings settings;
      CHECK(lookupDpQmpPhy(kDpHbr2Khz, {1, 1}, settings));
      for (uint64_t bank : {kTxA, kTxB}) {
        CHECK(f.regs[bank + 0x14] == (settings.swing | 0x20u));
        CHECK(f.regs[bank + 0x0c] == (settings.preemphasis | 0x20u));
      }

      CHECK(engine.sendVideo() && f.regs[kState] == 0x80);
      if (four) f.regs[kPipe] |= 0x8000; // Shared unrelated bit changes while the lease is held.
      CHECK(engine.hpd(event(pin, reversed, false)));
      CHECK(f.states.back() == 0x100 && f.regs[kState] == 0 && !(f.regs[kMain] & 1));
      CHECK(f.regs[kPipe] == (four ? 0xc020u : 0x4020u));
      CHECK(f.pipeWrites == (four ? std::vector<uint32_t>{0x100, 0x109, 9, 0x109, 0x100, 0} : std::vector<uint32_t>{}));
      CHECK(f.dioStores[3] == (std::pair<uint8_t, uint8_t>{4, four ? 0x80u : 0x98u}));
      CHECK(f.inherited[unsigned(DpResource::QmpClocks)] == unsigned(!four));
      checkUsbRestored(f, combo);
      const size_t after = f.stores.size();
      CHECK(engine.hpd(event(pin, reversed, false)) && f.stores.size() == after);
    }
  }
}

void testAux()
{
  Fake f;
  DpComboPhy combo(f.ops());
  DpAuxEngine engine(2, combo);
  CHECK(engine.hpd(event(4, false)));
  constexpr uint32_t addr = 0xa1234;
  const std::array<uint8_t, 16> payload{0x10, 0xaa, 0xff, 0xab, 0x6e};
  CHECK(engine.auxWrite(addr, payload.data(), payload.size()) == DpAuxStatus::Ack);
  CHECK(f.requests.back().address == addr && f.requests.back().size == 16 && !f.requests.back().read);
  std::array<uint8_t, 16> output{};
  f.faults = {Fault::Defer, Fault::Defer};
  CHECK(engine.auxRead(addr, output.data(), output.size()) == DpAuxStatus::Ack);
  CHECK(output == payload && f.requests.size() == 4 && engine.lastAuxStatus() == 0xba000000);
  for (const auto test : {
           std::pair{Fault::Defer, DpAuxStatus::Defer}, std::pair{Fault::Nack, DpAuxStatus::Nack},
           std::pair{Fault::WrongAddress, DpAuxStatus::Nack}, std::pair{Fault::Timeout, DpAuxStatus::Timeout},
           std::pair{Fault::NoIrq, DpAuxStatus::Timeout}, std::pair{Fault::Short, DpAuxStatus::ShortTransfer},
           std::pair{Fault::WrongCount, DpAuxStatus::ShortTransfer}, std::pair{Fault::Phy, DpAuxStatus::IoError}}) {
    const bool retry = test.second == DpAuxStatus::Timeout || test.second == DpAuxStatus::Defer;
    f.faults.assign(retry ? 4 : 1, test.first);
    const size_t before = f.requests.size();
    const uint64_t start = f.us;
    output.fill(0xee);
    CHECK(engine.auxRead(addr, output.data(), output.size()) == test.second);
    CHECK(f.requests.size() - before == (retry ? 4u : 1u) && f.faults.empty());
    if (test.first == Fault::NoIrq) CHECK(f.us - start == 4 * 251000 + 3 * 400);
    CHECK(std::all_of(output.begin(), output.end(), [](uint8_t b) { return b == 0xee; }));
  }
  CHECK(f.resets == 8);
  f.faults = {Fault::Defer, Fault::Timeout};
  CHECK(engine.auxWrite(addr, payload.data(), payload.size()) == DpAuxStatus::Ack);
  const size_t before = f.stores.size();
  CHECK(engine.auxRead(0xfffff, output.data(), 2) == DpAuxStatus::IoError);
  CHECK(engine.auxRead(addr, output.data(), 17) == DpAuxStatus::IoError);
  CHECK(engine.auxRead(addr, output.data(), 0) == DpAuxStatus::IoError);
  CHECK(engine.auxWrite(addr, nullptr, 1) == DpAuxStatus::IoError && f.stores.size() == before);
  CHECK(engine.close());
  checkUsbRestored(f, combo);
}

void testEdid()
{
  Fake f;
  DpComboPhy combo(f.ops());
  DpAuxEngine engine(2, combo);
  CHECK(engine.hpd(event(3, false)));
  std::array<uint8_t, 512> output{};
  size_t length = 0;
  CHECK(engine.readEdid(output.data(), output.size(), length) == DpEdidRead::Ok);
  CHECK(length == 512 && output == f.edid && !f.ddcOpen);
  CHECK(f.requests.size() == 38);
  size_t i = 0;
  for (unsigned block = 0; block < 4; ++block) {
    if (block >= 2) {
      const auto &segment = f.requests[i++];
      CHECK(segment.i2c() && segment.address == 0x30 && segment.mot() && segment.payload == std::vector<uint8_t>{1});
    }
    const auto &offset = f.requests[i++];
    CHECK(offset.i2c() && offset.address == 0x50 && offset.mot() && offset.payload[0] == (block % 2) * 128);
    for (unsigned chunk = 0; chunk < 8; ++chunk) {
      const auto &read = f.requests[i++];
      CHECK(read.i2c() && read.read && read.address == 0x50 && read.size == 16);
      CHECK(read.noAddress() == (chunk != 0) && read.mot() == (chunk != 7));
    }
  }

  f.faults = {Fault::None, Fault::None, Fault::I2cDefer};
  CHECK(engine.readEdid(output.data(), output.size(), length) == DpEdidRead::Ok && output == f.edid && !f.ddcOpen);
  for (Fault fault : {Fault::I2cNack, Fault::I2cDeferDone}) {
    f.faults = {Fault::None, fault};
    const size_t start = f.requests.size();
    CHECK(engine.readEdid(output.data(), output.size(), length) == DpEdidRead::AuxError && !length && !f.ddcOpen);
    CHECK(f.requests.size() == start + 3 && !f.requests.back().mot()); // STOP recovery only.
  }
  CHECK(engine.readEdid(output.data(), 128, length) == DpEdidRead::InvalidBuffer && !length);
  f.edid[511] ^= 3;
  CHECK(engine.readEdid(output.data(), output.size(), length) == DpEdidRead::InvalidEdid && !length);
  CHECK(engine.close());
}

void testFallback()
{
  Fake f;
  f.forceFallback = true;
  DpComboPhy combo(f.ops());
  DpAuxEngine engine(2, combo);
  CHECK(engine.hpd(event(3, true)));
  const auto trained = engine.train();
  CHECK(trained.status == DpTrainStatus::Trained && trained.attempts == 6);
  const std::vector<std::pair<uint32_t, unsigned>> expected{
    {540000000, 4}, {270000000, 4}, {162000000, 4}, {540000000, 2}, {270000000, 2}, {162000000, 2},
  };
  CHECK(f.links == expected && trained.link.rateKhz == 162000 && trained.link.lanes == 2);
  CHECK(f.regs[kPhy + 0x18] == 0x6d && f.regs[kPhy + 0x70] == 1);
  CHECK(engine.hpd(event(3, true, false)));
  checkUsbRestored(f, combo);
  f.forceFallback = false;
  f.dpcd[2] = 0xc1;
  CHECK(engine.hpd(event(4, false)));
  const auto singleLane = engine.train();
  CHECK(singleLane.status == DpTrainStatus::Trained && singleLane.link.lanes == 1);
  CHECK(f.regs[kPhy + 0x18] == 0x75 && f.regs[kTxB + 0x58] == 0x13);
  CHECK(engine.close());
  checkUsbRestored(f, combo);
}

void testRollback()
{
  for (DpResource resource : {DpResource::QmpDomain, DpResource::QmpClocks, DpResource::UsbGlue,
                              DpResource::DioBus, DpResource::AuxClocks, DpResource::LinkClocks}) {
    for (bool noVote : {false, true}) {
      Fake f;
      (noVote ? f.failAcquire : f.failReady) = resource;
      DpComboPhy combo(f.ops());
      DpAuxEngine engine(2, combo);
      const bool linkResource = resource == DpResource::LinkClocks;
      CHECK(engine.hpd(event(3, false)) == linkResource);
      if (linkResource) CHECK(engine.train().status == DpTrainStatus::PhyError);
      CHECK(engine.close());
      CHECK(std::count(f.puts.begin(), f.puts.end(), resource) == (noVote ? 0 : 1));
      checkUsbRestored(f, combo);
    }
  }
  for (const auto fault : {std::pair{kPll + 0x2f0, 0u}, std::pair{kPll + 0x2c8, 0u},
                           std::pair{kPll + 0x2c8, 1u}, std::pair{kPhy + 0xe4, 1u},
                           std::pair{kLink + 0x40, 0u}}) {
    Fake f;
    f.failRegister = fault.first;
    f.failRegisterValue = fault.second;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    CHECK(engine.hpd(event(3, false)));
    CHECK(engine.train().status == DpTrainStatus::PhyError);
    checkUsbRestored(f, combo);
  }
  for (unsigned failAt : {1u, 2u, 3u}) {
    Fake f;
    f.failDioAt = failAt;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    CHECK(!engine.hpd(event(3, false)));
    checkUsbRestored(f, combo);
  }
  {
    Fake f;
    f.failDioRead = true;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    CHECK(!engine.hpd(event(3, false)) && f.dioStores.empty());
    checkUsbRestored(f, combo);
  }
  {
    Fake f;
    f.regs[kPipe] |= 9; // USB owner was using UTMI beforehand.
    f.originalPipe = 9;
    f.dioEnable = f.originalDioEnable = 0x80; // Data switch was parked by its owner.
    f.dioSelect = f.originalDioSelect = 0x00;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo), next(2, combo);
    CHECK(engine.hpd(event(3, false)));
    f.failDio = true;
    CHECK(!engine.close() && f.claimed && f.regs[kPhy + 0x18] == 2);
    CHECK(!next.hpd(event(4, true)));
    f.failDio = false;
    CHECK(engine.close() && f.pipeWrites.empty());
    CHECK(next.hpd(event(4, true)) && next.hpd(event(3, true)) && next.close());
    checkUsbRestored(f, combo);
  }
  {
    Fake f;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    CHECK(engine.hpd(event(3, false)));
    f.glueDropsAt = f.us;
    CHECK(!engine.close() && f.claimed && !f.usb3Running && f.regs[kPipe] == 0x4029);
    f.glueDropsAt = UINT64_MAX;
    CHECK(engine.close());
    checkUsbRestored(f, combo);
  }
  {
    Fake f;
    // The PIPE switch starts after the five 500 us acquisitions.
    f.glueDropsAt = 2550;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    CHECK(!engine.hpd(event(3, false)) && f.claimed && f.regs[kPipe] == 0x4120);
    CHECK(f.dioStores.empty() && f.regs[kQmp] == 0x101);
    f.glueDropsAt = UINT64_MAX;
    CHECK(engine.close());
    checkUsbRestored(f, combo);
  }
}

void testDefaultOff()
{
  for (unsigned level : {0u, 1u, 2u}) {
    Fake f;
    f.allowClaim = level <= 1;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(level, combo);
    CHECK(!engine.hpd(event(3, false)));
    CHECK(!engine.hpd(event(4, true)));
    uint8_t value = 0;
    std::array<uint8_t, 128> edid{};
    size_t length = 1;
    CHECK(engine.readEdid(edid.data(), edid.size(), length) == DpEdidRead::AuxError && !length);
    CHECK(engine.auxRead(0, &value, 1) == DpAuxStatus::IoError);
    CHECK(engine.auxWrite(0, &value, 1) == DpAuxStatus::IoError);
    CHECK(engine.train().status == DpTrainStatus::AuxError && !engine.sendVideo() && !engine.pushIdle());
    CHECK(engine.close());
    CHECK(f.stores.empty() && f.dioStores.empty() && f.gets.empty() && !f.reads && !f.claimCount);
    CHECK(f.claimAttempts == (level <= 1 ? 0u : 2u));
  }
}

void sealEdid(uint8_t *block)
{
  uint8_t sum = 0;
  for (unsigned i = 0; i < 127; ++i) sum += block[i];
  block[127] = uint8_t(-sum);
}

void prepareEdid(Fake &f, unsigned blocks)
{
  f.edid.fill(0);
  constexpr uint8_t header[] = {0, 255, 255, 255, 255, 255, 255, 0, 0x52, 0x74};
  std::copy(std::begin(header), std::end(header), f.edid.begin());
  f.edid[18] = 1;
  f.edid[19] = blocks == 1 ? 3 : 4;
  f.edid[20] = 0xa5;
  f.edid[24] = 2;
  // 1920x1080, 148.5 MHz, separate positive sync.
  constexpr uint8_t dtd[] = {0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58, 0x2c, 0x45, 0, 0, 0, 0, 0, 0, 0x1e};
  std::copy(std::begin(dtd), std::end(dtd), f.edid.begin() + 54);
  f.edid[126] = uint8_t(blocks - 1);
  sealEdid(f.edid.data());
  for (unsigned block = 1; block < blocks; ++block) {
    // Basic audio, underscan, YCbCr 4:4:4 and a 2-channel LPCM SAD.
    constexpr uint8_t cta[] = {2, 3, 8, 0xe0, 0x23, 0x09, 0x07, 0x07};
    uint8_t *start = f.edid.data() + 128 * block;
    std::copy(std::begin(cta), std::end(cta), start);
    sealEdid(start);
  }
}

void testTrainingDiscovery()
{
  for (unsigned blocks : {1u, 2u, 3u}) {
    Fake f;
    prepareEdid(f, blocks);
    // Advertised extended receiver caps supersede the older base caps.
    f.dpcd[0] = 0x12;
    f.dpcd[14] = 0x80;
    f.dpcd[0x2200] = 0x14;
    f.dpcd[0x2201] = 0x1e;
    f.dpcd[0x2202] = blocks >= 2 ? 0xc4 : 0x84;
    f.dpcd[0x2203] = blocks == 3 ? 0x81 : 1;
    f.dpcd[0x220e] = 1;
    f.trainingStatus = {
      {0, 0, 0, 0, 0x10},         // lane 1 requests swing 1
      {0x11, 1, 0, 0, 0xc0, 0x20}, // lanes 1/3 request pre 3 / swing 2 (clamp pre to 1)
      {0x11, 1, 0, 0, 0xc0, 0x30}, // lanes 1/3 request pre 3 / swing 3 (clamp pre to 0)
      {0x11, 0x11},         // CR done on all four lanes
      {0x77, 0x37, 1, 0, 3}, // EQ lacks lane 3 symbol lock
      {0x77, 0x77, 0, 0, 3}, // EQ lacks interlane alignment
      {0x77, 0x77, 1},        // EQ done
    };
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    DpTrainingHpd hpd;
    const auto plug = event(3, true);
    const DpTrainingTicket ticket{hpd, hpd.observe(plug)};
    DpDiscovery result;
    CHECK(engine.trainingEvent(1, plug, ticket, result) == DpDiscoveryStatus::Trained);
    CHECK(result.caps.revision == 0x14 && result.caps.extendedCapsPresent && result.caps.maxRateKhz == 810000);
    CHECK(result.caps.maxLanes == 4 && result.caps.enhancedFraming && result.caps.downspread);
    CHECK(result.caps.tps3 == (blocks >= 2) && result.caps.tps4 == (blocks == 3));
    CHECK(result.edid.extensionCount == blocks - 1 && result.edid.modeCount == 1 && result.edid.digitalInput);
    CHECK(result.edid.basicAudio == (blocks > 1) && result.edid.audioDataBlock == (blocks > 1));
    CHECK(result.edid.hasAudio() == (blocks > 1) && result.edid.ycbcr444 == (blocks > 1) && !result.edid.ycbcr422);
    const auto &timing = result.edid.modes[0].timing;
    CHECK(timing.pixelKhz == 148500 && timing.hActive == 1920 && timing.vActive == 1080);
    CHECK(f.requests[0].address == 0 && f.requests[1].address == 0x2200);
    CHECK(f.statusReads == 7 && f.trainingStatus.empty() && !f.ddcOpen);
    CHECK(f.dpcd[0x107] == 0x10 && f.dpcd[0x108] == 1 && f.dpcd[0x101] == 0x84);
    CHECK(f.states == (std::vector<uint32_t>{1, 1u << blocks}));
    CHECK(f.regs[kState] == 0 && f.dpcd[0x102] == 0 && (f.regs[kMain] & 1));
    const uint8_t patterns[] = {0x22, 0x23, 7};
    const std::vector<uint8_t> settings{1, 0x2a, 0x27};
    std::vector<uint8_t> driveWrites;
    unsigned statusReads = 0, chunks = 0, segments = 0;
    uint64_t patternAt = 0;
    for (const auto &req : f.requests) {
      if (req.i2c() && req.read) ++chunks;
      if (req.i2c() && req.address == 0x30) ++segments;
      if (!req.i2c() && req.address == 0x103 && !req.read) {
        CHECK(req.size == 4 && std::all_of(req.payload.begin(), req.payload.end(), [&](uint8_t value) {
          return value == req.payload[0];
        }));
        driveWrites.push_back(req.payload[0]);
      }
      if (!req.i2c() && req.address == 0x102 && !req.read && req.size == 5) {
        CHECK(req.payload[0] == (statusReads ? patterns[blocks - 1] : 0x21));
        CHECK(req.payload[1] == (statusReads ? 0x27 : 0));
        patternAt = req.started;
      }
      if (!req.i2c() && req.address == 0x202 && req.read) {
        if (statusReads == 0) CHECK(req.started - patternAt == 200); // 100 us AUX completion + 100 us CR
        if (statusReads == 4) CHECK(req.started - patternAt == 4100); // 100 us completion + 4 ms EQ
        ++statusReads;
      }
    }
    CHECK(driveWrites == settings && chunks == 8 * blocks && segments == (blocks >= 3 ? blocks - 2 : 0));
    const size_t stores = f.stores.size();
    CHECK(engine.trainingEvent(1, plug, ticket, result) == DpDiscoveryStatus::Ignored && f.stores.size() == stores);
    const auto unplug = event(3, true, false);
    CHECK(engine.trainingEvent(1, unplug, {hpd, hpd.observe(unplug)}, result) == DpDiscoveryStatus::Disconnected);
    checkUsbRestored(f, combo);
  }
}

void testTrainingFailures()
{
  for (unsigned bad : {0u, 1u, 2u, 3u}) {
    Fake f;
    prepareEdid(f, 2);
    if (bad == 0) f.edid[127] ^= 1;
    if (bad == 1) f.edid[255] ^= 1;
    if (bad == 2) {
      f.edid[0] = 1;
      sealEdid(f.edid.data());
    }
    if (bad == 3) {
      f.edid[132] = 0x22; // Audio blocks contain whole three-byte descriptors.
      sealEdid(f.edid.data() + 128);
    }
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    DpTrainingHpd hpd;
    const auto plug = event(4, false);
    DpDiscovery result;
    CHECK(engine.trainingEvent(1, plug, {hpd, hpd.observe(plug)}, result) == DpDiscoveryStatus::EdidError);
    CHECK(!result.edid.modeCount && f.links.empty() && f.statusReads == 0);
    CHECK(bad == 3 ? result.edidParse == EdidStatus::BadExtension : result.edidRead == DpEdidRead::InvalidEdid);
    checkUsbRestored(f, combo);
  }
  for (const auto fault : {Fault::Nack, Fault::Defer, Fault::None}) {
    Fake f;
    prepareEdid(f, 1);
    f.statusFaults = fault == Fault::None ? std::deque{Fault::Defer, Fault::Defer, Fault::Defer}
                                        : std::deque(fault == Fault::Defer ? 4u : 1u, fault);
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    DpTrainingHpd hpd;
    const auto plug = event(4, true);
    DpDiscovery result;
    const auto status = engine.trainingEvent(1, plug, {hpd, hpd.observe(plug)}, result);
    CHECK(result.training.attempts == 1 && f.statusFaults.empty());
    CHECK(f.dpcd[0x102] == 0 && f.regs[kState] == 0);
    if (fault == Fault::None) {
      CHECK(status == DpDiscoveryStatus::Trained && f.statusReads == 5);
      CHECK(engine.close());
    } else {
      CHECK(status == DpDiscoveryStatus::TrainError && result.training.status == DpTrainStatus::AuxError);
      CHECK(result.training.auxStatus == (fault == Fault::Nack ? DpAuxStatus::Nack : DpAuxStatus::Defer));
      CHECK(f.statusReads == (fault == Fault::Nack ? 1u : 4u) && !engine.sendVideo());
    }
    checkUsbRestored(f, combo);
  }
}

void testSinkCapsRetry()
{
  // The window's bound: the first read plus kSinkCapsRetries more, each kSinkCapsRetryUs after the last.
  const auto capsReads = [](const Fake &f) {
    return std::count_if(f.requests.begin(), f.requests.end(),
                         [](const Transfer &r) { return !r.i2c() && r.read && r.address == 0; });
  };
  {
    // One silent read (a hub re-attaching its upstream link), then the sink answers: trained, one wait.
    Fake f;
    prepareEdid(f, 1);
    f.faults = {Fault::Nack};
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    DpTrainingHpd hpd;
    const auto plug = event(4, true);
    DpDiscovery result;
    CHECK(engine.trainingEvent(1, plug, {hpd, hpd.observe(plug)}, result) == DpDiscoveryStatus::Trained);
    CHECK(result.capsRetries == 1 && capsReads(f) == 2 && f.capsDelays == 1 && f.faults.empty());
    CHECK(engine.close());
    checkUsbRestored(f, combo);
  }
  {
    // The AUX attempt bound of each read is unchanged: a timed-out read still spends its four attempts inside the window.
    Fake f;
    prepareEdid(f, 1);
    f.faults = {Fault::Nack, Fault::Timeout, Fault::Nack};
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    DpTrainingHpd hpd;
    const auto plug = event(4, true);
    DpDiscovery result;
    CHECK(engine.trainingEvent(1, plug, {hpd, hpd.observe(plug)}, result) == DpDiscoveryStatus::Trained);
    CHECK(result.capsRetries == 2 && capsReads(f) == 4 && f.capsDelays == 2 && f.faults.empty() && f.resets == 1);
    CHECK(engine.close());
    checkUsbRestored(f, combo);
  }
  {
    // A sink that never answers: the window closes the route after exactly the bound, with the last wire status reported.
    Fake f;
    prepareEdid(f, 1);
    f.faults.assign(kSinkCapsRetries + 1, Fault::Nack);
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    DpTrainingHpd hpd;
    const auto plug = event(4, true);
    DpDiscovery result;
    const auto status = engine.trainingEvent(1, plug, {hpd, hpd.observe(plug)}, result);
    CHECK(status == DpDiscoveryStatus::CapsError && result.training.status == DpTrainStatus::AuxError);
    CHECK(result.training.auxStatus == DpAuxStatus::Nack && result.capsRetries == kSinkCapsRetries);
    CHECK(capsReads(f) == kSinkCapsRetries + 1 && f.capsDelays == kSinkCapsRetries && f.faults.empty());
    CHECK(f.us >= kSinkCapsRetryUs * kSinkCapsRetries && !engine.active() && !result.restorePending);
    checkUsbRestored(f, combo);
  }
  {
    // HPD lost inside the window: the route is closed at once, no further read.
    Fake f;
    prepareEdid(f, 1);
    f.faults.assign(3, Fault::Nack);
    f.unplug = event(4, true, false);
    f.dropCapsAt = 2;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    DpTrainingHpd hpd;
    f.trainingHpd = &hpd;
    const auto plug = event(4, true);
    DpDiscovery result;
    CHECK(engine.trainingEvent(1, plug, {hpd, hpd.observe(plug)}, result) == DpDiscoveryStatus::HpdLost);
    CHECK(result.capsRetries == 2 && result.training.auxStatus == DpAuxStatus::HpdLost);
    // The revocation is checked before the third read: nothing more reaches the wire (one scripted fault stays).
    CHECK(capsReads(f) == 2 && f.capsDelays == 2 && f.faults.size() == 1 && !engine.active());
    checkUsbRestored(f, combo);
  }
  {
    // Caps the sink answered but that do not parse are not a wire failure: no retry, no wait.
    Fake f;
    prepareEdid(f, 1);
    f.dpcd[1] = 0;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(2, combo);
    DpTrainingHpd hpd;
    const auto plug = event(4, true);
    DpDiscovery result;
    CHECK(engine.trainingEvent(1, plug, {hpd, hpd.observe(plug)}, result) == DpDiscoveryStatus::CapsError);
    CHECK(result.capsRetries == 0 && result.training.auxStatus == DpAuxStatus::Ack && capsReads(f) == 1 && f.capsDelays == 0);
    checkUsbRestored(f, combo);
  }
}

void testTrainingFallback()
{
  Fake f;
  prepareEdid(f, 1);
  // The first attempt raises swing before failing five polls at that level.
  f.trainingStatus.assign(6, {0, 0, 0, 0, 1});
  f.trainingStatus.resize(16); // Five more failed polls at each remaining four-lane rate.
  f.trainingStatus.push_back({0x11});
  f.trainingStatus.push_back({0x77, 0, 1});
  DpComboPhy combo(f.ops());
  DpAuxEngine engine(2, combo);
  DpTrainingHpd hpd;
  const auto plug = event(3, true);
  DpDiscovery result;
  CHECK(engine.trainingEvent(1, plug, {hpd, hpd.observe(plug)}, result) == DpDiscoveryStatus::Trained);
  CHECK(result.training.attempts == 4 && result.training.link.lanes == 2 && result.training.link.rateKhz == 540000);
  CHECK(f.links == (std::vector<std::pair<uint32_t, unsigned>>{
    {540000000, 4}, {270000000, 4}, {162000000, 4}, {540000000, 2},
  }));
  CHECK(f.statusReads == 18 && f.trainingStatus.empty() && f.dpcd[0x103] == 0);
  for (const auto &req : f.requests)
    if (!req.read && req.address == 0x102 && req.payload[0] == 0x21)
      CHECK(std::all_of(req.payload.begin() + 1, req.payload.end(), [](uint8_t drive) { return drive == 0; }));
  CHECK(engine.close());
  checkUsbRestored(f, combo);
}

void testTrainingHpdDrop()
{
  Fake f;
  prepareEdid(f, 1);
  f.requireAdjust = true;
  DpComboPhy combo(f.ops());
  DpAuxEngine engine(2, combo);
  DpTrainingHpd hpd;
  f.trainingHpd = &hpd;
  f.dropHpdAt = 2;
  f.unplug = event(3, true, false);
  const auto plug = event(3, true);
  const DpTrainingTicket old{hpd, hpd.observe(plug)};
  DpDiscovery result;
  CHECK(engine.trainingEvent(1, plug, old, result) == DpDiscoveryStatus::HpdLost);
  CHECK(result.training.auxStatus == DpAuxStatus::HpdLost && f.statusReads == 2 && f.resets == 0);
  CHECK(!old.current() && f.requestsAtDrop == f.requests.size() && !engine.sendVideo());
  CHECK(f.regs[kTrans] == 0 && f.regs[kState] == 0 && !(f.regs[kMain] & 1));
  for (uint64_t bank : {kTxA, kTxB}) {
    CHECK(f.regs[bank + 0x14] == 0 && f.regs[bank + 0x0c] == 0);
    for (size_t i = f.storesAtDrop; i < f.stores.size(); ++i)
      if (f.stores[i].first == bank + 0x14 || f.stores[i].first == bank + 0x0c) CHECK(!f.stores[i].second);
  }
  checkUsbRestored(f, combo);

  const DpTrainingTicket fresh{hpd, hpd.observe(plug)};
  const size_t stores = f.stores.size();
  CHECK(engine.trainingEvent(1, plug, old, result) == DpDiscoveryStatus::Ignored && f.stores.size() == stores);
  CHECK(engine.trainingEvent(1, plug, fresh, result) == DpDiscoveryStatus::Trained);
  CHECK(engine.close());
  checkUsbRestored(f, combo);
}

void testTrainingMailbox()
{
  Fake f;
  prepareEdid(f, 1);
  DpComboPhy combo(f.ops());
  DpAuxEngine engine(2, combo);
  DpTrainingEvents events;
  DpDiscovery result;
  PortEvent work;
  uint32_t generation = 0;
  const auto run = [&] {
    CHECK(events.pending() && events.take(work, generation) && !events.pending());
    return engine.trainingEvent(1, work, events.ticket(generation), result);
  };

  const auto four = event(3, false);
  const auto two = event(4, true);
  events.submit(four);
  CHECK(run() == DpDiscoveryStatus::Trained && result.training.link.lanes == 4);
  const auto stale = events.ticket(generation);
  CHECK(engine.sendVideo());
  events.submit(event(3, false, false));
  events.submit(two);
  auto other = event(3, false);
  other.port = 1;
  for (unsigned i = 0; i < 32; ++i) events.submit(other);
  CHECK(!stale.current());
  CHECK(run() == DpDiscoveryStatus::Trained && result.training.link.lanes == 2);
  CHECK(f.claimCount == 2 && f.unclaimCount == 1 && f.regs[kPhy + 0x1c] == 0x4c && f.dioSelect == 0x78);
  CHECK(std::count(f.states.begin(), f.states.end(), 0x100) == 1); // Park before changing the route.
  CHECK(engine.trainingEvent(1, four, stale, result) == DpDiscoveryStatus::Ignored && f.unclaimCount == 1);

  auto irq = two;
  irq.irq = true;
  events.submit(irq);
  events.submit(two); // Duplicate HPD-high preserves the pending IRQ.
  f.dpcd[0x202] = 0x77;
  f.dpcd[0x204] = 1;
  const size_t requests = f.requests.size();
  CHECK(engine.sendVideo());
  CHECK(run() == DpDiscoveryStatus::Ignored && work.irq);
  CHECK(f.requests.size() == requests + 1 && f.requests.back().address == 0x200 &&
        f.requests.back().size == 8 && f.regs[kState] == 0x80 && f.claimCount == 2);

  f.dpcd[0x204] = 0; // Loss of alignment, with HPD still high.
  events.submit(irq);
  CHECK(run() == DpDiscoveryStatus::Trained && f.claimCount == 3 && f.unclaimCount == 2);
  auto unplug = event(4, true, false);
  unplug.irq = true;
  events.submit(unplug);
  f.failDio = true;
  CHECK(run() == DpDiscoveryStatus::RouteError && !work.irq);
  CHECK(result.restorePending && engine.restorePending() && !engine.sendVideo() && f.claimed);
  f.failDio = false;
  CHECK(engine.close() && !engine.restorePending());
  checkUsbRestored(f, combo);
}

void testTrainingPllDrop()
{
  Fake f;
  prepareEdid(f, 1);
  DpComboPhy combo(f.ops());
  DpAuxEngine engine(2, combo);
  DpTrainingHpd hpd;
  f.trainingHpd = &hpd;
  f.dropDuringPllWait = true;
  f.unplug = event(4, true, false);
  const auto plug = event(4, true);
  DpDiscovery result;
  CHECK(engine.trainingEvent(1, plug, {hpd, hpd.observe(plug)}, result) == DpDiscoveryStatus::HpdLost);
  CHECK(result.training.status == DpTrainStatus::AuxError && result.training.auxStatus == DpAuxStatus::HpdLost);
  CHECK(!f.dropDuringPllWait && f.links.empty() && f.statusReads == 0);
  CHECK(f.regs[kPhy + 0x10] == 0x09); // Wait cancelled before the next PHY configuration step.
  checkUsbRestored(f, combo);
}

void testTrainingBranch()
{
  Fake f;
  prepareEdid(f, 1);
  f.dpcd[5] = 1; // A downstream port is present.
  f.dpcd[7] = 2;
  DpComboPhy combo(f.ops());
  DpAuxEngine engine(2, combo);
  DpTrainingHpd hpd;
  DpDiscovery result;
  auto plug = event(3, true);
  const auto ticket = DpTrainingTicket{hpd, hpd.observe(plug)};
  CHECK(engine.trainingEvent(1, plug, ticket, result) == DpDiscoveryStatus::TopologyError);
  CHECK(f.requests.size() == 2 && f.requests.back().address == 0x200);
  checkUsbRestored(f, combo);

  plug.irq = true;
  f.dpcd[0x200] = 1;
  CHECK(engine.trainingEvent(1, plug, ticket, result) == DpDiscoveryStatus::Trained);
  f.dpcd[0x200] = 2;
  f.dpcd[0x202] = 0x77;
  f.dpcd[0x203] = 0x77;
  f.dpcd[0x204] = 1;
  CHECK(engine.trainingEvent(1, plug, ticket, result) == DpDiscoveryStatus::TopologyError);
  checkUsbRestored(f, combo);
}

void testTrainingGate()
{
  for (const auto &args : {std::pair{0u, 1u}, {1u, 1u}, {2u, 0u}, {3u, 2u}}) {
    Fake f;
    DpComboPhy combo(f.ops());
    DpAuxEngine engine(args.first, combo);
    DpTrainingHpd hpd;
    const auto plug = event(3, false);
    const auto unplug = event(3, false, false);
    DpDiscovery result;
    CHECK(engine.trainingEvent(args.second, plug, {hpd, hpd.observe(plug)}, result) == DpDiscoveryStatus::Ignored);
    CHECK(engine.trainingEvent(args.second, unplug, {hpd, hpd.observe(unplug)}, result) == DpDiscoveryStatus::Ignored);
    CHECK(!f.claimAttempts && f.stores.empty() && !f.reads && f.dioStores.empty() && f.gets.empty());
  }
}

} // namespace

int main()
{
  testRoutes();
  testAux();
  testEdid();
  testFallback();
  testRollback();
  testDefaultOff();
  testTrainingDiscovery();
  testTrainingFailures();
  testSinkCapsRetry();
  testTrainingFallback();
  testTrainingHpdDrop();
  testTrainingMailbox();
  testTrainingPllDrop();
  testTrainingBranch();
  testTrainingGate();
  std::printf("Sm8750Dp AUX, combo PHY and link training host tests: %u checks, 0 failures\n", checks);
  return 0;
}
