#include <cassert>
#include <cstdint>
#include <iostream>

#include "VrefPolicy.h"

using namespace nhos;

namespace {

void testCodeConversion() {
  assert(vrefMvToDacCode(0) == 0);
  assert(vrefMvToDacCode(330) == 410);   // 409.6 rounds up
  assert(vrefMvToDacCode(1650) == 2048);
  assert(vrefMvToDacCode(3300) == 4095);  // clamped, 4096 does not exist
  assert(vrefMvToDacCode(65535) == 4095);
  assert(dacCodeToVrefMv(410) == 330);
  assert(dacCodeToVrefMv(2048) == 1650);
  assert(dacCodeToVrefMv(5000) == dacCodeToVrefMv(4095));
  // The safe value survives a round trip within one LSB (0.8 mV).
  for (uint16_t mv = 50; mv <= 2000; mv += 7) {
    const uint16_t back = dacCodeToVrefMv(vrefMvToDacCode(mv));
    assert((back > mv ? back - mv : mv - back) <= 1);
  }
}

void testLimitAndRequest() {
  assert(clampVrefLimitMv(0) == kVrefSafeMv);
  assert(clampVrefLimitMv(800) == 800);
  assert(clampVrefLimitMv(50000) == kVrefAbsoluteMaxMv);
  assert(kVrefMinMv == 50);  // 100 until v2.12.0-beta.7
  assert(checkVrefRequest(49, 800) == VrefRequest::BelowMinimum);
  assert(checkVrefRequest(50, 800) == VrefRequest::Ok);
  assert(checkVrefRequest(100, 800) == VrefRequest::Ok);
  assert(checkVrefRequest(800, 800) == VrefRequest::Ok);
  assert(checkVrefRequest(801, 800) == VrefRequest::AboveLimit);
  // The default ceiling keeps the GPIO45 reset strap safe, with margin: a
  // reset that skips the shutdown handler keeps the DAC register value.
  assert(kVrefDefaultLimitMv == 700);
  assert(kVrefDefaultLimitMv < kVrefStrapRiskMv);
  assert(kVrefStrapRiskMv == 800);
  // The strap ceiling while D13 is scanned or unprobed is the default limit.
  assert(kVrefStrapSafeMv == kVrefDefaultLimitMv);
  assert(kStrapGpio == 45);
  // The default limit is what a fresh board reads back from clampVrefLimitMv.
  assert(clampVrefLimitMv(kVrefDefaultLimitMv) == kVrefDefaultLimitMv);
  assert(checkVrefRequest(700, kVrefDefaultLimitMv) == VrefRequest::Ok);
  assert(checkVrefRequest(701, kVrefDefaultLimitMv) == VrefRequest::AboveLimit);
  assert(checkVrefRequest(800, kVrefDefaultLimitMv) == VrefRequest::AboveLimit);
}

void testEepromDecision() {
  // Factory 1.65 V, a corrupted word and one LSB off are all rewritten.
  assert(dacEepromNeedsWrite(2048));
  assert(dacEepromNeedsWrite(0));
  assert(dacEepromNeedsWrite(409));
  assert(dacEepromNeedsWrite(411));
  // Already the safe code: never written again.
  assert(!dacEepromNeedsWrite(vrefMvToDacCode(kVrefSafeMv)));
}

void testReadDecode() {
  // Status RDY, DAC 0x19A (410) -> bytes 0x19, 0xA0; EEPROM 0x7FF.
  const uint8_t buf[5] = {0xC0, 0x19, 0xA0, 0x07, 0xFF};
  Mcp4725Read r;
  assert(decodeMcp4725Read(buf, 5, r));
  assert(r.ready && r.por);
  assert(r.dacCode == 410);
  assert(r.eepromCode == 0x7FF);
  const uint8_t busy[5] = {0x00, 0x00, 0x00, 0x00, 0x00};
  assert(decodeMcp4725Read(busy, 5, r));
  assert(!r.ready && !r.por);
  assert(!decodeMcp4725Read(buf, 4, r));
  assert(!decodeMcp4725Read(nullptr, 5, r));
}

void testWriteEncode() {
  uint8_t out[3] = {};
  assert(encodeMcp4725Write(410, false, out) == 2);
  assert(out[0] == 0x01 && out[1] == 0x9A);          // PD = 00, D11..D8 = 1
  assert(encodeMcp4725Write(410, true, out) == 3);
  assert(out[0] == 0x60 && out[1] == 0x19 && out[2] == 0xA0);
  assert(encodeMcp4725Write(9999, false, out) == 2);
  assert(out[0] == 0x0F && out[1] == 0xFF);           // clamped to 4095
}

void testPca9536() {
  // Off must be written to the output register before IO0 becomes an output.
  assert(pca9536OutputByte(false) == 0xFE);
  assert(pca9536OutputByte(true) == 0xFF);
  assert(pca9536ConfigByte() == 0xFE);  // only IO0 is an output
  assert((pca9536OutputByte(false) & 0x01U) == 0);
}

}  // namespace

bool nearMv(uint16_t a, uint16_t b, uint16_t tol) { return (a > b ? a - b : b - a) <= tol; }

void testStrapGuard() {
  // Nothing conducts: the absolute maximum.
  assert(strapSafeVrefMv(0.0f) == kVrefAbsoluteMaxMv);
  // Saturated / unmeasurable: the always-safe ceiling.
  assert(strapSafeVrefMv(-1.0f) == kVrefStrapSafeMv);
  // Only the margin (a free D13): 600 x 11 / 1 = 6.6 V -> 2 V.
  assert(strapSafeVrefMv(kStrapLoadMarginUs) == kVrefAbsoluteMaxMv);
  // 3 uS: 600 x 13 / 3 = 2600 -> 2 V. 5 uS: 600 x 15 / 5 = 1800 mV.
  assert(strapSafeVrefMv(3.0f) == kVrefAbsoluteMaxMv);
  assert(nearMv(strapSafeVrefMv(5.0f), 1800, 1));
  // 20 uS: 600 x 30 / 20 = 900 mV. 100 uS: 660 -> the 700 mV floor.
  assert(nearMv(strapSafeVrefMv(20.0f), 900, 1));
  assert(strapSafeVrefMv(100.0f) == kVrefStrapSafeMv);
  // Whatever the load, GPIO45 stays at or below the target at the ceiling
  // (or the ceiling is the always-safe one).
  for (float g = 0.1f; g < 1000.0f; g *= 1.3f) {
    const uint16_t mv = strapSafeVrefMv(g);
    const float pin = static_cast<float>(mv) * g / (g + kStrapPulldownUs);
    assert(mv == kVrefStrapSafeMv || pin <= kStrapTargetMv + 1.0f);
    assert(pin < 825.0f || mv == kVrefStrapSafeMv);
  }

  // Probe arithmetic: one row, Rfb 20k, Vref 500 mV, +10 mV -> 1 uS (+ margin).
  float released[3] = {500.0f, 500.0f, 500.0f};
  float driven[3] = {510.0f, 500.0f, 500.0f};
  float rfb[3] = {20000.0f, 20000.0f, 0.0f};
  float g = strapLoadUs(released, driven, rfb, 3, 500.0f);
  assert(g > 1.99f && g < 2.01f);
  // A row without Rfb is ignored, even if it reads differently.
  driven[2] = 900.0f;
  g = strapLoadUs(released, driven, rfb, 3, 500.0f);
  assert(g > 1.99f && g < 2.01f);
  // Noise below zero cancels in the sum, never below the margin.
  driven[0] = 499.0f;
  driven[1] = 498.0f;
  g = strapLoadUs(released, driven, rfb, 3, 500.0f);
  assert(g > kStrapLoadMarginUs - 0.001f && g < kStrapLoadMarginUs + 0.001f);
  // A saturated row: unmeasurable.
  driven[1] = 3100.0f;
  assert(strapLoadUs(released, driven, rfb, 3, 500.0f) < 0.0f);
  assert(strapSafeVrefMv(strapLoadUs(released, driven, rfb, 3, 500.0f)) == kVrefStrapSafeMv);
  // Bad input: unmeasurable.
  assert(strapLoadUs(nullptr, driven, rfb, 3, 500.0f) < 0.0f);
  assert(strapLoadUs(released, driven, rfb, 3, 0.0f) < 0.0f);
}

int main() {
  testCodeConversion();
  testLimitAndRequest();
  testEepromDecision();
  testReadDecode();
  testWriteEncode();
  testPca9536();
  testStrapGuard();
  std::cout << "vref policy tests passed\n";
  return 0;
}
