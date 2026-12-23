#pragma once

#include <Arduino.h>

namespace nhos {

class MatrixScanner;
class RangeCompensator;
class VrefManager;

// v2.0.F: keeps VrefManager's strap ceiling (VrefPolicy.h, "GPIO45 strap
// guard") true to the hardware. D13 scanned -> 700 mV. D13 not scanned and
// either auto range on or the operator allowing more than 700 mV -> every
// kProbeIntervalMs the cells on D13
// are measured (MatrixScanner::probeColumnPin) and the ceiling set to the
// highest Vref a reset survives with that load. Anything it cannot verify
// (no scan, a row with an unknown Rfb, failed reads for too long) -> 700 mV.
class StrapGuard {
 public:
  static constexpr uint32_t kProbeIntervalMs = 2000;
  // A failed probe keeps the last verdict this long, then falls back to 700 mV.
  static constexpr uint32_t kStaleMs = 10000;
  static constexpr uint8_t kProbeFrames = 4;

  void service(uint32_t nowMs, MatrixScanner& scanner, const RangeCompensator& range, VrefManager& vref);
  // One probe of D13 and the ceiling its load allows. rfbOhm: per row, <= 0 for
  // a row without feedback. False when a row that counts could not be read (the
  // ceiling is left as it was). Calibration switch off, D13 not a column.
  static bool probe(MatrixScanner& scanner, const float* rfbOhm, size_t rows, VrefManager& vref);
  // Before D13 joins the scan (set_matrix_layout): the ceiling drops first.
  static void beforeColumnSelected(VrefManager& vref);

 private:
  uint32_t lastProbeMs_ = 0;
  uint32_t lastGoodMs_ = 0;
  bool haveGood_ = false;
};

}  // namespace nhos
