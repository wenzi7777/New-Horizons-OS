#pragma once

#include <Arduino.h>

#include "VrefPolicy.h"

namespace nhos {

class Storage;

// v2.0.F only: owns the MCP4725 that sets Vref (0x60) and the PCA9536 whose
// IO0 switches the calibration network (0x41). It keeps one invariant: the
// DAC is at the safe 0.33 V -- and its EEPROM holds that value -- whenever
// the ESP32 could be starting up (see VrefPolicy.h for why). Boards without
// the parts compile this to an inert stub.
class VrefManager {
 public:
  // After Wire.begin() and before WiFi / the scanner: repairs the DAC's EEPROM
  // if it is not the safe code, drives the DAC to 0.33 V and opens the
  // calibration switch. `storage` holds the operator's Vref ceiling.
  void begin(Storage& storage);
  bool available() const { return dacOk_; }
  bool calibrationAvailable() const { return pcaOk_; }

  // Vref goes to the DAC register only, never to the EEPROM. Checked against
  // ceilingMv(); strapOnly checks the GPIO45 strap ceiling alone (rfb_measure:
  // its table serves auto range too, which the operator's limit does not cap).
  bool setVrefMv(uint32_t mv, const char*& error, bool strapOnly = false);
  bool setCalibration(bool on, const char*& error);
  // Operator ceiling for set_vref; persisted, clamped to the policy range.
  void setLimitMv(uint32_t mv);
  // The ceiling in force: the operator's, or the GPIO45 strap ceiling when that
  // is lower. Every check (set_vref, auto range, rfb_measure, sweeps) uses this.
  uint16_t limitMv() const { return limitMv_ < strapCeilingMv_ ? limitMv_ : strapCeilingMv_; }
  uint16_t operatorLimitMv() const { return limitMv_; }
  // Auto range runs (RangeCompensator::service keeps this in step): it may use
  // everything the strap ceiling allows, whatever the operator's limit (v2.9).
  void setAutoRange(bool on);
  bool autoRange() const { return autoRange_; }
  // What any Vref must stay within right now: the strap ceiling in auto range,
  // limitMv() otherwise.
  uint16_t ceilingMv() const { return autoRange_ ? strapCeilingMv_ : limitMv(); }
  // StrapGuard's verdict (VrefPolicy.h): the highest Vref a reset can survive
  // with what is on D13 now, why, and the measured load (-1 = none / unbounded).
  // A ceiling below the running Vref pulls it down at once. Not persisted:
  // every boot starts at kVrefStrapSafeMv until the guard has probed.
  void setStrapCeiling(uint16_t mv, const char* state, float loadUs);
  uint16_t strapCeilingMv() const { return strapCeilingMv_; }
  uint16_t vrefMv() const { return vrefMv_; }
  bool calibrationOn() const { return calibrationOn_; }

  // Back to 0.33 V with the calibration switch open. Registered as an ESP-IDF
  // shutdown handler (every ESP.restart()) and called before soft-off.
  void restoreSafeState();

  // Auto range's same-frame re-reads (AutoRangePolicy, HDR): the DAC moved to a
  // lower Vref for a few columns and back, inside one frame. vrefMv() stays the
  // frame's own Vref throughout; the caller waits kVrefSettleUs after each write.
  bool writeTransientMv(uint16_t mv);
  bool restoreDac();
  // Adaptive readout (RangeCompensator): the DAC at baseMv's code plus
  // offsetCodes (the dither), within [floorMv (kVrefMinMv when 0), ceilingMv()].
  // With spanCodes the triangle is placed by ditherWindow (RangeMath.h): at the
  // ceiling the base moves down so the whole +-spanCodes fits (a dither clipped
  // there leaves one side only and no slope), at the floor the triangle
  // shrinks; the offset is then clamped as before. actualMv: the Vref that code
  // gives, unrounded. vrefMv() stays the frame's own Vref.
  bool writeOffsetCodes(uint16_t baseMv, int offsetCodes, float& actualMv, int spanCodes = 0,
                        uint16_t floorMv = 0);
  // The dither span ditherWindow leaves at baseMv (spanCodes when it fits).
  int ditherSpanCodes(uint16_t baseMv, int spanCodes, uint16_t floorMv = 0) const;
  // The unrounded Vref of mv's DAC code (vrefMv() itself: the code written for it).
  float codeMv(uint16_t mv) const;
  // DAC writes since boot: a change tells the adaptive readout someone else
  // (set_vref, auto range, rfb_measure) moved the DAC after it did.
  uint32_t dacWrites() const { return dacWrites_; }

  String statusJson() const;
  static String i2cScanJson();

 private:
  bool readDac(Mcp4725Read& out);
  bool writeDac(uint16_t code, bool persist);
  bool setPcaOutput(bool on);
  void clampRunningVref();
  static void onShutdown();

  Storage* storage_ = nullptr;
  bool dacOk_ = false;
  bool pcaOk_ = false;
  bool eepromWritten_ = false;
  bool eepromVerified_ = false;
  bool calibrationOn_ = false;
  uint16_t vrefMv_ = kVrefSafeMv;
  uint16_t baseCode_ = vrefMvToDacCode(kVrefSafeMv);
  uint32_t dacWrites_ = 0;
  uint16_t limitMv_ = kVrefDefaultLimitMv;
  uint16_t strapCeilingMv_ = kVrefStrapSafeMv;
  const char* strapState_ = "unverified";
  bool autoRange_ = false;
  float strapLoadUs_ = -1.0f;
  uint16_t bootEepromCode_ = 0;
  uint16_t eepromCode_ = 0;
  const char* lastError_ = "";
};

}  // namespace nhos
