#include "RangeCompensator.h"

#include <Preferences.h>
#include <cstring>
#include <memory>
#include <new>

#include "BoardConfig.h"
#include "JsonUtils.h"
#include "Storage.h"
#include "VrefManager.h"
#include "VrefPolicy.h"

namespace nhos {
namespace {
// v2.2: raw / conductance / auto (conductance). The keys of the mV-only
// virtual / auto modes before it are removed at boot, never read.
constexpr const char* kModeKey = "rng_mode2";
constexpr const char* kLegacyModeKey = "rng_mode";
constexpr const char* kLegacyRefRfbKey = "rng_ref_rfb";
constexpr const char* kLeakKey = "rng_leak";
// ADC linearisation from the table (v2.6.2, on unless switched off by set_range adc_lin).
constexpr const char* kAdcLinKey = "rng_alin";
// Live B (v2.12, off unless switched on by set_range live_b).
constexpr const char* kLiveBKey = "rng_liveb";
// Deci-ohms, so a saved 0 stays distinct from "never set" (the board default).
constexpr const char* kSeriesKey = "rng_rser";
constexpr const char* kRfbKey = "rfb_tbl";
constexpr const char* kRfbStatusKey = "rfb_st";
// The per-Vref calibration table (v2.6). A blob of another size (another
// version or board) is ignored: the device is then uncalibrated.
constexpr const char* kCalTableKey = "rng_ctbl";
// The low-end ADC correction (v2.12.0-beta.9), fitted by rfb_measure with the table.
constexpr const char* kAdcLowKey = "rng_alow";
struct AdcLowBlob {
  uint8_t version;
  uint8_t rows;
  uint8_t params;
  uint8_t points;
  uint32_t rowMask;
  float h[kRows][kAdcLowParams];
  int16_t offFix[kRows][kCalTableMaxPoints];  // 0.01 mV
  int16_t onFix[kRows][kCalTableMaxPoints];
};
constexpr uint8_t kAdcLowVersion = 3;  // 1, 2: development builds (no smoothing; fit without the ADC offset)
// v2.9: 12 points (up to 2000 mV) and, per row, which C points were extrapolated.
struct CalTableBlob {
  uint8_t version;
  uint8_t points;
  uint8_t rows;
  uint8_t reserved;
  uint32_t rowMask;
  float pointsMv[kCalTableMaxPoints];
  float off[kRows][kCalTableMaxPoints];
  float on[kRows][kCalTableMaxPoints];
  uint16_t onExtrap[kRows];
};
constexpr uint8_t kCalTableVersion = 2;
// v2.6-v2.8: 10 points, no extrapolation. Loaded into the v2 layout.
constexpr size_t kCalTableV1Points = 10;
struct CalTableBlobV1 {
  uint8_t version;
  uint8_t points;
  uint8_t rows;
  uint8_t reserved;
  uint32_t rowMask;
  float pointsMv[kCalTableV1Points];
  float off[kRows][kCalTableV1Points];
  float on[kRows][kCalTableV1Points];
};
static_assert(kCalTableV1Points <= kCalTableMaxPoints, "a v1 table fits the v2 layout");
// One staging copy for load and save (about 1.5 KB; kept off the task stacks).
CalTableBlob gCalBlob;
constexpr uint32_t kAutoStepMinMs = 400;
// Auto range v2's policy (set_range auto_policy, v2.11).
constexpr const char* kPolicyKey = "rng_pol";
struct PolicyBlob {
  uint8_t version;
  uint8_t flags;  // bit 0 legacy, 1 table prediction, 2 hdr
  uint8_t maxRaiseGears;
  uint8_t hdrMaxCols;
  uint16_t targetMv;
  uint16_t settleTargetMv;
  uint16_t earlyDropMv;
  uint16_t reserved;
  uint32_t holdMs;
};
constexpr uint8_t kPolicyVersion = 1;
// Adaptive readout (set_readout, v2.12).
constexpr const char* kReadoutKey = "rng_rdo";
struct ReadoutBlob {
  uint8_t version;
  uint8_t flags;  // bit 0 adaptive, 1 dither, 2 local slope, 3 fine ADC
  uint8_t fpsFloor;
  int8_t diagCol;
  uint32_t maxAgeMs;
  float underMv;
};
constexpr uint8_t kReadoutVersion = 1;
// The tracker reads each row this many times and keeps the median (a single
// read now and then lands several mV low).
constexpr int kTrackerReads = 3;
// A gear HDR re-read at within this long counts as in use (RangeCompensator::trackerSlot).
constexpr uint32_t kTrackerHotMs = 2000;
// A slot that stays on the frame's gear moves the DAC up to 2 x 32 codes
// (51.6 mV): 8 tau of the 100 us Vref filter leaves 0.02 mV.
constexpr uint32_t kTrackerSameGearSettleUs = 800;
float median3(float* v, int n) {
  if (n <= 1) {
    return v[0];
  }
  if (n == 2) {
    return 0.5f * (v[0] + v[1]);
  }
  float a = v[0], b = v[1], c = v[2];
  if (a > b) { const float t = a; a = b; b = t; }
  if (b > c) { const float t = b; b = c; c = t; }
  if (a > b) { const float t = a; a = b; b = t; }
  return b;
}
static_assert(kRows <= 32, "the saturation mask is one bit per row");
}  // namespace

bool ReadoutConfig::sanitize() {
  bool same = true;
  if (fpsFloor < 10 || fpsFloor > 120) {
    fpsFloor = fpsFloor < 10 ? 10 : 120;
    same = false;
  }
  if (maxAgeMs < 200 || maxAgeMs > 60000) {
    maxAgeMs = maxAgeMs < 200 ? 200 : 60000;
    same = false;
  }
  if (!(underMv >= 0.0f) || underMv > 50.0f) {
    underMv = underMv > 50.0f ? 50.0f : 0.0f;
    same = false;
  }
  if (diagCol < -1 || diagCol >= static_cast<int8_t>(kCols)) {
    diagCol = -1;
    same = false;
  }
  return same;
}

const char* rfbRowStatusName(RfbRowStatus status) {
  switch (status) {
    case RfbRowStatus::Ok: return "ok";
    case RfbRowStatus::NoFeedback: return "no_feedback";
    case RfbRowStatus::Saturated: return "saturated";
    case RfbRowStatus::Open: return "open";
    case RfbRowStatus::AdcFailed: return "adc_read_failed";
    case RfbRowStatus::Unknown:
    default: return "unknown";
  }
}

void RangeCompensator::begin(Storage& storage) {
  storage_ = &storage;
#if NHOS_BOARD_HAS_DAC_VREF
  enabled_ = true;
  Preferences& prefs = storage.prefs();
  // Before v2.2 the modes were raw / virtual / auto, all in mV. Whatever one was
  // saved, the device now starts in raw ADC mV and the user chooses again.
  if (prefs.isKey(kLegacyModeKey) || prefs.isKey(kLegacyRefRfbKey)) {
    prefs.remove(kLegacyModeKey);
    prefs.remove(kLegacyRefRfbKey);
  }
  const uint32_t mode = storage.getUInt(kModeKey, 0);
  mode_ = mode <= 2 ? static_cast<RangeMode>(mode) : RangeMode::Raw;
  leakComp_ = storage.getUInt(kLeakKey, 1) != 0;
  adcLinOn_ = storage.getUInt(kAdcLinKey, 1) != 0;
  liveBOn_ = storage.getUInt(kLiveBKey, 0) != 0;
  {
    const float saved = static_cast<float>(storage.getUInt(kSeriesKey, NHOS_BOARD_COL_SERIES_OHM * 10U)) / 10.0f;
    colSeriesOhm_ = saved >= 0.0f && saved <= kColSeriesMaxOhm ? saved : static_cast<float>(NHOS_BOARD_COL_SERIES_OHM);
  }
  for (size_t r = 0; r < kRows; ++r) {
    liveB_[r].reset();
  }
  // Rfb per row, then the ADC offset per row. A table from before the offsets
  // existed has the wrong length and is ignored (measure again).
  float table[2 * kRows] = {0};
  if (prefs.getBytesLength(kRfbKey) == sizeof(table) &&
      prefs.getBytes(kRfbKey, table, sizeof(table)) == sizeof(table)) {
    for (size_t i = 0; i < kRows; ++i) {
      const bool good = table[i] > 0.0f && table[i] < 10000000.0f;
      rfb_[i] = good ? table[i] : 0.0f;
      offset_[i] = (good && table[kRows + i] > -100.0f && table[kRows + i] < 100.0f) ? table[kRows + i] : 0.0f;
    }
  }
  uint8_t statuses[kRows] = {0};
  const bool haveStatus = prefs.getBytesLength(kRfbStatusKey) == sizeof(statuses) &&
                          prefs.getBytes(kRfbStatusKey, statuses, sizeof(statuses)) == sizeof(statuses);
  for (size_t i = 0; i < kRows; ++i) {
    // A table measured before statuses were kept: what Rfb says is all we know.
    RfbRowStatus status = rfb_[i] > 0.0f ? RfbRowStatus::Ok : RfbRowStatus::Unknown;
    if (haveStatus && statuses[i] <= static_cast<uint8_t>(RfbRowStatus::AdcFailed)) {
      status = static_cast<RfbRowStatus>(statuses[i]);
    }
    // Never "ok" without an Rfb, never anything else with one.
    if ((status == RfbRowStatus::Ok) != (rfb_[i] > 0.0f)) {
      status = rfb_[i] > 0.0f ? RfbRowStatus::Ok : RfbRowStatus::Unknown;
    }
    status_[i] = status;
  }
  // The low-end correction first: rebuildAdcLin() below uses it.
  {
    std::unique_ptr<AdcLowBlob> lb(new (std::nothrow) AdcLowBlob());
    if (lb && prefs.getBytesLength(kAdcLowKey) == sizeof(*lb) &&
        prefs.getBytes(kAdcLowKey, lb.get(), sizeof(*lb)) == sizeof(*lb) && lb->version == kAdcLowVersion &&
        lb->rows == kRows && lb->params == kAdcLowParams && lb->points == kCalTableMaxPoints) {
      memcpy(adcLow_, lb->h, sizeof(adcLow_));
      memcpy(calOffFix_, lb->offFix, sizeof(calOffFix_));
      memcpy(calOnFix_, lb->onFix, sizeof(calOnFix_));
      adcLowMask_ = lb->rowMask;
    }
  }
  // The calibration table. Must ascend, rows within the board.
  CalTableBlob& blob = gCalBlob;
  bool loaded = prefs.getBytesLength(kCalTableKey) == sizeof(blob) &&
                prefs.getBytes(kCalTableKey, &blob, sizeof(blob)) == sizeof(blob) && blob.version == kCalTableVersion;
  if (!loaded && prefs.getBytesLength(kCalTableKey) == sizeof(CalTableBlobV1)) {
    // A table from v2.6-v2.8: same readings, fewer points, nothing extrapolated.
    // On the heap for this one conversion at boot, not in .bss for good.
    std::unique_ptr<CalTableBlobV1> oldBlob(new (std::nothrow) CalTableBlobV1());
    if (oldBlob && prefs.getBytes(kCalTableKey, oldBlob.get(), sizeof(CalTableBlobV1)) == sizeof(CalTableBlobV1) &&
        oldBlob->version == 1) {
      const CalTableBlobV1& old = *oldBlob;
      memset(&blob, 0, sizeof(blob));
      blob.version = kCalTableVersion;
      blob.points = old.points;
      blob.rows = old.rows;
      blob.rowMask = old.rowMask;
      for (size_t i = 0; i < kCalTableV1Points; ++i) {
        blob.pointsMv[i] = old.pointsMv[i];
        for (size_t r = 0; r < kRows; ++r) {
          blob.off[r][i] = old.off[r][i];
          blob.on[r][i] = old.on[r][i];
        }
      }
      loaded = old.points <= kCalTableV1Points;
    }
  }
  if (loaded && blob.points >= 1 && blob.points <= kCalTableMaxPoints && blob.rows == kRows) {
    bool ascending = true;
    for (size_t i = 1; i < blob.points; ++i) {
      ascending = ascending && blob.pointsMv[i] > blob.pointsMv[i - 1];
    }
    if (ascending) {
      calPoints_ = blob.points;
      calRowMask_ = blob.rowMask & ((kRows >= 32) ? 0xFFFFFFFFUL : ((1UL << kRows) - 1));
      memcpy(calPointsMv_, blob.pointsMv, sizeof(calPointsMv_));
      memcpy(calOff_, blob.off, sizeof(calOff_));
      memcpy(calOn_, blob.on, sizeof(calOn_));
      memcpy(calOnExtrap_, blob.onExtrap, sizeof(calOnExtrap_));
      rebuildAdcLin();
    }
  }
  // Conductance needs the calibration table. Without one -- never measured, or
  // measured by firmware before v2.6 (Rfb and a single offset only, which read
  // tens of percent off at low Vref) -- the device starts in raw.
  if (mode_ != RangeMode::Raw && !calibrated()) {
    mode_ = RangeMode::Raw;
    saveSettings();
  }
  PolicyBlob pb = {};
  if (prefs.getBytesLength(kPolicyKey) == sizeof(pb) && prefs.getBytes(kPolicyKey, &pb, sizeof(pb)) == sizeof(pb) &&
      pb.version == kPolicyVersion) {
    policyCfg_.legacy = (pb.flags & 0x01) != 0;
    policyCfg_.tablePredict = (pb.flags & 0x02) != 0;
    policyCfg_.hdr = (pb.flags & 0x04) != 0;
    policyCfg_.maxRaiseGears = pb.maxRaiseGears;
    policyCfg_.hdrMaxCols = pb.hdrMaxCols;
    policyCfg_.targetMv = pb.targetMv;
    policyCfg_.settleTargetMv = pb.settleTargetMv;
    policyCfg_.earlyDropMv = pb.earlyDropMv;
    policyCfg_.holdMs = pb.holdMs;
    policyCfg_.sanitize();
  }
  v2_ = new (std::nothrow) V2State();
  if (v2_ != nullptr) {
    v2_->policy.configure(policyCfg_);
  }
  ReadoutBlob rb = {};
  if (prefs.getBytesLength(kReadoutKey) == sizeof(rb) && prefs.getBytes(kReadoutKey, &rb, sizeof(rb)) == sizeof(rb) &&
      rb.version == kReadoutVersion) {
    readoutCfg_.adaptive = (rb.flags & 0x01) != 0;
    readoutCfg_.dither = (rb.flags & 0x02) != 0;
    readoutCfg_.localSlope = (rb.flags & 0x04) != 0;
    readoutCfg_.fineAdc = (rb.flags & 0x08) != 0;
    readoutCfg_.fpsFloor = rb.fpsFloor;
    readoutCfg_.diagCol = rb.diagCol;
    readoutCfg_.maxAgeMs = rb.maxAgeMs;
    readoutCfg_.underMv = rb.underMv;
    readoutCfg_.sanitize();
  }
  // Auto range carries adaptive readout (v2.12.0-beta.7, set_range): a board
  // saved in auto with adaptive off by an earlier firmware gets it now.
  if (mode_ == RangeMode::Auto && !readoutCfg_.adaptive) {
    readoutCfg_.adaptive = true;
  }
  if (readoutCfg_.adaptive) {
    // Every boot starts with an empty tracker: cells read invalid until it fills.
    tracker_ = new (std::nothrow) Tracker();
    if (tracker_ == nullptr) {
      readoutCfg_.adaptive = false;
    }
  }
  rebuildGears();
  resetWindow(millis());
#endif
}

void RangeCompensator::setAutoPolicy(const AutoPolicyConfig& config) {
  policyCfg_ = config;
  policyCfg_.sanitize();
  if (v2_ != nullptr) {
    v2_->policy.configure(policyCfg_);
    v2_->policy.setGear(v2_->policy.gearAtOrBelow(vrefMv_), millis());
  }
  if (storage_ != nullptr) {
    PolicyBlob pb = {};
    pb.version = kPolicyVersion;
    pb.flags = static_cast<uint8_t>((policyCfg_.legacy ? 0x01 : 0) | (policyCfg_.tablePredict ? 0x02 : 0) |
                                    (policyCfg_.hdr ? 0x04 : 0));
    pb.maxRaiseGears = policyCfg_.maxRaiseGears;
    pb.hdrMaxCols = policyCfg_.hdrMaxCols;
    pb.targetMv = static_cast<uint16_t>(policyCfg_.targetMv + 0.5f);
    pb.settleTargetMv = static_cast<uint16_t>(policyCfg_.settleTargetMv + 0.5f);
    pb.earlyDropMv = static_cast<uint16_t>(policyCfg_.earlyDropMv + 0.5f);
    pb.holdMs = policyCfg_.holdMs;
    storage_->prefs().putBytes(kPolicyKey, &pb, sizeof(pb));
  }
  lastSatMs_ = millis();
  resetWindow(lastSatMs_);
}

// The gears are the table's Vref points (raw readings: the policy compares
// ADC millivolts with the rail).
void RangeCompensator::rebuildGears() {
  if (v2_ == nullptr) {
    return;
  }
  GearTable t;
  t.pointsMv = calPointsMv_;
  t.points = calPoints_;
  t.off = calOff_;
  t.on = calOn_;
  t.rowMask = calRowMask_;
  t.rows = kRows;
  t.shift = tracker_ != nullptr ? tracker_->shiftRaw : nullptr;
  v2_->policy.setTable(t);
  v2_->policy.setCeilingMv(autoCeilingMv_);
}

bool RangeCompensator::v2Active() const {
  return enabled_ && v2_ != nullptr && mode_ == RangeMode::Auto && !policyCfg_.legacy && calibrated() &&
         v2_->policy.ready();
}

void RangeCompensator::saveSettings() {
  if (storage_ == nullptr) {
    return;
  }
  storage_->putUInt(kModeKey, static_cast<uint32_t>(mode_));
  storage_->putUInt(kLeakKey, leakComp_ ? 1 : 0);
  storage_->putUInt(kAdcLinKey, adcLinOn_ ? 1 : 0);
  storage_->putUInt(kLiveBKey, liveBOn_ ? 1 : 0);
  storage_->putUInt(kSeriesKey, static_cast<uint32_t>(colSeriesOhm_ * 10.0f + 0.5f));
}

void RangeCompensator::resetWindow(uint32_t nowMs) {
  peakWindow_.reset(nowMs);
  windowStartMs_ = nowMs;
  framesAtVref_ = 0;
}

bool RangeCompensator::setMode(RangeMode mode) {
  if (!enabled_) {
    return false;
  }
  mode_ = mode;
  lastSatMs_ = millis();
  resetWindow(lastSatMs_);
  if (v2_ != nullptr) {
    v2_->policy.setGear(v2_->policy.gearAtOrBelow(vrefMv_), lastSatMs_);
  }
  saveSettings();
  return true;
}

bool RangeCompensator::setLeakCompensation(bool on) {
  if (!enabled_) {
    return false;
  }
  leakComp_ = on;
  saveSettings();
  return true;
}

bool RangeCompensator::setColSeriesOhm(float ohm) {
  if (!enabled_ || !(ohm >= 0.0f) || ohm > kColSeriesMaxOhm) {
    return false;
  }
  colSeriesOhm_ = ohm;
  saveSettings();
  return true;
}

bool RangeCompensator::setAdcLinearization(bool on) {
  if (!enabled_) {
    return false;
  }
  adcLinOn_ = on;
  // The shifts were kept in the other domain (linearised or not): start again.
  for (size_t r = 0; r < kRows; ++r) {
    liveB_[r].reset();
  }
  resetTracker();
  saveSettings();
  return true;
}

bool RangeCompensator::setLiveB(bool on) {
  if (!enabled_) {
    return false;
  }
  if (on != liveBOn_) {
    for (size_t r = 0; r < kRows; ++r) {
      liveB_[r].reset();
    }
  }
  liveBOn_ = on;
  saveSettings();
  return true;
}

void RangeCompensator::updateLiveB(size_t row, float idleMv, float vrefMv) {
  if (row >= kRows || (calRowMask_ & (1UL << row)) == 0) {
    return;
  }
  const bool lin = adcLinOn_ && (adcLinMask_ & (1UL << row)) != 0;
  const float mv = lin ? linMv(row, idleMv) : idleMv;
  liveB_[row].update(mv, vrefMv, calPointsMv_, lin ? calOffLin_[row] : calOff_[row], calPoints_);
}

float RangeCompensator::liveBShiftMv(size_t row, float vrefMv, bool* known) const {
  if (known != nullptr) {
    *known = false;
  }
  if (!liveBOn_ || row >= kRows || (calRowMask_ & (1UL << row)) == 0) {
    return 0.0f;
  }
  return liveB_[row].at(vrefMv, calPointsMv_, calPoints_, known);
}

void RangeCompensator::rebuildAdcLin() {
  adcLinMask_ = 0;
  for (size_t r = 0; r < kRows; ++r) {
    float* p = adcLin_[r];
    const bool ok = (calRowMask_ & (1UL << r)) != 0 &&
                    adcLinFromTable(calPointsMv_, calOff_[r], calOn_[r], calPoints_, p, calOnExtrap_[r]);
    if (!ok) {
      for (size_t j = 0; j < kAdcLinParams; ++j) {
        p[j] = 0.0f;
      }
    }
    if (ok) {
      adcLinMask_ |= (1UL << r);
    } else {
      adcLowMask_ &= ~(1UL << r);  // the low-end correction sits on top of this one
    }
    for (size_t i = 0; i < kCalTableMaxPoints; ++i) {
      calOffLin_[r][i] = ok && i < calPoints_ ? linMv(r, calOff_[r][i]) : calOff_[r][i];
      calOnLin_[r][i] = ok && i < calPoints_ ? linMv(r, calOn_[r][i]) : calOn_[r][i];
      if (ok && i < calPoints_ && rowLow(r)) {
        calOffLin_[r][i] += calOffFix_[r][i] * 0.01f;
        calOnLin_[r][i] += calOnFix_[r][i] * 0.01f;
      }
    }
  }
}

size_t RangeCompensator::adcLinRows() const {
  return static_cast<size_t>(__builtin_popcount(adcLinMask_ & calRowMask_));
}

void RangeCompensator::setVrefMv(float mv) {
  if (mv > vrefMv_ + 0.5f || mv < vrefMv_ - 0.5f) {
    resetWindow(millis());  // the window's peak was read at the old Vref
    vrefMoving_ = true;
    vrefChangedUs_ = micros();
  }
  vrefMv_ = mv;
}

void RangeCompensator::waitVrefSettled() {
  if (vrefMoving_) {
    const uint32_t elapsed = micros() - vrefChangedUs_;
    if (elapsed < kVrefSettleUs) {
      delayMicroseconds(kVrefSettleUs - elapsed);
    }
    vrefMoving_ = false;
  }
  if (dacSettlePending_) {
    const uint32_t elapsed = micros() - dacSettleFromUs_;
    if (elapsed < dacSettleNeedUs_) {
      delayMicroseconds(dacSettleNeedUs_ - elapsed);
    }
    dacSettlePending_ = false;
  }
}

void RangeCompensator::setRfbTable(const float* ohm, const float* offsetMv, const RfbRowStatus* status,
                                   size_t rows) {
  dropCalTable();  // measured with the old Rfb: setCalTable follows when there is a new one
  float table[2 * kRows] = {0};
  uint8_t statuses[kRows] = {0};
  for (size_t i = 0; i < kRows; ++i) {
    rfb_[i] = (i < rows && ohm[i] > 0.0f) ? ohm[i] : 0.0f;
    offset_[i] = (rfb_[i] > 0.0f && i < rows) ? offsetMv[i] : 0.0f;
    RfbRowStatus s = (i < rows && status != nullptr) ? status[i] : RfbRowStatus::Unknown;
    if ((s == RfbRowStatus::Ok) != (rfb_[i] > 0.0f)) {
      s = rfb_[i] > 0.0f ? RfbRowStatus::Ok : (i < rows ? RfbRowStatus::NoFeedback : RfbRowStatus::Unknown);
    }
    status_[i] = s;
    table[i] = rfb_[i];
    table[kRows + i] = offset_[i];
    statuses[i] = static_cast<uint8_t>(s);
  }
  if (storage_ != nullptr) {
    storage_->prefs().putBytes(kRfbKey, table, sizeof(table));
    storage_->prefs().putBytes(kRfbStatusKey, statuses, sizeof(statuses));
  }
  resetWindow(millis());
}

void RangeCompensator::dropCalTable() {
  for (size_t r = 0; r < kRows; ++r) {
    liveB_[r].reset();
  }
  resetTracker();
  calPoints_ = 0;
  calRowMask_ = 0;
  adcLinMask_ = 0;
  adcLowMask_ = 0;
  memset(adcLow_, 0, sizeof(adcLow_));
  memset(calOffFix_, 0, sizeof(calOffFix_));
  memset(calOnFix_, 0, sizeof(calOnFix_));
  memset(calOnExtrap_, 0, sizeof(calOnExtrap_));
  rebuildGears();
  if (storage_ != nullptr && storage_->prefs().isKey(kCalTableKey)) {
    storage_->prefs().remove(kCalTableKey);
  }
  if (storage_ != nullptr && storage_->prefs().isKey(kAdcLowKey)) {
    storage_->prefs().remove(kAdcLowKey);
  }
}

void RangeCompensator::setAdcLow(const float (*params)[kAdcLowParams], const float (*offFix)[kCalTableMaxPoints],
                                 const float (*onFix)[kCalTableMaxPoints], uint32_t rowMask) {
  adcLowMask_ = 0;
  memset(adcLow_, 0, sizeof(adcLow_));
  memset(calOffFix_, 0, sizeof(calOffFix_));
  memset(calOnFix_, 0, sizeof(calOnFix_));
  const auto centi = [](float mv) {
    return static_cast<int16_t>(lroundf(constrain(mv, -300.0f, 300.0f) * 100.0f));
  };
  for (size_t r = 0; params != nullptr && r < kRows; ++r) {
    if ((rowMask & adcLinMask_ & (1UL << r)) == 0) {
      continue;
    }
    memcpy(adcLow_[r], params[r], sizeof(adcLow_[r]));
    for (size_t i = 0; i < kCalTableMaxPoints; ++i) {
      calOffFix_[r][i] = offFix != nullptr ? centi(offFix[r][i]) : 0;
      calOnFix_[r][i] = onFix != nullptr ? centi(onFix[r][i]) : 0;
    }
    adcLowMask_ |= (1UL << r);
  }
  rebuildAdcLin();
  rebuildGears();
  if (storage_ == nullptr) {
    return;
  }
  if (adcLowMask_ == 0) {
    if (storage_->prefs().isKey(kAdcLowKey)) {
      storage_->prefs().remove(kAdcLowKey);
    }
    return;
  }
  std::unique_ptr<AdcLowBlob> lb(new (std::nothrow) AdcLowBlob());
  if (!lb) {
    return;
  }
  lb->version = kAdcLowVersion;
  lb->rows = static_cast<uint8_t>(kRows);
  lb->params = static_cast<uint8_t>(kAdcLowParams);
  lb->points = static_cast<uint8_t>(kCalTableMaxPoints);
  lb->rowMask = adcLowMask_;
  memcpy(lb->h, adcLow_, sizeof(lb->h));
  memcpy(lb->offFix, calOffFix_, sizeof(lb->offFix));
  memcpy(lb->onFix, calOnFix_, sizeof(lb->onFix));
  storage_->prefs().putBytes(kAdcLowKey, lb.get(), sizeof(*lb));
}

bool RangeCompensator::setAdcLowEnabled(bool on) {
  if (!enabled_) {
    return false;
  }
  adcLowOn_ = on;
  rebuildAdcLin();
  rebuildGears();
  // The shifts were kept in the other domain: start again.
  for (size_t r = 0; r < kRows; ++r) {
    liveB_[r].reset();
  }
  resetTracker();
  return true;
}

void RangeCompensator::setCalTable(const float* pointsMv, size_t points,
                                   const float* const* offMv, const float* const* onMv,
                                   const bool* rowValid, size_t rows, const uint16_t* onExtrap) {
  dropCalTable();
  if (pointsMv == nullptr || offMv == nullptr || onMv == nullptr || points == 0 || points > kCalTableMaxPoints) {
    return;
  }
  for (size_t i = 0; i < points; ++i) {
    if (offMv[i] == nullptr || onMv[i] == nullptr || (i > 0 && !(pointsMv[i] > pointsMv[i - 1]))) {
      return;
    }
  }
  CalTableBlob& blob = gCalBlob;
  memset(&blob, 0, sizeof(blob));
  blob.version = kCalTableVersion;
  blob.points = static_cast<uint8_t>(points);
  blob.rows = static_cast<uint8_t>(kRows);
  for (size_t i = 0; i < points; ++i) {
    blob.pointsMv[i] = pointsMv[i];
  }
  for (size_t r = 0; r < kRows && r < rows; ++r) {
    if (rowValid == nullptr || !rowValid[r]) {
      continue;
    }
    for (size_t i = 0; i < points; ++i) {
      blob.off[r][i] = offMv[i][r];
      blob.on[r][i] = onMv[i][r];
    }
    blob.onExtrap[r] = onExtrap != nullptr ? onExtrap[r] : 0;
    blob.rowMask |= (1UL << r);
  }
  calPoints_ = blob.points;
  calRowMask_ = blob.rowMask;
  memcpy(calPointsMv_, blob.pointsMv, sizeof(calPointsMv_));
  memcpy(calOff_, blob.off, sizeof(calOff_));
  memcpy(calOn_, blob.on, sizeof(calOn_));
  memcpy(calOnExtrap_, blob.onExtrap, sizeof(calOnExtrap_));
  rebuildAdcLin();
  rebuildGears();
  if (storage_ != nullptr && calRowMask_ != 0) {
    storage_->prefs().putBytes(kCalTableKey, &blob, sizeof(blob));
  }
}

void RangeCompensator::clearRfb() {
  dropCalTable();
  for (size_t i = 0; i < kRows; ++i) {
    rfb_[i] = 0.0f;
    offset_[i] = 0.0f;
    status_[i] = RfbRowStatus::Unknown;
  }
  if (storage_ != nullptr) {
    storage_->prefs().remove(kRfbKey);
    storage_->prefs().remove(kRfbStatusKey);
  }
}

size_t RangeCompensator::rfbKnownRows() const {
  size_t n = 0;
  for (size_t i = 0; i < kRows; ++i) {
    if (rfb_[i] > 0.0f) {
      ++n;
    }
  }
  return n;
}

void RangeCompensator::beginFrame(size_t rows, size_t cols, bool capture) {
  frameSatMask_ = 0;
  frameRows_ = rows;
  frameCols_ = cols;
  hdrColMask_ = 0;
  skipColMask_ = 0;
  hdrLevel_ = 0;
  frameLevels_ = 0;
  frameHasCodes_ = false;
  frameOutMask_ = 0;
  frameCapture_ = capture;
  // v2 reads a frame only on one of its gears: right after someone else moved
  // Vref the frame is read as is, and service() puts Vref back on a gear.
  // A captured frame (matrix_sample) is read at whatever Vref is set.
  frameV2_ = !capture && v2Active() && !bypass_ && rows * cols <= kAutoMaxCells && cols <= 32 &&
             v2_->policy.onGear(vrefMv_, v2_->policy.gear());
  if (frameV2_) {
    memset(v2_->want, 0, sizeof(v2_->want));
    skipColMask_ = v2_->policy.clippedColumns(rows, cols);
  }
  // Adaptive readout: the frame at its dither offset (written at the end of
  // the last frame, so normally already settled), read at the Vref it is.
  frameAdaptive_ = adaptiveActive() && rows * cols <= kCellStatusMaxCells;
  ++cacheStamp_;
  frameInvalid_ = false;
  frameHasStatus_ = false;
  memset(frameStatus_, 0, sizeof(frameStatus_));
  frameNowMs_ = millis();
  if (frameAdaptive_) {
    const uint16_t base = vref_->vrefMv();
    const int8_t o = readoutCfg_.dither ? ditherOffsetCodes(ditherStep_) : 0;
    if (!writeDither(base, o, 0)) {
      frameInvalid_ = true;  // the DAC did not take it: nothing in this frame is known
    }
    waitVrefSettled();
    frameOffset_ = o;
    frameActualMv_ = dacActualMv_;
  }
}

float RangeCompensator::tableFloorMv() const {
  const float minMv = static_cast<float>(kVrefMinMv);
  return calPoints_ > 0 && calPointsMv_[0] > minMv ? calPointsMv_[0] : minMv;
}

float RangeCompensator::toConductance(size_t row, uint8_t colPin, float rawMv, float vrefMv, bool reread) {
  const bool hasTable = (calRowMask_ & (1UL << row)) != 0;
  const float rfb = rfb_[row];
  // Conductance reads Vout, B and C through the row's ADC linearisation (all
  // three or none); raw mV output stays the ADC's own reading.
  const bool lin = mode_ != RangeMode::Raw && hasTable && adcLinOn_ && (adcLinMask_ & (1UL << row)) != 0;
  const float* off = lin ? calOffLin_[row] : calOff_[row];
  const float* on = lin ? calOnLin_[row] : calOn_[row];
  const float readMv = rawMv;
  if (lin) {
    rawMv = linMv(row, rawMv);
  }
  if (colPin == kLeakColumnPin) {
    // This row, with column 13 itself driven: what its idle self leaks later
    // (kept as read at the frame's Vref; linearised when it is used). A
    // re-read at another Vref does not replace it.
    if (!reread) {
      leakV13_[row] = readMv;
      leakValid_[row] = true;
    }
  } else if (leakComp_ && rfb > 0.0f && leakValid_[row]) {
    const float v13 = lin ? linMv(row, leakV13_[row]) : leakV13_[row];
    // Column 13 was read at the frame's Vref: against B there, live B's shift included.
    const float shift13 = mode_ != RangeMode::Raw ? liveBShiftMv(row, vrefMv_) : 0.0f;
    float leak = hasTable ? leakFromTableMv(v13, vrefMv_, calPointsMv_, off, on, calPoints_, kLeakResistorOhm, shift13)
                          : leakMv(v13, vrefMv_, rfb, kLeakResistorOhm, offset_[row]);
    if (reread && hasTable) {
      // The same leak conductance, at the re-read's Vref: scale by C - B.
      float b0 = 0.0f, c0 = 0.0f, b1 = 0.0f, c1 = 0.0f;
      if (calTableAt(vrefMv_, calPointsMv_, off, on, calPoints_, b0, c0) &&
          calTableAt(vrefMv, calPointsMv_, off, on, calPoints_, b1, c1) && c0 - b0 > 0.0f) {
        leak *= (c1 - b1) / (c0 - b0);
      }
    }
    rawMv -= leak;
  }
  if (mode_ != RangeMode::Raw) {
    // A row without a calibration table has no conductance to report: 0.
    if (!hasTable) {
      return 0.0f;
    }
    return seriesCorrectedUs(conductanceFromTableUs(rawMv, vrefMv, calPointsMv_, off, on, calPoints_, liveBShiftMv(row, vrefMv)),
                             colSeriesOhm_);
  }
  return rawMv;
}

float RangeCompensator::process(size_t row, size_t col, uint8_t colPin, float rawMv, float* adcMv) {
  if (adcMv != nullptr) {
    *adcMv = rawMv;
  }
  if (!enabled_ || bypass_ || row >= kRows) {
    return rawMv;
  }
  const float rfb = rfb_[row];
  // Only a row with a measured Rfb says anything about the range: one without
  // has no feedback, sits at the rail, and must not drive auto range down.
  if (rfb > 0.0f) {
    if (rawMv >= kSaturationMv) {
      frameSatMask_ |= (1UL << row);
    }
    if (rawMv > framePeakMv_) {
      framePeakMv_ = rawMv;
    }
  }
  float value = 0.0f;
  CellStatus st = CellStatus::Ok;
  // Auto range compares readings with fixed millivolts: a dithered one as if
  // read at the gear's own Vref (a clipped one stays clipped).
  float policyMv = rawMv;
  if (frameAdaptive_) {
    value = adaptiveValue(row, colPin, rawMv, vrefMv_, frameActualMv_, false, st);
    setCellStatus(row, col, st);
    if (!isSaturatedMv(rawMv)) {
      policyMv = deditherMv(rawMv, vref_->codeMv(vref_->vrefMv()), frameActualMv_);
    }
  } else {
    value = toConductance(row, colPin, rawMv, vrefMv_, false);
  }
  if (frameV2_ && row < frameRows_ && col < frameCols_) {
    const size_t i = row * frameCols_ + col;
    const bool counts = v2_->policy.rowInTable(row) && rfb > 0.0f;
    AutoCell& cell = v2_->cells[i];
    cell.rawMv = counts ? policyMv : 0.0f;
    cell.code = kCellMain;
    cell.gear = static_cast<uint8_t>(v2_->policy.gear());
    // No measurement: the policy still needs to know what is on the cell.
    cell.gUs = st == CellStatus::Invalid ? v2_->policy.estimateUs(row, cell.gear, policyMv) : value;
    if (counts && v2_->policy.wantsReread(policyMv)) {
      v2_->want[i] = 1;
      hdrColMask_ |= (1UL << col);
    }
  }
  return value;
}

bool RangeCompensator::skipColumn(size_t col) {
  if (!frameV2_ || col >= frameCols_ || (skipColMask_ & (1UL << col)) == 0) {
    return false;
  }
  for (size_t r = 0; r < frameRows_; ++r) {
    const size_t i = r * frameCols_ + col;
    AutoCell& cell = v2_->cells[i];
    const bool counts = v2_->policy.rowInTable(r) && rfb_[r] > 0.0f;
    // As if it had been read and clipped: the re-read's gear then comes from
    // the cell's last conductance. Invalid until it is read.
    cell.rawMv = counts ? kSaturationMv : 0.0f;
    cell.gUs = 0.0f;
    cell.code = kCellMain;
    cell.gear = static_cast<uint8_t>(v2_->policy.gear());
    v2_->want[i] = counts ? 1 : 0;
    setCellStatus(r, col, CellStatus::Invalid);
  }
  hdrColMask_ |= (1UL << col);
  framePeakMv_ = framePeakMv_ > kSaturationMv ? framePeakMv_ : kSaturationMv;
  return true;
}

bool RangeCompensator::hdrBeginLevel(uint8_t level) {
  if (!frameV2_ || hdrColMask_ == 0 || vref_ == nullptr || level < 1 || level > 2 || level != hdrLevel_ + 1) {
    return false;
  }
  AutoRangePolicy& p = v2_->policy;
  const size_t below = level == 1 ? p.gear() : hdrGear_;
  if (below == 0) {
    return false;
  }
  if (level == 1) {
    // The column budget: those not read yet, then the first columns; the rest
    // stay as read (a clipped one is lost and drops the frame's gear, AutoRangePolicy).
    uint32_t keep = hdrColMask_ & skipColMask_;
    uint8_t n = static_cast<uint8_t>(__builtin_popcount(keep));
    for (size_t c = 0; c < frameCols_; ++c) {
      if ((hdrColMask_ & ~keep & (1UL << c)) != 0 && n < policyCfg_.hdrMaxCols) {
        keep |= (1UL << c);
        ++n;
      }
    }
    if (keep != hdrColMask_) {
      for (size_t i = 0; i < frameRows_ * frameCols_; ++i) {
        if ((keep & (1UL << (i % frameCols_))) == 0) {
          v2_->want[i] = 0;
        }
      }
      hdrColMask_ = keep;
    }
    hdrStartUs_ = micros();
    hdrFrameDacUs_ = 0;
  }
  const size_t gear = level == 1 ? p.rereadGear(v2_->cells, v2_->want, frameRows_, frameCols_, below) : 0;
  if (gear >= below) {
    return false;
  }
  const float mv = p.gearMv(gear);
  const uint32_t dacStartUs = micros();
  bool written = false;
  if (frameAdaptive_) {
    // The level is dithered by the frame's own offset.
    written = writeDither(static_cast<uint16_t>(mv + 0.5f), frameOffset_, kVrefSettleUs);
    hdrActualMv_ = dacActualMv_;
    ++cacheStamp_;
    if (!written) {
      frameInvalid_ = true;
    }
  } else {
    written = vref_->writeTransientMv(static_cast<uint16_t>(mv + 0.5f));
  }
  hdrFrameDacUs_ += micros() - dacStartUs;
  if (!written) {
    return false;
  }
  // The heavy cells alone chose the gear; a clipped one spoiled its column's
  // other rows too.
  p.widenClippedColumns(v2_->cells, v2_->want, frameRows_, frameCols_, hdrColMask_);
  hdrLevel_ = level;
  hdrGear_ = static_cast<uint8_t>(gear);
  if (gear < kCalTableMaxPoints) {
    hdrGearUsedMs_[gear] = millis() | 1UL;  // never 0: 0 is "never"
  }
  hdrVrefMv_ = mv;
  frameLevels_ = level;
  frameLevelMv_[level - 1] = static_cast<uint16_t>(mv + 0.5f);
  if (frameAdaptive_) {
    waitVrefSettled();
  } else {
    delayMicroseconds(kVrefSettleUs);
  }
  return true;
}

bool RangeCompensator::hdrWants(size_t row, size_t col) const {
  return frameV2_ && hdrLevel_ > 0 && row < frameRows_ && col < frameCols_ && v2_->want[row * frameCols_ + col];
}

float RangeCompensator::processReread(size_t row, size_t col, uint8_t colPin, float rawMv) {
  float value = 0.0f;
  CellStatus st = CellStatus::Ok;
  float policyMv = rawMv;
  if (frameAdaptive_) {
    // At the Vref the node really had: the big step down leaves a tail.
    value = adaptiveValue(row, colPin, rawMv, hdrVrefMv_, hdrActualMv_ + vrefTailMv(), true, st);
    setCellStatus(row, col, st);
    if (!isSaturatedMv(rawMv)) {
      policyMv = deditherMv(rawMv, vref_->codeMv(static_cast<uint16_t>(hdrVrefMv_ + 0.5f)), hdrActualMv_);
    }
  } else {
    value = toConductance(row, colPin, rawMv, hdrVrefMv_, true);
  }
  const size_t i = row * frameCols_ + col;
  AutoCell& cell = v2_->cells[i];
  cell.gUs = st == CellStatus::Invalid ? v2_->policy.estimateUs(row, hdrGear_, policyMv) : value;
  cell.rawMv = policyMv;
  cell.code = hdrLevel_;
  cell.gear = hdrGear_;
  v2_->want[i] = isSaturatedMv(rawMv) ? 1 : 0;  // the next level, if any
  ++hdrCells_;
  return value;
}

void RangeCompensator::hdrEndLevel() {
  uint32_t mask = 0;
  for (size_t i = 0; i < frameRows_ * frameCols_; ++i) {
    if (v2_->want[i]) {
      mask |= (1UL << (i % frameCols_));
    }
  }
  hdrColMask_ = mask;
}

void RangeCompensator::hdrFinish() {
  if (hdrLevel_ == 0) {
    return;
  }
  if (vref_ != nullptr) {
    const uint32_t dacStartUs = micros();
    if (frameAdaptive_) {
      prepareNextFrameDac(kVrefSettleUs);  // straight to the next frame's dither offset
    } else {
      vref_->restoreDac();
    }
    hdrFrameDacUs_ += micros() - dacStartUs;
  }
  // The next frame waits the filter out (waitVrefSettled).
  vrefMoving_ = true;
  vrefChangedUs_ = micros();
  lastHdrUs_ = micros() - hdrStartUs_;
  ++hdrFrames_;
  hdrSumUs_ += lastHdrUs_;
  hdrSumDacUs_ += hdrFrameDacUs_;
  hdrSumLevels_ += hdrLevel_;
  if (lastHdrUs_ > hdrMaxUs_) {
    hdrMaxUs_ = lastHdrUs_;
  }
  hdrColMask_ = 0;
}

void RangeCompensator::endFrame(uint32_t nowMs) {
  if (frameV2_) {
    // A cell clipped where it was read last is out of range: its value is a lower bound.
    const size_t n = frameRows_ * frameCols_;
    memset(frameCodes_, 0, sizeof(frameCodes_));
    for (size_t i = 0; i < n; ++i) {
      AutoCell& cell = v2_->cells[i];
      if (isSaturatedMv(cell.rawMv)) {
        cell.code = kCellOutOfRange;
        frameOutMask_ |= (1UL << (i / frameCols_));
        ++outOfRangeCells_;
      }
      if (cell.code != kCellMain) {
        frameHasCodes_ = true;
        frameCodes_[i / 4] |= static_cast<uint8_t>(cell.code << (2 * (i % 4)));
      }
    }
    lastDecision_ = v2_->policy.endFrame(v2_->cells, frameRows_, frameCols_, nowMs);
    frameSatMask_ = frameOutMask_;
    if (frameAdaptive_) {
      for (size_t i = 0; i < n; ++i) {
        if (v2_->cells[i].code == kCellOutOfRange) {
          putCellStatus(frameStatus_, i, CellStatus::Over);
        }
      }
    }
  } else {
    lastDecision_ = AutoDecision::Hold;
  }
  if (frameAdaptive_) {
    captureFrameEnd();
  }
  lastSatMask_ = frameSatMask_;
  haveFrame_ = true;
  lastFrameMs_ = nowMs;
  frameVrefMv_ = vrefMv_;
  if (frameSatMask_ != 0) {
    ++satFrames_;
    lastSatMs_ = nowMs;
  }
  peakWindow_.add(framePeakMv_, nowMs);
  framePeakMv_ = 0.0f;
  ++framesAtVref_;
}

void RangeCompensator::captureFrameEnd() {
  if (!frameAdaptive_) {
    return;
  }
  const size_t n = frameRows_ * frameCols_;
  if (frameInvalid_) {
    for (size_t i = 0; i < n; ++i) {
      putCellStatus(frameStatus_, i, CellStatus::Invalid);
    }
    ++invalidFrames_;
  }
  for (size_t i = 0; i < n; ++i) {
    switch (getCellStatus(frameStatus_, i)) {
      case CellStatus::Ok: break;
      case CellStatus::Under: ++underCells_; frameHasStatus_ = true; break;
      case CellStatus::Over: ++overCells_; frameHasStatus_ = true; break;
      case CellStatus::Invalid: ++invalidCells_; frameHasStatus_ = true; break;
    }
  }
  // The next frame's dither offset, now, so it settles while nothing reads.
  prepareNextFrameDac(0);
  if (readoutCfg_.dither) {
    ++ditherStep_;
  }
}

// ---- Adaptive readout -------------------------------------------------------

bool RangeCompensator::setReadout(const ReadoutConfig& config) {
  if (!enabled_) {
    return false;
  }
  ReadoutConfig next = config;
  next.sanitize();
  bool reset = next.adaptive != readoutCfg_.adaptive || next.fineAdc != readoutCfg_.fineAdc;
  if (next.adaptive && tracker_ == nullptr) {
    tracker_ = new (std::nothrow) Tracker();
    if (tracker_ == nullptr) {
      return false;
    }
    reset = true;
  }
  readoutCfg_ = next;
  rebuildGears();  // the policy's prediction follows the tracker's shifts
  if (reset) {
    resetTracker();
  }
  if (!readoutCfg_.adaptive) {
    // Off: the DAC back on the plain Vref, as before.
    if (dacValid_ && vref_ != nullptr) {
      vref_->restoreDac();
      vrefMoving_ = true;
      vrefChangedUs_ = micros();
    }
    dacValid_ = false;
  }
  saveReadout();
  return true;
}

void RangeCompensator::saveReadout() {
  if (storage_ == nullptr) {
    return;
  }
  ReadoutBlob rb = {};
  rb.version = kReadoutVersion;
  rb.flags = static_cast<uint8_t>((readoutCfg_.adaptive ? 0x01 : 0) | (readoutCfg_.dither ? 0x02 : 0) |
                                  (readoutCfg_.localSlope ? 0x04 : 0) | (readoutCfg_.fineAdc ? 0x08 : 0));
  rb.fpsFloor = readoutCfg_.fpsFloor;
  rb.diagCol = readoutCfg_.diagCol;
  rb.maxAgeMs = readoutCfg_.maxAgeMs;
  rb.underMv = readoutCfg_.underMv;
  storage_->prefs().putBytes(kReadoutKey, &rb, sizeof(rb));
}

bool RangeCompensator::adaptiveActive() const {
  return enabled_ && readoutCfg_.adaptive && tracker_ != nullptr && !bypass_ && mode_ != RangeMode::Raw &&
         calibrated() && vref_ != nullptr && vref_->available();
}

void RangeCompensator::resetTracker() {
  if (tracker_ != nullptr) {
    memset(tracker_, 0, sizeof(Tracker));
  }
  pacer_.reset();
  dacValid_ = false;
}

int RangeCompensator::entryFor(float baseMv) const {
  for (size_t g = 0; g < calPoints_; ++g) {
    const float d = calPointsMv_[g] - baseMv;
    if (d <= kGearToleranceMv && d >= -kGearToleranceMv) {
      return static_cast<int>(g);
    }
  }
  if (tracker_ != nullptr && tracker_->customMv > 0.0f) {
    const float d = tracker_->customMv - baseMv;
    if (d <= kGearToleranceMv && d >= -kGearToleranceMv) {
      return static_cast<int>(kCalTableMaxPoints);
    }
  }
  return -1;
}

float RangeCompensator::entryMv(int e) const {
  if (e >= 0 && e < static_cast<int>(kCalTableMaxPoints)) {
    return calPointsMv_[e];
  }
  return tracker_ != nullptr ? tracker_->customMv : 0.0f;
}

float RangeCompensator::entryTableB(size_t row, int e, bool lin) const {
  const float* off = lin ? calOffLin_[row] : calOff_[row];
  if (e >= 0 && e < static_cast<int>(kCalTableMaxPoints)) {
    return off[e];
  }
  const float* on = lin ? calOnLin_[row] : calOn_[row];
  float b = 0.0f, c = 0.0f;
  calTableAt(entryMv(e), calPointsMv_, off, on, calPoints_, b, c);
  return b;
}

bool RangeCompensator::predictB(size_t row, float baseMv, float actualMv, BPrediction& out) const {
  if (tracker_ == nullptr || row >= kRows) {
    return false;
  }
  const int e = entryFor(baseMv);
  if (e < 0) {
    return false;
  }
  const BaselineFit& f = tracker_->fit[row][e];
  if (!f.filled() || f.ageMs(frameNowMs_) > readoutCfg_.maxAgeMs) {
    return false;  // no live B, or one too old to stand for now: the cell is invalid
  }
  float b0 = 0.0f;
  if (!f.intercept(b0)) {
    return false;
  }
  const bool lin = rowLin(row);
  const float em = entryMv(e);
  const float beta = calTableSlope(em, calPointsMv_, lin ? calOffLin_[row] : calOff_[row], calPoints_);
  const float x = beta * (actualMv - vref_->codeMv(static_cast<uint16_t>(em + 0.5f)));
  float k = 1.0f;
  out.haveK = f.slope(k);
  out.k = out.haveK ? k : 1.0f;
  out.bMv = entryTableB(row, e, lin) + b0 + out.k * x;
  return true;
}

float RangeCompensator::adaptiveValue(size_t row, uint8_t colPin, float rawMv, float baseMv, float actualMv,
                                      bool reread, CellStatus& status) {
  status = CellStatus::Invalid;
  if (row >= kRows || (calRowMask_ & (1UL << row)) == 0 || !(rfb_[row] > 0.0f)) {
    return 0.0f;  // a row with no table measures nothing
  }
  const bool lin = rowLin(row);
  const float* off = lin ? calOffLin_[row] : calOff_[row];
  const float* on = lin ? calOnLin_[row] : calOn_[row];
  // Per row and frame: B's prediction and the table at the actual Vref (the
  // fit only changes in a tracker slot, between frames).
  RowCache& rc = rowCache_[row];
  if (rc.stamp != cacheStamp_ || rc.baseMv != baseMv || rc.actualMv != actualMv) {
    rc.stamp = cacheStamp_;
    rc.baseMv = baseMv;
    rc.actualMv = actualMv;
    rc.bp = BPrediction();
    rc.haveB = predictB(row, baseMv, actualMv, rc.bp);
    rc.tableOk = calTableAt(actualMv, calPointsMv_, off, on, calPoints_, rc.b, rc.c);
    rc.slopeHiMv = readoutCfg_.dither && vref_ != nullptr
                       ? static_cast<float>(vref_->ditherSpanCodes(static_cast<uint16_t>(baseMv + 0.5f),
                                                                   kDitherAmplitudeCodes,
                                                                   static_cast<uint16_t>(tableFloorMv() + 0.5f))) *
                             kDacMvPerCode
                       : kSlopeBlendHiMv;
  }
  const BPrediction& bp = rc.bp;
  const bool haveB = rc.haveB;
  if (colPin == kLeakColumnPin && !reread) {
    // Column 13 itself: kept for the leak of this row's later cells, with
    // the B and Vref it was read at.
    leakV13_[row] = rawMv;
    leakValid_[row] = haveB;
    leakActualMv_[row] = actualMv;
    leakBMv_[row] = bp.bMv;
  }
  if (!haveB) {
    return 0.0f;
  }
  float v = lin ? linMv(row, rawMv) : rawMv;
  if (colPin != kLeakColumnPin && leakComp_ && leakValid_[row]) {
    // Column 13's leak, the same for the row's every cell after it.
    if (rc.leakStamp != cacheStamp_ || rc.leakAt != leakActualMv_[row] || rc.leakV13 != leakV13_[row] ||
        rc.leakB != leakBMv_[row]) {
      rc.leakStamp = cacheStamp_;
      rc.leakAt = leakActualMv_[row];
      rc.leakV13 = leakV13_[row];
      rc.leakB = leakBMv_[row];
      rc.b13 = 0.0f;
      rc.c13 = 0.0f;
      rc.leakOk = calTableAt(rc.leakAt, calPointsMv_, off, on, calPoints_, rc.b13, rc.c13);
      if (rc.leakOk) {
        const float v13 = lin ? linMv(row, rc.leakV13) : rc.leakV13;
        rc.leak = leakFromTableMv(v13, rc.leakAt, calPointsMv_, off, on, calPoints_, kLeakResistorOhm,
                                  rc.leakB - rc.b13);
      }
    }
    if (rc.leakOk) {
      float leak = rc.leak;
      if (reread && rc.tableOk && rc.c13 - rc.b13 > 0.0f) {
        leak *= (rc.c - rc.b) / (rc.c13 - rc.b13);
      }
      v -= leak;
    }
  }
  if (!rc.tableOk) {
    return 0.0f;
  }
  const float b = rc.b;
  const float c = rc.c;
  float signal = v - bp.bMv;
  if (readoutCfg_.localSlope) {
    const float a = signal < 0.0f ? -signal : signal;
    if (!bp.haveK && a < rc.slopeHiMv) {
      return 0.0f;  // a small signal needs k and there is none yet
    }
    signal = localSlopeSignalMv(signal, bp.k, rc.slopeHiMv);
  }
  if (isSaturatedMv(rawMv)) {
    status = CellStatus::Over;
  } else if (readoutCfg_.underMv > 0.0f && signal < readoutCfg_.underMv) {
    status = CellStatus::Under;
  } else {
    status = CellStatus::Ok;
  }
  if (!(signal > 0.0f)) {
    return 0.0f;
  }
  return seriesCorrectedUs(signal / (c - b) * (1.0e6f / kCalResistorOhm), colSeriesOhm_);
}

bool RangeCompensator::writeDither(uint16_t baseMv, int8_t offset, uint32_t settleUs) {
  if (vref_ == nullptr) {
    return false;
  }
  const bool ours = dacValid_ && dacWritesSeen_ == vref_->dacWrites();
  if (ours && dacBase_ == baseMv && dacOffset_ == offset) {
    return true;
  }
  uint32_t need = settleUs;
  if (need == 0) {
    const int d = (ours && dacBase_ == baseMv) ? (offset > dacOffset_ ? offset - dacOffset_ : dacOffset_ - offset) : 1000;
    need = d <= 1 ? kDitherSettleUs : (d <= 2 * kDitherAmplitudeCodes + 4 ? kTrackerSameGearSettleUs : kVrefSettleUs);
  }
  float actual = 0.0f;
  // The whole dither span inside the DAC's range: at the ceiling it moves
  // down, at the floor (the table's first point) it shrinks.
  const bool ok = vref_->writeOffsetCodes(baseMv, offset, actual, kDitherAmplitudeCodes,
                                          static_cast<uint16_t>(tableFloorMv() + 0.5f));
  if (ok && ours) {
    vrefTail_.step(dacActualMv_, actual, micros(), kVrefTailPpm, kVrefTailTauUs);
  } else {
    vrefTail_ = VrefTail();  // where the node came from is not known
  }
  dacValid_ = ok;
  dacBase_ = baseMv;
  dacOffset_ = offset;
  dacActualMv_ = ok ? actual : vref_->codeMv(baseMv);
  dacWritesSeen_ = vref_->dacWrites();
  // An earlier wait still running keeps whichever ends later.
  const uint32_t now = micros();
  if (dacSettlePending_) {
    const uint32_t left = dacSettleNeedUs_ > now - dacSettleFromUs_ ? dacSettleNeedUs_ - (now - dacSettleFromUs_) : 0;
    need = left > need ? left : need;
  }
  dacSettlePending_ = true;
  dacSettleFromUs_ = now;
  dacSettleNeedUs_ = need;
  return ok;
}

void RangeCompensator::prepareNextFrameDac(uint32_t settleUs) {
  if (!adaptiveActive()) {
    return;
  }
  const int8_t o = readoutCfg_.dither ? ditherOffsetCodes(ditherStep_ + 1) : 0;
  writeDither(vref_->vrefMv(), o, settleUs);
}

void RangeCompensator::setCellStatus(size_t row, size_t col, CellStatus s) {
  if (row < frameRows_ && col < frameCols_ && row * frameCols_ + col < kCellStatusMaxCells) {
    putCellStatus(frameStatus_, row * frameCols_ + col, s);
  }
}

CellStatus RangeCompensator::cellStatus(size_t i) const {
  if (!frameAdaptive_ || i >= frameRows_ * frameCols_ || i >= kCellStatusMaxCells) {
    return CellStatus::Ok;
  }
  return getCellStatus(frameStatus_, i);
}

uint32_t RangeCompensator::trackerCostUs() const { return trackerCostEstUs_ + kVrefSettleUs; }

bool RangeCompensator::trackerEntryStale(int e, uint32_t nowMs) const {
  const uint32_t limit = readoutCfg_.maxAgeMs / 2;
  for (size_t r = 0; r < kRows; ++r) {
    if ((calRowMask_ & (1UL << r)) == 0 || !(rfb_[r] > 0.0f)) {
      continue;
    }
    const BaselineFit& f = tracker_->fit[r][e];
    if (!f.filled() || f.ageMs(nowMs) > limit) {
      return true;
    }
  }
  return false;
}

bool RangeCompensator::trackerOverdue(uint32_t nowMs) const {
  if (!adaptiveActive()) {
    return false;
  }
  const int cur = entryFor(vrefMv_);
  if (cur < 0 || trackerEntryStale(cur, nowMs)) {
    return true;
  }
  if (v2Active()) {
    for (size_t g = 0; g < v2_->policy.usableGears() && g < kCalTableMaxPoints; ++g) {
      const uint32_t used = hdrGearUsedMs_[g];
      if (used != 0 && nowMs - used <= kTrackerHotMs && trackerEntryStale(static_cast<int>(g), nowMs)) {
        return true;
      }
    }
  }
  return false;
}

bool RangeCompensator::trackerStarving(uint32_t nowMs) const {
  if (!adaptiveActive()) {
    return false;
  }
  const int cur = entryFor(vrefMv_);
  if (cur < 0 || trackerEntryStale(cur, nowMs)) {
    return true;
  }
  if (v2Active()) {
    const float ceiling = static_cast<float>(vref_->ceilingMv());
    for (size_t g = 0; g < v2_->policy.usableGears(); ++g) {
      if (calPointsMv_[g] <= ceiling + 0.5f && trackerEntryStale(static_cast<int>(g), nowMs)) {
        return true;
      }
    }
  }
  return false;
}

void RangeCompensator::trackerSlot(TrackerReadFn read, void* ctx, size_t rows, bool forced) {
  if (!adaptiveActive() || read == nullptr) {
    return;
  }
  const uint32_t t0 = micros();
  const uint32_t nowMs = millis();
  int cur = entryFor(vrefMv_);
  if (cur < 0) {
    // An off-grid Vref (set_vref between table points): the extra entry follows it.
    const int e = static_cast<int>(kCalTableMaxPoints);
    for (size_t r = 0; r < kRows; ++r) {
      tracker_->fit[r][e].reset();
    }
    tracker_->phase[e] = 0;
    tracker_->customMv = vrefMv_;
    cur = e;
  }
  int use = cur;
  if (v2Active()) {
    const float ceiling = static_cast<float>(vref_->ceilingMv());
    // A gear's age: its oldest row (never read: the maximum).
    auto gearAge = [&](int g) {
      uint32_t age = 0;
      for (size_t r = 0; r < kRows; ++r) {
        if ((calRowMask_ & (1UL << r)) == 0) {
          continue;
        }
        const BaselineFit& f = tracker_->fit[r][g];
        const uint32_t a = f.filled() ? f.ageMs(nowMs) : 0xFFFFFFFFUL;
        age = a > age ? a : age;
      }
      return age;
    };
    // HDR re-reads at gears the frame does not sit at (level 2 always at the
    // floor). Their B must be fresh too, or the re-read cells read invalid;
    // the round robin over every gear alone let the floor's age past
    // max_age_ms (A6DC, 2026-12-22: 50 mV at 3.4 s with 12 gears). A gear HDR
    // used in the last kTrackerHotMs is refreshed once its B is a quarter of
    // max_age_ms old, the oldest first: in the odd slots, and in the even ones
    // too while the frame's own gear is still fresh.
    const uint32_t refreshMs = readoutCfg_.maxAgeMs / 4;
    int hot = -1;
    uint32_t hotAge = 0;
    for (size_t g = 0; g < v2_->policy.usableGears() && g < kCalTableMaxPoints; ++g) {
      const uint32_t used = hdrGearUsedMs_[g];
      if (static_cast<int>(g) == cur || used == 0 || nowMs - used > kTrackerHotMs || calPointsMv_[g] > ceiling + 0.5f) {
        continue;
      }
      const uint32_t age = gearAge(static_cast<int>(g));
      if (age > refreshMs && (hot < 0 || age > hotAge)) {
        hot = static_cast<int>(g);
        hotAge = age;
      }
    }
    if ((trackerSlots_ & 1U) != 0) {
      if (hot >= 0) {
        use = hot;
      } else {
        // The usable gear read longest ago (never read first).
        uint32_t oldest = 0;
        int pick = -1;
        for (size_t g = 0; g < v2_->policy.usableGears(); ++g) {
          if (static_cast<int>(g) == cur || calPointsMv_[g] > ceiling + 0.5f) {
            continue;
          }
          const uint32_t age = gearAge(static_cast<int>(g));
          if (pick < 0 || age > oldest) {
            pick = static_cast<int>(g);
            oldest = age;
          }
        }
        if (pick >= 0) {
          use = pick;
        }
      }
    } else if (hot >= 0 && gearAge(cur) <= refreshMs) {
      use = hot;
    }
  }
  const float em = entryMv(use);
  const uint16_t emU = static_cast<uint16_t>(em + 0.5f);
  // Its own triangle, 7 codes a visit: the first few visits already spread.
  const int8_t o = ditherOffsetCodes(tracker_->phase[use]++ * 7U);
  const bool moved = use != cur;
  if (!writeDither(emU, o, moved ? kVrefSettleUs : kTrackerSameGearSettleUs)) {
    ++trackerFails_;
    dacValid_ = false;
    return;
  }
  waitVrefSettled();
  const float actual = dacActualMv_;
  const float codeBase = vref_->codeMv(emU);
  const bool diag = readoutCfg_.diagCol >= 0 && !moved && (trackerSlots_ % 4U) == 0;
  for (size_t r = 0; r < rows && r < kRows; ++r) {
    if ((calRowMask_ & (1UL << r)) == 0 || !(rfb_[r] > 0.0f)) {
      continue;
    }
    float v[kTrackerReads];
    int good = 0;
    const float tail = vrefTailMv();
    for (int i = 0; i < kTrackerReads; ++i) {
      bool ok = true;
      const float mv = read(ctx, r, -1, &ok);
      if (ok) {
        v[good++] = mv;
      }
    }
    if (good == 0) {
      continue;
    }
    const bool lin = rowLin(r);
    float y = median3(v, good);
    if (lin) {
      y = linMv(r, y);
    }
    const float beta = calTableSlope(em, calPointsMv_, lin ? calOffLin_[r] : calOff_[r], calPoints_);
    const float x = beta * (actual + tail - codeBase);
    const float yRef = entryTableB(r, use, lin);
    BaselineFit& f = tracker_->fit[r][use];
    f.add(x, y - yRef, nowMs);
    float b0 = 0.0f;
    const bool haveB0 = f.intercept(b0);
    if (use < static_cast<int>(kCalTableMaxPoints) && haveB0) {
      tracker_->shiftRaw[r][use] = b0;
    }
    if (diag && haveB0) {
      bool ok = true;
      float d = read(ctx, r, readoutCfg_.diagCol, &ok);
      if (ok) {
        if (lin) {
          d = linMv(r, d);
        }
        float k = 1.0f;
        if (!f.slope(k)) {
          k = 1.0f;
        }
        const float resid = d - (yRef + b0 + k * x);
        uint32_t& n = tracker_->diagN[r];
        if (n < 64) {
          ++n;
        }
        tracker_->diagMv[r] += (resid - tracker_->diagMv[r]) / static_cast<float>(n);
      }
    }
  }
  // Back to the next frame's Vref; the frame waits the settle out.
  writeDither(vref_->vrefMv(), readoutCfg_.dither ? ditherOffsetCodes(ditherStep_) : 0,
              moved ? kVrefSettleUs : kTrackerSameGearSettleUs);
  const uint32_t us = micros() - t0;
  trackerLastUs_ = us;
  trackerSumUs_ += us;
  if (us > trackerMaxUs_) {
    trackerMaxUs_ = us;
  }
  // The cost estimate: up at once, down slowly (a slot to another gear costs more).
  trackerCostEstUs_ = us > trackerCostEstUs_ ? us : trackerCostEstUs_ - (trackerCostEstUs_ - us) / 32;
  ++cacheStamp_;  // the fits moved: no cached prediction outlives this slot
  ++trackerSlots_;
  if (forced) {
    ++trackerForced_;
  }
}

void RangeCompensator::noteFrameUs(uint32_t periodUs) {
  frameUsLast_ = periodUs;
  if (periodUs > frameUsMax_) {
    frameUsMax_ = periodUs;
  }
  if (adaptiveActive() && readoutCfg_.fpsFloor > 0 && periodUs > 1000000UL / readoutCfg_.fpsFloor) {
    ++floorMisses_;
  }
}

String RangeCompensator::readoutDetailJson() const {
  String out = "{";
  bool first = true;
  jsonBoolField(out, "active", adaptiveActive(), first);
  out += ",\"entries\":[";
  bool fe = true;
  if (tracker_ != nullptr) {
    const uint32_t nowMs = millis();
    for (int e = 0; e < kTrackerEntries; ++e) {
      if (e < static_cast<int>(kCalTableMaxPoints) ? static_cast<size_t>(e) >= calPoints_ : !(tracker_->customMv > 0.0f)) {
        continue;
      }
      String shift = "[", slope = "[", age = "[", n = "[";
      for (size_t r = 0; r < kRows; ++r) {
        const BaselineFit& f = tracker_->fit[r][e];
        float b0 = 0.0f, k = 0.0f;
        if (r) {
          shift += ",";
          slope += ",";
          age += ",";
          n += ",";
        }
        shift += f.intercept(b0) ? String(b0, 2) : String("null");
        slope += f.slope(k) ? String(k, 3) : String("null");
        age += f.n > 0 ? String(static_cast<unsigned long>(f.ageMs(nowMs))) : String("null");
        n += String(static_cast<unsigned long>(f.n));
      }
      if (!fe) {
        out += ",";
      }
      fe = false;
      out += "{\"mv\":";
      out += String(entryMv(e), 1);
      out += ",\"shift_mv\":" + shift + "]";
      out += ",\"k\":" + slope + "]";
      out += ",\"age_ms\":" + age + "]";
      out += ",\"n\":" + n + "]}";
    }
  }
  out += "]}";
  return out;
}

void RangeCompensator::service(uint32_t nowMs, VrefManager& vref) {
  if (!enabled_ || bypass_ || !vref.available()) {
    return;
  }
  // Auto range may use all the strap ceiling allows; leaving it brings Vref
  // back within the operator's limit (VrefManager::setAutoRange).
  vref.setAutoRange(mode_ == RangeMode::Auto && calibrated());
  // Follow whoever else moved Vref (set_vref, a lowered ceiling).
  setVrefMv(static_cast<float>(vref.vrefMv()));
  const float strapMv = static_cast<float>(vref.strapCeilingMv());
  const float tableTopMv = calPoints_ > 0 ? calPointsMv_[calPoints_ - 1] : 0.0f;
  const float floorMv = tableFloorMv();
  autoCeilingMv_ = autoRangeCeilingMv(strapMv, floorMv, tableTopMv);
  autoCeilingBy_ = autoCeilingMv_ <= floorMv
                       ? "floor"
                       : ((tableTopMv > 0.0f ? tableTopMv : kAutoRangeMaxVrefMv) < strapMv ? "table" : "strap");
  if (mode_ != RangeMode::Auto || !calibrated()) {
    settling_ = false;
    return;
  }
  if (v2_ != nullptr) {
    v2_->policy.setCeilingMv(autoCeilingMv_);
  }
  if (v2Active()) {
    serviceV2(nowMs, vref);
    return;
  }
  // No frame for a while (scan stopped or stalled): the saturation mask and the
  // peak are stale, so they must not move Vref either way.
  if (!autoRangeFrameFresh(haveFrame_, nowMs - lastFrameMs_)) {
    return;
  }
  if (settling_ && static_cast<int32_t>(nowMs - settleUntilMs_) > 0) {
    settling_ = false;  // the jump never came (nothing to raise to): slow rules again
  }
  // A drop or a settle jump acts on the very next frame; the slow steps keep
  // their pace.
  const bool fast = lastSatMask_ != 0 || settling_;
  if (!fast && nowMs - lastAutoStepMs_ < kAutoStepMinMs) {
    return;
  }
  AutoRangeInput in;
  in.currentVrefMv = vrefMv_;
  in.saturatedRows = static_cast<size_t>(__builtin_popcount(lastSatMask_));
  in.quietMs = nowMs - lastSatMs_;
  in.windowPeakMv = peakWindow_.peakMv();
  in.windowMs = nowMs - windowStartMs_;
  in.floorMv = floorMv;
  in.softFloorMv = kAutoRangeSoftFloorMv;
  in.ceilingMv = autoCeilingMv_;
  in.framesAtVref = framesAtVref_;
  in.settling = settling_;
  const float before = vrefMv_;
  const float next = autoRangeNextVrefMv(in);
  if (next > vrefMv_ + 0.5f || next < vrefMv_ - 0.5f) {
    const char* failure = "";
    if (vref.setVrefMv(static_cast<uint32_t>(next + 0.5f), failure)) {
      setVrefMv(static_cast<float>(vref.vrefMv()));
      resetWindow(nowMs);
      lastAutoStepMs_ = nowMs;
      ++autoSteps_;
      if (next < before) {
        // Dropped on a clip: the next frame measures every row, then one jump back.
        settling_ = true;
        settleUntilMs_ = nowMs + kAutoRangeSettleMs;
      } else {
        settling_ = false;
      }
    }
  }
}

// Auto range v2: puts Vref on the policy's gear. The policy itself moved at
// endFrame; a Vref someone else set (set_vref, a lower ceiling) becomes the
// gear at or below it.
void RangeCompensator::serviceV2(uint32_t nowMs, VrefManager& vref) {
  AutoRangePolicy& p = v2_->policy;
  if (vref.vrefMv() + kGearToleranceMv < v2AppliedMv_ || vref.vrefMv() > v2AppliedMv_ + kGearToleranceMv) {
    if (v2AppliedMv_ > 0.0f) {
      p.setGear(p.gearAtOrBelow(vrefMv_), nowMs);
    }
  }
  const float target = p.gearMv(p.gear());
  if (p.onGear(vrefMv_, p.gear())) {
    v2AppliedMv_ = vrefMv_;
    return;
  }
  const char* failure = "";
  if (vref.setVrefMv(static_cast<uint32_t>(target + 0.5f), failure)) {
    setVrefMv(static_cast<float>(vref.vrefMv()));
    v2AppliedMv_ = vrefMv_;
    resetWindow(nowMs);
    lastAutoStepMs_ = nowMs;
    ++autoSteps_;
  } else {
    // Out of reach (a ceiling below the gear): the highest gear that is not.
    p.setGear(p.gearAtOrBelow(static_cast<float>(vref.ceilingMv())), nowMs);
  }
}

size_t RangeCompensator::encodeFrameTlv(uint8_t* out, size_t capacity) const {
  if (!enabled_) {
    return 0;
  }
  const float mv = frameVrefMv_ < 0.0f ? 0.0f : (frameVrefMv_ > 65535.0f ? 65535.0f : frameVrefMv_);
  uint8_t extra = 0;
  if (frameV2_) {
    extra = static_cast<uint8_t>((policyCfg_.hdr ? kRangeFlagHdr : 0) |
                                 ((static_cast<uint8_t>(lastDecision_) << kRangeDecisionShift) & kRangeDecisionMask));
  }
  size_t len = encodeRangeTlv(conductance(), autoRange(), static_cast<uint16_t>(mv + 0.5f), lastSatMask_, out,
                              capacity, extra);
  if (len > 0 && frameV2_ && frameHasCodes_) {
    len += encodeRangeCellsTlv(frameLevelMv_, frameLevels_, frameCodes_, frameRows_ * frameCols_, out + len,
                               capacity - len);
  }
  if (len > 0 && frameAdaptive_ && frameHasStatus_) {
    len += encodeCellStatusTlv(frameInvalid_ ? kCellStatusFlagFrameInvalid : 0, frameStatus_, frameRows_ * frameCols_,
                               out + len, capacity - len);
  }
  return len;
}

String RangeCompensator::statusJson() const {
  String out = "{";
  bool first = true;
  jsonBoolField(out, "supported", enabled_, first);
  if (!enabled_) {
    out += "}";
    return out;
  }
  const char* modeName =
      mode_ == RangeMode::Raw ? "raw" : (mode_ == RangeMode::Conductance ? "conductance" : "auto");
  jsonStringField(out, "mode", modeName, first);
  jsonStringField(out, "output_unit", conductance() ? "uS" : "mV", first);
  jsonBoolField(out, "auto", autoRange(), first);
  // The mV calibration curves and tare are not applied to conductance.
  jsonBoolField(out, "leak_compensation", leakComp_, first);
  jsonRawField(out, "col_series_ohm", String(colSeriesOhm_, 1), first);
  // ADC linearisation (conductance only): the switch, and the rows whose
  // table gave a correction.
  jsonBoolField(out, "adc_linearization", adcLinOn_, first);
  jsonUnsignedField(out, "adc_lin_rows", adcLinRows(), first);
  jsonBoolField(out, "adc_low", adcLowOn_, first);
  jsonUnsignedField(out, "adc_low_rows", adcLowRows(), first);
  // Live B: the switch and, per row, the shift in use at the current Vref
  // (mV, null while a row has none yet or no table).
  jsonBoolField(out, "live_b", liveBOn_, first);
  if (liveBOn_) {
    out += ",\"live_b_shift_mv\":[";
    for (size_t r = 0; r < kRows; ++r) {
      bool known = false;
      const float v = liveBShiftMv(r, vrefMv_, &known);
      if (r) out += ",";
      out += known ? String(v, 2) : String("null");
    }
    out += "]";
  }
  {
    // Adaptive readout (set_readout): the settings, the frame just read, the
    // tracker, and per row the live B / k / age at the current Vref.
    String ro = "{";
    bool rf = true;
    jsonBoolField(ro, "adaptive", readoutCfg_.adaptive, rf);
    jsonBoolField(ro, "active", adaptiveActive(), rf);
    jsonBoolField(ro, "dither", readoutCfg_.dither, rf);
    jsonBoolField(ro, "local_slope", readoutCfg_.localSlope, rf);
    jsonBoolField(ro, "fine_adc", readoutCfg_.fineAdc, rf);
    jsonUnsignedField(ro, "max_age_ms", readoutCfg_.maxAgeMs, rf);
    jsonUnsignedField(ro, "fps_floor", readoutCfg_.fpsFloor, rf);
    jsonRawField(ro, "under_mv", String(readoutCfg_.underMv, 2), rf);
    jsonRawField(ro, "diag_col", String(static_cast<int>(readoutCfg_.diagCol)), rf);
    jsonRawField(ro, "dither_offset_codes", String(static_cast<int>(frameOffset_)), rf);
    jsonRawField(ro, "frame_vref_actual_mv", String(frameActualMv_, 2), rf);
    jsonUnsignedField(ro, "frame_period_us", frameUsLast_, rf);
    jsonUnsignedField(ro, "frame_period_max_us", frameUsMax_, rf);
    jsonUnsignedField(ro, "floor_misses", floorMisses_, rf);
    jsonUnsignedField(ro, "tracker_slots", trackerSlots_, rf);
    jsonUnsignedField(ro, "tracker_forced", trackerForced_, rf);
    jsonUnsignedField(ro, "tracker_skips", trackerSkips_, rf);
    jsonUnsignedField(ro, "tracker_fails", trackerFails_, rf);
    jsonUnsignedField(ro, "tracker_last_us", trackerLastUs_, rf);
    jsonUnsignedField(ro, "tracker_max_us", trackerMaxUs_, rf);
    jsonUnsignedField(ro, "tracker_cost_us", trackerCostUs(), rf);
    jsonUnsignedField(ro, "tracker_gap", pacer_.gap, rf);
    jsonUnsignedField(ro, "tracker_backoffs", pacer_.backoffs, rf);
    jsonUnsignedField(ro, "tracker_usual_late_us", static_cast<uint32_t>(pacer_.usualLateUs + 0.5f), rf);
    jsonUnsignedField(ro, "tracker_sum_ms", static_cast<uint32_t>(trackerSumUs_ / 1000), rf);
    jsonUnsignedField(ro, "invalid_frames", invalidFrames_, rf);
    jsonUnsignedField(ro, "invalid_cells", invalidCells_, rf);
    jsonUnsignedField(ro, "under_cells", underCells_, rf);
    jsonUnsignedField(ro, "over_cells", overCells_, rf);
    if (tracker_ != nullptr) {
      const int e = entryFor(vrefMv_);
      const uint32_t nowMs = millis();
      String shift = "[", slope = "[", age = "[", diag = "[";
      for (size_t r = 0; r < kRows; ++r) {
        if (r) {
          shift += ",";
          slope += ",";
          age += ",";
          diag += ",";
        }
        float b0 = 0.0f, k = 0.0f;
        const BaselineFit* f = e >= 0 ? &tracker_->fit[r][e] : nullptr;
        shift += (f != nullptr && f->intercept(b0)) ? String(b0, 2) : String("null");
        slope += (f != nullptr && f->slope(k)) ? String(k, 3) : String("null");
        age += (f != nullptr && f->n > 0) ? String(static_cast<unsigned long>(f->ageMs(nowMs))) : String("null");
        diag += tracker_->diagN[r] > 0 ? String(tracker_->diagMv[r], 2) : String("null");
      }
      jsonRawField(ro, "live_b_shift_mv", shift + "]", rf);
      jsonRawField(ro, "local_slope_k", slope + "]", rf);
      jsonRawField(ro, "baseline_age_ms", age + "]", rf);
      if (readoutCfg_.diagCol >= 0) {
        jsonRawField(ro, "diag_driven_minus_idle_mv", diag + "]", rf);
      }
    }
    ro += "}";
    jsonRawField(out, "readout", ro, first);
  }
  jsonUnsignedField(out, "vref_mv", static_cast<uint32_t>(vrefMv_ + 0.5f), first);
  jsonUnsignedField(out, "auto_ceiling_mv", static_cast<uint32_t>(autoCeilingMv_ + 0.5f), first);
  // What holds auto range's ceiling: the GPIO45 strap check, the table's top
  // (measure Rfb again once the strap allows more), or the floor.
  jsonStringField(out, "auto_ceiling_by", autoCeilingBy_, first);
  jsonUnsignedField(out, "cal_table_top_mv",
                    calPoints_ > 0 ? static_cast<uint32_t>(calPointsMv_[calPoints_ - 1] + 0.5f) : 0, first);
  jsonUnsignedField(out, "rfb_known_rows", rfbKnownRows(), first);
  // Rows with a calibration table: conductance and auto range need at least one.
  jsonUnsignedField(out, "cal_table_rows", calTableRows(), first);
  jsonUnsignedField(out, "cal_table_points", calPoints_, first);
  jsonBoolField(out, "calibration_required", !calibrated(), first);
  jsonBoolField(out, "calibration_outdated", calibrationOutdated(), first);
  String table = "[";
  String offsets = "[";
  String statuses = "[";
  for (size_t i = 0; i < kRows; ++i) {
    if (i) {
      table += ",";
      offsets += ",";
      statuses += ",";
    }
    table += String(static_cast<unsigned long>(rfb_[i] + 0.5f));
    offsets += String(offset_[i], 1);
    statuses += "\"";
    statuses += rfbRowStatusName(status_[i]);
    statuses += "\"";
  }
  table += "]";
  offsets += "]";
  statuses += "]";
  jsonRawField(out, "rfb_ohm", table, first);
  jsonRawField(out, "offset_mv", offsets, first);
  jsonRawField(out, "rfb_status", statuses, first);
  jsonUnsignedField(out, "saturated_rows", __builtin_popcount(lastSatMask_), first);
  jsonUnsignedField(out, "saturated_rows_mask", lastSatMask_, first);
  jsonUnsignedField(out, "saturated_frames", satFrames_, first);
  jsonUnsignedField(out, "window_peak_mv", static_cast<uint32_t>(peakWindow_.peakMv() + 0.5f), first);
  jsonUnsignedField(out, "auto_steps", autoSteps_, first);
  // Auto range v2 (set_range auto_policy): the settings, then what it did.
  String pol = "{";
  bool pf = true;
  jsonStringField(pol, "rule", policyCfg_.legacy ? "legacy" : "v2", pf);
  jsonStringField(pol, "predict", policyCfg_.tablePredict ? "table" : "proportional", pf);
  jsonUnsignedField(pol, "target_mv", static_cast<uint32_t>(policyCfg_.targetMv + 0.5f), pf);
  jsonUnsignedField(pol, "settle_target_mv", static_cast<uint32_t>(policyCfg_.settleTargetMv + 0.5f), pf);
  jsonUnsignedField(pol, "early_drop_mv", static_cast<uint32_t>(policyCfg_.earlyDropMv + 0.5f), pf);
  jsonUnsignedField(pol, "hold_ms", policyCfg_.holdMs, pf);
  jsonUnsignedField(pol, "max_raise_gears", policyCfg_.maxRaiseGears, pf);
  jsonBoolField(pol, "hdr", policyCfg_.hdr, pf);
  jsonUnsignedField(pol, "hdr_max_cols", policyCfg_.hdrMaxCols, pf);
  pol += "}";
  jsonRawField(out, "auto_policy", pol, first);
  if (v2_ != nullptr) {
    const AutoRangePolicy& p = v2_->policy;
    String gears = "[";
    for (size_t g = 0; g < p.usableGears(); ++g) {
      if (g) {
        gears += ",";
      }
      gears += String(static_cast<unsigned long>(p.gearMv(g) + 0.5f));
    }
    gears += "]";
    jsonRawField(out, "auto_gears_mv", gears, first);
    jsonBoolField(out, "auto_v2_active", v2Active(), first);
    jsonUnsignedField(out, "auto_clip_drops", p.decisions(AutoDecision::ClipDrop), first);
    jsonUnsignedField(out, "auto_early_drops", p.decisions(AutoDecision::EarlyDrop), first);
    jsonUnsignedField(out, "auto_raises", p.decisions(AutoDecision::Raise), first);
  }
  jsonUnsignedField(out, "hdr_frames", hdrFrames_, first);
  jsonUnsignedField(out, "hdr_cells", hdrCells_, first);
  jsonUnsignedField(out, "hdr_last_us", lastHdrUs_, first);
  jsonUnsignedField(out, "hdr_sum_ms", static_cast<uint32_t>(hdrSumUs_ / 1000), first);
  jsonUnsignedField(out, "hdr_sum_dac_ms", static_cast<uint32_t>(hdrSumDacUs_ / 1000), first);
  jsonUnsignedField(out, "hdr_levels", hdrSumLevels_, first);
  jsonUnsignedField(out, "hdr_max_us", hdrMaxUs_, first);
  jsonUnsignedField(out, "out_of_range_cells", outOfRangeCells_, first);
  out += "}";
  return out;
}

}  // namespace nhos
