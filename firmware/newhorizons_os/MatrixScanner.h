#pragma once

#include <Arduino.h>

#include "Config.h"
#include "DeviceConfig.h"
#include "StreamStall.h"
#include "ScanLateness.h"
#include "StreamTransport.h"

namespace nhos {

class Calibration;
class RangeCompensator;

// Units of MatrixFrame::values.
//
// Readings are filtered millivolts passed through the calibration curve, so
// they are NOT normalised -- a value of a few thousand is ordinary. These two
// constants are the scale: divide by kPressureFullScale for a 0..1 reading,
// and compare against kPressureActiveThreshold to decide whether a cell is
// being touched at all.
//
// Promoted out of MatrixScanner.cpp so consumers share one definition. An app
// that invented its own threshold reported permanent contact on real hardware
// (0.02 is effectively zero at this scale), which is exactly the divergence
// having a single source of truth prevents.
static constexpr float kPressureFullScale = 2000.0f;
static constexpr float kPressureActiveThreshold = 50.0f;

struct MatrixFrame {
  uint32_t seq = 0;
  uint32_t timestampMs = 0;
  // esp_timer_get_time() at scan start: what ClockService::epochMsAt()
  // turns into the packet's wall-clock timestamp.
  int64_t timestampUs = 0;
  uint16_t rows = 0;
  uint16_t cols = 0;
  uint16_t pointCount = 0;
  float values[kMaxSensors] = {0};
  float rawValues[kMaxSensors] = {0};
  bool hasRaw = false;
};

struct ScanHealth {
  bool active = false;
  uint16_t rows = 0;
  uint16_t cols = 0;
  uint32_t produced = 0;
  uint32_t consumed = 0;
  uint32_t dropped = 0;
  uint32_t actualScanFps = 0;
  uint32_t lastScanDurationUs = 0;
  uint32_t maxScanDurationUs = 0;
  uint32_t budgetUs = 0;
  uint32_t overrunFrames = 0;
  uint32_t udpSentFrames = 0;
  // Frames the network refused at least once (each counted once), every
  // refusal, and the frames that never went out.
  uint32_t udpSendFailures = 0;
  uint32_t udpSendRefusals = 0;
  uint32_t lostFrames = 0;
  uint32_t sendStalls = 0;
  uint32_t sendStallMaxUs = 0;
  int lastSendErrno = 0;
  uint32_t lastUdpSendUs = 0;
  bool queueEnabled = false;
  uint16_t queueDepthFrames = 0;
  uint16_t queueCapacityFrames = 0;
  uint16_t queueOccupiedFrames = 0;
  uint32_t queueDroppedFrames = 0;
  uint16_t queueMaxOccupiedFrames = 0;
  // Most frames one drainQueuedPackets() call sent (> 1: a backlog was cleared at once).
  uint16_t queueDrainedMax = 0;
  uint16_t targetFps = kDefaultTargetFps;
  uint16_t settleUs = kDefaultSettleUs;
  uint16_t sendEveryNFrames = kDefaultSendEveryNFrames;
  uint16_t pointCount = kMaxSensors;
  // How late scans start against their due time (ScanLateness.h).
  ScanLateness startLateness;
  // Per ADC unit (ADC1, ADC2): reads that failed and held the cell's last
  // value (ADC2 losing arbitration to Wi-Fi), and the eFuse calibration
  // point the raw -> mV conversion uses (0 = none; the core converts).
  uint32_t adcReadErrors[2] = {0, 0};
  uint32_t adcCalDigi[2] = {0, 0};
};

class MatrixScanner {
 public:
  bool begin();
  bool start();
  void stop();
  bool active() const;
  bool hasLayout() const;
  bool setTiming(uint16_t targetFps, uint16_t settleUs, uint16_t sendEveryNFrames = kDefaultSendEveryNFrames);
  bool setStreamBufferConfig(bool enabled, uint8_t depthFrames);
  bool setFilterConfig(const FilterConfig& config);
  bool setLayout(const uint8_t* rows, size_t rowCount, const uint8_t* cols, size_t colCount);
  void setCalibration(Calibration* calibration);
  // v2.0.F: leak / virtual-Rfb correction applied to every row reading.
  void setRangeCompensator(RangeCompensator* range) { range_ = range; }
  // Every column released, so a row reads its op-amp alone (Rfb measurement):
  // the mean of the successful reads out of `samples` per row, in millivolts.
  // rowOk[r] is false when every read of that row failed (ADC2 vs Wi-Fi).
  // Returns false only for bad arguments.
  // Live B: the idle rows at vrefMv into the range compensator (when it wants them).
  void readLiveB(float vrefMv);
  bool readIdleRows(float* outMv, bool* rowOk, size_t rows, uint8_t samples);
  // The same, read the way the scan reads a cell: one column driven at a time,
  // the rows in turn, `frames` times; a row's answer is the median over the
  // columns of each cell's mean. rfb_measure's calibration table must come from
  // this path: the idle read (one pin read back to back, every column released)
  // reads 1-10 mV higher than the scan does on the same row (A6DC, 2026-12-05),
  // which is 8 % of a 98k cell's signal at 100 mV. The median keeps a pressed
  // cell or two out of it. Returns false for bad arguments or no layout.
  bool readScannedRows(float* outMv, bool* rowOk, size_t rows, uint8_t frames);
  // GPIO45 strap guard (StrapGuard): a pin that is not a scanned column, read
  // the way the scan reads a column, `frames` times interleaved: every column
  // released (releasedMv), then `gpio` driven low (drivenMv), row by row. Only
  // while scanning (the rows must be ADC inputs); `gpio` is left an input.
  // rowOk[r] false: every read of that row failed. False for bad arguments, a
  // pin that is a scanned column, or no scan running.
  bool probeColumnPin(uint8_t gpio, float* releasedMv, float* drivenMv, bool* rowOk, size_t rows,
                      uint8_t frames);
  bool usesColumnPin(uint8_t gpio) const;
  size_t rowCount() const { return rowCount_; }
  void setStreamRawAdc(bool enabled) { streamRawAdc_ = enabled; }
  bool scanDue() const;
  size_t scanIntoPacketPayload(uint8_t* out, size_t capacity, MatrixFrame& frame);
  // Adaptive readout: one tracker slot in the idle time after a frame, when it
  // fits before the next one (or, starving, within the fps floor). Call often;
  // it does at most one slot a frame.
  void serviceTracker();
  // matrix_sample: per cell (column-major, as captured) the worst status any
  // captured frame gave it (0 ok, 1 under, 2 over, 3 invalid), and whether
  // the last capture had them (adaptive readout on).
  const uint8_t* lastCaptureStatus() const { return captureStatus_; }
  bool lastCaptureHasStatus() const { return captureHasStatus_; }
  bool streamBufferEnabled() const;
  // Calibration captures: the median of ~0.5 s block means over durationMs.
  // markSaturated (calibration only): in conductance, a sample whose measured
  // row's ADC is saturated counts as calibration_curve::kSaturatedCaptureUs,
  // so the fit can leave that point out as it does a clipped mV reading.
  bool captureCellBlockMedian(uint16_t sensorIndex, uint32_t durationMs, float& outValue, bool markSaturated = false);
  bool captureAllBlockMedians(float* outValues, size_t count, uint32_t durationMs, bool markSaturated = false);
  // Frames the last captureAllBlockMedians read (matrix_sample reports it).
  uint32_t lastCaptureFrames() const { return lastCaptureFrames_; }
  bool shouldSendFrame(const MatrixFrame& frame) const;
  bool enqueuePacket(const uint8_t* data, size_t len, uint32_t seq, uint32_t timestampMs, uint8_t flags);
  // Sends queued packets oldest first until the queue is empty, the transport
  // is not ready or a send fails (that packet stays queued for the next call).
  // Returns the packets sent.
  size_t drainQueuedPackets(StreamTransport& transport);
  void recordUdpSend(bool ok, uint32_t durationUs);
  // Called in a scan before each column, while no column is driven and no
  // reading is under way: where ESP-NOW may send. Null: no gap.
  void setScanGapHook(void (*hook)()) { scanGapHook_ = hook; }
  // Frames the ESP-NOW transport took and then gave up (its running total).
  void setTransportLostFrames(uint32_t frames) { transportLost_ = frames; }
  ScanHealth health() const;
  String healthJson() const;
  String matrixShapeJson() const;
  String matrixLayoutJson() const;
  uint32_t scanIntervalUs() const;
  uint16_t targetFps() const { return targetFps_; }
  uint16_t sendEveryNFrames() const { return sendEveryNFrames_; }
  uint32_t nextScanDueUs() const { return nextScanDueUs_; }
  // Most recent frame's normalized peak pressure (0..1) and active cell count,
  // for driving indicator LEDs. Reset to 0 when scanning stops.
  float lastPeak01() const { return lastPeak01_; }
  uint16_t lastActiveCells() const { return lastActiveCells_; }

 // The filter's history, started again (set_range when the unit changes).
  void restartFilter() { resetFilterState(); }

 private:
  RangeCompensator* range_ = nullptr;
  struct SensorFilterState {
    bool initialized = false;
    float lowpass = 0.0f;
    uint8_t medianCount = 0;
    uint8_t medianCursor = 0;
    float medianValues[kFilterMedianMax] = {0};
  };

  void loadAdcCalibration();
  static float trackerRead(void* ctx, size_t row, int col, bool* ok);
  // ok (optional) is set false when the ADC read failed.
  float readCellMv(size_t rowIndex, uint16_t cellIndex, bool* ok = nullptr);
  // readCellMv() through the range compensator (when there is one).
  // adcMv, when given, receives the ADC reading before the compensator.
  float readCompensatedMv(size_t rowIndex, size_t colIndex, uint16_t cellIndex, float* adcMv = nullptr);
  bool sampleRawFrame(float* outValues, size_t count, bool markSaturated = false);
  bool sampleRawCell(uint16_t sensorIndex, float& outValue, bool markSaturated = false);
  // One capture sample: readCompensatedMv(), or kSaturatedCaptureUs as above.
  float readCaptureSample(size_t rowIndex, size_t colIndex, uint16_t cellIndex, bool markSaturated);
  void resetFilterState();
  float applyFilter(float value, uint16_t sensorIndex);
  void configurePins();
  void setAllColsInactive();
  void clearPacketQueue();
  void scheduleNextScan(uint32_t scanStartUs, uint32_t scanEndUs);
  void updateScanFps(uint32_t nowMs);
  void logPerformanceIfDue(uint32_t nowMs);

  struct PacketSlot {
    bool refused = false;  // already counted in udpSendFailures
    bool occupied = false;
    size_t len = 0;
    uint32_t seq = 0;
    uint32_t timestampMs = 0;
    uint8_t flags = 0;
    uint8_t bytes[kMaxPacketBytes] = {0};
  };

  volatile bool running_ = false;
  uint8_t rows_[kRows] = {0};
  uint8_t cols_[kCols] = {0};
  size_t rowCount_ = 0;
  size_t colCount_ = 0;
  uint16_t targetFps_ = kDefaultTargetFps;
  uint16_t settleUs_ = kDefaultSettleUs;
  uint32_t lastCaptureFrames_ = 0;
  uint16_t sendEveryNFrames_ = kDefaultSendEveryNFrames;
  uint32_t frameSeq_ = 0;
  uint32_t nextScanDueUs_ = 0;
  uint32_t produced_ = 0;
  uint32_t consumed_ = 0;
  uint32_t dropped_ = 0;
  uint32_t actualScanFps_ = 0;
  uint32_t scanWindowStartedMs_ = 0;
  uint32_t scanWindowFrames_ = 0;
  uint32_t lastScanDurationUs_ = 0;
  uint32_t maxScanDurationUs_ = 0;
  uint32_t overrunFrames_ = 0;
  ScanLateness startLateness_;
  uint32_t udpSentFrames_ = 0;
  uint32_t udpSendFailures_ = 0;
  uint32_t lastUdpSendUs_ = 0;
  uint32_t unbufferedLost_ = 0;
  uint32_t transportLost_ = 0;
  void (*scanGapHook_)() = nullptr;
  SendStall sendStall_;
  volatile float lastPeak01_ = 0.0f;
  volatile uint16_t lastActiveCells_ = 0;
  bool queueEnabled_ = false;
  uint8_t queueDepthFrames_ = 0;
  uint8_t queueHead_ = 0;
  uint8_t queueTail_ = 0;
  uint8_t queueCount_ = 0;
  uint32_t queueDroppedFrames_ = 0;
  uint8_t queueMaxOccupiedFrames_ = 0;
  uint8_t queueDrainedMax_ = 0;
  PacketSlot packetQueue_[kMaxScanRingFrames];
  uint32_t lastPerfLogMs_ = 0;
  float captureTotalsScratch_[kMaxSensors] = {0};
  float captureSampleScratch_[kMaxSensors] = {0};
  uint8_t captureStatus_[kMaxSensors] = {0};
  bool captureHasStatus_ = false;
  uint32_t captureSampleFrames_ = 0;
  uint32_t lastScanStartUs_ = 0;
  uint32_t trackerDoneSeq_ = 0;
  uint32_t trackerSkipSeq_ = 0;
  bool trackerDoneForced_ = false;
  FilterConfig filterConfig_;
  SensorFilterState filterStates_[kMaxSensors];
  Calibration* calibration_ = nullptr;
  bool streamRawAdc_ = false;
  uint32_t adcCalDigi_[2] = {0, 0};
  uint32_t adcReadErrors_[2] = {0, 0};
  // Last good reading per cell (column-major), held over a failed read.
  float lastCellMv_[kMaxSensors] = {0};
};

}  // namespace nhos
