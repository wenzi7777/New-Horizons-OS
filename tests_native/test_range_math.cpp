#include <cassert>
#include <cmath>
#include <cstdint>
#include <iostream>

#include "RangeMath.h"
#include "VrefPolicy.h"

using namespace nhos;

namespace {

bool near(float a, float b, float tol) { return std::fabs(a - b) <= tol; }

void testSeriesCorrection() {
  // A 330 ohm cell behind 25 ohm reads 1/355 ohm; taking 25 ohm off gives 1/330 back.
  const float read = 1.0e6f / 355.0f;
  assert(near(seriesCorrectedUs(read, 25.0f), 1.0e6f / 330.0f, 1e-2f));
  assert(near(seriesCorrectedUs(1.0e6f / 10025.0f, 25.0f), 100.0f, 1e-3f));
  assert(seriesCorrectedUs(read, 0.0f) == read);    // off
  assert(seriesCorrectedUs(0.0f, 25.0f) == 0.0f);   // no signal stays none
  assert(seriesCorrectedUs(-3.0f, 25.0f) == -3.0f);
  // G x Rs at or past one half (R under ~Rs): left alone, not blown up.
  assert(seriesCorrectedUs(20000.0f, 25.0f) == 20000.0f);
  assert(seriesCorrectedUs(19000.0f, 25.0f) > 19000.0f);
}

void testRfbFromCalibration() {
  // Rfb 20k at Vref 330 mV: Vout = 330 * (1 + 20k/10k) = 990 mV.
  assert(near(rfbFromCalibration(990.0f, 330.0f), 20000.0f, 1.0f));
  assert(near(rfbFromCalibration(330.0f * 1.5f, 330.0f), 5000.0f, 1.0f));  // Rfb 5k
  // Not fitted: output stays at Vref.
  assert(rfbFromCalibration(330.0f, 330.0f) == 0.0f);
  assert(rfbFromCalibration(333.0f, 330.0f) == 0.0f);  // inside the 2 % margin
  // Rfb too big for this Vref: the row saturates.
  assert(rfbFromCalibration(3100.0f, 330.0f) == 0.0f);
  assert(rfbFromCalibration(0.0f, 330.0f) == 0.0f);
  assert(rfbFromCalibration(990.0f, 0.0f) == 0.0f);
}

void testConductance() {
  // Rs = 10k at Vref 330, Rfb 20k: Vout = 330 * 3 = 990 -> 100 uS.
  assert(near(conductanceUs(990.0f, 330.0f, 20000.0f), 100.0f, 0.01f));
  // The same cell at another Vref and Rfb is the same conductance.
  assert(near(conductanceUs(165.0f * (1.0f + 5000.0f / 10000.0f), 165.0f, 5000.0f), 100.0f, 0.01f));
  assert(near(conductanceUs(700.0f * (1.0f + 47000.0f / 10000.0f), 700.0f, 47000.0f), 100.0f, 0.02f));
  // Rs = 1M: 1 uS.
  assert(near(conductanceUs(330.0f * (1.0f + 20000.0f / 1.0e6f), 330.0f, 20000.0f), 1.0f, 0.001f));
  // No signal, below baseline, unknown Rfb, no Vref: 0.
  assert(conductanceUs(330.0f, 330.0f, 20000.0f) == 0.0f);
  assert(conductanceUs(300.0f, 330.0f, 20000.0f) == 0.0f);
  assert(conductanceUs(990.0f, 330.0f, 0.0f) == 0.0f);
  assert(conductanceUs(990.0f, 0.0f, 20000.0f) == 0.0f);
}

void testLeak() {
  // Column 13 shorted (Rs13 -> 0): leak = Vref * Rfb / 100k = 0.2 Vref for 20k.
  // A reading of Vref * (1 + 20k / 1) is far past the rail, so use a large V13.
  assert(near(leakMv(330.0f * (1.0f + 20000.0f / 10.0f), 330.0f, 20000.0f), 66.0f, 0.5f));
  // Rs13 = 100k, Rfb 20k, Vref 330: V13 = 330 * 1.2 = 396; leak = 330*20k/200k = 33.
  assert(near(leakMv(396.0f, 330.0f, 20000.0f), 33.0f, 0.2f));
  // Open sensor on column 13: no leak. Unknown Rfb: none.
  assert(leakMv(330.0f, 330.0f, 20000.0f) == 0.0f);
  assert(leakMv(396.0f, 330.0f, 0.0f) == 0.0f);
  // The correction removes the leak from a real reading.
  const float vref = 330.0f, rfb = 20000.0f;
  const float rsActive = 10000.0f, rs13 = 100000.0f;
  const float trueV = vref * (1.0f + rfb / rsActive);                       // 990
  const float measured = trueV + vref * rfb / (rs13 + kLeakResistorOhm);    // + leak
  const float v13 = vref * (1.0f + rfb / rs13);
  assert(near(measured - leakMv(v13, vref, rfb), trueV, 0.5f));
}

void testFit() {
  // The measured board (ADC1): off = 1.002*V - 9.96, on = 3.0102*V + 7.62 for a
  // 20k Rfb. The single-point value at 330 mV was 2.5 % high; the fit is not.
  const float gOff = 1.002f, eOff = -9.96f, gOn = 3.0102f, eOn = 7.62f;
  const float v[5] = {200.0f, 350.0f, 500.0f, 650.0f, 800.0f};
  float off[5], on[5];
  for (int i = 0; i < 5; ++i) {
    off[i] = gOff * v[i] + eOff;
    on[i] = gOn * v[i] + eOn;
  }
  float offset = 0.0f;
  assert(near(rfbFromPoints(v, off, on, 5, &offset), 20042.0f, 40.0f));
  assert(near(offset, -9.96f + 0.002f * 500.0f, 0.5f));
  assert(rfbFromCalibration(gOn * 330 + eOn, gOff * 330 + eOff) > 20400.0f);
  // Scatter of a few mV on the ends does not move it much (the reason for five points).
  float noisyOff[5], noisyOn[5];
  const float jitter[5] = {4.0f, -3.0f, 2.0f, -5.0f, 6.0f};
  for (int i = 0; i < 5; ++i) {
    noisyOff[i] = off[i] + jitter[i];
    noisyOn[i] = on[i] - jitter[i] * 1.5f;
  }
  const float noisy = rfbFromPoints(v, noisyOff, noisyOn, 5, nullptr);
  assert(near(noisy, 20000.0f, 600.0f));
  // Ideal ADC: exact.
  const float ideal[3] = {100.0f, 300.0f, 500.0f};
  const float idealOn[3] = {300.0f, 900.0f, 1500.0f};
  assert(near(rfbFromPoints(ideal, ideal, idealOn, 3, nullptr), 20000.0f, 1.0f));
  // Unusable: too few, too close, a clipped point, no gain.
  assert(rfbFromPoints(ideal, ideal, idealOn, 1, nullptr) == 0.0f);
  const float close[2] = {300.0f, 340.0f};
  const float closeOn[2] = {900.0f, 1020.0f};
  assert(rfbFromPoints(close, close, closeOn, 2, nullptr) == 0.0f);
  const float railOn[3] = {300.0f, 900.0f, 3100.0f};
  assert(rfbFromPoints(ideal, ideal, railOn, 3, nullptr) == 0.0f);
  assert(rfbFromPoints(ideal, ideal, ideal, 3, nullptr) == 0.0f);
}

void testOffsets() {
  // A row whose idle reading sits 9 mV above Vref: that is where "no signal" is.
  assert(conductanceUs(339.0f, 330.0f, 20000.0f, 9.0f) == 0.0f);
  assert(near(conductanceUs(339.0f + 660.0f, 330.0f, 20000.0f, 9.0f), 100.0f, 0.01f));
  assert(leakMv(339.0f, 330.0f, 20000.0f, kLeakResistorOhm, 9.0f) == 0.0f);
}

void testSaturation() {
  assert(!isSaturatedMv(2999.0f));
  assert(isSaturatedMv(3000.0f));
  assert(isSaturatedMv(4983.0f));
}

AutoRangeInput autoIn(float vref, size_t sat, uint32_t quiet, float peak, uint32_t window) {
  AutoRangeInput in;
  in.currentVrefMv = vref;
  in.saturatedRows = sat;
  in.quietMs = quiet;
  in.windowPeakMv = peak;
  in.windowMs = window;
  in.floorMv = 100.0f;
  in.ceilingMv = 700.0f;
  in.framesAtVref = 1;
  return in;
}

void testAutoRange() {
  // A clipped row drops Vref straight to the floor (how far past the rail is unknown).
  assert(near(autoRangeNextVrefMv(autoIn(330.0f, 3, 0, 3100.0f, 9000)), 100.0f, 0.01f));
  assert(near(autoRangeNextVrefMv(autoIn(700.0f, 1, 0, 3100.0f, 9000)), 100.0f, 0.01f));
  assert(near(autoRangeNextVrefMv(autoIn(100.0f, 1, 0, 3100.0f, 9000)), 100.0f, 0.01f));
  // Nothing moves before a frame has been read at this Vref (its mask is the old one's).
  AutoRangeInput stale = autoIn(330.0f, 3, 0, 3100.0f, 9000);
  stale.framesAtVref = 0;
  assert(near(autoRangeNextVrefMv(stale), 330.0f, 0.01f));
  // Nothing pressed (peak = baseline): it climbs, at most x1.25 a step, to the ceiling.
  assert(near(autoRangeNextVrefMv(autoIn(330.0f, 0, 9000, 340.0f, 9000)), 412.5f, 0.01f));
  assert(near(autoRangeNextVrefMv(autoIn(600.0f, 0, 9000, 610.0f, 9000)), 700.0f, 0.01f));
  assert(near(autoRangeNextVrefMv(autoIn(700.0f, 0, 9000, 710.0f, 9000)), 700.0f, 0.01f));
  // The predicted Vref puts the peak at the target: 330 * 2000 / 1800 = 366.7.
  assert(near(autoRangeNextVrefMv(autoIn(330.0f, 0, 9000, 1800.0f, 9000)), 366.67f, 0.05f));
  // Between the target and the rail: held (hysteresis), never lowered without a clip.
  assert(near(autoRangeNextVrefMv(autoIn(330.0f, 0, 9000, 1990.0f, 9000)), 330.0f, 0.01f));
  assert(near(autoRangeNextVrefMv(autoIn(330.0f, 0, 9000, 2900.0f, 9000)), 330.0f, 0.01f));
  // It waits until both the quiet time and the window at this Vref are long enough.
  assert(near(autoRangeNextVrefMv(autoIn(330.0f, 0, kAutoRangeRaiseHoldMs - 1, 340.0f, 9000)), 330.0f, 0.01f));
  assert(near(autoRangeNextVrefMv(autoIn(330.0f, 0, 9000, 340.0f, kAutoRangeRaiseHoldMs - 1)), 330.0f, 0.01f));
  assert(near(autoRangeNextVrefMv(autoIn(330.0f, 0, 9000, 0.0f, 9000)), 330.0f, 0.01f));  // no peak yet
  // A lowered limit pulls it down to the ceiling.
  assert(near(autoRangeNextVrefMv(autoIn(740.0f, 0, 0, 900.0f, 0)), 700.0f, 0.01f));
  // The ceiling: the GPIO45 strap ceiling (the operator's limit is not part of it, v2.9).
  assert(near(autoRangeCeilingMv(700.0f, 100.0f, 0.0f), 700.0f, 0.01f));
  // No table: the fixed ceiling.
  assert(near(autoRangeCeilingMv(2000.0f, 100.0f, 0.0f), kAutoRangeMaxVrefMv, 0.01f));
  assert(near(autoRangeCeilingMv(50.0f, 100.0f, 0.0f), 100.0f, 0.01f));
  // A table: never above its top point (no extrapolated conductance)...
  assert(near(autoRangeCeilingMv(2000.0f, 100.0f, 700.0f), 700.0f, 0.01f));
  assert(near(autoRangeCeilingMv(2000.0f, 100.0f, 877.0f), 877.0f, 0.01f));
  // ...nor above the strap ceiling.
  assert(near(autoRangeCeilingMv(700.0f, 100.0f, 877.0f), 700.0f, 0.01f));
  // D13 free and a table up to 2 V: the whole range.
  assert(near(autoRangeCeilingMv(2000.0f, 100.0f, 2000.0f), 2000.0f, 0.01f));
  assert(near(autoRangeCeilingMv(1240.0f, 100.0f, 2000.0f), 1240.0f, 0.01f));
}

AutoRangeInput settleIn(float vref, size_t sat, float peak) {
  AutoRangeInput in = autoIn(vref, sat, 0, peak, 20);  // just dropped: no quiet time, short window
  in.settling = true;
  return in;
}

void testAutoRangeSettle() {
  // The bench run of 2026-12-02: at 10 kPa the peak sat at 2990 mV with Vref
  // 229. At the floor it reads 100/229 of that; one jump puts it at the target.
  const float peakAtFloor = 2990.0f * 100.0f / 229.0f;  // ~1306 mV
  const float next = autoRangeNextVrefMv(settleIn(100.0f, 0, peakAtFloor));
  assert(near(next, 229.0f * kAutoRangeSettleTargetMv / 2990.0f, 0.05f));  // ~122.5 mV
  // Uncapped (> x1.25) and no waiting for the quiet time or the window.
  const float big = autoRangeNextVrefMv(settleIn(100.0f, 0, 400.0f));  // light press: x4
  assert(near(big, 400.0f, 0.01f));
  assert(big > 100.0f * kAutoRangeMaxRaiseFactor);
  // Never above the ceiling.
  assert(near(autoRangeNextVrefMv(settleIn(100.0f, 0, 150.0f)), 700.0f, 0.01f));
  // Even at the floor the peak is above the target: stay.
  assert(near(autoRangeNextVrefMv(settleIn(100.0f, 0, 2500.0f)), 100.0f, 0.01f));
  // Still clipping at the floor: stay at the floor.
  assert(near(autoRangeNextVrefMv(settleIn(100.0f, 2, 3100.0f)), 100.0f, 0.01f));
  // No peak measured yet: stay.
  assert(near(autoRangeNextVrefMv(settleIn(100.0f, 0, 0.0f)), 100.0f, 0.01f));
  // Not settling, the same reading only climbs the slow way (it waits first).
  assert(near(autoRangeNextVrefMv(autoIn(100.0f, 0, 0, 400.0f, 20)), 100.0f, 0.01f));
  // Linearity: after the jump the peak lands on the target, whatever the Vref.
  for (float want = 120.0f; want <= 700.0f; want += 40.0f) {
    const float atFloor = 1600.0f * 100.0f / want;  // the reading at the floor of a cell whose
    const float v = autoRangeNextVrefMv(settleIn(100.0f, 0, atFloor));  // peak is 1600 at `want`
    assert(near(v, want, 0.05f));
  }
}

void testRangeTlv() {
  uint8_t buf[16] = {0};
  assert(encodeRangeTlv(true, true, 412, 0x00002005u, buf, sizeof(buf)) == 10);
  const uint8_t want[10] = {kPacketExtRange, 8, kRangeUnitUs, kRangeFlagAuto, 0x9C, 0x01, 0x05, 0x20, 0x00, 0x00};
  for (int i = 0; i < 10; ++i) assert(buf[i] == want[i]);
  assert(encodeRangeTlv(false, false, 330, 0, buf, sizeof(buf)) == 10);
  assert(buf[2] == kRangeUnitMv && buf[3] == 0 && buf[4] == 0x4A && buf[5] == 0x01);
  assert(encodeRangeTlv(false, false, 330, 0, buf, 9) == 0);
}

}  // namespace

void testReadingMean() {
  // Failed ADC2 reads are skipped, not averaged in as 0 mV.
  ReadingMean m;
  m.add(true, 330.0f);
  m.add(false, 0.0f);
  m.add(true, 334.0f);
  m.add(false, 0.0f);
  float out = -1.0f;
  assert(m.mean(out));
  assert(near(out, 332.0f, 0.001f));
  assert(m.good == 2 && m.failed == 2);
  // Every read failed: no value, reported as a failure.
  ReadingMean none;
  for (int i = 0; i < 24; ++i) none.add(false, 0.0f);
  out = 123.0f;
  assert(!none.mean(out));
  assert(out == 123.0f);
  // Nothing added at all is a failure too.
  ReadingMean empty;
  assert(!empty.mean(out));
}

void testAutoRangeStaleFrames() {
  // No frame yet: never act on the (empty) mask.
  assert(!autoRangeFrameFresh(false, 0));
  // Frames coming at 1..1000 fps are fresh.
  assert(autoRangeFrameFresh(true, 0));
  assert(autoRangeFrameFresh(true, 1000));
  assert(autoRangeFrameFresh(true, kAutoRangeFrameStaleMs));
  // Scan stopped: a stale saturation mask must not keep lowering Vref.
  assert(!autoRangeFrameFresh(true, kAutoRangeFrameStaleMs + 1));
  assert(!autoRangeFrameFresh(true, 60000));
  assert(kAutoRangeFrameStaleMs >= 1000 && kAutoRangeFrameStaleMs <= 2000);
}

void testCalTableTop() {
  // As high as the strap ceiling allows, 2 V at most; the largest Rfb no longer matters.
  assert(near(calTableTopMv(static_cast<float>(kVrefStrapSafeMv)), 700.0f, 0.01f));
  assert(near(calTableTopMv(1240.0f), 1240.0f, 0.01f));
  assert(near(calTableTopMv(2000.0f), 2000.0f, 0.01f));
  assert(near(calTableTopMv(2500.0f), kCalTableMaxTopMv, 0.01f));
}

// A 19.7k row: C = 2.97 x Vref + 4 mV, read up to the rail, filled in above it.
void testExtrapolateCalOn() {
  const float pts[] = {100, 125, 150, 200, 250, 330, 450, 550, 700, 1000, 1400, 2000};
  const size_t n = sizeof(pts) / sizeof(pts[0]);
  float off[n], on[n], truth[n];
  for (size_t i = 0; i < n; ++i) {
    off[i] = pts[i] + 3.0f;
    truth[i] = pts[i] * 2.97f + 4.0f;
    on[i] = truth[i] >= kCalOnLinearMaxMv ? 3100.0f : truth[i];  // the rail
  }
  uint16_t mask = 0;
  assert(extrapolateCalOn(pts, on, n, mask));
  // 1000 mV reads 2974 (past 2600): 1000, 1400 and 2000 are filled in.
  assert(mask == ((1u << 9) | (1u << 10) | (1u << 11)));
  for (size_t i = 0; i < n; ++i) {
    assert(near(on[i], truth[i], 0.05f));
  }
  // Conductance from the filled-in table, at and between the new points, within 0.5 %.
  for (float v : {1000.0f, 1400.0f, 1700.0f, 2000.0f}) {
    const float g = 2.0f;  // 2 uS = 500k
    const float vout = v + 3.0f + v * 19700.0f * g * 1e-6f;
    const float got = conductanceFromTableUs(vout, v, pts, off, on, n);
    assert(std::fabs(got - g) / g < 0.005f);
  }
  // Nothing past the rail: unchanged, empty mask.
  float flat[n];
  for (size_t i = 0; i < n; ++i) flat[i] = pts[i] * 1.2f;
  assert(extrapolateCalOn(pts, flat, n, mask) && mask == 0 && near(flat[11], 2400.0f, 0.01f));
  // Fewer than three readings off the rail: cannot.
  float few[n];
  for (size_t i = 0; i < n; ++i) few[i] = i < 2 ? pts[i] * 10.0f : 3100.0f;
  assert(!extrapolateCalOn(pts, few, n, mask) && mask == 0);
  // A rail reading below a good one is not the rail: cannot.
  float odd[n];
  for (size_t i = 0; i < n; ++i) odd[i] = pts[i] * 1.2f;
  odd[3] = 3100.0f;
  assert(!extrapolateCalOn(pts, odd, n, mask));
  // The ADC linearisation leaves extrapolated C points out of its fit.
  float p[kAdcLinParams];
  float onA[n];
  for (size_t i = 0; i < n; ++i) onA[i] = truth[i] >= kCalOnLinearMaxMv ? 3100.0f : truth[i];
  assert(extrapolateCalOn(pts, onA, n, mask));
  assert(adcLinFromTable(pts, off, onA, n, p, mask));
  for (size_t j = 0; j < kAdcLinParams; ++j) {
    assert(std::fabs(p[j]) < 0.5f);  // straight lines: no ripple to correct
  }
}

void testAutoRangePeakWindow() {
  AutoRangePeakWindow w;
  w.reset(0);
  w.add(2900.0f, 100);  // heavy press right after Vref moved
  assert(near(w.peakMv(), 2900.0f, 0.01f));
  // Load gone: the press stays in view for 5-10 s, then drops out.
  for (uint32_t t = 200; t < kAutoRangeRaiseHoldMs; t += 100) {
    w.add(250.0f, t);
  }
  assert(near(w.peakMv(), 2900.0f, 0.01f));  // same bucket as the press
  for (uint32_t t = kAutoRangeRaiseHoldMs; t < 2 * kAutoRangeRaiseHoldMs; t += 100) {
    w.add(250.0f, t);
  }
  assert(near(w.peakMv(), 2900.0f, 0.01f));  // previous bucket still holds the press
  for (uint32_t t = 2 * kAutoRangeRaiseHoldMs; t < 2 * kAutoRangeRaiseHoldMs + 1000; t += 100) {
    w.add(250.0f, t);
  }
  assert(near(w.peakMv(), 250.0f, 0.01f));   // the press is gone after at most 10 s
  // With the rolled peak, auto range climbs again (before the fix it held at
  // 183 mV forever: the bench run of 2026-12-02).
  const float next = autoRangeNextVrefMv(autoIn(183.0f, 0, 20000, w.peakMv(), 20000));
  assert(near(next, 183.0f * kAutoRangeMaxRaiseFactor, 0.01f));
  // A gap of more than two buckets forgets everything older.
  w.add(1000.0f, 20000);
  w.add(100.0f, 20000 + 2 * kAutoRangeRaiseHoldMs + 1);
  assert(near(w.peakMv(), 100.0f, 0.01f));
  // reset() (Vref moved) clears both buckets.
  w.add(3000.0f, 40000);
  w.reset(40001);
  assert(w.peakMv() == 0.0f);
  // millis() wrap-around: unsigned age still rolls.
  w.reset(0xFFFFF000u);
  w.add(2000.0f, 0xFFFFF100u);
  w.add(300.0f, 0xFFFFF000u + kAutoRangeRaiseHoldMs);        // wrapped past 0
  w.add(300.0f, 0xFFFFF000u + 2 * kAutoRangeRaiseHoldMs);
  assert(near(w.peakMv(), 300.0f, 0.01f));
}

void testCalTable() {
  // Ideal front end: B = V, C = 3V (Rfb 20k): G = (Vout - V) / 2V x 100 uS.
  const float pts[3] = {100.0f, 300.0f, 700.0f};
  const float off[3] = {100.0f, 300.0f, 700.0f};
  const float on[3] = {300.0f, 900.0f, 2100.0f};
  assert(near(conductanceFromTableUs(900.0f, 300.0f, pts, off, on, 3), 100.0f, 0.01f));  // on a point
  assert(near(conductanceFromTableUs(400.0f, 200.0f, pts, off, on, 3), 50.0f, 0.01f));   // between
  assert(near(conductanceFromTableUs(2400.0f, 800.0f, pts, off, on, 3), 100.0f, 0.01f)); // past the top
  assert(near(conductanceFromTableUs(240.0f, 80.0f, pts, off, on, 3), 100.0f, 0.01f));   // below the bottom
  assert(conductanceFromTableUs(300.0f, 300.0f, pts, off, on, 3) == 0.0f);  // at B: no signal
  assert(conductanceFromTableUs(250.0f, 300.0f, pts, off, on, 3) == 0.0f);  // below B
  float b = 0.0f, c = 0.0f;
  assert(calTableAt(200.0f, pts, off, on, 3, b, c) && near(b, 200.0f, 0.01f) && near(c, 600.0f, 0.01f));
  // One point: used as it is. None, or no span (no Rfb on the row): nothing.
  assert(near(conductanceFromTableUs(900.0f, 300.0f, pts + 1, off + 1, on + 1, 1), 100.0f, 0.01f));
  assert(conductanceFromTableUs(900.0f, 300.0f, pts, off, on, 0) == 0.0f);
  assert(conductanceFromTableUs(900.0f, 300.0f, pts, off, off, 3) == 0.0f);
  assert(conductanceFromTableUs(900.0f, 300.0f, nullptr, off, on, 3) == 0.0f);

  // Measured, A6DC row 2 (Rfb 19.8k, 2026-12-04): B / C from the calibration
  // network, and a precision resistor's reading at each Vref. The old single-
  // offset formula read 197k 40 % low at 100 mV and 11 % low at 150 mV.
  const float v[7] = {100, 150, 250, 330, 450, 550, 700};
  const float mb[7] = {88.0f, 138.3f, 241.4f, 323.9f, 446.0f, 541.5f, 689.2f};
  const float mc[7] = {291.8f, 442.0f, 732.3f, 966.2f, 1329.8f, 1630.7f, 2081.2f};
  struct Cell { float ohm; float vout[7]; };
  const Cell cells[3] = {
      {22078.0f, {179.5f, 274.2f, 465.4f, 614.9f, 835.4f, 1024.1f, 1309.5f}},
      {98470.0f, {106.9f, 170.8f, 292.8f, 389.6f, 532.4f, 651.5f, 823.9f}},
      {196950.0f, {96.3f, 154.2f, 266.2f, 355.3f, 488.0f, 596.0f, 756.9f}},
  };
  for (const Cell& cell : cells) {
    const float want = 1.0e6f / cell.ohm;
    for (size_t i = 1; i < 7; ++i) {  // from 150 mV up (auto range's soft floor)
      const float g = conductanceFromTableUs(cell.vout[i], v[i], v, mb, mc, 7);
      assert(std::fabs(g / want - 1.0f) <= 0.07f);
    }
  }
}

void testLeakFromTable() {
  // Ideal table, Rfb 20k: B = V, C = 3V. Column 13 at 50 kOhm (20 uS) reads
  // V + 0.4 V at 1 V... use 330 mV: signal 132 mV; in series with 100k -> 150k.
  const float pts[2] = {100.0f, 700.0f};
  const float off[2] = {100.0f, 700.0f};
  const float on[2] = {300.0f, 2100.0f};
  const float want = 330.0f * 20000.0f / 150000.0f;  // Vref Rfb / (Rs13 + 100k)
  assert(near(leakFromTableMv(330.0f + 132.0f, 330.0f, pts, off, on, 2), want, 0.05f));
  assert(near(leakMv(330.0f + 132.0f, 330.0f, 20000.0f), want, 0.05f));  // agrees with the old one
  // Column 13 idle, reading at B or within the deadband: nothing.
  assert(leakFromTableMv(330.0f, 330.0f, pts, off, on, 2) == 0.0f);
  assert(leakFromTableMv(330.9f, 330.0f, pts, off, on, 2) == 0.0f);
  // A6DC row 2 at 450 mV: idle reads 445.7 mV, 4.2 mV above Vref + the mean
  // offset (-8.5). The old formula subtracts ~4 mV; the table one nothing.
  const float v[2] = {330.0f, 450.0f};
  const float mb[2] = {323.5f, 445.7f};
  const float mc[2] = {965.8f, 1328.8f};
  assert(leakMv(445.7f, 450.0f, 19700.0f, kLeakResistorOhm, -8.5f) > 3.0f);
  assert(leakFromTableMv(445.7f, 450.0f, v, mb, mc, 2) == 0.0f);
}

void testAutoRangeSoftFloor() {
  // A clip drops to the soft floor first, and to the floor only from there.
  AutoRangeInput in = autoIn(330.0f, 2, 0, 3100.0f, 9000);
  in.softFloorMv = kAutoRangeSoftFloorMv;
  assert(near(autoRangeNextVrefMv(in), 150.0f, 0.01f));
  in.currentVrefMv = 700.0f;
  assert(near(autoRangeNextVrefMv(in), 150.0f, 0.01f));
  in.currentVrefMv = 150.0f;  // still clipping at the soft floor
  assert(near(autoRangeNextVrefMv(in), 100.0f, 0.01f));
  in.currentVrefMv = 130.0f;  // settled between the two
  assert(near(autoRangeNextVrefMv(in), 100.0f, 0.01f));
  in.currentVrefMv = 100.0f;
  assert(near(autoRangeNextVrefMv(in), 100.0f, 0.01f));
  // Without a soft floor (0, or below the floor): straight to the floor, as before.
  in.currentVrefMv = 330.0f;
  in.softFloorMv = 50.0f;
  assert(near(autoRangeNextVrefMv(in), 100.0f, 0.01f));
}

// The ADC's mV reading: the true voltage plus a ripple through the knots.
static float rippleMv(float trueMv, const float* ripple) {
  return adcLinearMv(trueMv, ripple) - trueMv;
}

void testAdcLin() {
  float p[kAdcLinParams];
  // The identity outside the knots and with no correction.
  const float zero[kAdcLinParams] = {};
  assert(adcLinearMv(50.0f, zero) == 50.0f && adcLinearMv(1000.0f, zero) == 1000.0f);
  const float ripple[kAdcLinParams] = {-5.0f, -1.0f, 9.0f, 2.0f};
  assert(adcLinearMv(60.0f, ripple) == 60.0f);
  assert(adcLinearMv(2500.0f, ripple) == 2500.0f);
  assert(near(adcLinearMv(970.0f, ripple), 979.0f, 1e-3f));          // on a knot
  assert(near(adcLinearMv(190.0f, ripple), 190.0f - 2.5f, 1e-3f));   // halfway 80 -> 300
  assert(near(adcLinearMv(1865.0f, ripple), 1865.0f + 1.0f, 1e-3f)); // halfway 1630 -> 2100

  // Synthetic board: linear DAC and op-amp (B = 0.99 V - 1, C = 2.98 V + 2,
  // Rfb ~ 19.8k), read through an ADC with the ripple above. The fit must
  // undo the ripple, and with it the conductance error of a 4.7k cell.
  const float v[9] = {100, 125, 150, 200, 250, 330, 450, 550, 700};
  float bt[9], ct[9], b[9], c[9];
  for (int i = 0; i < 9; ++i) {
    bt[i] = 0.99f * v[i] - 1.0f;
    ct[i] = 2.98f * v[i] + 2.0f;
    b[i] = bt[i] + rippleMv(bt[i], ripple);
    c[i] = ct[i] + rippleMv(ct[i], ripple);
  }
  assert(adcLinFromTable(v, b, c, 9, p));
  float bl[9], cl[9];
  for (int i = 0; i < 9; ++i) {
    bl[i] = adcLinearMv(b[i], p);
    cl[i] = adcLinearMv(c[i], p);
  }
  float worstRaw = 0.0f, worstLin = 0.0f;
  const float g0 = 1.0e6f / 4700.0f;
  for (int i = 2; i < 9; ++i) {
    const float voutTrue = bt[i] + (ct[i] - bt[i]) * (10000.0f / 4700.0f);
    if (voutTrue >= 2100.0f) {
      continue;  // beyond the knots nothing is corrected
    }
    const float vout = voutTrue + rippleMv(voutTrue, ripple);
    const float eRaw = std::fabs(conductanceFromTableUs(vout, v[i], v, b, c, 9) / g0 - 1.0f);
    const float eLin = std::fabs(conductanceFromTableUs(adcLinearMv(vout, p), v[i], v, bl, cl, 9) / g0 - 1.0f);
    worstRaw = eRaw > worstRaw ? eRaw : worstRaw;
    worstLin = eLin > worstLin ? eLin : worstLin;
  }
  assert(worstRaw > 0.01f);   // the ripple costs over 1 %
  assert(worstLin < 0.002f);  // and the fit takes it back under 0.2 %

  // A6DC row 2 as measured (2026-12-04): the same curve as the offline fit
  // (tactile-shear-experiment/recordings/paper_autorange/adc_lin.py).
  const float ab[9] = {88.9f, 113.77f, 138.92f, 189.73f, 241.77f, 323.92f, 445.96f, 541.02f, 689.0f};
  const float ac[9] = {292.08f, 365.87f, 442.44f, 585.21f, 732.29f, 966.04f, 1329.13f, 1629.98f, 2080.75f};
  const float want[kAdcLinParams] = {-5.555f, -1.303f, 8.749f, 1.964f};
  assert(adcLinFromTable(v, ab, ac, 9, p));
  for (size_t j = 0; j < kAdcLinParams; ++j) {
    assert(near(p[j], want[j], 0.05f));
  }

  // Too few points, no table, or a bend no ADC has: no correction.
  assert(!adcLinFromTable(v, ab, ac, 4, p) && p[0] == 0.0f);
  assert(!adcLinFromTable(nullptr, ab, ac, 9, p));
  float bent[9];
  for (int i = 0; i < 9; ++i) {
    bent[i] = ac[i] + (i == 5 ? 200.0f : 0.0f);
  }
  assert(!adcLinFromTable(v, ab, bent, 9, p));
  for (size_t j = 0; j < kAdcLinParams; ++j) {
    assert(p[j] == 0.0f);
  }
  // A saturated reading is left out, not fitted.
  float sat[9];
  for (int i = 0; i < 9; ++i) {
    sat[i] = i == 8 ? 3150.0f : ac[i];
  }
  assert(adcLinFromTable(v, ab, sat, 9, p));
}

void testLiveB() {
  // Table: B = Vref - 10, C = B + 200 at 330, 700, 2000 mV.
  const float pts[3] = {330.0f, 700.0f, 2000.0f};
  const float off[3] = {320.0f, 690.0f, 1990.0f};
  const float on[3] = {520.0f, 890.0f, 2190.0f};
  // A cell 4 mV above B at 2000 mV: 4/200 x 100 uS = 2 uS. With B drifted +3 mV it is 1/200 -> 0.5 uS.
  assert(near(conductanceFromTableUs(1994.0f, 2000.0f, pts, off, on, 3), 2.0f, 1e-4f));
  assert(near(conductanceFromTableUs(1994.0f, 2000.0f, pts, off, on, 3, 3.0f), 0.5f, 1e-4f));
  // Below the shifted B: 0, never negative.
  assert(conductanceFromTableUs(1992.0f, 2000.0f, pts, off, on, 3, 3.0f) == 0.0f);
  // Leak against the shifted B too.
  assert(leakFromTableMv(1993.5f, 2000.0f, pts, off, on, 3, kLeakResistorOhm, 3.0f) == 0.0f);  // inside the deadband

  LiveBShift lb;
  lb.reset();
  bool known = true;
  assert(lb.at(2000.0f, pts, 3, &known) == 0.0f && !known);
  // Off-grid Vref: not kept.
  assert(!lb.update(1500.0f, 1500.0f, pts, off, 3));
  // Plain mean over the first frames.
  assert(lb.update(1992.0f, 2000.0f, pts, off, 3));   // +2
  assert(lb.update(1994.0f, 2001.0f, pts, off, 3));   // +4, within the gear tolerance
  assert(near(lb.at(2000.0f, pts, 3, &known), 3.0f, 1e-5f) && known);
  // Another gear stays unknown; between a known and an unknown point: 0.
  assert(lb.at(700.0f, pts, 3, &known) == 0.0f && !known);
  assert(lb.at(1500.0f, pts, 3, &known) == 0.0f && !known);
  // Both neighbours known: interpolated.
  lb.update(691.0f, 700.0f, pts, off, 3);  // +1
  assert(near(lb.at(1350.0f, pts, 3, &known), 2.0f, 1e-4f) && known);
  // After the window the mean is exponential: a step of +10 mV moves it by 1/32 per frame.
  for (int i = 0; i < 200; ++i) lb.update(1993.0f, 2000.0f, pts, off, 3);  // +3
  assert(near(lb.at(2000.0f, pts, 3), 3.0f, 1e-3f));
  lb.update(2003.0f, 2000.0f, pts, off, 3);  // +13
  assert(near(lb.at(2000.0f, pts, 3), 3.0f + 10.0f / kLiveBWindow, 1e-3f));
  // Noise of +-2 mV around +1 averages out.
  lb.reset();
  for (int i = 0; i < 400; ++i) lb.update(1991.0f + ((i & 1) ? 2.0f : -2.0f), 2000.0f, pts, off, 3);
  assert(near(lb.at(2000.0f, pts, 3), 1.0f, 0.1f));
}

void testAdaptiveReadout() {
  // Dither: a triangle 0 -> +32 -> -32 -> 0, one code a step, period 128, mean 0.
  assert(kDitherAmplitudeCodes == 32);
  int sum = 0;
  for (uint32_t i = 0; i < 128; ++i) {
    const int o = ditherOffsetCodes(i);
    const int next = ditherOffsetCodes(i + 1);
    assert(o >= -kDitherAmplitudeCodes && o <= kDitherAmplitudeCodes);
    assert(next - o == 1 || o - next == 1);
    sum += o;
  }
  assert(sum == 0);
  assert(ditherOffsetCodes(0) == 0 && ditherOffsetCodes(32) == 32 && ditherOffsetCodes(96) == -32);
  assert(ditherOffsetCodes(128) == 0 && ditherOffsetCodes(129) == 1);
  assert(ditherOffsetCodes(30, 10) == -10 && ditherOffsetCodes(40, 10) == 0);
  assert(ditherOffsetCodes(5, 0) == 0);

  // De-dithered: as if read at the base Vref.
  assert(near(deditherMv(2016.0f, 1000.0f, 1008.0f), 2000.0f, 1e-3f));
  assert(deditherMv(5.0f, 1000.0f, 0.0f) == 5.0f);

  // Local slope: divided by k below 4 mV, blended to the dither's amplitude
  // (25.8 mV), untouched above: k is only known over the span the dither moves B.
  assert(near(kSlopeBlendHiMv, 25.78f, 1e-2f));
  assert(near(localSlopeSignalMv(3.0f, 1.25f), 2.4f, 1e-5f));
  {
    const float a = 15.0f, w = (kSlopeBlendHiMv - a) / (kSlopeBlendHiMv - kSlopeBlendLoMv);
    assert(near(localSlopeSignalMv(a, 1.25f), w * a / 1.25f + (1.0f - w) * a, 1e-4f));
  }
  assert(localSlopeSignalMv(30.0f, 1.25f) == 30.0f);
  assert(localSlopeSignalMv(60.0f, 1.25f) == 60.0f);  // beta.4 divided this one by k (w 0.08)
  assert(near(localSlopeSignalMv(-3.0f, 1.25f), -2.4f, 1e-5f));
  assert(localSlopeSignalMv(3.0f, 2.0f) == 3.0f);  // an implausible k is not used
  // A smaller span near the Vref floor (ditherWindow): k only below its amplitude.
  assert(localSlopeSignalMv(10.0f, 1.25f, 8.0f) == 10.0f);
  assert(near(localSlopeSignalMv(3.0f, 1.25f, 8.0f), 2.4f, 1e-5f));
  assert(localSlopeSignalMv(3.0f, 1.25f, 0.0f) == 3.0f);  // no dither at all: no k

  // ditherWindow: DAC codes, 1 code ~0.8 mV; floor 50 mV ~62, ceiling 2000 mV ~2482.
  {
    int base = 1000;  // the middle: untouched
    assert(ditherWindow(base, 62, 2482, 32) == 32 && base == 1000);
    base = 2482;  // at the ceiling: the whole span moves down (beta.5)
    assert(ditherWindow(base, 62, 2482, 32) == 32 && base == 2450);
    base = 62;  // at the floor: no dither, the base stays (beta.7)
    assert(ditherWindow(base, 62, 2482, 32) == 0 && base == 62);
    base = 124;  // 100 mV over a 50 mV floor: 62 codes of room, the whole span
    assert(ditherWindow(base, 62, 2482, 32) == 32 && base == 124);
    base = 80;  // 18 codes above the floor: shrunk to 18, never above the base + 18
    assert(ditherWindow(base, 62, 2482, 32) == 18 && base == 80);
    base = 100;  // no room for the span at all: left alone, the caller clamps
    assert(ditherWindow(base, 90, 120, 32) == 32 && base == 100);
    assert(ditherWindow(base, 62, 2482, 0) == 0);
  }
  assert(ditherScaledOffset(32, 32, 32) == 32 && ditherScaledOffset(-32, 32, 32) == -32);
  assert(ditherScaledOffset(32, 18, 32) == 18 && ditherScaledOffset(-32, 18, 32) == -18);
  assert(ditherScaledOffset(16, 18, 32) == 9 && ditherScaledOffset(-31, 18, 32) == -17);
  assert(ditherScaledOffset(20, 0, 32) == 0);
  for (int o = -32; o <= 32; ++o) {
    const int v = ditherScaledOffset(o, 18, 32);
    assert(v >= -18 && v <= 18);
  }

  // The table's B slope: inside a segment that segment's, at a point the mean.
  const float pts[3] = {330.0f, 700.0f, 2000.0f};
  const float off[3] = {300.0f, 700.0f, 2000.0f};
  assert(near(calTableSlope(500.0f, pts, off, 3), 400.0f / 370.0f, 1e-4f));
  assert(near(calTableSlope(700.0f, pts, off, 3), 0.5f * (400.0f / 370.0f + 1.0f), 1e-4f));
  assert(near(calTableSlope(1500.0f, pts, off, 3), 1.0f, 1e-5f));
  assert(near(calTableSlope(2005.0f, pts, off, 3), 1.0f, 1e-5f));

  // The fit: B = 1.5 + 1.17 x over the tracker's offsets (7 codes a visit).
  BaselineFit f;
  f.reset();
  float b0 = 0.0f, k = 0.0f;
  assert(!f.intercept(b0) && !f.slope(k) && f.ageMs(100) == 0xFFFFFFFFUL);
  for (uint32_t i = 0; i < 15; ++i) {
    const float x = ditherOffsetCodes(i * 7U) * kDacMvPerCode;
    f.add(x, 1.5f + 1.17f * x + ((i & 1) ? 0.4f : -0.4f), 1000 + 20 * i);
  }
  assert(!f.filled() && !f.intercept(b0));
  for (uint32_t i = 15; i < 200; ++i) {
    const float x = ditherOffsetCodes(i * 7U) * kDacMvPerCode;
    f.add(x, 1.5f + 1.17f * x + ((i & 1) ? 0.4f : -0.4f), 1000 + 20 * i);
  }
  assert(f.filled() && f.slope(k) && near(k, 1.17f, 0.02f));
  assert(f.intercept(b0) && near(b0, 1.5f, 0.1f));
  assert(f.ageMs(4980) == 0 && f.ageMs(5281) == 301 && f.ageMs(4000) == 0);  // never negative
  // B moves by +2 mV: the fit follows within a few windows.
  for (uint32_t i = 200; i < 600; ++i) {
    const float x = ditherOffsetCodes(i * 7U) * kDacMvPerCode;
    f.add(x, 3.5f + 1.17f * x, 5000 + 50 * (i - 200));
  }
  assert(f.intercept(b0) && near(b0, 3.5f, 0.05f));
  // The time constant does not depend on the read rate: 3 s after a +2 mV step
  // of B, a fit read every 20 ms and one read every 100 ms have both moved
  // about 1 - 1/e of the way (the slope term is the same in both).
  {
    auto stepAfter = [&](uint32_t everyMs) {
      BaselineFit a;
      a.reset();
      uint32_t t = 0, i = 0;
      for (; t < 30000; t += everyMs, ++i) {
        const float x = ditherOffsetCodes(i * 7U) * kDacMvPerCode;
        a.add(x, 1.5f + 1.17f * x, t);
      }
      for (const uint32_t end = t + 3000; t < end; t += everyMs, ++i) {
        const float x = ditherOffsetCodes(i * 7U) * kDacMvPerCode;
        a.add(x, 3.5f + 1.17f * x, t);
      }
      float bb = 0.0f;
      a.intercept(bb);
      return (bb - 1.5f) / 2.0f;
    };
    const float fast = stepAfter(20), slow = stepAfter(100);
    assert(near(fast, 0.63f, 0.08f) && near(slow, 0.63f, 0.08f) && near(fast, slow, 0.06f));
    // Starved (a read every 2 s, slower than tau / 16): about 16 reads, not 1.5.
    BaselineFit z;
    z.reset();
    for (uint32_t i = 0; i < 100; ++i) {
      const float x = ditherOffsetCodes(i * 7U) * kDacMvPerCode;
      z.add(x, 1.5f + 1.17f * x, 2000 * i);
    }
    const float w = z.sw;
    assert(near(w, kFitMinWindow, 0.5f));
  }
  // The pacer: a slot every frame while it costs nothing; back off when the
  // next frame starts late; creep back; a probe frame every few.
  {
    TrackerPacer p;
    p.reset();
    assert(p.allows() && p.gap == 1);
    p.noteFrameStart(100, false, false);  // first usual sample
    int slots = 0;
    for (int f = 0; f < 80; ++f) {
      const bool slot = p.allows();
      slots += slot ? 1 : 0;
      p.noteFrameStart(slot ? 150 : 100, slot, false);  // +50 us: within the margin
    }
    assert(p.gap == 1 && slots >= 68 && slots < 80);  // probes take one frame in 8
    // Every slot now makes the next frame 2 ms late: the gap doubles each time.
    for (int f = 0; f < 200; ++f) {
      const bool slot = p.allows();
      p.noteFrameStart(slot ? 2100 : 100, slot, false);
    }
    assert(p.gap == kPacerMaxGap && p.backoffs >= 6);
    // Load gone: the gap comes back one frame per harmless slot.
    for (int f = 0; f < 4000; ++f) {
      const bool slot = p.allows();
      p.noteFrameStart(100, slot, false);
    }
    assert(p.gap == 1);
    // A long stall does not drag "usual" up (clamped), and forced slots are not judged.
    const float before = p.usualLateUs;
    p.noteFrameStart(800000, false, false);
    assert(p.usualLateUs < before + kPacerLateClampUs / 16.0f + 1.0f);
    const uint16_t g = p.gap;
    p.noteFrameStart(9000, false, true);
    assert(p.gap == g);
  }
  // No spread (dither off and one offset): no slope; the intercept is the mean.
  BaselineFit g;
  g.reset();
  for (int i = 0; i < 40; ++i) g.add(0.0f, 2.0f, 10);
  assert(!g.slope(k) && g.intercept(b0) && near(b0, 2.0f, 1e-4f));

  // End to end on a model ADC: whole-mV readings (floor) with a local slope
  // of 1.17 over a few mV; a 3.30 mV signal above B = 1000.37 mV.
  const float u0 = 1000.0f, kTrue = 1.17f;
  auto adc = [&](float u) { return std::floor(u0 + kTrue * (u - u0)); };
  const float bTrue = 1000.37f, sig = 3.30f;
  // Fixed Vref: every frame reads the same codes, so averaging does not help.
  const float fixedErr = (adc(bTrue + sig) - adc(bTrue)) - sig;
  // Dithered: B and the cell move together by the offset; the tracker's fit
  // gives B at each offset; the mean signal divided by k is the signal.
  BaselineFit t;
  t.reset();
  for (uint32_t i = 0; i < 400; ++i) {
    const float x = ditherOffsetCodes(i * 7U) * kDacMvPerCode;
    t.add(x, adc(bTrue + x) - bTrue, 0);
  }
  float tk = 0.0f, tb = 0.0f;
  assert(t.slope(tk) && t.intercept(tb));
  double acc = 0.0;
  for (uint32_t i = 0; i < 40; ++i) {
    const float x = ditherOffsetCodes(i) * kDacMvPerCode;
    const float bPred = bTrue + tb + tk * x;
    acc += localSlopeSignalMv(adc(bTrue + x + sig) - bPred, tk);
  }
  const float ditherErr = static_cast<float>(acc / 40.0) - sig;
  assert(std::fabs(fixedErr) > 0.3f);
  assert(std::fabs(ditherErr) < 0.15f);

  // The cell_status TLV: flags, then 2 bits a cell, the last byte padded.
  uint8_t codes[2] = {0xFF, 0xFF};
  putCellStatus(codes, 0, CellStatus::Ok);
  putCellStatus(codes, 1, CellStatus::Under);
  putCellStatus(codes, 2, CellStatus::Over);
  putCellStatus(codes, 3, CellStatus::Invalid);
  putCellStatus(codes, 4, CellStatus::Under);
  assert(getCellStatus(codes, 2) == CellStatus::Over && getCellStatus(codes, 4) == CellStatus::Under);
  uint8_t out[16] = {0};
  assert(encodeCellStatusTlv(kCellStatusFlagFrameInvalid, codes, 5, out, 4) == 0);  // does not fit
  assert(encodeCellStatusTlv(kCellStatusFlagFrameInvalid, codes, 5, out, sizeof(out)) == 5);
  assert(out[0] == kPacketExtCellStatus && out[1] == 3 && out[2] == kCellStatusFlagFrameInvalid);
  assert(out[3] == (0 | (1 << 2) | (2 << 4) | (3 << 6)));
  assert(out[4] == 1);  // cell 4 = under; the padding bits 0 although codes[1] had them set
}

// The low-end correction (adcLowFit): an ADC reading up to ~13 mV low under
// 300 mV, a DAC bent at the low end and an op-amp offset; the ratio fit only
// sees raw B / C pairs and must make g(C) = a g(B) hold again.
static float lowAdcRaw(float trueMv) { return trueMv - 13.0f * std::exp(-trueMv / 120.0f); }
void testAdcLow() {
  const float a = 2.9638f;
  float b[40], c[40];
  size_t n = 0;
  for (int v = 50; v <= 300; v += 10) {
    const float node = v + 3.0f * std::exp(-(v - 50) / 40.0f) + 1.5f;  // DAC bend + offset
    b[n] = lowAdcRaw(node);
    c[n++] = lowAdcRaw(a * node);
  }
  const int table[] = {330, 450, 550, 700};
  for (int v : table) {
    b[n] = lowAdcRaw(static_cast<float>(v));
    c[n++] = lowAdcRaw(a * v);
  }
  float p[kAdcLowParams], ratio = 0.0f, rms = 0.0f, off = 0.0f;
  assert(adcLowFit(b, c, n, nullptr, p, &ratio, &rms, &off));
  assert(rms < 0.6f);
  // a and the offset trade off a little against each other; the gears below are what counts.
  assert(near(ratio, a, 0.015f) && near(off, 0.0f, 6.0f));
  auto g = [&](float x) { return x + adcLowMv(x, p); };
  // The 50 mV gear with a heavy cell: (V - B) / (C - B), before and after.
  const float node = 50.0f + 3.0f + 1.5f, cell = 12.0f * node;
  const float rb = lowAdcRaw(node), rc = lowAdcRaw(a * node), rv = lowAdcRaw(cell);
  const float want = (cell - node) / (a * node - node);
  const float before = (rv - rb) / (rc - rb) / want - 1.0f;
  const float after = (g(rv) - g(rb)) / (g(rc) - g(rb)) / want - 1.0f;
  assert(std::fabs(before) > 0.025f && std::fabs(after) < 0.01f);
  // Outside the knots nothing changes; too few low readings: no fit.
  assert(adcLowMv(10.0f, p) == 0.0f && adcLowMv(600.0f, p) == 0.0f);
  assert(!adcLowFit(b + n - 4, c + n - 4, 4, nullptr, p) && p[0] == 0.0f);
}

// A constant ADC offset (16D4 rows 0-9: +20..28 mV below the true level): V - B
// and C - B do not see it, so the fit must find it instead of bending the gears.
void testAdcLowOffset() {
  const float a = 2.9865f;
  for (float e : {-18.0f, 0.0f, 24.0f}) {
    const auto raw = [&](float v) { return lowAdcRaw(v) - e; };
    float b[40], c[40];
    size_t n = 0;
    for (int v = 50; v <= 300; v += 10) {
      b[n] = raw(v);
      c[n++] = raw(a * v);
    }
    for (int v : {330, 450, 550, 700}) {
      b[n] = raw(static_cast<float>(v));
      c[n++] = raw(a * v);
    }
    float p[kAdcLowParams], ratio = 0.0f, rms = 0.0f, off = 0.0f;
    assert(adcLowFit(b, c, n, nullptr, p, &ratio, &rms, &off));
    assert(rms < 0.6f && near(ratio, a, 0.035f) && near(off, e, 12.0f));
    // A heavy cell (V far above C) in the low gears: V - B over C - B.
    const auto g = [&](float x) { return x + adcLowMv(x, p); };
    for (float v : {50.0f, 100.0f, 200.0f}) {
      const float cell = std::min(12.0f * v, 3000.0f);
      const float want = (cell - v) / (a * v - v);
      const float got = (g(raw(cell)) - g(raw(v))) / (g(raw(a * v)) - g(raw(v)));
      assert(std::fabs(got / want - 1.0f) < 0.012f);
    }
  }
  // An offset no board shows is refused.
  float b[30], c[30], p[kAdcLowParams];
  size_t n = 0;
  for (int v = 90; v <= 380; v += 10) {
    b[n] = v - 80.0f;
    c[n++] = a * v - 80.0f;
  }
  assert(!adcLowFit(b, c, n, nullptr, p) && p[0] == 0.0f);
}

void testVrefTail() {
  VrefTail t;
  assert(t.at(123, kVrefTailTauUs) == 0.0f);
  t.step(2000.0f, 50.0f, 1000, kVrefTailPpm, kVrefTailTauUs);
  const float at1 = t.at(2000 + 50, kVrefTailTauUs), at2 = t.at(3000 + 50, kVrefTailTauUs);
  assert(at1 > 0.75f && at1 < 1.05f && at2 > 0.2f && at2 < 0.35f);  // still above, and fading
  assert(t.at(1000 + 50000, kVrefTailTauUs) == 0.0f);
  // The way back up leaves the node low; what is left of the first step counts too.
  t.step(50.0f, 2000.0f, 2050, kVrefTailPpm, kVrefTailTauUs);
  assert(near(t.at(2050, kVrefTailTauUs), at1 - 1950.0f * kVrefTailPpm * 1e-6f, 1e-3f));
  // The micros() wrap.
  t = VrefTail();
  t.step(2000.0f, 50.0f, 0xFFFFFF00u, kVrefTailPpm, kVrefTailTauUs);
  assert(near(t.at(0xFFFFFF00u + 1050u, kVrefTailTauUs), at1, 1e-3f));
  t = VrefTail();
  t.step(2000.0f, 50.0f, 0, 0, kVrefTailTauUs);  // 0 ppm: off
  assert(t.at(10, kVrefTailTauUs) == 0.0f);
}

void testLineAtZero() {
  // A line with an alternating error: the single reading at 0 is 1.4 off, the fit is not.
  const float dx[] = {-40.0f, -20.0f, 0.0f, 20.0f, 40.0f};
  const float y[] = {60.0f - 0.7f, 80.0f + 0.7f, 100.0f - 1.4f, 120.0f + 0.7f, 140.0f - 0.7f};
  float at = 0.0f;
  assert(lineAtZero(dx, y, 5, at) && near(at, 99.72f, 0.01f));
  // One-sided (the 50 mV point): the line is carried to 0, not averaged.
  const float dx1[] = {0.0f, 10.0f, 20.0f, 30.0f, 40.0f};
  const float y1[] = {50.0f, 60.0f, 70.0f, 80.0f, 90.0f};
  assert(lineAtZero(dx1, y1, 5, at) && near(at, 50.0f, 1e-3f));
  assert(!lineAtZero(dx1, y1, 2, at));
  const float same[] = {5.0f, 5.0f, 5.0f};
  assert(!lineAtZero(same, y1, 3, at));
}

void testTrackerSlotAllowed() {
  // 45 fps: 22222 us.
  assert(trackerSlotAllowed(16000, 6000, 45, false));
  assert(!trackerSlotAllowed(17500, 5300, 45, false));
  assert(trackerSlotAllowed(17500, 5300, 45, true));    // 14x13 with four clipping columns
  assert(!trackerSlotAllowed(25000, 5300, 45, true));   // not without end
  assert(!trackerSlotAllowed(40000, 5300, 45, true));   // past the limit already: no wrap
  assert(!trackerSlotAllowed(40000, 5300, 45, false));
}

int main() {
  testTrackerSlotAllowed();
  testSeriesCorrection();
  testRfbFromCalibration();
  testConductance();
  testLeak();
  testFit();
  testOffsets();
  testSaturation();
  testAutoRange();
  testAutoRangeSettle();
  testRangeTlv();
  testReadingMean();
  testAutoRangeStaleFrames();
  testAutoRangePeakWindow();
  testCalTableTop();
  testExtrapolateCalOn();
  testCalTable();
  testAutoRangeSoftFloor();
  testLeakFromTable();
  testAdcLin();
  testAdcLow();
  testAdcLowOffset();
  testVrefTail();
  testLineAtZero();
  testLiveB();
  testAdaptiveReadout();
  std::cout << "range math tests passed\n";
  return 0;
}
