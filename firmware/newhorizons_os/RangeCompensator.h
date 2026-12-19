#pragma once

#include <Arduino.h>

#include "AutoRangePolicy.h"
#include "Config.h"
#include "RangeMath.h"

namespace nhos {

class Storage;
class VrefManager;

// What the scanner does with a raw row reading before the filter (and, in mV,
// the calibration curve) see it (v2.0.F; inert on every other board).
enum class RangeMode : uint8_t {
  Raw = 0,          // ADC mV as read: the old boards' way, and the default
  Conductance = 1,  // the cell's conductance in microsiemens (needs rfb_measure)
  Auto = 2,         // conductance, with Vref chosen by auto range
};

// What rfb_measure found on a row. Users solder Rfb only on the rows they use,
// so "no_feedback" is normal; "saturated" means fitted but too large to measure.
enum class RfbRowStatus : uint8_t {
  Unknown = 0,  // never measured
  Ok = 1,
  NoFeedback = 2,
  Saturated = 3,
  Open = 4,
  AdcFailed = 5,
};
const char* rfbRowStatusName(RfbRowStatus status);

class RangeCompensator {
 public:
  // Loads the saved mode, leak switch and measured Rfb table. A mode saved by
  // firmware before v2.2 (virtual / auto in mV) is dropped: the device starts in Raw.
  void begin(Storage& storage);
  bool enabled() const { return enabled_; }

  RangeMode mode() const { return mode_; }
  bool conductance() const { return enabled_ && mode_ != RangeMode::Raw; }
  bool autoRange() const { return enabled_ && mode_ == RangeMode::Auto; }
  bool leakCompensation() const { return leakComp_; }
  bool setMode(RangeMode mode);
  bool setLeakCompensation(bool on);
  // ADC linearisation of conductance (RangeMath adcLinFromTable): on by default,
  // persisted; off only for comparison.
  bool adcLinearization() const { return adcLinOn_; }
  bool setAdcLinearization(bool on);
  // Live B (v2.12, RangeMath LiveBShift): each frame reads every row once with
  // no column driven and takes the drift of B since rfb_measure off the
  // conductance. Off by default, persisted. wantsLiveB(): the scanner should
  // read the idle rows (live B on, a conductance mode, a table).
  bool liveB() const { return liveBOn_; }
  bool setLiveB(bool on);
  bool wantsLiveB() const { return enabled_ && liveBOn_ && !bypass_ && mode_ != RangeMode::Raw && calibrated(); }
  // A row's idle reading (ADC mV as read) at vrefMv: the frame's Vref, or a re-read level's.
  void updateLiveB(size_t row, float idleMv, float vrefMv);
  // The shift in use for a row at vrefMv (0 when none yet).
  float liveBShiftMv(size_t row, float vrefMv, bool* known = nullptr) const;
  float hdrVrefMv() const { return hdrVrefMv_; }

  // vref_sweep / rfb_measure read the unprocessed rows and keep auto range from
  // moving Vref.
  void setBypass(bool on) { bypass_ = on; }
  // rfb_measure / vref_sweep own the front end (the scan paused, the calibration switch moving).
  bool bypassed() const { return bypass_; }

  void setVrefMv(float mv);
  float vrefMv() const { return vrefMv_; }
  // Before a scan: wait out the Vref filter if Vref changed under 1 ms ago
  // (kVrefSettleUs), so no column is read on a reference still moving.
  void waitVrefSettled();

  // Measured Rfb, ADC offset and status per row (Rfb 0 = unknown). Persisted.
  void setRfbTable(const float* ohm, const float* offsetMv, const RfbRowStatus* status, size_t rows);
  void clearRfb();
  float rfbOhm(size_t row) const { return row < kRows ? rfb_[row] : 0.0f; }
  float offsetMv(size_t row) const { return row < kRows ? offset_[row] : 0.0f; }
  RfbRowStatus rfbStatus(size_t row) const { return row < kRows ? status_[row] : RfbRowStatus::Unknown; }
  size_t rfbKnownRows() const;

  // rfb_measure's per-Vref table (RangeMath conductanceFromTableUs): the Vref
  // points, and per row the reading with the calibration network off and on at
  // each. Conductance output uses it and nothing else: a row without a table
  // reads 0, and with no row calibrated the range modes are unavailable
  // (set_range: calibration_required; at boot the device falls back to raw).
  // setRfbTable / clearRfb drop it, so a table never outlives its measurement.
  // offMv / onMv point-major: offMv[point][row]. rowValid[r] false (or
  // r >= rows): no table for that row. onExtrap[r] (may be null): the row's C
  // points that were extrapolated past the rail (extrapolateCalOn), kept out of
  // the ADC linearisation fit. Persisted.
  void setCalTable(const float* pointsMv, size_t points, const float* const* offMv,
                   const float* const* onMv, const bool* rowValid, size_t rows,
                   const uint16_t* onExtrap = nullptr);
  size_t calTableRows() const { return static_cast<size_t>(__builtin_popcount(calRowMask_)); }
  size_t calTablePoints() const { return calPoints_; }
  bool calibrated() const { return calTableRows() > 0; }
  // Rows of the table whose readings gave an ADC correction, and that correction
  // (kAdcLinParams mV at the interior kAdcLinKnotsMv; all 0 for other rows).
  size_t adcLinRows() const;
  const float* adcLinParams(size_t row) const { return row < kRows ? adcLin_[row] : nullptr; }

  // The scan path. One pass over a frame is bracketed by beginFrame/endFrame.
  // process() returns what goes on the wire (mV or µS); adcMv, when given,
  // receives the ADC reading as read (before leak compensation).
  void beginFrame(size_t rows, size_t cols);
  float process(size_t row, size_t col, uint8_t colPin, float rawMv, float* adcMv = nullptr);
  void endFrame(uint32_t nowMs);

  // Auto range v2's same-frame re-reads (docs/auto-range-v2-hdr.md), between
  // the frame's columns and endFrame. The scanner asks for a level, re-reads
  // the cells hdrWants() in the columns of hdrColumns() through
  // processReread(), and ends the level; then hdrFinish() puts the DAC back.
  // hdrBeginLevel moves the DAC (and waits kVrefSettleUs); false = nothing (more) to re-read.
  bool hdrBeginLevel(uint8_t level);
  uint32_t hdrColumns() const { return hdrColMask_; }
  bool hdrWants(size_t row, size_t col) const;
  float processReread(size_t row, size_t col, uint8_t colPin, float rawMv);
  void hdrEndLevel();
  void hdrFinish();

  // Auto range v2's policy (set_range auto_policy); persisted.
  const AutoPolicyConfig& autoPolicy() const { return policyCfg_; }
  void setAutoPolicy(const AutoPolicyConfig& config);
  // The VrefManager the re-reads move (set once in setup).
  void attachVref(VrefManager* vref) { vref_ = vref; }

  // Auto range: call often; moves Vref through `vref` when the mode is Auto.
  void service(uint32_t nowMs, VrefManager& vref);

  // The range TLV for the frame just scanned (0 bytes when not enabled), then
  // the range_cells TLV when a cell of it was re-read or out of range.
  size_t encodeFrameTlv(uint8_t* out, size_t capacity) const;

  String statusJson() const;

 private:
  void saveSettings();
  void dropCalTable();
  void rebuildAdcLin();
  void resetWindow(uint32_t nowMs);
  bool v2Active() const;
  void rebuildGears();
  float toConductance(size_t row, uint8_t colPin, float rawMv, float vrefMv, bool reread);
  void serviceV2(uint32_t nowMs, VrefManager& vref);

  Storage* storage_ = nullptr;
  bool enabled_ = false;
  bool bypass_ = false;
  RangeMode mode_ = RangeMode::Raw;
  bool leakComp_ = true;
  bool adcLinOn_ = true;
  bool liveBOn_ = false;
  LiveBShift liveB_[kRows] = {};
  float vrefMv_ = 330.0f;
  float rfb_[kRows] = {0};
  float offset_[kRows] = {0};
  RfbRowStatus status_[kRows] = {};
  float calPointsMv_[kCalTableMaxPoints] = {0};
  uint8_t calPoints_ = 0;
  uint32_t calRowMask_ = 0;
  float calOff_[kRows][kCalTableMaxPoints] = {};
  float calOn_[kRows][kCalTableMaxPoints] = {};
  uint16_t calOnExtrap_[kRows] = {0};
  // The table through each row's ADC correction, and the correction itself.
  float calOffLin_[kRows][kCalTableMaxPoints] = {};
  float calOnLin_[kRows][kCalTableMaxPoints] = {};
  float adcLin_[kRows][kAdcLinParams] = {};
  uint32_t adcLinMask_ = 0;
  float leakV13_[kRows] = {0};
  bool leakValid_[kRows] = {false};

  uint32_t frameSatMask_ = 0;
  uint32_t lastSatMask_ = 0;
  uint32_t satFrames_ = 0;
  uint32_t lastSatMs_ = 0;
  bool haveFrame_ = false;
  uint32_t lastFrameMs_ = 0;
  uint32_t lastAutoStepMs_ = 0;
  uint32_t autoSteps_ = 0;
  // Highest measured-row reading of this frame, and of the last 5-10 s (auto
  // range's raise); windowStartMs_ = when Vref last moved.
  float framePeakMv_ = 0.0f;
  AutoRangePeakWindow peakWindow_;
  uint32_t windowStartMs_ = 0;
  uint32_t framesAtVref_ = 0;      // frames scanned since Vref last moved
  bool settling_ = false;          // dropped to the floor, jump back pending
  uint32_t settleUntilMs_ = 0;
  bool vrefMoving_ = false;        // changed, kVrefSettleUs not yet waited out
  uint32_t vrefChangedUs_ = 0;
  float autoCeilingMv_ = kAutoRangeMaxVrefMv;
  const char* autoCeilingBy_ = "table";  // strap / table / floor: what holds auto range down
  float frameVrefMv_ = 330.0f;

  // Auto range v2 (heap, v2.0.F only: about 7 KB).
  struct V2State {
    AutoRangePolicy policy;
    AutoCell cells[kAutoMaxCells];
    uint8_t want[kAutoMaxCells];  // 1: re-read at the coming level
  };
  V2State* v2_ = nullptr;
  AutoPolicyConfig policyCfg_;
  VrefManager* vref_ = nullptr;
  float v2AppliedMv_ = 0.0f;      // the Vref serviceV2 last set (0: none yet)
  size_t frameRows_ = 0;
  size_t frameCols_ = 0;
  bool frameV2_ = false;          // this frame is read under v2 (gear known)
  uint32_t hdrColMask_ = 0;       // columns with cells to re-read at the coming level
  uint8_t hdrLevel_ = 0;          // levels begun this frame
  uint8_t hdrGear_ = 0;           // the level's gear
  float hdrVrefMv_ = 0.0f;
  uint16_t hdrLevelMv_[2] = {0, 0};
  uint8_t frameLevels_ = 0;       // levels this frame used (range_cells)
  uint16_t frameLevelMv_[2] = {0, 0};
  bool frameHasCodes_ = false;
  uint8_t frameCodes_[(kAutoMaxCells + 3) / 4] = {};
  uint32_t frameOutMask_ = 0;     // rows with a cell out of range
  AutoDecision lastDecision_ = AutoDecision::Hold;
  uint32_t hdrFrames_ = 0;
  uint32_t hdrCells_ = 0;
  uint32_t outOfRangeCells_ = 0;
  uint32_t lastHdrUs_ = 0;
  uint32_t hdrStartUs_ = 0;
  // HDR cost split (cumulative since boot; a reader takes deltas): total time,
  // DAC writes (both the level writes and the restore), the levels run, and
  // the slowest frame.
  uint64_t hdrSumUs_ = 0;
  uint64_t hdrSumDacUs_ = 0;
  uint32_t hdrSumLevels_ = 0;
  uint32_t hdrMaxUs_ = 0;
  uint32_t hdrFrameDacUs_ = 0;
};

}  // namespace nhos
