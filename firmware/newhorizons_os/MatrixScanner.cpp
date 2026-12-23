#include "MatrixScanner.h"

#include <errno.h>

#include <driver/gpio.h>
#include <esp_timer.h>
#if defined(ESP_ARDUINO_VERSION_MAJOR)
#include <esp_efuse_rtc_calib.h>
#include <hal/adc_types.h>
#endif

#include <memory>
#include <new>

#include "Watchdog.h"

#include "AdcCurveFit.h"
#include "BoardPins.h"
#include "Calibration.h"
#include "CalibrationCurve.h"
#include "RangeCompensator.h"

namespace nhos {

namespace {

// ESP32-S3: GPIO1-10 are ADC1, GPIO11-20 ADC2 (Calibration.cpp splits its
// readout settings the same way).
constexpr uint8_t kFirstAdc2Gpio = 11;

bool timeReached(uint32_t nowUs, uint32_t dueUs) {
  return dueUs == 0 || static_cast<int32_t>(nowUs - dueUs) >= 0;
}

void putFloat(uint8_t* out, float value) {
  memcpy(out, &value, sizeof(float));
}

void sortMedianValues(float* values, uint8_t count) {
  for (uint8_t i = 1; i < count; ++i) {
    const float value = values[i];
    int j = static_cast<int>(i) - 1;
    while (j >= 0 && values[j] > value) {
      values[j + 1] = values[j];
      --j;
    }
    values[j + 1] = value;
  }
}

}  // namespace

bool MatrixScanner::begin() {
  rowCount_ = 0;
  colCount_ = 0;
  clearPacketQueue();
  resetFilterState();
  configurePins();
  loadAdcCalibration();
  return validatePinMap();
}

// The calibration point analogReadMilliVolts() would build its curve from,
// read once. The rows are converted by AdcCurveFit instead: the core's curve
// overflows near the top of the range (4983 mV on a saturated ADC2 row).
// Attenuation 12 dB: the Arduino core's default, which nothing here changes.
void MatrixScanner::loadAdcCalibration() {
#if defined(ESP_ARDUINO_VERSION_MAJOR) && defined(CONFIG_IDF_TARGET_ESP32S3)
  const int version = esp_efuse_rtc_calib_get_ver();
  if (version < ESP_EFUSE_ADC_CALIB_VER_MIN || version > ESP_EFUSE_ADC_CALIB_VER_MAX) {
    return;
  }
  const adc_unit_t units[2] = {ADC_UNIT_1, ADC_UNIT_2};
  for (uint8_t i = 0; i < 2; ++i) {
    uint32_t digi = 0;
    uint32_t mv = 0;
    if (esp_efuse_rtc_calib_get_cal_voltage(version, units[i], ADC_ATTEN_DB_12, &digi, &mv) == ESP_OK &&
        mv == adc_curve::kCalVoltageMv) {
      adcCalDigi_[i] = digi;
    }
  }
#endif
}

float MatrixScanner::readCompensatedMv(size_t rowIndex, size_t colIndex, uint16_t cellIndex, float* adcMv) {
  bool good = true;
  const float raw = readCellMv(rowIndex, cellIndex, &good);
  if (adcMv != nullptr) {
    *adcMv = raw;
  }
  if (!range_) {
    return raw;
  }
  const float value = range_->process(rowIndex, colIndex, cols_[colIndex], raw);
  if (!good) {
    range_->markCellInvalid(rowIndex, colIndex);
  }
  return value;
}

float MatrixScanner::trackerRead(void* ctx, size_t row, int col, bool* ok) {
  MatrixScanner* self = static_cast<MatrixScanner*>(ctx);
  if (col < 0 || static_cast<size_t>(col) >= self->colCount_) {
    return self->readCellMv(row, kMaxSensors, ok);
  }
  // diag_col: that column driven, the way the scan reads it.
  digitalWrite(self->cols_[col], LOW);
  delayMicroseconds(self->settleUs_);
  const float mv = self->readCellMv(row, kMaxSensors, ok);
  digitalWrite(self->cols_[col], HIGH);
  return mv;
}

void MatrixScanner::serviceTracker() {
  if (!range_ || !running_ || !hasLayout() || !range_->adaptiveActive() || frameSeq_ == 0 ||
      trackerDoneSeq_ == frameSeq_) {
    return;
  }
  const uint32_t now = micros();
  const uint32_t cost = range_->trackerCostUs();
  // Free: done before the next frame is due. Otherwise only when a row/gear is
  // getting old, and only as far as the fps floor allows.
  const bool fits = nextScanDueUs_ != 0 && static_cast<int32_t>(nextScanDueUs_ - now) >= static_cast<int32_t>(cost);
  // The pacer (RangeMath TrackerPacer) spaces voluntary slots by what they
  // did to the next frame's start; the cost estimate alone missed the loop's
  // other work, and a slot every frame pushed frames late (2026-12-21, 16D4).
  const bool paced = range_->trackerPacerAllows();
  bool forced = false;
  if (!fits || !paced) {
    // The floor is frame start to frame start: the next one may begin no later
    // than the last one's start + 1/fps_floor (a little later when overdue).
    const uint32_t nowMs = millis();
    if (range_->trackerStarving(nowMs) && trackerSlotAllowed(now - lastScanStartUs_, cost, range_->readout().fpsFloor,
                                                             range_->trackerOverdue(nowMs))) {
      forced = true;
    } else {
      if (!fits && trackerSkipSeq_ != frameSeq_) {  // wanted, but no time (pacing is not a skip)
        trackerSkipSeq_ = frameSeq_;
        range_->trackerSkipped();
      }
      return;
    }
  }
  setAllColsInactive();
  delayMicroseconds(settleUs_);
  range_->trackerSlot(&MatrixScanner::trackerRead, this, rowCount_, forced);
  trackerDoneSeq_ = frameSeq_;
  trackerDoneForced_ = forced;
}

void MatrixScanner::readLiveB(float vrefMv) {
  // Live B (RangeCompensator::wantsLiveB): every row once with no column
  // driven -- no current, so the row reads its B -- before the columns. A
  // failed read (ADC2 lost to Wi-Fi) is skipped; the running mean keeps going.
  if (!range_ || !range_->wantsLiveB()) {
    return;
  }
  setAllColsInactive();
  delayMicroseconds(settleUs_);
  for (size_t r = 0; r < rowCount_; ++r) {
    bool good = true;
    const float mv = readCellMv(r, kMaxSensors, &good);
    if (good) {
      range_->updateLiveB(r, mv, vrefMv);
    }
  }
}

bool MatrixScanner::readIdleRows(float* outMv, bool* rowOk, size_t rows, uint8_t samples) {
  if (!outMv || !rowOk || rows == 0 || rows > rowCount_ || samples == 0) {
    return false;
  }
  setAllColsInactive();
  delayMicroseconds(settleUs_ > 50 ? settleUs_ : 50);
  for (size_t r = 0; r < rows; ++r) {
    // A failed read (ADC2 lost to Wi-Fi) is skipped, not averaged in as 0 mV;
    // a row with no good read at all is reported as failed.
    ReadingMean mean;
    for (uint8_t s = 0; s < samples; ++s) {
      bool good = true;
      // kMaxSensors as the cell index: no last-value hold for a failed read.
      const float mv = readCellMv(r, kMaxSensors, &good);
      mean.add(good, mv);
    }
    rowOk[r] = mean.mean(outMv[r]);
    if (!rowOk[r]) {
      outMv[r] = 0.0f;
    }
  }
  return true;
}

bool MatrixScanner::readScannedRows(float* outMv, bool* rowOk, size_t rows, uint8_t frames) {
  const size_t totalPoints = rowCount_ * colCount_;
  if (!outMv || !rowOk || rows == 0 || rows > rowCount_ || frames == 0 || totalPoints == 0 ||
      totalPoints > kMaxSensors || colCount_ > kCols) {
    return false;
  }
  // Column-major, as the scan indexes cells: sums, and good reads per cell.
  for (size_t i = 0; i < totalPoints; ++i) {
    captureTotalsScratch_[i] = 0.0f;
    captureSampleScratch_[i] = 0.0f;
  }
  for (uint8_t f = 0; f < frames; ++f) {
    for (size_t c = 0; c < colCount_; ++c) {
      digitalWrite(cols_[c], LOW);
      delayMicroseconds(settleUs_);
      for (size_t r = 0; r < rows; ++r) {
        bool good = true;
        const float mv = readCellMv(r, kMaxSensors, &good);  // no last-value hold
        if (good) {
          captureTotalsScratch_[c * rowCount_ + r] += mv;
          captureSampleScratch_[c * rowCount_ + r] += 1.0f;
        }
      }
      digitalWrite(cols_[c], HIGH);
    }
    watchdogFeed();
  }
  setAllColsInactive();
  for (size_t r = 0; r < rows; ++r) {
    float values[kCols];
    size_t n = 0;
    for (size_t c = 0; c < colCount_; ++c) {
      const float count = captureSampleScratch_[c * rowCount_ + r];
      if (count > 0.0f) {
        values[n++] = captureTotalsScratch_[c * rowCount_ + r] / count;
      }
    }
    rowOk[r] = n > 0;
    outMv[r] = n > 0 ? calibration_curve::medianInPlace(values, n) : 0.0f;
  }
  return true;
}

bool MatrixScanner::usesColumnPin(uint8_t gpio) const {
  for (size_t c = 0; c < colCount_; ++c) {
    if (cols_[c] == gpio) {
      return true;
    }
  }
  return false;
}

bool MatrixScanner::probeColumnPin(uint8_t gpio, float* releasedMv, float* drivenMv, bool* rowOk,
                                   size_t rows, uint8_t frames) {
  if (!running_ || !releasedMv || !drivenMv || !rowOk || rows == 0 || rows > rowCount_ ||
      rows > kRows || frames == 0 || usesColumnPin(gpio)) {
    return false;
  }
  float sumReleased[kRows] = {0};
  float sumDriven[kRows] = {0};
  uint8_t goodReleased[kRows] = {0};
  uint8_t goodDriven[kRows] = {0};
  setAllColsInactive();
  digitalWrite(gpio, HIGH);  // released before it becomes an output
  pinMode(gpio, OUTPUT_OPEN_DRAIN);
  digitalWrite(gpio, HIGH);
  for (uint8_t f = 0; f < frames; ++f) {
    delayMicroseconds(settleUs_);
    for (size_t r = 0; r < rows; ++r) {
      bool good = true;
      const float mv = readCellMv(r, kMaxSensors, &good);
      if (good) {
        sumReleased[r] += mv;
        ++goodReleased[r];
      }
    }
    digitalWrite(gpio, LOW);
    delayMicroseconds(settleUs_);
    for (size_t r = 0; r < rows; ++r) {
      bool good = true;
      const float mv = readCellMv(r, kMaxSensors, &good);
      if (good) {
        sumDriven[r] += mv;
        ++goodDriven[r];
      }
    }
    digitalWrite(gpio, HIGH);
  }
  pinMode(gpio, INPUT);
  for (size_t r = 0; r < rows; ++r) {
    rowOk[r] = goodReleased[r] > 0 && goodDriven[r] > 0;
    releasedMv[r] = goodReleased[r] > 0 ? sumReleased[r] / goodReleased[r] : 0.0f;
    drivenMv[r] = goodDriven[r] > 0 ? sumDriven[r] / goodDriven[r] : 0.0f;
  }
  return true;
}

// One row's reading for the column currently driven, in mV. cellIndex is the
// column-major sensor index, for holding the last value over a failed read.
float MatrixScanner::readCellMv(size_t rowIndex, uint16_t cellIndex, bool* ok) {
  if (ok) {
    *ok = true;
  }
  const uint8_t pin = rows_[rowIndex];
#if defined(ESP_ARDUINO_VERSION_MAJOR)
  const uint8_t unit = pin >= kFirstAdc2Gpio ? 1 : 0;
  const uint32_t digi = adcCalDigi_[unit];
  if (digi == 0) {
    return static_cast<float>(analogReadMilliVolts(pin));
  }
  // A 12-bit code; the core hands back 0xFFFF when ADC2 lost arbitration
  // to Wi-Fi (adc_oneshot_read's -1, its error ignored).
  const uint16_t raw = analogRead(pin);
  if (raw > adc_curve::kMaxRaw) {
    ++adcReadErrors_[unit];
    if (ok) {
      *ok = false;
    }
    return cellIndex < kMaxSensors ? lastCellMv_[cellIndex] : 0.0f;
  }
  // Adaptive readout keeps the fraction of a mV (fine_adc); otherwise IDF's whole mV.
  const float mv = (range_ != nullptr && range_->fineAdc())
                       ? adc_curve::rawToMvFine(static_cast<adc_curve::Unit>(unit), digi, raw)
                       : static_cast<float>(adc_curve::rawToMv(static_cast<adc_curve::Unit>(unit), digi, raw));
  if (cellIndex < kMaxSensors) {
    lastCellMv_[cellIndex] = mv;
  }
  return mv;
#else
  (void)cellIndex;
  return static_cast<float>(analogRead(pin));
#endif
}

bool MatrixScanner::start() {
  running_ = true;
  nextScanDueUs_ = 0;
  scanWindowStartedMs_ = millis();
  scanWindowFrames_ = 0;
  clearPacketQueue();
  resetFilterState();
  return true;
}

void MatrixScanner::stop() {
  running_ = false;
  lastPeak01_ = 0.0f;
  lastActiveCells_ = 0;
  clearPacketQueue();
  resetFilterState();
  setAllColsInactive();
  for (size_t i = 0; i < rowCount_; ++i) {
    pinMode(rows_[i], INPUT_PULLDOWN);
  }
}

bool MatrixScanner::active() const {
  return running_;
}

bool MatrixScanner::hasLayout() const {
  return rowCount_ > 0 && colCount_ > 0;
}

bool MatrixScanner::setTiming(uint16_t targetFps, uint16_t settleUs, uint16_t sendEveryNFrames) {
  if (targetFps == 0 || targetFps > kMaxTargetFps || settleUs > 500 || sendEveryNFrames == 0 || sendEveryNFrames > 120) {
    return false;
  }
  targetFps_ = targetFps;
  settleUs_ = settleUs;
  sendEveryNFrames_ = sendEveryNFrames;
  nextScanDueUs_ = 0;
  return true;
}

bool MatrixScanner::setStreamBufferConfig(bool enabled, uint8_t depthFrames) {
  if (!enabled) {
    queueEnabled_ = false;
    queueDepthFrames_ = 0;
    clearPacketQueue();
    return true;
  }
  if (depthFrames != kStandardScanRingFrames && depthFrames != kExtendedScanRingFrames) {
    return false;
  }
  queueEnabled_ = true;
  queueDepthFrames_ = min<uint8_t>(depthFrames, static_cast<uint8_t>(kMaxScanRingFrames));
  clearPacketQueue();
  return true;
}

bool MatrixScanner::setFilterConfig(const FilterConfig& config) {
  if ((config.median != 1 && config.median != 3 && config.median != 5) ||
      config.alpha < kFilterAlphaMin || config.alpha > kFilterAlphaMax) {
    return false;
  }
  filterConfig_ = config;
  resetFilterState();
  return true;
}

bool MatrixScanner::setLayout(const uint8_t* rows, size_t rowCount, const uint8_t* cols, size_t colCount) {
  if (rowCount == 0 || colCount == 0) {
    if (rowCount != 0 || colCount != 0) {
      return false;
    }
    setAllColsInactive();
    rowCount_ = 0;
    colCount_ = 0;
    nextScanDueUs_ = 0;
    resetFilterState();
    return true;
  }
  if (!rows || !cols || rowCount > kRows || colCount > kCols) {
    return false;
  }
  for (size_t i = 0; i < rowCount; ++i) {
    if (!isAllowedRowPin(rows[i])) {
      return false;
    }
  }
  for (size_t i = 0; i < colCount; ++i) {
    if (!isAllowedColPin(cols[i])) {
      return false;
    }
  }
  memcpy(rows_, rows, rowCount);
  memcpy(cols_, cols, colCount);
  rowCount_ = rowCount;
  colCount_ = colCount;
  nextScanDueUs_ = 0;
  resetFilterState();
  for (size_t i = 0; i < kMaxSensors; ++i) {
    lastCellMv_[i] = 0.0f;
  }
  configurePins();
  return true;
}

void MatrixScanner::setCalibration(Calibration* calibration) {
  calibration_ = calibration;
}

bool MatrixScanner::streamBufferEnabled() const {
  return queueEnabled_ && queueDepthFrames_ > 0;
}

bool MatrixScanner::scanDue() const {
  return running_ && hasLayout() && timeReached(micros(), nextScanDueUs_);
}

void MatrixScanner::resetFilterState() {
  for (size_t i = 0; i < kMaxSensors; ++i) {
    filterStates_[i] = SensorFilterState{};
  }
}

float MatrixScanner::applyFilter(float value, uint16_t sensorIndex) {
  if (!filterConfig_.enabled || sensorIndex >= kMaxSensors || sensorIndex >= rowCount_ * colCount_) {
    return value;
  }

  SensorFilterState& state = filterStates_[sensorIndex];
  float medianValue = value;
  if (filterConfig_.median > 1) {
    if (state.medianCount < filterConfig_.median) {
      ++state.medianCount;
    }
    state.medianValues[state.medianCursor] = value;
    state.medianCursor = (state.medianCursor + 1) % filterConfig_.median;
    float ordered[kFilterMedianMax];
    for (uint8_t i = 0; i < state.medianCount; ++i) {
      ordered[i] = state.medianValues[i];
    }
    sortMedianValues(ordered, state.medianCount);
    medianValue = ordered[state.medianCount / 2];
  }

  if (!state.initialized) {
    state.initialized = true;
    state.lowpass = medianValue;
    return medianValue;
  }

  state.lowpass = (filterConfig_.alpha * medianValue) + ((1.0f - filterConfig_.alpha) * state.lowpass);
  return state.lowpass;
}

size_t MatrixScanner::scanIntoPacketPayload(uint8_t* out, size_t capacity, MatrixFrame& frame) {
  const uint16_t pointCount = static_cast<uint16_t>(rowCount_ * colCount_);
  const size_t payloadBytes = static_cast<size_t>(pointCount) * sizeof(float);
  if (!running_ || !out || capacity < payloadBytes || pointCount > kMaxSensors) {
    return 0;
  }

  const uint32_t scanStartUs = micros();
  if (range_ && lastScanStartUs_ != 0 && scanStartUs - lastScanStartUs_ < 1000000UL) {
    range_->noteFrameUs(scanStartUs - lastScanStartUs_);
  }
  lastScanStartUs_ = scanStartUs;
  // A due time of 0 means "scan now" (just started or retimed): there is
  // nothing to be late against.
  if (nextScanDueUs_ != 0) {
    const int32_t lateUs = static_cast<int32_t>(scanStartUs - nextScanDueUs_);
    startLateness_.record(lateUs > 0 ? static_cast<uint32_t>(lateUs) : 0, scanStartUs);
    if (range_) {
      const bool afterSlot = trackerDoneSeq_ == frameSeq_ && frameSeq_ != 0;
      range_->noteTrackerFrameStart(lateUs > 0 ? static_cast<uint32_t>(lateUs) : 0, afterSlot && !trackerDoneForced_,
                                    afterSlot && trackerDoneForced_);
    }
  }
  frame.seq = ++frameSeq_;
  frame.timestampUs = esp_timer_get_time();
  frame.timestampMs = millis();
  frame.rows = static_cast<uint16_t>(rowCount_);
  frame.cols = static_cast<uint16_t>(colCount_);
  frame.pointCount = pointCount;
  frame.hasRaw = streamRawAdc_;

  // Indicator metrics: empirical full-scale / active threshold used only to
  // normalize the LED pressure meter. Tune against real calibrated readings.
  float peakValue = 0.0f;
  uint16_t activeCells = 0;

  // Conductance (v2.0.F range modes): the raw_adc block carries the ADC
  // reading itself, before the compensator, so a recording can be recomputed
  // if an Rfb was measured wrong. The calibration applies in either unit; one
  // captured in the other unit leaves the value as it is (Calibration::apply).
  const bool conductance = range_ != nullptr && range_->conductance();
  if (range_) {
    range_->waitVrefSettled();
    range_->beginFrame(rowCount_, colCount_);
    readLiveB(range_->vrefMv());
  }
  // 1. Read every cell: frame.values holds the compensated reading (before the
  //    filter), frame.rawValues the ADC reading.
  uint16_t colMajorIdx = 0;
  //    A column sure to clip is left to step 2, whole (column 13 is not: its
  //    reading at the frame's Vref is what the leak compensation uses).
  for (size_t c = 0; c < colCount_; ++c) {
    if (scanGapHook_ != nullptr) {
      scanGapHook_();
    }
    if (range_ && cols_[c] != kLeakColumnPin && range_->skipColumn(c)) {
      for (size_t r = 0; r < rowCount_; ++r) {
        frame.values[r * colCount_ + c] = 0.0f;
        frame.rawValues[r * colCount_ + c] = 0.0f;
      }
      colMajorIdx += static_cast<uint16_t>(rowCount_);
      continue;
    }
    digitalWrite(cols_[c], LOW);
    delayMicroseconds(settleUs_);
    for (size_t r = 0; r < rowCount_; ++r) {
      float adcMv = 0.0f;
      const uint16_t rowMajorIdx = static_cast<uint16_t>(r * colCount_ + c);
      frame.values[rowMajorIdx] = readCompensatedMv(r, c, colMajorIdx, &adcMv);
      frame.rawValues[rowMajorIdx] = adcMv;
      ++colMajorIdx;
    }
    digitalWrite(cols_[c], HIGH);
  }
  // 2. Auto range v2: the cells at or past the rail again, in this frame, at
  //    a lower Vref (RangeCompensator hdrBeginLevel; up to two levels).
  if (range_) {
    for (uint8_t level = 1; range_->hdrBeginLevel(level); ++level) {
      readLiveB(range_->hdrVrefMv());
      const uint32_t colMask = range_->hdrColumns();
      for (size_t c = 0; c < colCount_; ++c) {
        if ((colMask & (1UL << c)) == 0) {
          continue;
        }
        digitalWrite(cols_[c], LOW);
        delayMicroseconds(settleUs_);
        for (size_t r = 0; r < rowCount_; ++r) {
          if (!range_->hdrWants(r, c)) {
            continue;
          }
          const uint16_t rowMajorIdx = static_cast<uint16_t>(r * colCount_ + c);
          bool good = true;
          const float adcMv = readCellMv(r, static_cast<uint16_t>(c * rowCount_ + r), &good);
          frame.values[rowMajorIdx] = range_->processReread(r, c, cols_[c], adcMv);
          if (!good) {
            range_->markCellInvalid(r, c);
          }
          frame.rawValues[rowMajorIdx] = adcMv;
        }
        digitalWrite(cols_[c], HIGH);
      }
      range_->hdrEndLevel();
    }
    range_->hdrFinish();
  }
  // 3. Filter, calibration, payload, in the order the cells were read.
  colMajorIdx = 0;
  for (size_t c = 0; c < colCount_; ++c) {
    for (size_t r = 0; r < rowCount_; ++r) {
      const uint16_t rowMajorIdx = static_cast<uint16_t>(r * colCount_ + c);
      float value = applyFilter(frame.values[rowMajorIdx], colMajorIdx);
      // In mV: the pre-calibration reading (filtered millivolts), captured
      // before the calibration curve overwrites it, so it can be streamed.
      if (!conductance) {
        frame.rawValues[rowMajorIdx] = value;
      }
      if (calibration_) {
        float calibratedValue = value;
        calibration_->apply(value, colMajorIdx, calibratedValue);
        value = calibratedValue;
      }
      putFloat(out + rowMajorIdx * sizeof(float), value);
      frame.values[rowMajorIdx] = value;
      if (value > peakValue) {
        peakValue = value;
      }
      if (value > kPressureActiveThreshold) {
        ++activeCells;
      }
      ++colMajorIdx;
    }
  }
  setAllColsInactive();
  if (range_) {
    range_->endFrame(millis());
  }

  float peak01 = peakValue / kPressureFullScale;
  if (peak01 < 0.0f) {
    peak01 = 0.0f;
  } else if (peak01 > 1.0f) {
    peak01 = 1.0f;
  }
  lastPeak01_ = peak01;
  lastActiveCells_ = activeCells;

  const uint32_t scanEndUs = micros();
  const uint32_t durationUs = scanEndUs - scanStartUs;
  const uint32_t budgetUs = scanIntervalUs();
  lastScanDurationUs_ = durationUs;
  if (durationUs > maxScanDurationUs_) {
    maxScanDurationUs_ = durationUs;
  }
  if (durationUs > budgetUs) {
    ++overrunFrames_;
  }
  ++produced_;
  updateScanFps(millis());
  scheduleNextScan(scanStartUs, scanEndUs);
  logPerformanceIfDue(millis());
  return payloadBytes;
}

// Both captures report the median of ~0.5 s block means (see
// calibration_curve::kCaptureBlockMs): a valve pulse or a twitch shifts one
// block, not the result.
bool MatrixScanner::captureCellBlockMedian(uint16_t sensorIndex, uint32_t durationMs, float& outValue,
                                           bool markSaturated) {
  if (!hasLayout() || sensorIndex >= rowCount_ * colCount_) {
    return false;
  }
  const uint32_t blocks = calibration_curve::captureBlockCount(durationMs);
  const uint32_t blockMs = max<uint32_t>(1, durationMs / blocks);
  float blockMeans[calibration_curve::kMaxCaptureBlocks];
  for (uint32_t b = 0; b < blocks; ++b) {
    const uint32_t startedMs = millis();
    float total = 0;
    uint32_t samples = 0;
    do {
      float value = 0;
      if (!sampleRawCell(sensorIndex, value, markSaturated)) {
        return false;
      }
      total += value;
      ++samples;
      // durationMs comes straight from the operator's calibration command and
      // is not clamped, so this can legitimately run past the 5s task WDT.
      watchdogFeed();
    } while ((millis() - startedMs) < blockMs);
    blockMeans[b] = total / static_cast<float>(samples);
  }
  outValue = calibration_curve::medianInPlace(blockMeans, blocks);
  return true;
}

bool MatrixScanner::captureAllBlockMedians(float* outValues, size_t count, uint32_t durationMs,
                                           bool markSaturated) {
  const size_t totalPoints = rowCount_ * colCount_;
  if (!hasLayout() || !outValues || totalPoints == 0 || count < totalPoints) {
    return false;
  }
  const uint32_t blocks = calibration_curve::captureBlockCount(durationMs);
  const uint32_t blockMs = max<uint32_t>(1, durationMs / blocks);
  // blocks x sensors means: 18 KB for a 10 s capture on a 225-sensor board,
  // only for the length of the capture.
  std::unique_ptr<float[]> blockMeans(new (std::nothrow) float[blocks * totalPoints]);
  if (!blockMeans) {
    return false;
  }
  lastCaptureFrames_ = 0;
  memset(captureStatus_, 0, sizeof(captureStatus_));
  captureHasStatus_ = range_ != nullptr && range_->adaptiveActive();
  captureSampleFrames_ = 0;
  for (uint32_t b = 0; b < blocks; ++b) {
    for (size_t i = 0; i < totalPoints; ++i) {
      captureTotalsScratch_[i] = 0;
    }
    const uint32_t startedMs = millis();
    uint32_t samples = 0;
    do {
      if (!sampleRawFrame(captureSampleScratch_, totalPoints, markSaturated)) {
        return false;
      }
      for (size_t i = 0; i < totalPoints; ++i) {
        captureTotalsScratch_[i] += captureSampleScratch_[i];
      }
      ++samples;
      watchdogFeed();  // same unbounded durationMs as captureCellBlockMedian()
    } while ((millis() - startedMs) < blockMs);
    lastCaptureFrames_ += samples;
    for (size_t i = 0; i < totalPoints; ++i) {
      blockMeans[b * totalPoints + i] = captureTotalsScratch_[i] / static_cast<float>(samples);
    }
  }
  float column[calibration_curve::kMaxCaptureBlocks];
  for (size_t i = 0; i < totalPoints; ++i) {
    for (uint32_t b = 0; b < blocks; ++b) {
      column[b] = blockMeans[b * totalPoints + i];
    }
    outValues[i] = calibration_curve::medianInPlace(column, blocks);
  }
  return true;
}

bool MatrixScanner::shouldSendFrame(const MatrixFrame& frame) const {
  const uint16_t sendEvery = max<uint16_t>(1, sendEveryNFrames_);
  return sendEvery <= 1 || (frame.seq % sendEvery) == 0;
}

bool MatrixScanner::enqueuePacket(const uint8_t* data, size_t len, uint32_t seq, uint32_t timestampMs, uint8_t flags) {
  if (!streamBufferEnabled() || !data || len == 0 || len > kMaxPacketBytes) {
    return false;
  }
  if (queueCount_ >= queueDepthFrames_) {
    packetQueue_[queueTail_].occupied = false;
    queueTail_ = static_cast<uint8_t>((queueTail_ + 1) % queueDepthFrames_);
    if (queueCount_ > 0) {
      --queueCount_;
    }
    ++queueDroppedFrames_;
    ++dropped_;
  }

  PacketSlot& slot = packetQueue_[queueHead_];
  slot.occupied = true;
  slot.refused = false;
  slot.len = len;
  slot.seq = seq;
  slot.timestampMs = timestampMs;
  slot.flags = flags;
  memcpy(slot.bytes, data, len);

  queueHead_ = static_cast<uint8_t>((queueHead_ + 1) % queueDepthFrames_);
  if (queueCount_ < queueDepthFrames_) {
    ++queueCount_;
  }
  if (queueCount_ > queueMaxOccupiedFrames_) {
    queueMaxOccupiedFrames_ = queueCount_;
  }
  return true;
}

size_t MatrixScanner::drainQueuedPackets(StreamTransport& transport) {
  // All of the backlog, not one packet a call: the scan runs as the
  // scheduler's urgent task, so a slow loop pass (a 5 ms tracker slot, the
  // IMU) held two frames for one send and a full queue dropped the rest --
  // 14 of 55 frames a second on a 14x13 matrix with adaptive readout
  // (2026-12-22, A6DC), whatever the queue's depth.
  size_t sent = 0;
  const uint8_t depth = max<uint8_t>(1, queueDepthFrames_);
  if (!sendStall_.mayTry(micros())) {
    return 0;
  }
  while (streamBufferEnabled() && queueCount_ > 0 && sent < depth && transport.ready() &&
         !transport.busy()) {
    PacketSlot& slot = packetQueue_[queueTail_];
    if (slot.occupied && slot.len != 0) {
      const uint32_t udpStartUs = micros();
      errno = 0;
      const bool ok = transport.sendFrame(slot.bytes, slot.len);
      const int err = errno;
      const uint32_t nowUs = micros();
      if (!ok) {
        sendStall_.refused(nowUs, err);
        udpSendFailures_ += slot.refused ? 0 : 1;
        slot.refused = true;
        lastUdpSendUs_ = nowUs - udpStartUs;
        break;  // the network stalled: the packet waits in the ring for the next call
      }
      sendStall_.sent(nowUs);
      recordUdpSend(true, nowUs - udpStartUs);
      ++sent;
    }
    slot.occupied = false;
    slot.len = 0;
    queueTail_ = static_cast<uint8_t>((queueTail_ + 1) % depth);
    --queueCount_;
  }
  if (sent > queueDrainedMax_) {
    queueDrainedMax_ = static_cast<uint8_t>(sent);
  }
  return sent;
}

void MatrixScanner::recordUdpSend(bool ok, uint32_t durationUs) {
  lastUdpSendUs_ = durationUs;
  if (ok) {
    ++udpSentFrames_;
    consumed_ = udpSentFrames_;
  } else {
    // Not from the ring: nothing keeps this frame for another try.
    ++udpSendFailures_;
    ++unbufferedLost_;
  }
}

float MatrixScanner::readCaptureSample(size_t rowIndex, size_t colIndex, uint16_t cellIndex, bool markSaturated) {
  float adcMv = 0.0f;
  const float value = readCompensatedMv(rowIndex, colIndex, cellIndex, &adcMv);
  if (markSaturated && range_ != nullptr && range_->conductance() && range_->rfbOhm(rowIndex) > 0.0f &&
      isSaturatedMv(adcMv)) {
    return calibration_curve::kSaturatedCaptureUs;
  }
  return value;
}

bool MatrixScanner::sampleRawFrame(float* outValues, size_t count, bool markSaturated) {
  const size_t totalPoints = rowCount_ * colCount_;
  if (!outValues || count < totalPoints || totalPoints == 0) {
    return false;
  }
  const bool adaptive = range_ != nullptr && range_->adaptiveActive();
  if (adaptive) {
    // As a streamed frame: at its dither offset, computed at its actual Vref.
    range_->captureFrameBegin(rowCount_, colCount_);
  } else if (range_) {
    readLiveB(range_->vrefMv());
  }
  size_t index = 0;
  for (size_t c = 0; c < colCount_; ++c) {
    digitalWrite(cols_[c], LOW);
    delayMicroseconds(settleUs_);
    for (size_t r = 0; r < rowCount_; ++r) {
      outValues[index] = readCaptureSample(r, c, static_cast<uint16_t>(index), markSaturated);
      ++index;
    }
    digitalWrite(cols_[c], HIGH);
  }
  setAllColsInactive();
  if (adaptive) {
    range_->captureFrameEnd();
    // Worst status per cell over the capture (invalid > over > under > ok).
    static const uint8_t kRank[4] = {0, 1, 2, 3};
    for (size_t c = 0; c < colCount_; ++c) {
      for (size_t r = 0; r < rowCount_; ++r) {
        const uint8_t st = static_cast<uint8_t>(range_->cellStatus(r * colCount_ + c));
        uint8_t& worst = captureStatus_[c * rowCount_ + r];
        if (kRank[st & 3] > kRank[worst & 3]) {
          worst = st;
        }
      }
    }
    // The tracker between captured frames: every other frame, or whenever a
    // fit is getting old.
    ++captureSampleFrames_;
    if ((captureSampleFrames_ & 1U) == 0 || range_->trackerStarving(millis())) {
      delayMicroseconds(settleUs_);
      range_->trackerSlot(&MatrixScanner::trackerRead, this, rowCount_, true);
    }
  }
  return true;
}

bool MatrixScanner::sampleRawCell(uint16_t sensorIndex, float& outValue, bool markSaturated) {
  if (rowCount_ == 0) {
    return false;
  }
  const size_t rowIndex = sensorIndex % rowCount_;
  const size_t colIndex = sensorIndex / rowCount_;
  if (rowIndex >= rowCount_ || colIndex >= colCount_) {
    return false;
  }
  digitalWrite(cols_[colIndex], LOW);
  delayMicroseconds(settleUs_);
  outValue = readCaptureSample(rowIndex, colIndex, sensorIndex, markSaturated);
  digitalWrite(cols_[colIndex], HIGH);
  setAllColsInactive();
  return true;
}

ScanHealth MatrixScanner::health() const {
  ScanHealth item;
  item.active = running_;
  item.rows = rowCount_;
  item.cols = colCount_;
  item.produced = produced_;
  item.consumed = consumed_;
  item.dropped = dropped_;
  item.actualScanFps = actualScanFps_;
  item.lastScanDurationUs = lastScanDurationUs_;
  item.maxScanDurationUs = maxScanDurationUs_;
  item.budgetUs = scanIntervalUs();
  item.overrunFrames = overrunFrames_;
  item.udpSentFrames = udpSentFrames_;
  item.udpSendFailures = udpSendFailures_;
  item.lastUdpSendUs = lastUdpSendUs_;
  item.udpSendRefusals = sendStall_.refusals();
  item.lostFrames = queueDroppedFrames_ + unbufferedLost_ + transportLost_;
  item.sendStalls = sendStall_.stalls();
  item.sendStallMaxUs = sendStall_.longestUs();
  item.lastSendErrno = sendStall_.lastErrno();
  item.queueEnabled = queueEnabled_;
  item.queueDepthFrames = queueEnabled_ ? queueDepthFrames_ : 0;
  item.queueCapacityFrames = queueEnabled_ ? queueDepthFrames_ : 0;
  item.queueOccupiedFrames = queueEnabled_ ? queueCount_ : 0;
  item.queueDroppedFrames = queueDroppedFrames_;
  item.queueMaxOccupiedFrames = queueMaxOccupiedFrames_;
  item.queueDrainedMax = queueDrainedMax_;
  item.targetFps = targetFps_;
  item.settleUs = settleUs_;
  item.sendEveryNFrames = sendEveryNFrames_;
  item.pointCount = rowCount_ * colCount_;
  item.startLateness = startLateness_;
  for (uint8_t i = 0; i < 2; ++i) {
    item.adcReadErrors[i] = adcReadErrors_[i];
    item.adcCalDigi[i] = adcCalDigi_[i];
  }
  return item;
}

String MatrixScanner::healthJson() const {
  ScanHealth h = health();
  String out = "{";
  out.reserve(540);
  out += "\"scan_active\":";
  out += h.active ? "true" : "false";
  out += ",\"requested_target_fps\":";
  out += h.targetFps;
  out += ",\"settle_us\":";
  out += h.settleUs;
  out += ",\"send_every_n_frames\":";
  out += h.sendEveryNFrames;
  out += ",\"point_count\":";
  out += h.pointCount;
  out += ",\"produced_frames\":";
  out += h.produced;
  out += ",\"consumed_frames\":";
  out += h.consumed;
  out += ",\"dropped_frames\":";
  out += h.dropped;
  out += ",\"actual_scan_fps\":";
  out += h.actualScanFps;
  out += ",\"last_scan_duration_us\":";
  out += h.lastScanDurationUs;
  out += ",\"max_scan_duration_us\":";
  out += h.maxScanDurationUs;
  out += ",\"budget_us\":";
  out += h.budgetUs;
  out += ",\"overrun_frames\":";
  out += h.overrunFrames;
  out += ",\"udp_sent_frames\":";
  out += h.udpSentFrames;
  out += ",\"udp_send_failures\":";
  out += h.udpSendFailures;
  out += ",\"udp_send_refusals\":";
  out += h.udpSendRefusals;
  out += ",\"lost_frames\":";
  out += h.lostFrames;
  out += ",\"send_stalls\":";
  out += h.sendStalls;
  out += ",\"send_stall_max_us\":";
  out += h.sendStallMaxUs;
  out += ",\"last_send_errno\":";
  out += h.lastSendErrno;
  out += ",\"last_udp_send_us\":";
  out += h.lastUdpSendUs;
  out += ",\"queue_enabled\":";
  out += h.queueEnabled ? "true" : "false";
  out += ",\"queue_depth_frames\":";
  out += h.queueDepthFrames;
  out += ",\"queue_capacity_frames\":";
  out += h.queueCapacityFrames;
  out += ",\"queue_occupied_frames\":";
  out += h.queueOccupiedFrames;
  out += ",\"queue_dropped_frames\":";
  out += h.queueDroppedFrames;
  out += ",\"queue_max_occupied_frames\":";
  out += h.queueMaxOccupiedFrames;
  out += ",\"queue_drained_max\":";
  out += h.queueDrainedMax;
  const ScanLateness& late = h.startLateness;
  out += ",\"start_lateness\":{\"samples\":";
  out += late.samples;
  out += ",\"late\":";
  out += late.lateStarts();
  out += ",\"gaps\":";
  out += late.gaps;
  out += ",\"max_us\":";
  out += late.maxUs;
  out += ",\"recent_max_us\":";
  out += late.recentMaxUs;
  out += ",\"hist\":[";
  for (uint8_t i = 0; i < ScanLateness::kBucketCount; ++i) {
    if (i > 0) out += ",";
    out += late.hist[i];
  }
  out += "],\"bounds_us\":[";
  for (uint8_t i = 0; i < ScanLateness::kBucketCount - 1; ++i) {
    if (i > 0) out += ",";
    out += ScanLateness::kBucketBoundsUs[i];
  }
  out += "]}";
  out += ",\"adc_read_errors\":[";
  out += h.adcReadErrors[0];
  out += ",";
  out += h.adcReadErrors[1];
  out += "],\"adc_cal_digi\":[";
  out += h.adcCalDigi[0];
  out += ",";
  out += h.adcCalDigi[1];
  out += "]}";
  return out;
}

String MatrixScanner::matrixShapeJson() const {
  String out = "{\"rows\":";
  out += static_cast<unsigned int>(rowCount_);
  out += ",\"cols\":";
  out += static_cast<unsigned int>(colCount_);
  out += "}";
  return out;
}

String MatrixScanner::matrixLayoutJson() const {
  String out = "{\"analog_pins\":[";
  for (size_t i = 0; i < rowCount_; ++i) {
    if (i) {
      out += ",";
    }
    out += static_cast<unsigned int>(rows_[i]);
  }
  out += "],\"select_pins\":[";
  for (size_t i = 0; i < colCount_; ++i) {
    if (i) {
      out += ",";
    }
    out += static_cast<unsigned int>(cols_[i]);
  }
  out += "],\"active_rows\":[";
  for (size_t i = 0; i < rowCount_; ++i) {
    if (i) {
      out += ",";
    }
    out += static_cast<unsigned int>(rows_[i]);
  }
  out += "],\"active_cols\":[";
  for (size_t i = 0; i < colCount_; ++i) {
    if (i) {
      out += ",";
    }
    out += static_cast<unsigned int>(cols_[i]);
  }
  out += "]}";
  return out;
}

void MatrixScanner::configurePins() {
  for (size_t i = 0; i < rowCount_; ++i) {
    pinMode(rows_[i], INPUT);
  }
  for (size_t i = 0; i < colCount_; ++i) {
    pinMode(cols_[i], OUTPUT_OPEN_DRAIN);
#if NHOS_BOARD_COL_DRIVE_CAP >= 0
    // The driver's on-resistance is in series with every cell (BoardConfig.h).
    gpio_set_drive_capability(static_cast<gpio_num_t>(cols_[i]),
                              static_cast<gpio_drive_cap_t>(NHOS_BOARD_COL_DRIVE_CAP));
#endif
    digitalWrite(cols_[i], HIGH);
  }
}

void MatrixScanner::setAllColsInactive() {
  for (size_t i = 0; i < colCount_; ++i) {
    digitalWrite(cols_[i], HIGH);
  }
}

void MatrixScanner::clearPacketQueue() {
  queueHead_ = 0;
  queueTail_ = 0;
  queueCount_ = 0;
  queueMaxOccupiedFrames_ = 0;
  queueDrainedMax_ = 0;
  for (size_t i = 0; i < kMaxScanRingFrames; ++i) {
    packetQueue_[i].occupied = false;
    packetQueue_[i].len = 0;
    packetQueue_[i].seq = 0;
    packetQueue_[i].timestampMs = 0;
    packetQueue_[i].flags = 0;
  }
}

uint32_t MatrixScanner::scanIntervalUs() const {
  return 1000000UL / static_cast<uint32_t>(max<uint16_t>(1, targetFps_));
}

void MatrixScanner::scheduleNextScan(uint32_t scanStartUs, uint32_t scanEndUs) {
  const uint32_t intervalUs = scanIntervalUs();
  const uint32_t dueUs = scanStartUs + intervalUs;
  nextScanDueUs_ = static_cast<int32_t>(scanEndUs - dueUs) > 0 ? scanEndUs : dueUs;
}

void MatrixScanner::updateScanFps(uint32_t nowMs) {
  if (scanWindowStartedMs_ == 0) {
    scanWindowStartedMs_ = nowMs;
  }
  ++scanWindowFrames_;
  const uint32_t windowMs = max<uint32_t>(1, nowMs - scanWindowStartedMs_);
  actualScanFps_ = (scanWindowFrames_ * 1000UL) / windowMs;
  if (windowMs >= 1000) {
    scanWindowStartedMs_ = nowMs;
    scanWindowFrames_ = 0;
  }
}

void MatrixScanner::logPerformanceIfDue(uint32_t nowMs) {
#if NHOS_ENABLE_SERIAL_PERF_DIAGNOSTICS
  if (lastPerfLogMs_ != 0 && nowMs - lastPerfLogMs_ < 5000) {
    return;
  }
  lastPerfLogMs_ = nowMs;
  Serial.print(F("scan_perf target_fps="));
  Serial.print(targetFps_);
  Serial.print(F(" actual_scan_fps="));
  Serial.print(actualScanFps_);
  Serial.print(F(" last_us="));
  Serial.print(lastScanDurationUs_);
  Serial.print(F(" max_us="));
  Serial.print(maxScanDurationUs_);
  Serial.print(F(" budget_us="));
  Serial.print(scanIntervalUs());
  Serial.print(F(" overrun_frames="));
  Serial.print(overrunFrames_);
  Serial.print(F(" udp_sent="));
  Serial.print(udpSentFrames_);
  Serial.print(F(" udp_failures="));
  Serial.print(udpSendFailures_);
  Serial.print(F(" last_udp_us="));
  Serial.println(lastUdpSendUs_);
  maxScanDurationUs_ = lastScanDurationUs_;
#else
  (void)nowMs;
#endif
}

}  // namespace nhos
