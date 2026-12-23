#pragma once

#include <cstddef>
#include <cstdint>

#include "PacketWireConstants.h"

namespace nhos {

// v2.0.F front end, per row: the op-amp's + input sits at Vref, a pressed
// cell (Rs) to a driven-low column draws Vref/Rs through Rfb, so
//
//     Vout = Vref * (1 + Rfb / Rs)                     (clips near the rail)
//
// Rfb is not fitted at the factory -- the user solders it -- so everything
// here starts from a measured Rfb per row. Pure functions, no Arduino.

// The calibration network: 14 x 10k 0.1 % from each GIN to CAL, CAL to GND
// through Q1. With it on and every column released, Rs = 10k.
static constexpr float kCalResistorOhm = 10000.0f;
// GPIO45's boot pull-down (R27) is on column 13 whenever that column is idle.
static constexpr float kLeakResistorOhm = 100000.0f;
static constexpr uint8_t kLeakColumnPin = 45;
// The ADC stops being trustworthy about here (a saturated row reads ~3.1 V).
static constexpr float kSaturationMv = 3000.0f;

// Rfb from one row's reading with the calibration network on:
// Vout = Vref (1 + Rfb / 10k)  ->  Rfb = 10k (Vout / Vref - 1).
// Returns 0 when it cannot be trusted: no Rfb fitted (Vout stays at Vref),
// Rfb too large for this Vref (Vout saturates), or bad inputs.
float rfbFromCalibration(float calOnMv, float vrefMv);

// Conductance of a row's pressed cell, in microsiemens:
//   Vout - (Vref + offset) = Vref * Rfb / Rs   ->   G = 1/Rs = signal / (Vref * Rfb)
// Vref and Rfb both cancel out of what the cell is, so the answer does not move
// when auto range changes Vref. offsetMv is the row's ADC offset (with nothing
// pressed the row reads vref + offsetMv). Readings at or below that are no
// signal (0); a row with no measured Rfb has no conductance either (0).
float conductanceUs(float voutMv, float vrefMv, float rfbOhm, float offsetMv = 0.0f);

// The column driver's on-resistance (and the FPC's) is in series with every
// cell, and the calibration network (its own switch) does not see it: a cell
// of R reads 1/(R + Rs). Taken off: G' = G / (1 - G x Rs). A reading where
// G x Rs reaches kSeriesMaxFraction (R under ~Rs) is left as it is: no cell is
// that low, and the correction would blow up near 1.
static constexpr float kColSeriesMaxOhm = 200.0f;
static constexpr float kSeriesMaxFraction = 0.5f;
float seriesCorrectedUs(float gUs, float seriesOhm);

// Conductance from the row's calibration table (what conductance output uses).
// conductanceUs() above trusts the DAC to put out exactly the Vref it was set
// to and the ADC to read Vref + one constant offset; neither holds closely
// enough at low Vref, where a cell's signal is only tens of mV (2026-12-03/04,
// two v2.0.F boards: 197k at 100 mV read -40 %). rfb_measure therefore keeps,
// for each of its Vref points, the row's reading with the calibration network
// off (B: nothing pressed) and on (C: exactly 10k pressed). At any Vref, B and
// C are interpolated linearly between the points (the end segment extended
// past either end), and
//   G = (Vout - B) / (C - B) x 1 / 10k
// cancels the DAC's error, the ADC's gain and the offset at that Vref (to
// within +-6 % from 150 mV up on both boards, 4.7k-197k). Readings at or below
// B are no signal (0); a table with no usable span (C - B under
// kCalTableMinSpanMv) gives 0 as well. pointsMv must ascend.
static constexpr size_t kCalTableMaxPoints = 12;
// The 10k reading C is trusted up to here; above it the op-amp nears the rail
// and the ADC bends (rfb_measure used to stop the table where the largest Rfb
// put C at this level).
static constexpr float kCalOnLinearMaxMv = 2600.0f;
// The table's top (and auto range's) never goes above this (kVrefAbsoluteMaxMv).
static constexpr float kCalTableMaxTopMv = 2000.0f;
// C where it is past kCalOnLinearMaxMv (from about 1 V for Rfb 20k): the DAC and
// the op-amp are linear, so C is a straight line in Vref. A least-squares line
// through the highest kCalOnExtrapFitPoints trusted C points (at least
// kCalOnExtrapMinPoints of them) fills in every point above them; onMv is
// rewritten in place and extrapMask gets one bit per filled-in point. False
// when the row cannot be extrapolated: too few trusted points, or an untrusted
// point below a trusted one (something other than the rail).
static constexpr size_t kCalOnExtrapMinPoints = 3;
static constexpr size_t kCalOnExtrapFitPoints = 4;
bool extrapolateCalOn(const float* pointsMv, float* onMv, size_t count, uint16_t& extrapMask);
static constexpr float kCalTableMinSpanMv = 5.0f;
// bShiftMv (live B, v2.12): how far the row's idle reading has moved from the
// table's B since rfb_measure. B and C move together (an offset of the op-amp,
// the DAC or the ADC), so the shift comes off the reading and C - B stays.
float conductanceFromTableUs(float voutMv, float vrefMv, const float* pointsMv, const float* offMv,
                             const float* onMv, size_t count, float bShiftMv = 0.0f);
// leakMv() in the table's terms: column 13's reading v13Mv against B, not
// against Vref + one offset. That offset is a mean over Vref; where the row's
// real idle reading sits a few mV above it (A6DC row 2 at 330-450 mV) the old
// formula took the difference for a ~2 MOhm sensor on column 13 and took
// 2-4 mV off every cell of the row (-8 % on 98k at 450 mV, 2026-12-05).
// Readings within kLeakDeadbandMv of B are noise, not a sensor.
static constexpr float kLeakDeadbandMv = 1.0f;
float leakFromTableMv(float v13Mv, float vrefMv, const float* pointsMv, const float* offMv, const float* onMv,
                      size_t count, float leakOhm = kLeakResistorOhm, float bShiftMv = 0.0f);
// ADC linearisation from the same table (v2.6.2). The ESP32-S3's calibrated mV
// (IDF curve fitting) is off by a fixed ripple of about +-5-10 mV over
// 0.1-2.1 V -- the same shape on every row and both boards measured
// (2026-12-04: -5 mV near 450 mV, +9-11 mV near 970 mV). Wherever Vout, B and
// C sit on differently bent parts of it, the ratio above is off by 1-3 %.
// The table shows the ripple by itself: the DAC and the op-amp are linear, so
// the true B and C are straight lines in Vref, and whatever bends them is the
// ADC. adcLinFromTable() finds the correction h (piecewise linear through
// kAdcLinKnotsMv = 80/300/560/970/1630/2100 mV, 0 at both end knots and outside them) that makes
// B + h(B) and C + h(C) as straight as possible (linear least squares, each
// line with its own slope and intercept, a small ridge for knots no reading
// constrains). The linear part of h cancels in the ratio, so it has none.
// Knots are wide on purpose: for a small signal (a high-resistance cell, Vout
// a few tens of mV above B) the ratio depends on h's slope near B, and with
// 100-150 mV between knots half a millivolt of fit noise is a 1 % slope error.
// Ten knots (80..2100 every 100-370 mV) cost 98k-198k 3-4 % at 200-400 mV on
// the bench (A6DC, 2026-12-04); six keep the gain on large signals and cut
// the p90 on all three data sets offline.
// Conductance then uses g(x) = x + h(x) on Vout, B and C alike. Offline on the
// E1 resistor runs (no reference resistor used to fit), median / p90 error
// from 150 mV up: A6DC 1.30 / 4.1 -> 0.82 / 3.8 %, 16D4 1.34 / 3.7 -> 0.45 / 2.4 %.
// Returns false (params all 0) when the table cannot say: fewer than
// kAdcLinMinPoints usable readings on both lines, or a correction above
// kAdcLinMaxMv anywhere (something else bent the table).
static constexpr size_t kAdcLinKnots = 6;
static constexpr size_t kAdcLinParams = kAdcLinKnots - 2;  // the interior knots
extern const float kAdcLinKnotsMv[kAdcLinKnots];
static constexpr size_t kAdcLinMinPoints = 5;
static constexpr float kAdcLinMaxMv = 25.0f;
static constexpr float kAdcLinRidge = 0.01f;
// onSkipMask: C points left out of the fit (extrapolated ones say nothing about the ADC).
bool adcLinFromTable(const float* pointsMv, const float* offMv, const float* onMv, size_t count,
                     float* paramsOut, uint16_t onSkipMask = 0);
// g(mv) = mv + h(mv); h = 0 at and beyond the end knots. params: kAdcLinParams values.
float adcLinearMv(float mv, const float* params);

// Low-end ADC correction (v2.12.0-beta.9). The table above has B and C only
// at its 12 Vref points, so below ~100 mV nothing pins h, and the ADC reads
// 10-13 mV low there (A6DC row 2, against a DMM on the Vref node,
// 2026-12-22): the 50 mV gear (B near 37 mV) read conductance 3-4 % low.
// rfb_measure adds a fine sweep (Vref 50-300 mV every 10 mV) and fits a second
// piecewise-linear correction h_low through kAdcLowKnotsMv (0 at both end
// knots and outside them), on top of the table's h, by the ratio the
// calibration network fixes: at one Vref the true C is a * the true B
// (a = 1 + Rfb / 10k), so g(C) + e = a (g(B) + e) with
// g(x) = x + h(x) + h_low(x). e is a constant offset of the ADC: it cancels in
// V - B and C - B and is not applied, but the ratio does not hold without it.
// Until 2026-12-22 the fit left e out and bent h_low and a instead: right on
// A6DC row 2 (e 11 mV) by luck, 6.4 % high at 471 Ohm on 16D4 row 2 (e 24 mV).
// The ratio holds whatever the DAC and the op-amp offset do, which the
// straight-line-in-Vref fit above cannot say at the low end (the DAC bends
// there by 3 mV). Gauss-Newton on h_low, e and a together, a small ridge on
// h_low. Offline against 471 / 1955 Ohm (DMM) at 50-200 mV, rms error without /
// with it: A6DC row 2 1.9 / 0.8 %, 16D4 row 2 0.5 / 0.6 %, row 11 2.5 / 0.5 %.
static constexpr size_t kAdcLowKnots = 9;
static constexpr size_t kAdcLowParams = kAdcLowKnots - 2;
extern const float kAdcLowKnotsMv[kAdcLowKnots];
static constexpr size_t kAdcLowMinPoints = 12;   // readings with B below 300 mV
static constexpr float kAdcLowMaxMv = 25.0f;
static constexpr float kAdcLowMaxOffsetMv = 60.0f;  // rows measured: -19..+29 mV
static constexpr size_t kAdcLowMaxReadings = 72;
// h_low(mv) alone (0 outside the end knots). params: kAdcLowParams values.
float adcLowMv(float mv, const float* params);
// Fits h_low for one row from paired readings b[i] (switch off) and c[i]
// (switch on, same Vref). linParams: that row's table correction (nullptr: none).
// False (params 0) with too few readings, no convergence, a correction above
// kAdcLowMaxMv or an offset above kAdcLowMaxOffsetMv.
bool adcLowFit(const float* b, const float* c, size_t count, const float* linParams, float* paramsOut,
               float* ratioOut = nullptr, float* rmsOut = nullptr, float* offsetOut = nullptr);

// A calibration point from several readings around it: the value at dx = 0 of
// the straight line through (dx[i], y[i]). One reading carries the ADC's fixed
// code-level error (about 1-1.4 mV rms), and as B or C of a table point it
// became that gear's gain error (A6DC 150 mV: C - B 1.0 % high, 2026-12-22).
// Fitted on g(reading), +-kCalSmoothSpanMv in Vref. Offline, 14 rows: the spread of
// (C - B) / B over 50-250 mV went from 0.50-0.72 % to 0.09-0.24 %.
// False with fewer than 3 readings or all at one dx.
static constexpr int kCalSmoothSpanMv = 40;
static constexpr int kCalSmoothStepMv = 20;
bool lineAtZero(const float* dx, const float* y, size_t count, float& out);

// B and C at vrefMv (the interpolation above); false without a usable table.
bool calTableAt(float vrefMv, const float* pointsMv, const float* offMv, const float* onMv, size_t count,
                float& offOut, float& onOut);

// How much the idle column 13 adds to a row's Vout while another column is
// scanned: its sensor Rs13 in series with the 100k pull-down.
//   Rs13 = Rfb * Vref / (V13 - Vref)
//   leak = Vref * Rfb / (Rs13 + 100k)
// v13Mv is that row's reading while column 13 itself was driven low.
float leakMv(float v13Mv, float vrefMv, float rfbOhm, float leakOhm = kLeakResistorOhm,
             float offsetMv = 0.0f);

// Rfb from several Vref points, each read with the calibration network off and on.
// The readings are  off = g*V + e  and  on = g*V*(1 + Rfb/10k) + e,  so the
// slopes of both against V cancel the ADC offset e and gain g (and the DAC's):
//   Rfb = 10k * (slopeOn / slopeOff - 1).
// A least-squares fit over the points averages out the ADC's few-mV scatter, which
// two points alone cannot. `offsetMv` returns e as the row's reading above Vref
// with nothing pressed. Returns 0 when there are fewer than two points, they span
// less than 100 mV, or any reading is at the rail.
float rfbFromPoints(const float* vrefMv, const float* offMv, const float* onMv, size_t count,
                    float* offsetMv);

inline bool isSaturatedMv(float voutMv) { return voutMv >= kSaturationMv; }

// Auto range: one step of the Vref chooser (v2.0.F, conductance output).
// Nothing moves until a frame has been read at the current Vref. Then:
//   - a measured row clipped in that frame: straight down ("drop"), to the soft
//     floor (kAutoRangeSoftFloorMv) first and to the floor only if a row still
//     clips there. How far past the rail it went is unknown, so one step clears
//     every row it can. Below 150 mV a light press's signal is a few mV and its
//     conductance is off by 10-40 % even with the calibration table, while a
//     day of pressing on the bench (2026-12-02) never settled below ~174 mV:
//     the soft floor keeps every other cell readable at no cost in practice;
//   - settling (just dropped, see kAutoRangeSettleMs): the frame at the floor
//     measured every row, and Vout - Vref scales exactly with Vref, so one jump
//     puts the peak at kAutoRangeSettleTargetMv: no x1.25 cap, no waiting. A
//     heavy press finds its Vref in two frames instead of x0.8 every 400 ms
//     (700 -> 183 mV took 2.4 s that way);
//   - otherwise, nothing clipped for kAutoRangeRaiseHoldMs, and the window has
//     run as long at this Vref: raise it toward where the window's peak would
//     sit at kAutoRangeTargetPeakMv, at most x1.25 a step and never above the
//     ceiling. Peaks between the target and the rail are left alone
//     (hysteresis), so it does not hunt at the edge of saturation.
//   - above the ceiling (the operator lowered the limit): back to the ceiling.
// Only rows with a measured Rfb count, for the peak and the saturation alike:
// a row without Rfb has no feedback and sits at the rail.
static constexpr float kAutoRangeMaxRaiseFactor = 1.25f;
static constexpr float kAutoRangeMinRaiseFactor = 1.03f;
static constexpr float kAutoRangeTargetPeakMv = 2000.0f;
static constexpr uint32_t kAutoRangeRaiseHoldMs = 5000;
// After a drop: the jump aims lower than the slow target, leaving x1.9 of
// headroom for a press that is still building; the slow rule lifts it later.
static constexpr float kAutoRangeSettleTargetMv = 1600.0f;
static constexpr uint32_t kAutoRangeSettleMs = 1500;
// Vref reaches the amplifiers through R1 1k + C2 100 nF (tau 100 us): after a
// change the scan waits this long (10 tau, under 0.1 mV left of a 700 mV step).
static constexpr uint32_t kVrefSettleUs = 1000;
// Auto range's ceiling with no calibration table to go by. With a table, auto
// range goes no higher than its top point (conductance above it would be
// extrapolated) and no higher than the GPIO45 strap ceiling; the operator's
// limit is for manual Vref only (v2.9).
static constexpr float kAutoRangeMaxVrefMv = 750.0f;
static constexpr float kAutoRangeSoftFloorMv = 150.0f;

struct AutoRangeInput {
  float currentVrefMv = 0.0f;
  size_t saturatedRows = 0;  // measured rows that clipped in the last frame
  uint32_t quietMs = 0;      // since a measured row last clipped
  float windowPeakMv = 0.0f; // highest measured-row reading lately (AutoRangePeakWindow)
  uint32_t windowMs = 0;     // how long that window has run
  float floorMv = 0.0f;
  float softFloorMv = 0.0f;  // the first drop's target (0 or below floorMv: floorMv)
  float ceilingMv = 0.0f;
  uint32_t framesAtVref = 0; // frames read since Vref last moved
  bool settling = false;     // dropped lately and not yet jumped back
};
float autoRangeNextVrefMv(const AutoRangeInput& in);

// The peak auto range raises on: the highest measured-row reading of the last
// kAutoRangeRaiseHoldMs to 2 x that, kept in two buckets that roll. A peak that
// only lived until Vref last moved would keep a heavy press forever once the
// load is gone (Vref then never climbs back; seen on the bench 2026-12-02).
// reset() when Vref moves: peaks read at the old Vref no longer apply.
struct AutoRangePeakWindow {
  float current = 0.0f;   // peak since bucketStartMs
  float previous = 0.0f;  // peak of the bucket before (0 when none)
  uint32_t bucketStartMs = 0;

  void reset(uint32_t nowMs) {
    current = 0.0f;
    previous = 0.0f;
    bucketStartMs = nowMs;
  }
  // Start a new bucket once this one has run kAutoRangeRaiseHoldMs; after a gap
  // of twice that, the old bucket is too old to keep.
  void roll(uint32_t nowMs) {
    const uint32_t age = nowMs - bucketStartMs;
    if (age < kAutoRangeRaiseHoldMs) {
      return;
    }
    previous = age < 2 * kAutoRangeRaiseHoldMs ? current : 0.0f;
    current = 0.0f;
    bucketStartMs = nowMs;
  }
  void add(float peakMv, uint32_t nowMs) {
    roll(nowMs);
    if (peakMv > current) {
      current = peakMv;
    }
  }
  float peakMv() const { return current > previous ? current : previous; }
};

// min(strap ceiling, table top -- kAutoRangeMaxVrefMv when tableTopMv <= 0),
// and never below the floor.
float autoRangeCeilingMv(float strapCeilingMv, float floorMv, float tableTopMv);

// Auto range acts on the last frame's saturation mask only while frames keep
// coming: once the scan has stopped (or stalled) for this long the mask is
// stale and Vref is left where it is. 1.5 s: the slowest scan (1 fps) still
// counts as running.
static constexpr uint32_t kAutoRangeFrameStaleMs = 1500;
// frameAgeMs: time since the last endFrame; haveFrame false = none yet.
inline bool autoRangeFrameFresh(bool haveFrame, uint32_t frameAgeMs) {
  return haveFrame && frameAgeMs <= kAutoRangeFrameStaleMs;
}

// Mean of the ADC reads that succeeded (ADC2 loses reads to Wi-Fi; a failed
// read is skipped, not counted as 0 mV). mean() is false when none succeeded.
struct ReadingMean {
  float total = 0.0f;
  uint32_t good = 0;
  uint32_t failed = 0;
  void add(bool ok, float mv) {
    if (ok) {
      total += mv;
      ++good;
    } else {
      ++failed;
    }
  }
  bool mean(float& out) const {
    if (good == 0) {
      return false;
    }
    out = total / static_cast<float>(good);
    return true;
  }
};

// The range TLV (wire.json packet.range, PROTOCOL.md 3.1): type, length, then
// unit u8, flags u8, vref_mv u16, saturated_rows u32, little-endian. Returns
// the bytes written (2 + kRangeTlvLen), or 0 when it does not fit.
// extraFlags: auto range v2's hdr flag and decision (kRangeFlagHdr, kRangeDecisionMask).
size_t encodeRangeTlv(bool conductance, bool autoRange, uint16_t vrefMv, uint32_t saturatedRows,
                      uint8_t* out, size_t capacity, uint8_t extraFlags = 0);

// The range_cells TLV (wire.json packet.range_cells): levels u8, vref_mv u16
// per level, then `codes` (2 bits a cell, already packed) for `cells` cells.
// Returns the bytes written, 0 when it does not fit or levels > kRangeCellsMaxLevels.
size_t encodeRangeCellsTlv(const uint16_t* levelMv, size_t levels, const uint8_t* codes, size_t cells,
                           uint8_t* out, size_t capacity);

// rfb_measure: the table's top point, as high as the GPIO45 strap ceiling
// allows (VrefManager::strapCeilingMv), kCalTableMaxTopMv at most. C past the
// rail there is extrapolated (extrapolateCalOn), so the largest Rfb no longer
// sets the top (v2.9).
float calTableTopMv(float strapCeilingMv);

// Live B (v2.12, set_range live_b). The table's B (the row's idle reading at
// each Vref) is measured once, by rfb_measure; it then drifts by a few mV over
// hours and days (op-amp offset, DAC, ADC; 2026-12-20, E1 of the auto-range
// paper: +-1-4 mV at 1000-2000 mV), and against a high-resistance cell's few-mV
// signal that is tens of percent. With live B the scanner reads every row once
// per frame with no column driven (no column driven = no current = B) and this
// keeps, per table point, a running mean of that reading minus the table's B:
// the shift conductanceFromTableUs takes off. The mean is over kLiveBWindow
// frames (a plain mean until then, an exponential one after), so the frame's
// noise is not added to every cell.
static constexpr uint16_t kLiveBWindow = 32;
static constexpr float kLiveBGearTolMv = 2.0f;
struct LiveBShift {
  float shiftMv[kCalTableMaxPoints];
  uint16_t n[kCalTableMaxPoints];
  void reset();
  // idleMv: the row's idle reading at vrefMv, in the table's terms (linearised
  // when the table is). Updates the table point within kLiveBGearTolMv of
  // vrefMv; false when there is none (an off-grid Vref).
  bool update(float idleMv, float vrefMv, const float* pointsMv, const float* offMv, size_t count);
  // The shift at vrefMv: the point's own when it has one, else between the
  // known points either side, else 0 (known false).
  float at(float vrefMv, const float* pointsMv, size_t count, bool* known = nullptr) const;
};

// ---- Adaptive readout (v2.12, set_readout adaptive) -------------------------
// Design and the measurements behind it: docs/adaptive-readout.md. Three
// errors limit a high-resistance cell's few-mV signal: B (the idle reading)
// drifts from the table's (+0.3-1.7 mV, E1 2026-12-20), the reading is
// quantised (98 % of single reads at fixed Vref on 1-2 integer mV), and the
// ADC's slope over a few mV is not 1 (local INL, 3-4 mV jumps). So:
//   - a background tracker reads every row's B in the idle time between frames,
//     at each gear and a spread of DAC offsets, and fits B = b0 + k x per row
//     and gear (BaselineFit): b0 is live B, k the ADC's local slope;
//   - every frame's Vref (and every HDR level's) is dithered by the same
//     offset, a triangle of +-kDitherAmplitudeCodes DAC codes, one code a frame,
//     and the frame is computed at the Vref it was actually read at;
//   - a small signal is divided by k (localSlopeSignalMv).
// Nothing falls back to a stale value: a row/gear whose fit is too old or not
// yet filled reads invalid (CellStatus).

// The DAC's millivolts per code (MCP4725 from the 3.3 V rail).
static constexpr float kDacMvPerCode = 3300.0f / 4096.0f;
// +-32 codes = +-25.8 mV; a triangle 0 -> +A -> -A -> 0 of 4A steps. The span
// (64 codes, 51.6 mV) is one period of the ESP32-S3 ADC's nonlinearity, which
// repeats every 64 ADC codes (~50 mV): B and B + signal sit at different
// places in that period, and only a dither over a whole one averages both
// alike. At +-10 codes (until v2.12.0-beta.5) a 1M cell read -7..+13 % off
// depending on where its Vref put it (16D4 Vref sweep, 2026-12-22).
static constexpr int8_t kDitherAmplitudeCodes = 32;
// A one-code step needs < 0.05 LSB left of 0.8 mV: 4 tau of the 100 us Vref filter.
static constexpr uint32_t kDitherSettleUs = 400;
int8_t ditherOffsetCodes(uint32_t step, int8_t amplitude = kDitherAmplitudeCodes);
// Where the +-spanCodes triangle sits for a base DAC code inside [bottomCode,
// topCode]. At the top the whole span moves down (a small signal there needs
// all of it, v2.12.0-beta.5). At the bottom it shrinks instead of moving up:
// until beta.6 a 100 mV floor dithered over 100-151.6 mV, and the top of that
// set where a low-resistance cell saturates (about 1 kOhm with a 20k Rfb). The
// floor only serves cells near saturation, whose hundreds of mV the ADC's
// ripple (about 1 mV) barely touches. Returns the span left; baseCode may move.
int ditherWindow(int& baseCode, int bottomCode, int topCode, int spanCodes);
// offsetCodes (a step of the +-spanCodes triangle) on a triangle shrunk to effSpan.
int ditherScaledOffset(int offsetCodes, int effSpan, int spanCodes);
// A reading taken at actualVrefMv, as if read at baseVrefMv (auto range's
// thresholds and HDR trigger compare it with fixed millivolts).
float deditherMv(float vMv, float baseVrefMv, float actualVrefMv);

// The Vref node's slow tail. After a large DAC step the node is still a little
// towards where it came from when kVrefSettleUs is over: about 0.05 % of the
// step, gone with ~0.8 ms. From 2000 to 50 mV that is 0.8-1 mV, so a low
// resistance re-read by HDR came out 1.8-2.3 % high (0.8 % less from 1000 mV,
// the same on rows 2 and 11 of 16D4; 2 ms settle on A6DC left 0.8 %). Waiting
// longer costs FPS; the reading is computed at the Vref it was read at instead.
static constexpr uint16_t kVrefTailPpm = 1700;   // of the step, at the write
static constexpr uint16_t kVrefTailTauUs = 800;
struct VrefTail {
  float mv = 0.0f;       // at atUs, signed: the node minus what the DAC is set to
  uint32_t atUs = 0;
  void step(float fromMv, float toMv, uint32_t nowUs, uint16_t ppm, uint16_t tauUs);
  float at(uint32_t nowUs, uint16_t tauUs) const;
};

// Local slope: k is the ADC's slope over the few mV the dither moves B, so it
// only describes a signal that stays inside that span. A signal under
// kSlopeBlendLoMv is divided by k, one over kSlopeBlendHiMv (the dither's
// amplitude; the frame's own where ditherWindow shrank it) is left as it is (adc_lin covers that scale), and between the two
// the weight of 1/k falls linearly. (Until v2.12.0-beta.4: 16 and 64 mV, which
// put a +-8..18 % bias on 20-60 mV signals, 470k-1M at 550-1000 mV, 2026-12-22.)
static constexpr float kSlopeBlendLoMv = 4.0f;
static constexpr float kSlopeBlendHiMv = kDitherAmplitudeCodes * kDacMvPerCode;
static constexpr float kSlopeMin = 0.5f;
static constexpr float kSlopeMax = 1.5f;
// hiMv: the frame's dither amplitude in mV (smaller near the Vref floor, see
// ditherWindow); k means nothing for a signal past it.
float localSlopeSignalMv(float signalMv, float k, float hiMv = kSlopeBlendHiMv);

// The table's dB/dVref at vrefMv (the mean of the two segments at a point): the
// true change of B a DAC step makes, which the tracker regresses its readings on.
float calTableSlope(float vrefMv, const float* pointsMv, const float* offMv, size_t count);

// One row at one gear: B readings (y) against the true change of B their DAC
// offset made (x, mV), as exponentially weighted sums with a time constant of
// kFitTauMs: how fast live B follows does not depend on how often the tracker
// gets to read (which follows the load, TrackerPacer). When reads come slower
// than kFitTauMs / kFitMinWindow apart, the weight keeps about kFitMinWindow
// reads instead, so a starved fit is slower rather than noisier.
// y is kept relative to yRef (the table's B) so float sums stay exact.
static constexpr float kFitTauMs = 3000.0f;
static constexpr float kFitMinWindow = 16.0f;
static constexpr uint16_t kFitMinReads = 16;
// Below this spread of x (mV, standard deviation) the slope is not known.
static constexpr float kFitMinSpreadMv = 3.0f;
struct BaselineFit {
  float sw, sx, sy, sxx, sxy;
  uint16_t n;
  uint32_t lastMs;
  void reset();
  void add(float x, float yRel, uint32_t nowMs);
  bool filled() const { return n >= kFitMinReads; }
  // b0 relative to yRef (the shift of B from the table); false until filled.
  bool intercept(float& b0Rel) const;
  // k; false until filled, without enough spread, or outside [kSlopeMin, kSlopeMax].
  bool slope(float& k) const;
  // Milliseconds since the last read (UINT32_MAX when never read).
  uint32_t ageMs(uint32_t nowMs) const {
    if (n == 0) {
      return 0xFFFFFFFFUL;
    }
    const int32_t d = static_cast<int32_t>(nowMs - lastMs);
    return d < 0 ? 0 : static_cast<uint32_t>(d);
  }
};

// How often the tracker may take a voluntary slot (one that fits before the
// next frame is due), judged by its effect: the lateness of the frame that
// starts after a slot against that of frames after none. A slot that left the
// next frame no later than usual (within kPacerMarginUs) shortens the gap by
// one frame; one that made it later doubles it (AIMD). Every kPacerProbeFrames
// frames one frame goes without a slot so "usual" stays measured. Forced
// slots (a fit about to expire) are not judged: they may delay by design.
static constexpr uint32_t kPacerMarginUs = 300;
static constexpr uint16_t kPacerMaxGap = 64;
static constexpr uint16_t kPacerProbeFrames = 8;
static constexpr uint32_t kPacerLateClampUs = 5000;  // one long stall does not move "usual"
struct TrackerPacer {
  uint16_t gap = 1;            // frames from one voluntary slot to the next (1 = every frame)
  uint16_t sinceSlot = 0;      // frames started since the last voluntary slot
  uint16_t sinceProbe = 0;     // frames since the last one read without a slot before it
  float usualLateUs = 0.0f;    // mean lateness of frames after no slot
  bool usualKnown = false;
  uint32_t backoffs = 0;
  void reset() { *this = TrackerPacer(); }
  // May a voluntary slot run after the frame that just ended?
  bool allows() const;
  // At a frame's start: how late it began, and what ran before it.
  void noteFrameStart(uint32_t lateUs, bool afterVoluntarySlot, bool afterForcedSlot);
};

// May a slot of `costUs` delay the next frame, `sinceStartUs` after the last
// one's start? Normally only as far as frames still start fps_floor times a
// second. `overdue` (a baseline in use expires soon, or is not there yet, and
// its cells would read invalid): up to a third longer, or a frame that fills
// the floor's period never got one. That is a slot a second or two.
bool trackerSlotAllowed(uint32_t sinceStartUs, uint32_t costUs, uint8_t fpsFloor, bool overdue);

// What a cell's value in a frame is (the cell_status TLV, wire.json).
enum class CellStatus : uint8_t { Ok = 0, Under = 1, Over = 2, Invalid = 3 };
static constexpr size_t kCellStatusMaxCells = 256;
// The cell_status TLV: flags u8, then 2 bits a cell (already packed). Returns
// the bytes written, 0 when it does not fit.
size_t encodeCellStatusTlv(uint8_t flags, const uint8_t* codes, size_t cells, uint8_t* out, size_t capacity);
inline void putCellStatus(uint8_t* codes, size_t i, CellStatus s) {
  codes[i / 4] = static_cast<uint8_t>((codes[i / 4] & ~(3u << (2 * (i % 4)))) |
                                      (static_cast<uint8_t>(s) << (2 * (i % 4))));
}
inline CellStatus getCellStatus(const uint8_t* codes, size_t i) {
  return static_cast<CellStatus>((codes[i / 4] >> (2 * (i % 4))) & 3u);
}

}  // namespace nhos
