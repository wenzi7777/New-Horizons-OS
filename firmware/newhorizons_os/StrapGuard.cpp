#include "StrapGuard.h"

#include "BoardConfig.h"
#include "MatrixScanner.h"
#include "RangeCompensator.h"
#include "VrefManager.h"
#include "VrefPolicy.h"

namespace nhos {

void StrapGuard::beforeColumnSelected(VrefManager& vref) {
  vref.setStrapCeiling(kVrefStrapSafeMv, "column_selected", -1.0f);
}

#if NHOS_BOARD_HAS_DAC_VREF

bool StrapGuard::probe(MatrixScanner& scanner, const float* rfbOhm, size_t rows, VrefManager& vref) {
  float released[kRows] = {0};
  float driven[kRows] = {0};
  bool ok[kRows] = {false};
  if (!scanner.probeColumnPin(kStrapGpio, released, driven, ok, rows, kProbeFrames)) {
    return false;
  }
  for (size_t r = 0; r < rows; ++r) {
    if (rfbOhm[r] > 0.0f && !ok[r]) {
      return false;  // ADC2 lost to Wi-Fi on a row that counts
    }
  }
  const float load = strapLoadUs(released, driven, rfbOhm, rows, static_cast<float>(vref.vrefMv()));
  const uint16_t ceiling = strapSafeVrefMv(load);
  vref.setStrapCeiling(ceiling, ceiling >= kVrefAbsoluteMaxMv ? "clear" : "loaded", load);
  return true;
}

void StrapGuard::service(uint32_t nowMs, MatrixScanner& scanner, const RangeCompensator& range,
                         VrefManager& vref) {
  if (!vref.available()) {
    return;
  }
  if (scanner.usesColumnPin(kStrapGpio)) {
    haveGood_ = false;
    vref.setStrapCeiling(kVrefStrapSafeMv, "column_selected", -1.0f);
    return;
  }
  // rfb_measure / vref_sweep own the front end: the scan is paused and the
  // calibration switch moves, so nothing could be probed. The verdict from
  // before holds (D13 is not scanned, and nothing on it changes the table's
  // own readings); dropping to 700 mV would cut a measurement above it short.
  if (range.bypassed()) {
    return;
  }
  // Auto range uses whatever the strap allows (v2.9); manual Vref only past
  // 700 mV when the operator's limit is.
  if (!vref.autoRange() && vref.operatorLimitMv() <= kVrefStrapSafeMv) {
    haveGood_ = false;  // nothing to allow: no probe, no cost
    vref.setStrapCeiling(kVrefStrapSafeMv, "not_needed", -1.0f);
    return;
  }
  if (haveGood_ && nowMs - lastProbeMs_ < kProbeIntervalMs) {
    return;
  }
  lastProbeMs_ = nowMs;

  const size_t rows = scanner.rowCount();
  float rfb[kRows] = {0};
  bool verifiable = scanner.active() && rows > 0 && rows <= kRows;
  for (size_t r = 0; verifiable && r < rows; ++r) {
    switch (range.rfbStatus(r)) {
      case RfbRowStatus::Ok:
        rfb[r] = range.rfbOhm(r);
        verifiable = rfb[r] > 0.0f;
        break;
      case RfbRowStatus::NoFeedback:
      case RfbRowStatus::Open:
        break;  // no Rfb: the row's input is not held at Vref
      default:
        verifiable = false;  // never measured, or unreadable: cannot vouch for it
        break;
    }
  }
  if (!verifiable || !probe(scanner, rfb, rows, vref)) {
    if (!verifiable || !haveGood_ || nowMs - lastGoodMs_ > kStaleMs) {
      haveGood_ = false;
      vref.setStrapCeiling(kVrefStrapSafeMv, "unverified", -1.0f);
    }
    return;
  }
  haveGood_ = true;
  lastGoodMs_ = nowMs;
}

#else

void StrapGuard::service(uint32_t, MatrixScanner&, const RangeCompensator&, VrefManager&) {}

#endif

}  // namespace nhos
