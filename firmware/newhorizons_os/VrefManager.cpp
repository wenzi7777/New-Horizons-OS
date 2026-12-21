#include "VrefManager.h"

#include <Wire.h>
#include <esp_system.h>

#include "BoardConfig.h"
#include "JsonUtils.h"
#include "RangeMath.h"
#include "Storage.h"

namespace nhos {
namespace {

constexpr uint8_t kMcp4725Address = 0x60;
constexpr uint8_t kPca9536Address = 0x41;
constexpr const char* kLimitKey = "vref_lim_mv";
// MCP4725 EEPROM write: 25 ms typical, 50 ms maximum.
constexpr uint32_t kEepromWriteTimeoutMs = 120;

VrefManager* shutdownInstance = nullptr;

}  // namespace

#if NHOS_BOARD_HAS_DAC_VREF

bool VrefManager::readDac(Mcp4725Read& out) {
  uint8_t buf[5] = {};
  const uint8_t got = Wire.requestFrom(kMcp4725Address, static_cast<uint8_t>(5));
  if (got != 5) {
    while (Wire.available()) {
      Wire.read();
    }
    lastError_ = "dac_read_failed";
    return false;
  }
  for (uint8_t i = 0; i < 5; ++i) {
    buf[i] = static_cast<uint8_t>(Wire.read());
  }
  return decodeMcp4725Read(buf, sizeof(buf), out);
}

bool VrefManager::writeDac(uint16_t code, bool persist) {
  uint8_t bytes[3] = {};
  const size_t len = encodeMcp4725Write(code, persist, bytes);
  Wire.beginTransmission(kMcp4725Address);
  Wire.write(bytes, len);
  if (Wire.endTransmission(true) != 0) {
    lastError_ = "dac_write_failed";
    return false;
  }
  ++dacWrites_;
  return true;
}

bool VrefManager::setPcaOutput(bool on) {
  Wire.beginTransmission(kPca9536Address);
  Wire.write(kPca9536OutputReg);
  Wire.write(pca9536OutputByte(on));
  if (Wire.endTransmission(true) != 0) {
    lastError_ = "pca9536_write_failed";
    return false;
  }
  return true;
}

void VrefManager::begin(Storage& storage) {
  storage_ = &storage;
  limitMv_ = clampVrefLimitMv(storage.getUInt(kLimitKey, kVrefDefaultLimitMv));

  // 1. DAC: the EEPROM is what the chip comes up with after any reset, so it
  //    must be the safe code. Compare to the target (not to the factory
  //    1.65 V) and write only on a mismatch -- a correct board costs no wear.
  Mcp4725Read state;
  if (readDac(state)) {
    dacOk_ = true;
    bootEepromCode_ = state.eepromCode;
    eepromCode_ = state.eepromCode;
    const uint16_t safeCode = vrefMvToDacCode(kVrefSafeMv);
    if (dacEepromNeedsWrite(state.eepromCode)) {
      if (writeDac(safeCode, true)) {
        const uint32_t startMs = millis();
        Mcp4725Read after;
        bool done = false;
        while (millis() - startMs < kEepromWriteTimeoutMs) {
          delay(5);
          if (readDac(after) && after.ready) {
            done = true;
            break;
          }
        }
        eepromWritten_ = true;
        if (done) {
          eepromCode_ = after.eepromCode;
          eepromVerified_ = !dacEepromNeedsWrite(after.eepromCode);
        }
        if (!eepromVerified_) {
          lastError_ = "dac_eeprom_verify_failed";
        }
      }
    } else {
      eepromVerified_ = true;
    }
    // 2. The register may hold anything (a soft reboot keeps it): safe value.
    if (writeDac(vrefMvToDacCode(kVrefSafeMv), false)) {
      vrefMv_ = kVrefSafeMv;
      baseCode_ = vrefMvToDacCode(kVrefSafeMv);
    }
  } else {
    dacOk_ = false;
  }

  // 3. Calibration switch. The PCA9536 output register powers up high, so
  //    write it low first, then turn IO0 into an output.
  if (setPcaOutput(false)) {
    Wire.beginTransmission(kPca9536Address);
    Wire.write(kPca9536ConfigReg);
    Wire.write(pca9536ConfigByte());
    pcaOk_ = Wire.endTransmission(true) == 0;
    if (!pcaOk_) {
      lastError_ = "pca9536_config_failed";
    }
  }
  calibrationOn_ = false;

  shutdownInstance = this;
  esp_register_shutdown_handler(&VrefManager::onShutdown);
}

bool VrefManager::setVrefMv(uint32_t mv, const char*& error, bool strapOnly) {
  if (!dacOk_) {
    error = "vref_unavailable";
    return false;
  }
  const uint16_t ceiling = strapOnly ? strapCeilingMv_ : ceilingMv();
  switch (checkVrefRequest(mv, ceiling)) {
    case VrefRequest::BelowMinimum:
      error = "vref_below_minimum";
      return false;
    case VrefRequest::AboveLimit:
      // Within the operator's limit (or not bound by it) but above the GPIO45 strap ceiling.
      error = (strapOnly || autoRange_ || mv <= limitMv_) ? "vref_above_strap_ceiling" : "vref_above_limit";
      return false;
    case VrefRequest::Ok:
      break;
  }
  if (!writeDac(vrefMvToDacCode(static_cast<uint16_t>(mv)), false)) {
    error = lastError_;
    return false;
  }
  baseCode_ = vrefMvToDacCode(static_cast<uint16_t>(mv));
  vrefMv_ = dacCodeToVrefMv(baseCode_);
  return true;
}

bool VrefManager::writeTransientMv(uint16_t mv) {
  // Only ever below the frame's Vref, which is within every ceiling already.
  if (!dacOk_ || mv > vrefMv_ || mv < kVrefMinMv) {
    return false;
  }
  return writeDac(vrefMvToDacCode(mv), false);
}

bool VrefManager::restoreDac() {
  return dacOk_ && writeDac(baseCode_, false);
}

bool VrefManager::writeOffsetCodes(uint16_t baseMv, int offsetCodes, float& actualMv, int spanCodes,
                                   uint16_t floorMv) {
  // The frame's own Vref (baseMv = vrefMv()) or an HDR level / tracker gear,
  // moved by the dither offset; never above what any Vref may be now.
  int base = static_cast<int>(baseMv == vrefMv_ ? baseCode_ : vrefMvToDacCode(baseMv));
  const int top = static_cast<int>(vrefMvToDacCode(ceilingMv()));
  const int bottom = static_cast<int>(vrefMvToDacCode(floorMv > kVrefMinMv ? floorMv : kVrefMinMv));
  if (spanCodes > 0) {
    const int eff = ditherWindow(base, bottom, top, spanCodes);
    offsetCodes = ditherScaledOffset(offsetCodes, eff, spanCodes);
  }
  int code = base + offsetCodes;
  if (code > top) {
    code = top;
  }
  if (code < bottom) {
    code = bottom;
  }
  if (!dacOk_ || code < 0 || code > static_cast<int>(kDacMaxCode)) {
    return false;
  }
  if (!writeDac(static_cast<uint16_t>(code), false)) {
    return false;
  }
  actualMv = static_cast<float>(code) * (static_cast<float>(kDacSupplyMv) / 4096.0f);
  return true;
}

int VrefManager::ditherSpanCodes(uint16_t baseMv, int spanCodes, uint16_t floorMv) const {
  int base = static_cast<int>(baseMv == vrefMv_ ? baseCode_ : vrefMvToDacCode(baseMv));
  const int top = static_cast<int>(vrefMvToDacCode(ceilingMv()));
  const int bottom = static_cast<int>(vrefMvToDacCode(floorMv > kVrefMinMv ? floorMv : kVrefMinMv));
  return ditherWindow(base, bottom, top, spanCodes);
}

float VrefManager::codeMv(uint16_t mv) const {
  const uint16_t code = mv == vrefMv_ ? baseCode_ : vrefMvToDacCode(mv);
  return static_cast<float>(code) * (static_cast<float>(kDacSupplyMv) / 4096.0f);
}

bool VrefManager::setCalibration(bool on, const char*& error) {
  if (!pcaOk_) {
    error = "calibration_switch_unavailable";
    return false;
  }
  if (!setPcaOutput(on)) {
    error = lastError_;
    return false;
  }
  calibrationOn_ = on;
  return true;
}

void VrefManager::setLimitMv(uint32_t mv) {
  limitMv_ = clampVrefLimitMv(mv);
  if (storage_ != nullptr) {
    storage_->putUInt(kLimitKey, limitMv_);
  }
  clampRunningVref();
}

void VrefManager::setAutoRange(bool on) {
  if (autoRange_ == on) {
    return;
  }
  autoRange_ = on;
  clampRunningVref();  // leaving auto range: back within the operator's limit
}

void VrefManager::setStrapCeiling(uint16_t mv, const char* state, float loadUs) {
  strapCeilingMv_ = mv < kVrefStrapSafeMv ? kVrefStrapSafeMv : (mv > kVrefAbsoluteMaxMv ? kVrefAbsoluteMaxMv : mv);
  strapState_ = state != nullptr ? state : "unverified";
  strapLoadUs_ = loadUs;
  clampRunningVref();
}

// Lowering the ceiling below the running Vref pulls it down at once.
void VrefManager::clampRunningVref() {
  const uint16_t ceiling = ceilingMv();
  if (dacOk_ && vrefMv_ > ceiling) {
    const uint16_t code = vrefMvToDacCode(ceiling);
    if (writeDac(code, false)) {
      vrefMv_ = dacCodeToVrefMv(code);
      baseCode_ = code;
    }
  }
}

void VrefManager::restoreSafeState() {
  if (dacOk_ && vrefMv_ != kVrefSafeMv) {
    if (writeDac(vrefMvToDacCode(kVrefSafeMv), false)) {
      vrefMv_ = kVrefSafeMv;
      baseCode_ = vrefMvToDacCode(kVrefSafeMv);
    }
  }
  if (pcaOk_ && calibrationOn_) {
    if (setPcaOutput(false)) {
      calibrationOn_ = false;
    }
  }
}

void VrefManager::onShutdown() {
  if (shutdownInstance != nullptr) {
    shutdownInstance->restoreSafeState();
  }
}

String VrefManager::statusJson() const {
  String out = "{";
  bool first = true;
  jsonBoolField(out, "supported", true, first);
  jsonBoolField(out, "ok", dacOk_, first);
  jsonUnsignedField(out, "mv", vrefMv_, first);
  jsonUnsignedField(out, "limit_mv", limitMv(), first);
  jsonUnsignedField(out, "limit_set_mv", limitMv_, first);
  // What Vref must stay within now: the strap ceiling in auto range, limit_mv otherwise.
  jsonUnsignedField(out, "ceiling_mv", ceilingMv(), first);
  jsonBoolField(out, "auto_range", autoRange_, first);
  String strap = "{";
  bool strapFirst = true;
  jsonUnsignedField(strap, "gpio", kStrapGpio, strapFirst);
  jsonStringField(strap, "state", strapState_, strapFirst);
  jsonUnsignedField(strap, "ceiling_mv", strapCeilingMv_, strapFirst);
  if (strapLoadUs_ >= 0.0f) {
    jsonUnsignedField(strap, "load_nS", static_cast<uint32_t>(strapLoadUs_ * 1000.0f + 0.5f), strapFirst);
  }
  strap += "}";
  jsonRawField(out, "strap", strap, first);
  jsonUnsignedField(out, "safe_mv", kVrefSafeMv, first);
  jsonUnsignedField(out, "eeprom_mv", dacCodeToVrefMv(eepromCode_), first);
  jsonBoolField(out, "eeprom_written_at_boot", eepromWritten_, first);
  jsonBoolField(out, "eeprom_ok", eepromVerified_, first);
  jsonUnsignedField(out, "boot_eeprom_mv", dacCodeToVrefMv(bootEepromCode_), first);
  jsonBoolField(out, "calibration_available", pcaOk_, first);
  jsonBoolField(out, "calibration_on", calibrationOn_, first);
  if (lastError_[0] != '\0') {
    jsonStringField(out, "last_error", lastError_, first);
  }
  out += "}";
  return out;
}

#else  // !NHOS_BOARD_HAS_DAC_VREF

bool VrefManager::readDac(Mcp4725Read&) { return false; }
bool VrefManager::writeDac(uint16_t, bool) { return false; }
bool VrefManager::setPcaOutput(bool) { return false; }
void VrefManager::begin(Storage&) {}
bool VrefManager::setVrefMv(uint32_t, const char*& error, bool) {
  error = "vref_unsupported";
  return false;
}
bool VrefManager::writeTransientMv(uint16_t) { return false; }
bool VrefManager::restoreDac() { return false; }
bool VrefManager::writeOffsetCodes(uint16_t, int, float&, int, uint16_t) { return false; }
int VrefManager::ditherSpanCodes(uint16_t, int spanCodes, uint16_t) const { return spanCodes; }
float VrefManager::codeMv(uint16_t mv) const { return static_cast<float>(mv); }
bool VrefManager::setCalibration(bool, const char*& error) {
  error = "calibration_switch_unsupported";
  return false;
}
void VrefManager::setLimitMv(uint32_t) {}
void VrefManager::setAutoRange(bool) {}
void VrefManager::setStrapCeiling(uint16_t, const char*, float) {}
void VrefManager::clampRunningVref() {}
void VrefManager::restoreSafeState() {}
void VrefManager::onShutdown() {}
String VrefManager::statusJson() const { return "{\"supported\":false}"; }

#endif

// A plain probe of every address the boards use; works on all boards so a
// freshly assembled one can be checked without extra tooling.
String VrefManager::i2cScanJson() {
  static const uint8_t kKnown[] = {0x14, 0x36, 0x3C, 0x3D, 0x41, 0x60, 0x68, 0x6A};
  static const char kHex[] = "0123456789abcdef";
  String out = "[";
  bool first = true;
  for (uint8_t address : kKnown) {
    Wire.beginTransmission(address);
    if (Wire.endTransmission(true) == 0) {
      if (!first) {
        out += ",";
      }
      first = false;
      out += "\"0x";
      out += kHex[address >> 4];
      out += kHex[address & 0x0F];
      out += "\"";
    }
  }
  out += "]";
  return out;
}

}  // namespace nhos
