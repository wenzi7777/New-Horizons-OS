#pragma once

#include <Arduino.h>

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
  void beginFrame() { frameSatMask_ = 0; }
  float process(size_t row, size_t col, uint8_t colPin, float rawMv, float* adcMv = nullptr);
  void endFrame(uint32_t nowMs);

  // Auto range: call often; moves Vref through `vref` when the mode is Auto.
  void service(uint32_t nowMs, VrefManager& vref);

  // The range TLV for the frame just scanned (0 bytes when not enabled).
  size_t encodeFrameTlv(uint8_t* out, size_t capacity) const;

  String statusJson() const;

 private:
  void saveSettings();
  void dropCalTable();
  void rebuildAdcLin();
  void resetWindow(uint32_t nowMs);

  Storage* storage_ = nullptr;
  bool enabled_ = false;
  bool bypass_ = false;
  RangeMode mode_ = RangeMode::Raw;
  bool leakComp_ = true;
  bool adcLinOn_ = true;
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
};

}  // namespace nhos
