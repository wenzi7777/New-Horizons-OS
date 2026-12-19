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
constexpr const char* kRfbKey = "rfb_tbl";
constexpr const char* kRfbStatusKey = "rfb_st";
// The per-Vref calibration table (v2.6). A blob of another size (another
// version or board) is ignored: the device is then uncalibrated.
constexpr const char* kCalTableKey = "rng_ctbl";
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
static_assert(kRows <= 32, "the saturation mask is one bit per row");
}  // namespace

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

bool RangeCompensator::setAdcLinearization(bool on) {
  if (!enabled_) {
    return false;
  }
  adcLinOn_ = on;
  // The shifts were kept in the other domain (linearised or not): start again.
  for (size_t r = 0; r < kRows; ++r) {
    liveB_[r].reset();
  }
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
  const float mv = lin ? adcLinearMv(idleMv, adcLin_[row]) : idleMv;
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
    for (size_t i = 0; i < kCalTableMaxPoints; ++i) {
      calOffLin_[r][i] = ok && i < calPoints_ ? adcLinearMv(calOff_[r][i], p) : calOff_[r][i];
      calOnLin_[r][i] = ok && i < calPoints_ ? adcLinearMv(calOn_[r][i], p) : calOn_[r][i];
    }
    if (ok) {
      adcLinMask_ |= (1UL << r);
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
  if (!vrefMoving_) {
    return;
  }
  const uint32_t elapsed = micros() - vrefChangedUs_;
  if (elapsed < kVrefSettleUs) {
    delayMicroseconds(kVrefSettleUs - elapsed);
  }
  vrefMoving_ = false;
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
  calPoints_ = 0;
  calRowMask_ = 0;
  adcLinMask_ = 0;
  memset(calOnExtrap_, 0, sizeof(calOnExtrap_));
  rebuildGears();
  if (storage_ != nullptr && storage_->prefs().isKey(kCalTableKey)) {
    storage_->prefs().remove(kCalTableKey);
  }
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

void RangeCompensator::beginFrame(size_t rows, size_t cols) {
  frameSatMask_ = 0;
  frameRows_ = rows;
  frameCols_ = cols;
  hdrColMask_ = 0;
  hdrLevel_ = 0;
  frameLevels_ = 0;
  frameHasCodes_ = false;
  frameOutMask_ = 0;
  // v2 reads a frame only on one of its gears: right after someone else moved
  // Vref the frame is read as is, and service() puts Vref back on a gear.
  frameV2_ = v2Active() && !bypass_ && rows * cols <= kAutoMaxCells && cols <= 32 &&
             v2_->policy.onGear(vrefMv_, v2_->policy.gear());
  if (frameV2_) {
    memset(v2_->want, 0, sizeof(v2_->want));
  }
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
    rawMv = adcLinearMv(rawMv, adcLin_[row]);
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
    const float v13 = lin ? adcLinearMv(leakV13_[row], adcLin_[row]) : leakV13_[row];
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
    return conductanceFromTableUs(rawMv, vrefMv, calPointsMv_, off, on, calPoints_, liveBShiftMv(row, vrefMv));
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
  const float value = toConductance(row, colPin, rawMv, vrefMv_, false);
  if (frameV2_ && row < frameRows_ && col < frameCols_) {
    const size_t i = row * frameCols_ + col;
    const bool counts = v2_->policy.rowInTable(row) && rfb > 0.0f;
    AutoCell& cell = v2_->cells[i];
    cell.gUs = value;
    cell.rawMv = counts ? rawMv : 0.0f;
    cell.code = kCellMain;
    cell.gear = static_cast<uint8_t>(v2_->policy.gear());
    if (counts && v2_->policy.wantsReread(rawMv)) {
      v2_->want[i] = 1;
      hdrColMask_ |= (1UL << col);
    }
  }
  return value;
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
    // The column budget: the first columns only; the rest stay as read (a
    // clipped one is lost and drops the frame's gear, AutoRangePolicy).
    uint32_t keep = 0;
    uint8_t n = 0;
    for (size_t c = 0; c < frameCols_; ++c) {
      if ((hdrColMask_ & (1UL << c)) != 0 && n < policyCfg_.hdrMaxCols) {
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
  const bool written = vref_->writeTransientMv(static_cast<uint16_t>(mv + 0.5f));
  hdrFrameDacUs_ += micros() - dacStartUs;
  if (!written) {
    return false;
  }
  hdrLevel_ = level;
  hdrGear_ = static_cast<uint8_t>(gear);
  hdrVrefMv_ = mv;
  frameLevels_ = level;
  frameLevelMv_[level - 1] = static_cast<uint16_t>(mv + 0.5f);
  delayMicroseconds(kVrefSettleUs);
  return true;
}

bool RangeCompensator::hdrWants(size_t row, size_t col) const {
  return frameV2_ && hdrLevel_ > 0 && row < frameRows_ && col < frameCols_ && v2_->want[row * frameCols_ + col];
}

float RangeCompensator::processReread(size_t row, size_t col, uint8_t colPin, float rawMv) {
  const float value = toConductance(row, colPin, rawMv, hdrVrefMv_, true);
  const size_t i = row * frameCols_ + col;
  AutoCell& cell = v2_->cells[i];
  cell.gUs = value;
  cell.rawMv = rawMv;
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
    vref_->restoreDac();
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
  } else {
    lastDecision_ = AutoDecision::Hold;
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
  autoCeilingMv_ = autoRangeCeilingMv(strapMv, static_cast<float>(kVrefMinMv), tableTopMv);
  autoCeilingBy_ = autoCeilingMv_ <= static_cast<float>(kVrefMinMv)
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
  in.floorMv = static_cast<float>(kVrefMinMv);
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
  // ADC linearisation (conductance only): the switch, and the rows whose
  // table gave a correction.
  jsonBoolField(out, "adc_linearization", adcLinOn_, first);
  jsonUnsignedField(out, "adc_lin_rows", adcLinRows(), first);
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
