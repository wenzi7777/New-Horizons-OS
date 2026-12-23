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

// Adaptive readout (v2.12, set_readout; docs/adaptive-readout.md). Off by
// default: with it off every reading is what v2.11.2 gave. Persisted.
struct ReadoutConfig {
  bool adaptive = false;     // the tracker, live B and k, per-cell status
  bool dither = true;        // the frame's Vref steps through +-8 mV (all gears, HDR levels too)
  bool localSlope = true;    // a small signal divided by the ADC's local slope k
  bool fineAdc = true;       // readings keep their fraction of a mV (adc_curve::rawToMvFine)
  uint32_t maxAgeMs = 3000;  // a row/gear whose fit is older reads invalid
  uint8_t fpsFloor = 45;     // the tracker may delay a frame only this far, and only when starving (trackerSlotAllowed)
  float underMv = 1.0f;      // a signal below this reads "under" (0: never)
  int8_t diagCol = -1;       // >= 0: the tracker also reads this (open) column driven, against idle B
  bool sanitize();
};

// The tracker's read of one row: col < 0 with no column driven (B), else with
// column col driven. ok false: the read failed (ADC2 lost to Wi-Fi).
using TrackerReadFn = float (*)(void* ctx, size_t row, int col, bool* ok);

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
  // The column's series resistance taken off conductance (RangeMath
  // seriesCorrectedUs), 0..kColSeriesMaxOhm; persisted, board default
  // NHOS_BOARD_COL_SERIES_OHM.
  float colSeriesOhm() const { return colSeriesOhm_; }
  bool setColSeriesOhm(float ohm);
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
  bool wantsLiveB() const { return enabled_ && liveBOn_ && !readoutCfg_.adaptive && !bypass_ && mode_ != RangeMode::Raw && calibrated(); }
  // A row's idle reading (ADC mV as read) at vrefMv: the frame's Vref, or a re-read level's.
  void updateLiveB(size_t row, float idleMv, float vrefMv);
  // The shift in use for a row at vrefMv (0 when none yet).
  float liveBShiftMv(size_t row, float vrefMv, bool* known = nullptr) const;
  float hdrVrefMv() const { return hdrVrefMv_; }

  // Adaptive readout (ReadoutConfig). adaptiveActive(): on, in a conductance
  // mode, with a table and the DAC; what the scanner checks before each frame.
  const ReadoutConfig& readout() const { return readoutCfg_; }
  bool setReadout(const ReadoutConfig& config);
  bool adaptiveActive() const;
  bool fineAdc() const { return adaptiveActive() && readoutCfg_.fineAdc; }
  // The tracker (between frames, MatrixScanner::serviceTracker): its cost in
  // micros (the slot itself and the settle after it), whether a row/gear it
  // keeps is getting old enough that it must run even at the frame's expense
  // (within fpsFloor), one slot, and a frame that had no time for one.
  uint32_t trackerCostUs() const;
  bool trackerStarving(uint32_t nowMs) const;
  // The same for the gears frames use now (theirs and HDR's): without a slot
  // soon, cells read invalid (RangeMath trackerSlotAllowed).
  bool trackerOverdue(uint32_t nowMs) const;
  void trackerSlot(TrackerReadFn read, void* ctx, size_t rows, bool forced);
  void trackerSkipped() { ++trackerSkips_; }
  // TrackerPacer: whether a voluntary slot may run now, and each frame's start.
  bool trackerPacerAllows() const { return pacer_.allows(); }
  void noteTrackerFrameStart(uint32_t lateUs, bool afterVoluntarySlot, bool afterForcedSlot) {
    if (adaptiveActive()) {
      pacer_.noteFrameStart(lateUs, afterVoluntarySlot, afterForcedSlot);
    }
  }
  // The frame's duration (MatrixScanner, after each frame), for the floor check.
  void noteFrameUs(uint32_t us);
  // matrix_sample: one captured frame between these (the dither and the
  // frame's actual Vref as in a streamed frame; no auto range).
  void captureFrameBegin(size_t rows, size_t cols) { beginFrame(rows, cols, true); }
  void captureFrameEnd();
  // The status of a cell (row-major) in the frame just read, and of the frame.
  CellStatus cellStatus(size_t i) const;
  bool frameInvalid() const { return frameAdaptive_ && frameInvalid_; }
  bool frameAdaptive() const { return frameAdaptive_; }
  // A cell whose ADC read failed (ADC2 lost to Wi-Fi): invalid in this frame.
  void markCellInvalid(size_t row, size_t col) {
    if (frameAdaptive_) {
      setCellStatus(row, col, CellStatus::Invalid);
    }
  }
  // set_readout / readout_status detail: per gear and row, live B, k and age.
  String readoutDetailJson() const;

  // vref_sweep / rfb_measure read the unprocessed rows and keep auto range from
  // moving Vref.
  void setBypass(bool on) {
    bypass_ = on;
    dacValid_ = false;
  }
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
  // Calibrated, but without the low-end correction this firmware measures (a
  // table from older firmware): it works, and reads small resistances less
  // accurately until rfb_measure runs again.
  bool calibrationOutdated() const { return calibrated() && adcLowRows() == 0; }
  // The lowest Vref anything here may use: kVrefMinMv, or the table's first
  // point when that is higher (a table measured before v2.12.0-beta.7 starts
  // at 100 mV; nothing extrapolates below it until rfb_measure runs again).
  float tableFloorMv() const;
  // Rows of the table whose readings gave an ADC correction, and that correction
  // (kAdcLinParams mV at the interior kAdcLinKnotsMv; all 0 for other rows).
  size_t adcLinRows() const;
  const float* adcLinParams(size_t row) const { return row < kRows ? adcLin_[row] : nullptr; }
  bool adcLinRow(size_t row) const { return row < kRows && (adcLinMask_ & (1UL << row)) != 0; }
  // The low-end correction rfb_measure fits from its fine sweep (RangeMath
  // adcLowFit), on top of adcLinParams; applied only on a row that has that
  // one too. rowMask: rows with one; params[r]: kAdcLowParams mV at the interior
  // kAdcLowKnotsMv. Persisted; dropped with the table (setCalTable, clearRfb).
  // offFix / onFix [row][point]: mV added to g(B) / g(C) of each table point, which
  // turns the single reading into the value of the readings around it (lineAtZero).
  void setAdcLow(const float (*params)[kAdcLowParams], const float (*offFix)[kCalTableMaxPoints],
                 const float (*onFix)[kCalTableMaxPoints], uint32_t rowMask);
  // Off = the readout before v2.12.0-beta.9 (neither the low-end correction nor
  // the smoothed table), to compare on one calibration. Not persisted: on at boot.
  bool setAdcLowEnabled(bool on);
  bool adcLowEnabled() const { return adcLowOn_; }
  // g(mv) of a row as conductance uses it (mv itself without a correction).
  float linearizedMv(size_t row, float mv) const { return adcLinRow(row) ? linMv(row, mv) : mv; }
  size_t adcLowRows() const { return static_cast<size_t>(__builtin_popcount(adcLowMask_ & calRowMask_)); }
  const float* adcLowParams(size_t row) const { return row < kRows ? adcLow_[row] : nullptr; }

  // The scan path. One pass over a frame is bracketed by beginFrame/endFrame.
  // process() returns what goes on the wire (mV or µS); adcMv, when given,
  // receives the ADC reading as read (before leak compensation).
  void beginFrame(size_t rows, size_t cols, bool capture = false);
  float process(size_t row, size_t col, uint8_t colPin, float rawMv, float* adcMv = nullptr);
  void endFrame(uint32_t nowMs);

  // Auto range v2: true when this column is sure to clip at the frame's Vref;
  // the scanner then leaves it to the re-read, which reads all its rows.
  bool skipColumn(size_t col);
  // Auto range v2's same-frame re-reads (docs/auto-range-v2-hdr.md), between
  // the frame's columns and endFrame. The scanner asks for a level, re-reads
  // the cells hdrWants() in the columns of hdrColumns() through
  // processReread(), and ends the level; then hdrFinish() puts the DAC back.
  // hdrBeginLevel moves the DAC (and waits kVrefSettleUs); false = nothing (more) to re-read.
  bool hdrBeginLevel(uint8_t level);
  uint32_t hdrColumns() const { return hdrColMask_; }
  float vrefTailMv() const { return vrefTail_.at(micros(), kVrefTailTauUs); }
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
  // Adaptive readout.
  struct BPrediction {
    float bMv = 0.0f;   // B at the actual Vref, in the reading's terms
    float k = 1.0f;
    bool haveK = false;
  };
  void resetTracker();
  void saveReadout();
  bool rowLin(size_t row) const { return adcLinOn_ && (adcLinMask_ & (1UL << row)) != 0; }
  // The tracker entry for a base Vref: a gear (table point) or the extra
  // off-grid one; -1 when neither.
  int entryFor(float baseMv) const;
  float entryMv(int e) const;
  float entryTableB(size_t row, int e, bool lin) const;
  bool predictB(size_t row, float baseMv, float actualMv, BPrediction& out) const;
  // What adaptiveValue needs per row, the same for every cell of a row in one
  // frame (or HDR level): B's prediction, the table at the actual Vref, and
  // column 13's leak. Computed for the row's first cell; cacheStamp_ moves on
  // at every frame, HDR level and tracker slot, so nothing outlives the frame.
  struct RowCache {
    uint32_t stamp = 0;
    float baseMv = 0.0f;
    float actualMv = 0.0f;
    bool haveB = false;
    BPrediction bp;
    bool tableOk = false;
    float b = 0.0f;
    float c = 0.0f;
    float slopeHiMv = kSlopeBlendHiMv;  // the dither's amplitude at baseMv (ditherWindow)
    uint32_t leakStamp = 0;
    float leakAt = 0.0f;
    float leakV13 = 0.0f;
    float leakB = 0.0f;
    bool leakOk = false;
    float b13 = 0.0f;
    float c13 = 0.0f;
    float leak = 0.0f;  // at the frame's Vref; a re-read scales it
  };
  float adaptiveValue(size_t row, uint8_t colPin, float rawMv, float baseMv, float actualMv, bool reread,
                      CellStatus& status);
  // The DAC to baseMv's code plus offset codes, unless it is there already.
  // settleUs: how long the next read must wait (waitVrefSettled).
  bool writeDither(uint16_t baseMv, int8_t offset, uint32_t settleUs);
  void prepareNextFrameDac(uint32_t settleUs);
  void setCellStatus(size_t row, size_t col, CellStatus s);

  Storage* storage_ = nullptr;
  bool enabled_ = false;
  bool bypass_ = false;
  RangeMode mode_ = RangeMode::Raw;
  bool leakComp_ = true;
  float colSeriesOhm_ = static_cast<float>(NHOS_BOARD_COL_SERIES_OHM);
  bool adcLinOn_ = true;
  bool liveBOn_ = false;
  LiveBShift liveB_[kRows] = {};
  RowCache rowCache_[kRows] = {};
  TrackerPacer pacer_;
  uint32_t cacheStamp_ = 1;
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
  float adcLow_[kRows][kAdcLowParams] = {};
  uint32_t adcLowMask_ = 0;
  bool adcLowOn_ = true;
  // The table points' smoothing (setAdcLow), in 0.01 mV.
  int16_t calOffFix_[kRows][kCalTableMaxPoints] = {};
  int16_t calOnFix_[kRows][kCalTableMaxPoints] = {};
  bool rowLow(size_t row) const { return adcLowOn_ && (adcLowMask_ & (1UL << row)) != 0; }
  // g(x): the table's correction plus the low-end one (call only when rowLin(row)).
  float linMv(size_t row, float mv) const {
    const float y = adcLinearMv(mv, adcLin_[row]);
    return rowLow(row) ? y + adcLowMv(mv, adcLow_[row]) : y;
  }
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
  uint32_t skipColMask_ = 0;      // columns read only at the re-read's Vref this frame
  uint32_t hdrColMask_ = 0;       // columns with cells to re-read at the coming level
  uint8_t hdrLevel_ = 0;          // levels begun this frame
  uint8_t hdrGear_ = 0;           // the level's gear
  // When each gear last served as an HDR level (millis, 0 = never): the
  // tracker keeps those gears' B fresh before the round robin over the rest.
  uint32_t hdrGearUsedMs_[kCalTableMaxPoints] = {};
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

  // Adaptive readout.
  ReadoutConfig readoutCfg_;
  static constexpr int kTrackerEntries = static_cast<int>(kCalTableMaxPoints) + 1;  // gears + one off-grid
  struct Tracker {
    BaselineFit fit[kRows][kCalTableMaxPoints + 1];
    float shiftRaw[kRows][kCalTableMaxPoints];  // live B - table B per gear (auto range's prediction)
    uint32_t phase[kCalTableMaxPoints + 1];
    float customMv;                             // the off-grid entry's Vref (0: none)
    float diagMv[kRows];                        // diag_col: driven-open minus idle B (EWMA)
    uint32_t diagN[kRows];
  };
  Tracker* tracker_ = nullptr;
  uint32_t ditherStep_ = 0;
  // What the DAC holds as the adaptive readout last wrote it.
  bool dacValid_ = false;
  uint16_t dacBase_ = 0;
  int8_t dacOffset_ = 0;
  float dacActualMv_ = 0.0f;
  VrefTail vrefTail_;  // what the node still lacks of the last DAC steps
  uint32_t dacWritesSeen_ = 0;
  bool dacSettlePending_ = false;
  uint32_t dacSettleFromUs_ = 0;
  uint32_t dacSettleNeedUs_ = 0;
  // The frame being read.
  bool frameAdaptive_ = false;
  bool frameCapture_ = false;
  bool frameInvalid_ = false;
  bool frameHasStatus_ = false;
  uint32_t frameNowMs_ = 0;
  int8_t frameOffset_ = 0;
  float frameActualMv_ = 0.0f;
  float hdrActualMv_ = 0.0f;
  uint8_t frameStatus_[(kCellStatusMaxCells + 3) / 4] = {};
  float leakActualMv_[kRows] = {0};
  float leakBMv_[kRows] = {0};
  bool trackerEntryStale(int entry, uint32_t nowMs) const;  // a row past half of max_age_ms, or not filled
  // Tracker counters (since boot) and cost.
  uint32_t trackerSlots_ = 0;
  uint32_t trackerForced_ = 0;
  uint32_t trackerSkips_ = 0;
  uint32_t trackerFails_ = 0;
  uint32_t trackerLastUs_ = 0;
  uint32_t trackerMaxUs_ = 0;
  uint32_t trackerCostEstUs_ = 4000;
  uint64_t trackerSumUs_ = 0;
  uint32_t frameUsLast_ = 0;
  uint32_t frameUsMax_ = 0;
  uint32_t floorMisses_ = 0;
  uint32_t invalidFrames_ = 0;
  uint32_t invalidCells_ = 0;
  uint32_t underCells_ = 0;
  uint32_t overCells_ = 0;
};

}  // namespace nhos
