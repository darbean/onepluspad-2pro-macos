// SPDX-License-Identifier: GPL-2.0-or-later
#include "DpSm8750.h"
#include "DpuSurvey.h"
#include "UsbHostSurvey.h"
#include "XhciHost.h"

namespace sm8750dp {
namespace {

using namespace sm8750hw;
using namespace sm8750usbhost;

constexpr uint64_t kPhyGdsc = kGcc + kGccUsb3PhyGdsc;
constexpr uint64_t kPhyAux = kGcc + kGccUsb3PhyAux, kPhyComAux = kGcc + kGccUsb3PhyComAux;
constexpr uint64_t kPhyPipe = kGcc + kGccUsb3PhyPipe;
constexpr uint64_t kUsbPhyBcr = kGcc + 0x50000, kComboBcr = kGcc + 0x50008;
constexpr uint32_t kQmpWaits = 2u << 20 | 2u << 16 | 2u << 12;
constexpr uint32_t kQmpDownComplete = 1u << 15;
constexpr uint64_t kDisp = sm8750dpu::kDispCc;
constexpr uint32_t kRcgMask = 0x371f; // dual-edge mode, source and HID divider
constexpr uint32_t kRcgXo = 1, kRcgDpLink = 0x101; // TCXO and DP0 PHY link clock, both /1

constexpr uint32_t bit(DpResource r) { return 1u << unsigned(r); }
bool matches(uint32_t word, uint32_t mask, uint32_t value) { return word != UINT32_MAX && (word & mask) == value; }
bool clockOn(uint32_t word) { return matches(word, kCbcrClkOff | kCbcrClkEnable, kCbcrClkEnable); }
bool clockOff(uint32_t word) { return matches(word, kCbcrClkOff | kCbcrClkEnable, kCbcrClkOff); }
bool dpBranch(uint64_t reg)
{
  return reg == kDisp + kCcDpAux || reg == kDisp + kCcDpLink || reg == kDisp + kCcDpLinkIntf || reg == kDisp + kCcDpPixel0;
}

} // namespace

DpComboOps DpSm8750::ops()
{
  return {
    {this, [](void *p, uint64_t reg) {
       auto &s = *static_cast<DpSm8750 *>(p);
       return s.accessible(reg) ? s.read(reg) : UINT32_MAX;
     }, [](void *p, uint64_t reg, uint32_t val) {
       auto &s = *static_cast<DpSm8750 *>(p);
       if (s.accessible(reg)) s.write(reg, val);
     }, [](void *p, unsigned us) { static_cast<DpSm8750 *>(p)->delay(us); }},
    [](void *p, DpComboMode m, bool flip) { return static_cast<DpSm8750 *>(p)->claim(m, flip); },
    [](void *p) { static_cast<DpSm8750 *>(p)->unclaim(); },
    [](void *p, DpResource r, uint32_t hz) { return static_cast<DpSm8750 *>(p)->acquire(r, hz); },
    [](void *p, DpResource r) { return static_cast<DpSm8750 *>(p)->ready(r); },
    [](void *p, DpResource r) { return static_cast<DpSm8750 *>(p)->release(r); },
    [](void *p, uint8_t dev, uint8_t reg, uint8_t &val) { return static_cast<DpSm8750 *>(p)->readDio(dev, reg, val); },
    [](void *p, uint8_t dev, uint8_t reg, uint8_t val) { return static_cast<DpSm8750 *>(p)->writeDio(dev, reg, val); },
    [](void *p, bool dp, bool usb, bool reversed) {
      auto &s = *static_cast<DpSm8750 *>(p);
      return s.io_.setMux && s.io_.setMux(s.io_.mmio.context, dp, usb, reversed);
    },
    [](void *p) { return static_cast<DpSm8750 *>(p)->pipePresent_; },
  };
}

bool DpSm8750::wait(uint64_t reg, uint32_t mask, uint32_t value, unsigned attempts) const
{
  for (unsigned i = 0; i != attempts; ++i) {
    if (matches(read(reg), mask, value)) return true;
    delay(10);
  }
  return false;
}

bool DpSm8750::updateRcg(uint64_t cmd) const
{
  const uint32_t word = read(cmd);
  if (word == UINT32_MAX) return false;
  write(cmd, word | 1);
  return wait(cmd, 1, 0);
}

bool DpSm8750::set(Journal &journal, uint64_t reg, uint32_t mask, uint32_t value, uint64_t rcg)
{
  if (journal.count == sizeof journal.changes / sizeof journal.changes[0]) return false;
  const uint32_t current = read(reg);
  const bool changed = current != UINT32_MAX && (current & mask) != value;
  if (changed) {
    journal.changes[journal.count++] = {reg, mask, current & mask, rcg};
    write(reg, (current & ~mask) | value);
  }
  return current != UINT32_MAX && (!rcg || !changed || updateRcg(rcg)) && matches(read(reg), mask, value);
}

bool DpSm8750::restore(Journal &journal)
{
  while (journal.count) {
    const Change &c = journal.changes[journal.count - 1];
    if (c.reg >= kDpAhb && c.reg < kDpAhb + kDpAhbBytes && !auxClocked()) return false;
    const uint32_t current = read(c.reg);
    if (current != UINT32_MAX && (current & c.mask) != c.saved) write(c.reg, (current & ~c.mask) | c.saved);
    const bool ok = matches(read(c.reg), c.mask, c.saved) && (!c.rcg || updateRcg(c.rcg));
    if (!ok) return false;
    // The branch must actually halt before restoring its RCG or removing PHY power.
    if (dpBranch(c.reg) && !wait(c.reg, kCbcrClkOff, kCbcrClkOff)) return false;
    --journal.count;
  }
  return true;
}

bool DpSm8750::usbParked()
{
  const auto clocks = surveyClocks([this](uint64_t reg) { return read(reg); });
  pipePresent_ = clocks.coreOn && clocks.usb30Gdsc != UINT32_MAX;
  if (!pipePresent_) return matches(clocks.usb30Gdsc, kGdscPwrOn | kGdscSwCollapse, kGdscSwCollapse);
  if (!knownIp(read(kDwc3 + kGsnpsid))) return false;
  const uint32_t gctl = read(kDwc3 + kGctl);
  switch ((gctl & kGctlPrtcapMask) >> kGctlPrtcapShift) {
    case kPrtcapDevice:
      return matches(read(kDwc3 + kDctl), kDctlRunStop | kDctlCsftrst, 0) &&
             matches(read(kDwc3 + kDsts), kDstsDevCtrlHlt, kDstsDevCtrlHlt);
    case kPrtcapHost: {
      const uint32_t cap = read(kXhci + kCapLength) & 0xff;
      return cap >= 0x20 && cap < 0x100 && matches(read(kXhci + cap + kOpUsbCmd), kUsbCmdRun | kUsbCmdHcrst, 0) &&
             matches(read(kXhci + cap + kOpUsbSts), kUsbStsHalted | kUsbStsCnr, kUsbStsHalted);
    }
    default: return false;
  }
}

// QSCRATCH GENERAL_CFG already selects UTMI as PIPE (UTMI_CLK_SEL + PIPE3_PHYSTATUS_SW, the clock not disabled): what Sm8750Dwc3 sets
// in both roles and what the USB2 host lease locks. 4-lane DP then writes no USB register at all.
bool DpSm8750::pipeOnUtmi()
{
  // Before any acquire: the controller is powered (usbParked set pipePresent_) and the glue's clocks run, as ready(UsbGlue) checks.
  if (!pipePresent_ || !surveyClocks([this](uint64_t reg) { return read(reg); }).coreOn ||
      !clockOn(read(kGcc + kGccUsb30MockUtmi))) return false;
  const uint32_t cfg = read(kQscratch + kQsGeneralCfg);
  constexpr uint32_t select = kQsPipeUtmiClkSel | kQsPipe3PhystatusSw;
  return cfg != UINT32_MAX && (cfg & (select | kQsPipeUtmiClkDis)) == select;
}

bool DpSm8750::claim(DpComboMode mode, bool flipped)
{
  if (mode_ != DpComboMode::UsbOnly) return false;
  // C0 (G2): a halted controller is needed only for a PIPE switch. With PIPE already on UTMI, 4-lane DP claims beside a running
  // controller (the USB2 host loan or device mode); under the USB2 host lease a PIPE switch is never allowed.
  const bool parked = usbParked();
  const bool utmi = pipeOnUtmi();
  if (lease_.usb2HostHeld() && !utmi) return false;
  if (!parked && !(mode == DpComboMode::Dp4LaneOnly && utmi)) return false;
  if (mode == DpComboMode::Dp4LaneOnly) {
    if (!lease_.claimDp(false, flipped)) return false;
    ownsDp_ = true;
  } else if (mode != DpComboMode::Usb3PlusDp2Lane) return false;
  mode_ = mode;
  flipped_ = flipped;
  return true;
}

void DpSm8750::unclaim()
{
  if (ownsDp_) lease_.releaseDp(inheritedUsb3_);
  mode_ = DpComboMode::UsbOnly;
  inheritedUsb3_ = ownsDp_ = pipePresent_ = false;
}

bool DpSm8750::qmpDomain(Journal &j)
{
  if (!io_.railsReady(io_.mmio.context)) return false;
  if (mode_ == DpComboMode::Usb3PlusDp2Lane)
    return matches(read(kPhyGdsc), kGdscPwrOn | kGdscSwCollapse, kGdscPwrOn);

  const uint32_t state = read(kPhyGdsc);
  if (state == UINT32_MAX) return false;
  if (state & kGdscPwrOn) return !(state & kGdscSwCollapse);
  if (!(state & kGdscSwCollapse)) return false;
  domainRaised_ = true;
  if (!set(j, kPhyGdsc, kGdscSwCollapse | kGdscWaitMask | kGdscRetainFf, kQmpWaits | kGdscRetainFf) ||
      !wait(kPhyGdsc + kGdscCfgOff, kGdscPowerUpComplete, kGdscPowerUpComplete)) return false;
  // Only the cold, exclusive route can assert the shared GCC resets.
  const unsigned domainChanges = j.count;
  if (!matches(read(kUsbPhyBcr), 1, 0) || !matches(read(kComboBcr), 1, 0) ||
      !set(j, kUsbPhyBcr, 1, 1) || !set(j, kComboBcr, 1, 1)) return false;
  delay(10);
  if (!set(j, kComboBcr, 1, 0) || !set(j, kUsbPhyBcr, 1, 0)) return false;
  j.count = domainChanges; // Both BCRs are back at their inherited values.
  return true;
}

bool DpSm8750::qmpOn() const
{
  return matches(read(kPhyGdsc), kGdscPwrOn | kGdscSwCollapse, kGdscPwrOn) &&
         clockOn(read(kPhyAux)) && clockOn(read(kPhyComAux)) &&
         matches(read(kTcsrUsb3ClkRef), 1, 1) &&
         matches(read(kUsbPhyBcr), 1, 0) && matches(read(kComboBcr), 1, 0);
}

bool DpSm8750::usb3Ready() const
{
  return qmpOn() && clockOn(read(kPhyPipe)) &&
         matches(read(kQmp + kPcs + kPcsStatus1), kPcsPhyStatus, 0) &&
         matches(read(kQmp + kPcs + kPcsSwReset), 1, 0) &&
         matches(read(kQmp + kPcs + kPcsPowerDown), 1, 1) &&
         matches(read(kQmp + kPcs + kPcsStart), 3, 3) &&
         matches(read(kQmp + kDpComPowerDown), 1, 1) &&
         matches(read(kQmp + kDpComSwReset), 1, 0) &&
         matches(read(kQmp + kDpComResetOvrd), kOvrdUsbReset | kOvrdUsbResetMux, 0) &&
         matches(read(kQmp + kDpComTypec), 3, kTypecPortSelectMux | unsigned(flipped_));
}

bool DpSm8750::qmpClocks(Journal &j)
{
  const bool share = mode_ == DpComboMode::Usb3PlusDp2Lane;
  if (!share && (!set(j, kTcsrUsb3ClkRef, 1, 1) ||
                 !set(j, kPhyAux, 1, 1) || !set(j, kPhyComAux, 1, 1) ||
                 !wait(kPhyAux, kCbcrClkOff, 0) || !wait(kPhyComAux, kCbcrClkOff, 0))) return false;
  // Shared GCC resets are deasserted here. DP_COM owns subsequent DP resets.
  if (!qmpOn()) return false;

  const uint32_t mode = read(kQmp + kDpComPhyMode);
  const uint32_t pcs = read(kQmp + kPcs + kPcsStart);
  if (mode == UINT32_MAX || pcs == UINT32_MAX || (mode & 7) > kPhyModeUsb3) return false;
  const bool usb3 = (mode & kPhyModeUsb3) && (pcs & 3);
  if (!share) return !usb3;
  if (!usb3 || !usb3Ready()) return false;

  ownsDp_ = lease_.claimDp(true, flipped_);
  if (!ownsDp_) ownsDp_ = inheritedUsb3_ = lease_.borrowUsb3ForDp(flipped_);
  return ownsDp_;
}

bool DpSm8750::dioOn() const

{
  return true; // Erhai: the mux is the WCD9395-USBSS, owned by ErhaiPump; no GENI/DIO4485 bus
}

bool DpSm8750::dioBus(Journal &j)

{
  (void)j;
  return true;
}

bool DpSm8750::dioCommand(unsigned opcode, unsigned flags, unsigned length, uint32_t data)

{
  (void)opcode; (void)flags; (void)length; (void)data;
  return false;
}

bool DpSm8750::stopDio()

{
  return true;
}

bool DpSm8750::readDio(uint8_t dev, uint8_t reg, uint8_t &value)

{
  (void)dev; (void)reg; (void)value;
  return false;
}

bool DpSm8750::writeDio(uint8_t dev, uint8_t reg, uint8_t value)

{
  (void)dev; (void)reg; (void)value;
  return false;
}

bool DpSm8750::dispOn() const
{
  const uint32_t ahb = read(kGcc + sm8750dpu::kGccDispAhb);
  return (clockOn(ahb) || sm8750dpu::branchHwGated(ahb)) &&
         matches(read(kDisp + sm8750dpu::kCcMdssGdsc), kGdscPwrOn | kGdscSwCollapse, kGdscPwrOn) &&
         clockOn(read(kDisp + sm8750dpu::kCcAhb));
}

bool DpSm8750::auxClocked() const
{
  return dispOn() && clockOn(read(kDisp + kCcDpAux));
}

bool DpSm8750::pulseDpReset(Journal &j, uint64_t reg, uint32_t mask)
{
  const unsigned count = j.count;
  if (!auxClocked() || !matches(read(reg), mask, 0) ||
      !set(j, reg, mask, mask) || j.count == count) return false;
  delay(1000);
  if (!auxClocked()) return false;
  const uint32_t asserted = read(reg);
  if (asserted == UINT32_MAX) return false;
  write(reg, asserted & ~mask);
  if (!matches(read(reg), mask, 0)) return false;
  --j.count;
  return true;
}

bool DpSm8750::auxClocks(Journal &j)
{
  if (!dispOn()) return false;
  constexpr uint32_t exclusive[] = {kCcDpAux, kCcDpLink, kCcDpLinkIntf, kCcDpRouterLinkIntf, kCcDpCrypto, kCcDpPixel0, kCcDpPixel1};
  for (uint32_t offset : exclusive)
    if (!clockOff(read(kDisp + offset))) return false;

  mmcxAttempted_ = true;
  if (!io_.voteMmcx(io_.mmio.context, true) ||
      !dispOn() ||
      !set(j, kDisp + kCcDpAuxRcg + 4, kRcgMask, kRcgXo, kDisp + kCcDpAuxRcg) ||
      !set(j, kDisp + kCcDpAux, 1, 1) || !wait(kDisp + kCcDpAux, kCbcrClkOff, 0)) return false;

  if (!pulseDpReset(j, kDpAhb + kAhbSwReset, 1)) return false;
  const uint32_t version = read(kDpAhb + kAhbHwVersion);
  return version != UINT32_MAX && version && pulseDpReset(j, kDpAhb + kAhbPhyCtrl, 5);
}

bool DpSm8750::linkClocks(Journal &j, uint32_t hz)
{
  if (!ready(DpResource::AuxClocks) || (hz != 162000000 && hz != 270000000 && hz != 540000000)) return false;
  return set(j, kDisp + kCcDpLinkRcg + 4, kRcgMask, kRcgDpLink, kDisp + kCcDpLinkRcg) &&
         set(j, kDisp + kCcDpLink, 1, 1) && set(j, kDisp + kCcDpLinkIntf, 1, 1);
}

bool DpSm8750::startStream(DpLink link, uint32_t pixelHz, const DpMsaTu &msa)
{
  const auto clock = pixelClock(link, pixelHz);
  const auto tu = tuWords(msa, link, pixelHz * 2);
  const uint64_t rcg = kDisp + kCcDpPixel0Rcg, branch = kDisp + kCcDpPixel0;
  if (!clock.cfg || !tu.size || pixelUpdate_ || !ready(DpResource::LinkClocks) ||
      !clockOff(read(branch)) || !wait(rcg, 1, 0))
    return false;
  pixelUpdate_ = true;
  if (!set(pixel_, rcg + kRcgM, 0xffff, clock.m) || !set(pixel_, rcg + kRcgN, 0xffff, clock.n) ||
      !set(pixel_, rcg + kRcgD, 0xffff, clock.d) || !set(pixel_, rcg + kRcgCfg, kRcgMask, clock.cfg) ||
      !updateRcg(rcg) || !set(pixel_, branch, 1, 1) || !wait(branch, kCbcrClkOff, 0))
    return false;

  // INTF_0 supplies timing. P0 is in wide bus with its own TPG and
  // standalone timing engine idle. MSA still describes the full raster.
  if (!matches(read(kDpP0 + kP0BistEnable), 1, 0) ||
      !matches(read(kDpP0 + kP0TimingEngineEn), 1, 0) ||
      !set(stream_, kDpP0 + kP0IntfConfig, 1u << 4, 1u << 4))
    return false;
  const uint32_t version = read(kDpAhb + kAhbHwVersion);
  if (!version || version == UINT32_MAX) return false;
  const auto pair = [](uint32_t h, uint32_t v) { return v << 16 | h; };
  const uint32_t sync = pair(msa.hSyncWidth | (uint32_t(!msa.hSyncPositive) << 15),
                             msa.vSyncWidth | (uint32_t(!msa.vSyncPositive) << 15));
  return set(stream_, kDpLink + kLinkMainlinkCtrl, 3u << 23, (version >= 0x10020000 ? 3u : 1u) << 23) &&
         set(stream_, kDpLink + kLinkConfigCtrl, 1, 0) && // asynchronous, software MVID
         set(stream_, kDpLink + 0x10, UINT32_MAX, msa.mvid) &&
         set(stream_, kDpLink + 0x18, UINT32_MAX, msa.nvid) &&
         set(stream_, kDpLink + kLinkTotalHorVer, UINT32_MAX, pair(msa.hTotal, msa.vTotal)) &&
         set(stream_, kDpLink + 0x20, UINT32_MAX, pair(msa.hStart, msa.vStart)) &&
         set(stream_, kDpLink + 0x24, UINT32_MAX, sync) &&
         set(stream_, kDpLink + kLinkActiveHorVer, UINT32_MAX, pair(msa.hActive, msa.vActive)) &&
         set(stream_, kDpLink + kLinkMisc, UINT32_MAX, pair(msa.misc0 | uint32_t(msa.misc1) << 8, 0)) &&
         set(stream_, kDpLink + 0x30, UINT32_MAX, tu.boundary) &&
         set(stream_, kDpLink + 0x34, UINT32_MAX, tu.moderation) &&
         set(stream_, kDpLink + kLinkTu, UINT32_MAX, tu.size);
}

bool DpSm8750::stopStream()
{
  if (!pixelUpdate_) return true;
  const uint64_t rcg = kDisp + kCcDpPixel0Rcg;
  if (!ready(DpResource::LinkClocks) || !wait(rcg, 1, 0) || !restore(stream_) ||
      !restore(pixel_) || !updateRcg(rcg))
    return false;
  pixelUpdate_ = false;
  return true;
}

bool DpSm8750::acquire(DpResource r, uint32_t hz)
{
  auto &j = journals_[unsigned(r)];
  bool ok = false;
  switch (r) {
    case DpResource::UsbGlue:
      ok = !pipePresent_ || (clockOn(read(kGcc + kGccUsb30MockUtmi)) &&
                           matches(read(kGcc + kGccUsb30MockUtmiRcg + 4), kRcgMask, kRcgXo));
      break;
    case DpResource::QmpDomain: ok = qmpDomain(j); break;
    case DpResource::QmpClocks: ok = qmpClocks(j); break;
    case DpResource::DioBus: ok = dioBus(j); break;
    case DpResource::AuxClocks: ok = auxClocks(j); break;
    case DpResource::LinkClocks: ok = linkClocks(j, hz); break;
    case DpResource::Count: return false;
  }
  if (ok) enabled_ |= bit(r);
  return ok;
}

bool DpSm8750::ready(DpResource r) const
{
  if (!(enabled_ & bit(r))) return false;
  switch (r) {
    case DpResource::UsbGlue:
      if (!pipePresent_) return true;
      return surveyClocks([this](uint64_t reg) { return read(reg); }).coreOn &&
             clockOn(read(kGcc + kGccUsb30MockUtmi));
    case DpResource::QmpDomain: return matches(read(kPhyGdsc), kGdscPwrOn, kGdscPwrOn);
    case DpResource::QmpClocks: return qmpOn();
    case DpResource::DioBus: return dioOn();
    case DpResource::AuxClocks:
      return auxClocked();
    case DpResource::LinkClocks:
      return ready(DpResource::AuxClocks) && clockOn(read(kDisp + kCcDpLink)) && clockOn(read(kDisp + kCcDpLinkIntf));
    case DpResource::Count: return false;
  }
  return false;
}

bool DpSm8750::release(DpResource r)
{
  auto &j = journals_[unsigned(r)];
  if (r == DpResource::LinkClocks && pixelUpdate_) return false;
  if (r == DpResource::DioBus && !stopDio()) return false;
  if (j.count && ((r == DpResource::AuxClocks || r == DpResource::LinkClocks) && !dispOn())) return false;
  if (!restore(j)) return false;
  if (r == DpResource::QmpClocks && mode_ == DpComboMode::Usb3PlusDp2Lane &&
      (enabled_ & bit(r)) && !usb3Ready()) return false;
  if (r == DpResource::QmpDomain && domainRaised_) {
    if (!wait(kPhyGdsc + kGdscCfgOff, kQmpDownComplete, kQmpDownComplete) ||
        !matches(read(kPhyGdsc), kGdscPwrOn, 0)) return false;
    domainRaised_ = false;
  }
  if (r == DpResource::AuxClocks && mmcxAttempted_) {
    if (!io_.voteMmcx(io_.mmio.context, false)) return false;
    mmcxAttempted_ = false;
  }
  enabled_ &= ~bit(r);
  return true;
}

bool DpSm8750::accessible(uint64_t address) const
{
  if (address == kQscratch + kQsGeneralCfg) return pipePresent_ && ready(DpResource::UsbGlue);
  if (address >= kQmp && address < kQmp + kQmpBytes) return ready(DpResource::QmpClocks);
  if ((address >= kDpAhb && address < kDpAhb + kDpAhbBytes) ||
      (address >= kDpAux && address < kDpAux + kDpAuxBytes)) return ready(DpResource::AuxClocks);
  if (address >= kDpLink && address < kDpLink + kDpLinkBytes) return ready(DpResource::LinkClocks);
  return false;
}

} // namespace sm8750dp
