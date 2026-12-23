#include "RangeMath.h"

#include <cmath>

namespace nhos {

float rfbFromCalibration(float calOnMv, float vrefMv) {
  if (!(vrefMv > 50.0f) || !(calOnMv > 0.0f)) {
    return 0.0f;
  }
  // Nothing fitted: the output sits at Vref (2 % margin for noise and offset).
  if (calOnMv < vrefMv * 1.02f) {
    return 0.0f;
  }
  if (isSaturatedMv(calOnMv)) {
    return 0.0f;
  }
  return kCalResistorOhm * (calOnMv / vrefMv - 1.0f);
}

float conductanceUs(float voutMv, float vrefMv, float rfbOhm, float offsetMv) {
  if (!(rfbOhm > 0.0f) || !(vrefMv > 0.0f)) {
    return 0.0f;
  }
  const float signal = voutMv - (vrefMv + offsetMv);
  if (!(signal > 0.0f)) {
    return 0.0f;
  }
  // mV / (mV * ohm) = siemens; x 1e6 for microsiemens.
  return signal / (vrefMv * rfbOhm) * 1.0e6f;
}

float seriesCorrectedUs(float gUs, float seriesOhm) {
  if (!(seriesOhm > 0.0f) || !(gUs > 0.0f)) {
    return gUs;
  }
  const float f = gUs * seriesOhm * 1.0e-6f;
  if (!(f < kSeriesMaxFraction)) {
    return gUs;
  }
  return gUs / (1.0f - f);
}

bool calTableAt(float vrefMv, const float* pointsMv, const float* offMv, const float* onMv, size_t count,
                float& offOut, float& onOut) {
  offOut = 0.0f;
  onOut = 0.0f;
  if (!pointsMv || !offMv || !onMv || count == 0) {
    return false;
  }
  if (count == 1) {
    offOut = offMv[0];
    onOut = onMv[0];
  } else {
    // The segment vrefMv falls in, or the end one it lies beyond.
    size_t i = 0;
    while (i + 2 < count && vrefMv > pointsMv[i + 1]) {
      ++i;
    }
    const float span = pointsMv[i + 1] - pointsMv[i];
    if (!(span > 0.0f)) {
      return false;
    }
    const float t = (vrefMv - pointsMv[i]) / span;
    offOut = offMv[i] + t * (offMv[i + 1] - offMv[i]);
    onOut = onMv[i] + t * (onMv[i + 1] - onMv[i]);
  }
  return onOut - offOut >= kCalTableMinSpanMv;
}

float conductanceFromTableUs(float voutMv, float vrefMv, const float* pointsMv, const float* offMv,
                             const float* onMv, size_t count, float bShiftMv) {
  float b = 0.0f, c = 0.0f;
  if (!calTableAt(vrefMv, pointsMv, offMv, onMv, count, b, c)) {
    return 0.0f;
  }
  const float signal = voutMv - (b + bShiftMv);
  if (!(signal > 0.0f)) {
    return 0.0f;
  }
  return signal / (c - b) * (1.0e6f / kCalResistorOhm);
}

float leakFromTableMv(float v13Mv, float vrefMv, const float* pointsMv, const float* offMv, const float* onMv,
                      size_t count, float leakOhm, float bShiftMv) {
  float b = 0.0f, c = 0.0f;
  if (!(leakOhm > 0.0f) || !calTableAt(vrefMv, pointsMv, offMv, onMv, count, b, c)) {
    return 0.0f;
  }
  const float signal = v13Mv - (b + bShiftMv);
  if (!(signal > kLeakDeadbandMv)) {
    return 0.0f;
  }
  // mV per siemens of a cell at this Vref: 10k x (C - B).
  const float mvPerS = kCalResistorOhm * (c - b);
  const float g13 = signal / mvPerS;               // column 13's sensor
  const float gLeak = g13 / (1.0f + g13 * leakOhm);  // in series with the pull-down
  return gLeak * mvPerS;
}

const float kAdcLinKnotsMv[kAdcLinKnots] = {80.0f, 300.0f, 560.0f, 970.0f, 1630.0f, 2100.0f};

namespace {

// Hat function of interior knot j (0-based: knot j + 1) at mv.
double adcLinBasis(size_t j, float mv) {
  const size_t k = j + 1;
  const float x = mv;
  if (x <= kAdcLinKnotsMv[k - 1] || x >= kAdcLinKnotsMv[k + 1]) {
    return 0.0;
  }
  if (x <= kAdcLinKnotsMv[k]) {
    return (x - kAdcLinKnotsMv[k - 1]) / static_cast<double>(kAdcLinKnotsMv[k] - kAdcLinKnotsMv[k - 1]);
  }
  return (kAdcLinKnotsMv[k + 1] - x) / static_cast<double>(kAdcLinKnotsMv[k + 1] - kAdcLinKnotsMv[k]);
}

// Adds one line's normal equations: the readings y (B or C) against Vref, with
// each column (y itself and every basis) first stripped of its own straight
// line in Vref. Returns false when the line has too few usable readings.
bool adcLinAccumulate(const float* pointsMv, const float* y, size_t count,
                      double ata[kAdcLinParams][kAdcLinParams], double atb[kAdcLinParams], uint16_t skipMask = 0) {
  size_t idx[kCalTableMaxPoints];
  size_t n = 0;
  for (size_t i = 0; i < count && i < kCalTableMaxPoints; ++i) {
    if (y[i] > 0.0f && !isSaturatedMv(y[i]) && (skipMask & (1u << i)) == 0) {
      idx[n++] = i;
    }
  }
  if (n < kAdcLinMinPoints) {
    return false;
  }
  double mv = 0.0;
  for (size_t a = 0; a < n; ++a) {
    mv += pointsMv[idx[a]];
  }
  mv /= static_cast<double>(n);
  double sxx = 0.0;
  for (size_t a = 0; a < n; ++a) {
    const double d = pointsMv[idx[a]] - mv;
    sxx += d * d;
  }
  if (!(sxx > 0.0)) {
    return false;
  }
  // Column c = 0..kAdcLinParams-1: basis c; column kAdcLinParams: y.
  double col[kAdcLinParams + 1][kCalTableMaxPoints];
  for (size_t c = 0; c <= kAdcLinParams; ++c) {
    double mean = 0.0, sxy = 0.0;
    for (size_t a = 0; a < n; ++a) {
      col[c][a] = c < kAdcLinParams ? adcLinBasis(c, y[idx[a]]) : y[idx[a]];
      mean += col[c][a];
    }
    mean /= static_cast<double>(n);
    for (size_t a = 0; a < n; ++a) {
      sxy += (pointsMv[idx[a]] - mv) * (col[c][a] - mean);
    }
    const double slope = sxy / sxx;
    for (size_t a = 0; a < n; ++a) {
      col[c][a] -= mean + slope * (pointsMv[idx[a]] - mv);
    }
  }
  // Minimise |P y + P Phi h|^2: (Phi'P'P Phi) h = -(Phi'P'P y).
  for (size_t r = 0; r < kAdcLinParams; ++r) {
    for (size_t c = 0; c < kAdcLinParams; ++c) {
      double s = 0.0;
      for (size_t a = 0; a < n; ++a) {
        s += col[r][a] * col[c][a];
      }
      ata[r][c] += s;
    }
    double s = 0.0;
    for (size_t a = 0; a < n; ++a) {
      s += col[r][a] * col[kAdcLinParams][a];
    }
    atb[r] -= s;
  }
  return true;
}

}  // namespace

bool adcLinFromTable(const float* pointsMv, const float* offMv, const float* onMv, size_t count,
                     float* paramsOut, uint16_t onSkipMask) {
  if (paramsOut == nullptr) {
    return false;
  }
  for (size_t j = 0; j < kAdcLinParams; ++j) {
    paramsOut[j] = 0.0f;
  }
  if (!pointsMv || !offMv || !onMv || count < kAdcLinMinPoints || count > kCalTableMaxPoints) {
    return false;
  }
  double a[kAdcLinParams][kAdcLinParams] = {};
  double b[kAdcLinParams] = {};
  const bool haveOff = adcLinAccumulate(pointsMv, offMv, count, a, b);
  const bool haveOn = adcLinAccumulate(pointsMv, onMv, count, a, b, onSkipMask);
  if (!haveOff && !haveOn) {
    return false;
  }
  for (size_t j = 0; j < kAdcLinParams; ++j) {
    a[j][j] += kAdcLinRidge;
  }
  // Gaussian elimination with partial pivoting (8 x 8, positive definite).
  for (size_t c = 0; c < kAdcLinParams; ++c) {
    size_t piv = c;
    for (size_t r = c + 1; r < kAdcLinParams; ++r) {
      if (std::fabs(a[r][c]) > std::fabs(a[piv][c])) {
        piv = r;
      }
    }
    if (!(std::fabs(a[piv][c]) > 1e-12)) {
      return false;
    }
    if (piv != c) {
      for (size_t k = 0; k < kAdcLinParams; ++k) {
        const double t = a[c][k];
        a[c][k] = a[piv][k];
        a[piv][k] = t;
      }
      const double t = b[c];
      b[c] = b[piv];
      b[piv] = t;
    }
    for (size_t r = c + 1; r < kAdcLinParams; ++r) {
      const double f = a[r][c] / a[c][c];
      for (size_t k = c; k < kAdcLinParams; ++k) {
        a[r][k] -= f * a[c][k];
      }
      b[r] -= f * b[c];
    }
  }
  double h[kAdcLinParams];
  for (size_t c = kAdcLinParams; c-- > 0;) {
    double s = b[c];
    for (size_t k = c + 1; k < kAdcLinParams; ++k) {
      s -= a[c][k] * h[k];
    }
    h[c] = s / a[c][c];
    if (!std::isfinite(h[c]) || std::fabs(h[c]) > kAdcLinMaxMv) {
      return false;
    }
  }
  for (size_t j = 0; j < kAdcLinParams; ++j) {
    paramsOut[j] = static_cast<float>(h[j]);
  }
  return true;
}

float adcLinearMv(float mv, const float* params) {
  if (params == nullptr || !(mv > kAdcLinKnotsMv[0]) || !(mv < kAdcLinKnotsMv[kAdcLinKnots - 1])) {
    return mv;
  }
  size_t k = 0;
  while (k + 2 < kAdcLinKnots && mv > kAdcLinKnotsMv[k + 1]) {
    ++k;
  }
  // h at knot k and k + 1 (end knots are 0).
  const float h0 = (k == 0) ? 0.0f : params[k - 1];
  const float h1 = (k + 1 == kAdcLinKnots - 1) ? 0.0f : params[k];
  const float t = (mv - kAdcLinKnotsMv[k]) / (kAdcLinKnotsMv[k + 1] - kAdcLinKnotsMv[k]);
  return mv + h0 + t * (h1 - h0);
}

const float kAdcLowKnotsMv[kAdcLowKnots] = {20.0f, 35.0f, 50.0f, 70.0f, 100.0f, 150.0f, 220.0f, 300.0f, 560.0f};

namespace {

double adcLowBasis(size_t j, float x) {
  const size_t k = j + 1;
  if (x <= kAdcLowKnotsMv[k - 1] || x >= kAdcLowKnotsMv[k + 1]) {
    return 0.0;
  }
  if (x <= kAdcLowKnotsMv[k]) {
    return (x - kAdcLowKnotsMv[k - 1]) / static_cast<double>(kAdcLowKnotsMv[k] - kAdcLowKnotsMv[k - 1]);
  }
  return (kAdcLowKnotsMv[k + 1] - x) / static_cast<double>(kAdcLowKnotsMv[k + 1] - kAdcLowKnotsMv[k]);
}

// Solves the n x n system in place (partial pivoting); false when singular.
template <size_t N>
bool solveSmall(double a[N][N], double b[N], double x[N]) {
  for (size_t c = 0; c < N; ++c) {
    size_t piv = c;
    for (size_t r = c + 1; r < N; ++r) {
      if (std::fabs(a[r][c]) > std::fabs(a[piv][c])) {
        piv = r;
      }
    }
    if (!(std::fabs(a[piv][c]) > 1e-12)) {
      return false;
    }
    if (piv != c) {
      for (size_t k = 0; k < N; ++k) {
        const double t = a[c][k];
        a[c][k] = a[piv][k];
        a[piv][k] = t;
      }
      const double t = b[c];
      b[c] = b[piv];
      b[piv] = t;
    }
    for (size_t r = c + 1; r < N; ++r) {
      const double f = a[r][c] / a[c][c];
      for (size_t k = c; k < N; ++k) {
        a[r][k] -= f * a[c][k];
      }
      b[r] -= f * b[c];
    }
  }
  for (size_t c = N; c-- > 0;) {
    double s = b[c];
    for (size_t k = c + 1; k < N; ++k) {
      s -= a[c][k] * x[k];
    }
    x[c] = s / a[c][c];
  }
  return true;
}

}  // namespace

float adcLowMv(float mv, const float* params) {
  if (params == nullptr || !(mv > kAdcLowKnotsMv[0]) || !(mv < kAdcLowKnotsMv[kAdcLowKnots - 1])) {
    return 0.0f;
  }
  size_t k = 0;
  while (k + 2 < kAdcLowKnots && mv > kAdcLowKnotsMv[k + 1]) {
    ++k;
  }
  const float h0 = (k == 0) ? 0.0f : params[k - 1];
  const float h1 = (k + 1 == kAdcLowKnots - 1) ? 0.0f : params[k];
  const float t = (mv - kAdcLowKnotsMv[k]) / (kAdcLowKnotsMv[k + 1] - kAdcLowKnotsMv[k]);
  return h0 + t * (h1 - h0);
}

bool adcLowFit(const float* b, const float* c, size_t count, const float* linParams, float* paramsOut,
               float* ratioOut, float* rmsOut, float* offsetOut) {
  if (paramsOut == nullptr) {
    return false;
  }
  for (size_t j = 0; j < kAdcLowParams; ++j) {
    paramsOut[j] = 0.0f;
  }
  if (b == nullptr || c == nullptr || count > kAdcLowMaxReadings) {
    return false;
  }
  // The usable pairs, with the table's correction already applied.
  // About 5 KB: static rather than on the command task's stack (one caller, rfb_measure).
  static float xb[kAdcLowMaxReadings], xc[kAdcLowMaxReadings];
  static float pb[kAdcLowMaxReadings][kAdcLowParams], pc[kAdcLowMaxReadings][kAdcLowParams];
  size_t n = 0, low = 0;
  for (size_t i = 0; i < count; ++i) {
    if (!(b[i] > 0.0f) || !(c[i] > b[i]) || isSaturatedMv(c[i])) {
      continue;
    }
    xb[n] = linParams ? adcLinearMv(b[i], linParams) : b[i];
    xc[n] = linParams ? adcLinearMv(c[i], linParams) : c[i];
    for (size_t j = 0; j < kAdcLowParams; ++j) {
      pb[n][j] = static_cast<float>(adcLowBasis(j, b[i]));
      pc[n][j] = static_cast<float>(adcLowBasis(j, c[i]));
    }
    low += b[i] < kAdcLowKnotsMv[kAdcLowKnots - 2] ? 1 : 0;
    ++n;
  }
  if (low < kAdcLowMinPoints) {
    return false;
  }
  // Start a from the pairs h_low cannot touch (B and C both past its top knot), else all.
  double sa = 0.0, sb = 0.0;
  for (int pass = 0; pass < 2 && !(sb > 0.0); ++pass) {
    for (size_t i = 0; i < n; ++i) {
      if (pass == 1 || xb[i] >= kAdcLowKnotsMv[kAdcLowKnots - 1]) {
        sa += xc[i] * xb[i];
        sb += xb[i] * xb[i];
      }
    }
  }
  double a = sa / sb;
  double e = 0.0;
  double h[kAdcLowParams] = {};
  // Gauss-Newton on h, e and a together: the residual of a pair is
  // (gc + e) - a (gb + e). Settles in 4-5 steps on both boards measured.
  constexpr size_t kE = kAdcLowParams, kA = kAdcLowParams + 1, kN = kAdcLowParams + 2;
  const double ridge = 1e-3 * static_cast<double>(n);
  double ss = 0.0;
  bool settled = false;
  for (int it = 0; it < 20 && !settled; ++it) {
    double ata[kN][kN] = {};
    double atb[kN] = {};
    double d[kN] = {};
    for (size_t i = 0; i < n; ++i) {
      double gb = xb[i] + e, gc = xc[i] + e;
      double row[kN];
      for (size_t j = 0; j < kAdcLowParams; ++j) {
        gb += pb[i][j] * h[j];
        gc += pc[i][j] * h[j];
        row[j] = pc[i][j] - a * pb[i][j];
      }
      row[kE] = 1.0 - a;
      row[kA] = -gb;
      const double res = gc - a * gb;
      for (size_t r = 0; r < kN; ++r) {
        for (size_t k = 0; k < kN; ++k) {
          ata[r][k] += row[r] * row[k];
        }
        atb[r] -= row[r] * res;
      }
    }
    for (size_t j = 0; j < kAdcLowParams; ++j) {
      ata[j][j] += ridge;
      atb[j] -= ridge * h[j];
    }
    if (!solveSmall<kN>(ata, atb, d)) {
      return false;
    }
    settled = std::fabs(d[kA]) < 1e-6 && std::fabs(d[kE]) < 1e-3;
    for (size_t j = 0; j < kAdcLowParams; ++j) {
      settled = settled && std::fabs(d[j]) < 1e-3;
      h[j] += d[j];
    }
    e += d[kE];
    a += d[kA];
  }
  if (!settled || !(std::fabs(e) <= kAdcLowMaxOffsetMv)) {
    return false;
  }
  for (size_t i = 0; i < n; ++i) {
    double gb = xb[i] + e, gc = xc[i] + e;
    for (size_t j = 0; j < kAdcLowParams; ++j) {
      gb += pb[i][j] * h[j];
      gc += pc[i][j] * h[j];
    }
    ss += (gc - a * gb) * (gc - a * gb);
  }
  for (size_t j = 0; j < kAdcLowParams; ++j) {
    if (!std::isfinite(h[j]) || std::fabs(h[j]) > kAdcLowMaxMv) {
      return false;
    }
  }
  for (size_t j = 0; j < kAdcLowParams; ++j) {
    paramsOut[j] = static_cast<float>(h[j]);
  }
  if (ratioOut) *ratioOut = static_cast<float>(a);
  if (rmsOut) *rmsOut = static_cast<float>(std::sqrt(ss / static_cast<double>(n)));
  if (offsetOut) *offsetOut = static_cast<float>(e);
  return true;
}

bool lineAtZero(const float* dx, const float* y, size_t count, float& out) {
  if (dx == nullptr || y == nullptr || count < 3) {
    return false;
  }
  double mx = 0.0, my = 0.0;
  for (size_t i = 0; i < count; ++i) {
    mx += dx[i];
    my += y[i];
  }
  mx /= static_cast<double>(count);
  my /= static_cast<double>(count);
  double sxx = 0.0, sxy = 0.0;
  for (size_t i = 0; i < count; ++i) {
    sxx += (dx[i] - mx) * (dx[i] - mx);
    sxy += (dx[i] - mx) * (y[i] - my);
  }
  if (!(sxx > 0.0)) {
    return false;
  }
  out = static_cast<float>(my - sxy / sxx * mx);
  return std::isfinite(out);
}

float leakMv(float v13Mv, float vrefMv, float rfbOhm, float leakOhm, float offsetMv) {
  if (!(rfbOhm > 0.0f) || !(vrefMv > 0.0f) || !(leakOhm > 0.0f)) {
    return 0.0f;
  }
  const float signal = v13Mv - (vrefMv + offsetMv);
  if (signal <= 0.0f) {
    return 0.0f;  // column 13's sensor is open: it leaks nothing
  }
  const float rs13 = rfbOhm * vrefMv / signal;
  return vrefMv * rfbOhm / (rs13 + leakOhm);
}

float rfbFromPoints(const float* vrefMv, const float* offMv, const float* onMv, size_t count,
                    float* offsetMv) {
  if (offsetMv) {
    *offsetMv = 0.0f;
  }
  if (!vrefMv || !offMv || !onMv || count < 2) {
    return 0.0f;
  }
  float minV = vrefMv[0], maxV = vrefMv[0];
  float meanV = 0.0f, meanOff = 0.0f, meanOn = 0.0f;
  for (size_t i = 0; i < count; ++i) {
    if (isSaturatedMv(onMv[i]) || isSaturatedMv(offMv[i])) {
      return 0.0f;
    }
    minV = vrefMv[i] < minV ? vrefMv[i] : minV;
    maxV = vrefMv[i] > maxV ? vrefMv[i] : maxV;
    meanV += vrefMv[i];
    meanOff += offMv[i];
    meanOn += onMv[i];
  }
  if (maxV - minV < 100.0f) {
    return 0.0f;
  }
  const float n = static_cast<float>(count);
  meanV /= n;
  meanOff /= n;
  meanOn /= n;
  float sxx = 0.0f, sxyOff = 0.0f, sxyOn = 0.0f;
  for (size_t i = 0; i < count; ++i) {
    const float dx = vrefMv[i] - meanV;
    sxx += dx * dx;
    sxyOff += dx * (offMv[i] - meanOff);
    sxyOn += dx * (onMv[i] - meanOn);
  }
  if (!(sxx > 0.0f) || !(sxyOff > 0.0f)) {
    return 0.0f;
  }
  const float ratio = sxyOn / sxyOff;
  if (!(ratio > 1.02f)) {
    return 0.0f;  // no gain above unity: nothing fitted
  }
  if (offsetMv) {
    float e = 0.0f;
    for (size_t i = 0; i < count; ++i) {
      e += offMv[i] - vrefMv[i];
    }
    *offsetMv = e / n;
  }
  return kCalResistorOhm * (ratio - 1.0f);
}

float autoRangeNextVrefMv(const AutoRangeInput& in) {
  const float current = in.currentVrefMv;
  if (in.framesAtVref == 0) {
    return current;  // the last frame was read at the old Vref
  }
  if (in.saturatedRows > 0) {
    float soft = in.softFloorMv > in.floorMv ? in.softFloorMv : in.floorMv;
    soft = soft > in.ceilingMv && in.ceilingMv >= in.floorMv ? in.ceilingMv : soft;
    return current > soft + 0.5f ? soft : in.floorMv;
  }
  if (current > in.ceilingMv) {
    return in.ceilingMv;
  }
  if (in.settling) {
    if (!(in.windowPeakMv > 0.0f) || !(current > 0.0f)) {
      return current;
    }
    float next = current * (kAutoRangeSettleTargetMv / in.windowPeakMv);
    if (!(next >= current * kAutoRangeMinRaiseFactor)) {
      return current;  // even the floor leaves no room to raise
    }
    return next > in.ceilingMv ? in.ceilingMv : next;
  }
  if (in.quietMs < kAutoRangeRaiseHoldMs || in.windowMs < kAutoRangeRaiseHoldMs ||
      !(in.windowPeakMv > 0.0f) || !(current > 0.0f)) {
    return current;
  }
  float next = current * (kAutoRangeTargetPeakMv / in.windowPeakMv);
  if (!(next >= current * kAutoRangeMinRaiseFactor)) {
    return current;  // already near (or past) the target: hold
  }
  const float maxStep = current * kAutoRangeMaxRaiseFactor;
  next = next > maxStep ? maxStep : next;
  return next > in.ceilingMv ? in.ceilingMv : next;
}

float autoRangeCeilingMv(float strapCeilingMv, float floorMv, float tableTopMv) {
  const float top = tableTopMv > 0.0f ? tableTopMv : kAutoRangeMaxVrefMv;
  float ceiling = strapCeilingMv < top ? strapCeilingMv : top;
  return ceiling < floorMv ? floorMv : ceiling;
}

float calTableTopMv(float strapCeilingMv) {
  const float top = strapCeilingMv > kCalTableMaxTopMv ? kCalTableMaxTopMv : strapCeilingMv;
  return top < 0.0f ? 0.0f : top;
}

bool extrapolateCalOn(const float* pointsMv, float* onMv, size_t count, uint16_t& extrapMask) {
  extrapMask = 0;
  if (pointsMv == nullptr || onMv == nullptr || count == 0 || count > kCalTableMaxPoints) {
    return false;
  }
  // Trusted points first, then only untrusted ones above them.
  size_t trusted = 0;
  bool seenUntrusted = false;
  for (size_t i = 0; i < count; ++i) {
    const bool ok = onMv[i] > 0.0f && onMv[i] < kCalOnLinearMaxMv;
    if (ok && seenUntrusted) {
      return false;
    }
    seenUntrusted = seenUntrusted || !ok;
    trusted += ok ? 1 : 0;
  }
  if (trusted < kCalOnExtrapMinPoints) {
    return false;
  }
  if (trusted == count) {
    return true;  // nothing past the rail
  }
  const size_t first = trusted > kCalOnExtrapFitPoints ? trusted - kCalOnExtrapFitPoints : 0;
  const size_t n = trusted - first;
  double mx = 0.0, my = 0.0;
  for (size_t i = first; i < trusted; ++i) {
    mx += pointsMv[i];
    my += onMv[i];
  }
  mx /= static_cast<double>(n);
  my /= static_cast<double>(n);
  double sxx = 0.0, sxy = 0.0;
  for (size_t i = first; i < trusted; ++i) {
    sxx += (pointsMv[i] - mx) * (pointsMv[i] - mx);
    sxy += (pointsMv[i] - mx) * (onMv[i] - my);
  }
  if (!(sxx > 0.0) || !(sxy > 0.0)) {
    return false;
  }
  const double slope = sxy / sxx;
  for (size_t i = trusted; i < count; ++i) {
    onMv[i] = static_cast<float>(my + slope * (pointsMv[i] - mx));
    extrapMask = static_cast<uint16_t>(extrapMask | (1u << i));
  }
  return true;
}

size_t encodeRangeTlv(bool conductance, bool autoRange, uint16_t vrefMv, uint32_t saturatedRows,
                      uint8_t* out, size_t capacity, uint8_t extraFlags) {
  const size_t total = kPacketExtensionTlvHeaderLen + kRangeTlvLen;
  if (out == nullptr || capacity < total) {
    return 0;
  }
  out[0] = kPacketExtRange;
  out[1] = static_cast<uint8_t>(kRangeTlvLen);
  out[2] = conductance ? kRangeUnitUs : kRangeUnitMv;
  out[3] = static_cast<uint8_t>((autoRange ? kRangeFlagAuto : 0) |
                                (extraFlags & static_cast<uint8_t>(kRangeFlagHdr | kRangeDecisionMask)));
  out[4] = static_cast<uint8_t>(vrefMv & 0xFFU);
  out[5] = static_cast<uint8_t>(vrefMv >> 8);
  for (int i = 0; i < 4; ++i) {
    out[6 + i] = static_cast<uint8_t>((saturatedRows >> (8 * i)) & 0xFFU);
  }
  return total;
}

size_t encodeRangeCellsTlv(const uint16_t* levelMv, size_t levels, const uint8_t* codes, size_t cells,
                           uint8_t* out, size_t capacity) {
  const size_t codeBytes = (cells + 3) / 4;
  const size_t len = 1 + 2 * levels + codeBytes;
  const size_t total = kPacketExtensionTlvHeaderLen + len;
  if (out == nullptr || codes == nullptr || levels > kRangeCellsMaxLevels || (levels > 0 && levelMv == nullptr) ||
      len > 255 || capacity < total) {
    return 0;
  }
  out[0] = kPacketExtRangeCells;
  out[1] = static_cast<uint8_t>(len);
  out[2] = static_cast<uint8_t>(levels);
  size_t o = 3;
  for (size_t i = 0; i < levels; ++i) {
    out[o++] = static_cast<uint8_t>(levelMv[i] & 0xFFU);
    out[o++] = static_cast<uint8_t>(levelMv[i] >> 8);
  }
  for (size_t i = 0; i < codeBytes; ++i) {
    out[o++] = codes[i];
  }
  return total;
}


void LiveBShift::reset() {
  for (size_t i = 0; i < kCalTableMaxPoints; ++i) {
    shiftMv[i] = 0.0f;
    n[i] = 0;
  }
}

bool LiveBShift::update(float idleMv, float vrefMv, const float* pointsMv, const float* offMv, size_t count) {
  if (pointsMv == nullptr || offMv == nullptr || count == 0 || count > kCalTableMaxPoints) {
    return false;
  }
  for (size_t i = 0; i < count; ++i) {
    if (std::fabs(pointsMv[i] - vrefMv) <= kLiveBGearTolMv) {
      const float d = idleMv - offMv[i];
      if (n[i] < kLiveBWindow) {
        ++n[i];
        shiftMv[i] += (d - shiftMv[i]) / static_cast<float>(n[i]);
      } else {
        shiftMv[i] += (d - shiftMv[i]) / static_cast<float>(kLiveBWindow);
      }
      return true;
    }
  }
  return false;
}

float LiveBShift::at(float vrefMv, const float* pointsMv, size_t count, bool* known) const {
  if (known != nullptr) {
    *known = false;
  }
  if (pointsMv == nullptr || count == 0 || count > kCalTableMaxPoints) {
    return 0.0f;
  }
  for (size_t i = 0; i < count; ++i) {
    if (std::fabs(pointsMv[i] - vrefMv) <= kLiveBGearTolMv) {
      if (n[i] == 0) {
        return 0.0f;
      }
      if (known != nullptr) {
        *known = true;
      }
      return shiftMv[i];
    }
  }
  for (size_t i = 0; i + 1 < count; ++i) {
    if (pointsMv[i] < vrefMv && vrefMv < pointsMv[i + 1] && n[i] > 0 && n[i + 1] > 0) {
      const float t = (vrefMv - pointsMv[i]) / (pointsMv[i + 1] - pointsMv[i]);
      if (known != nullptr) {
        *known = true;
      }
      return shiftMv[i] + (shiftMv[i + 1] - shiftMv[i]) * t;
    }
  }
  return 0.0f;
}


int8_t ditherOffsetCodes(uint32_t step, int8_t amplitude) {
  if (amplitude <= 0) {
    return 0;
  }
  const uint32_t a = static_cast<uint32_t>(amplitude);
  const uint32_t p = step % (4 * a);
  if (p <= a) {
    return static_cast<int8_t>(p);                         // 0 .. +A
  }
  if (p <= 3 * a) {
    return static_cast<int8_t>(static_cast<int32_t>(2 * a) - static_cast<int32_t>(p));  // +A-1 .. -A
  }
  return static_cast<int8_t>(static_cast<int32_t>(p) - static_cast<int32_t>(4 * a));    // -A+1 .. -1
}

void VrefTail::step(float fromMv, float toMv, uint32_t nowUs, uint16_t ppm, uint16_t tauUs) {
  mv = at(nowUs, tauUs) + (fromMv - toMv) * static_cast<float>(ppm) * 1.0e-6f;
  atUs = nowUs;
}

float VrefTail::at(uint32_t nowUs, uint16_t tauUs) const {
  const uint32_t t = nowUs - atUs;
  if (mv == 0.0f || tauUs == 0 || t > 20UL * tauUs) {
    return 0.0f;
  }
  return mv * std::exp(-static_cast<float>(t) / static_cast<float>(tauUs));
}

float deditherMv(float vMv, float baseVrefMv, float actualVrefMv) {
  if (!(actualVrefMv > 0.0f) || !(baseVrefMv > 0.0f)) {
    return vMv;
  }
  return vMv * baseVrefMv / actualVrefMv;
}

int ditherWindow(int& baseCode, int bottomCode, int topCode, int spanCodes) {
  if (spanCodes <= 0 || topCode - bottomCode < 2 * spanCodes) {
    return spanCodes > 0 ? spanCodes : 0;  // no room: the caller clamps each code
  }
  if (baseCode + spanCodes > topCode) {
    baseCode = topCode - spanCodes;
    return spanCodes;
  }
  if (baseCode - spanCodes < bottomCode) {
    const int left = baseCode - bottomCode;
    return left > 0 ? left : 0;
  }
  return spanCodes;
}

int ditherScaledOffset(int offsetCodes, int effSpan, int spanCodes) {
  if (spanCodes <= 0 || effSpan >= spanCodes) {
    return offsetCodes;
  }
  if (effSpan <= 0) {
    return 0;
  }
  return offsetCodes * effSpan / spanCodes;  // toward zero: stays inside +-effSpan
}

float localSlopeSignalMv(float signalMv, float k, float hiMv) {
  if (!(k >= kSlopeMin && k <= kSlopeMax)) {
    return signalMv;
  }
  const float a = signalMv < 0.0f ? -signalMv : signalMv;
  if (a >= hiMv) {
    return signalMv;
  }
  const float w = a <= kSlopeBlendLoMv ? 1.0f : (hiMv - a) / (hiMv - kSlopeBlendLoMv);
  return w * (signalMv / k) + (1.0f - w) * signalMv;
}

float calTableSlope(float vrefMv, const float* pointsMv, const float* offMv, size_t count) {
  if (pointsMv == nullptr || offMv == nullptr || count < 2) {
    return 1.0f;
  }
  float sum = 0.0f;
  int segs = 0;
  for (size_t i = 0; i + 1 < count; ++i) {
    const float lo = pointsMv[i];
    const float hi = pointsMv[i + 1];
    const bool in = vrefMv >= lo - kLiveBGearTolMv && vrefMv <= hi + kLiveBGearTolMv;
    const bool edge = (i == 0 && vrefMv < lo) || (i + 2 == count && vrefMv > hi);
    if ((in || edge) && hi > lo) {
      sum += (offMv[i + 1] - offMv[i]) / (hi - lo);
      ++segs;
    }
  }
  // Inside one segment only that one counts; at a point (within the
  // tolerance of both), the mean of the two.
  return segs > 0 ? sum / static_cast<float>(segs) : 1.0f;
}

void BaselineFit::reset() {
  sw = sx = sy = sxx = sxy = 0.0f;
  n = 0;
  lastMs = 0;
}

void BaselineFit::add(float x, float yRel, uint32_t nowMs) {
  // Time-weighted: the old sums fade by exp(-dt / tau), but never below the
  // weight that keeps about kFitMinWindow reads.
  float lambda = 0.0f;
  if (n > 0) {
    const int32_t d = static_cast<int32_t>(nowMs - lastMs);
    const float dt = d > 0 ? static_cast<float>(d) : 0.0f;
    lambda = expf(-dt / kFitTauMs);
    const float floorLambda = 1.0f - 1.0f / kFitMinWindow;
    if (lambda < floorLambda) {
      lambda = floorLambda;
    }
  }
  sw = lambda * sw + 1.0f;
  sx = lambda * sx + x;
  sy = lambda * sy + yRel;
  sxx = lambda * sxx + x * x;
  sxy = lambda * sxy + x * yRel;
  if (n < 0xFFFF) {
    ++n;
  }
  lastMs = nowMs;
}

bool BaselineFit::slope(float& k) const {
  if (!filled() || !(sw > 0.0f)) {
    return false;
  }
  const float mx = sx / sw;
  const float vx = sxx / sw - mx * mx;
  if (!(vx >= kFitMinSpreadMv * kFitMinSpreadMv)) {
    return false;
  }
  const float cxy = sxy / sw - mx * (sy / sw);
  const float s = cxy / vx;
  if (!(s >= kSlopeMin && s <= kSlopeMax)) {
    return false;
  }
  k = s;
  return true;
}

bool BaselineFit::intercept(float& b0Rel) const {
  if (!filled() || !(sw > 0.0f)) {
    return false;
  }
  const float my = sy / sw;
  float k = 0.0f;
  // With a slope: the line at x = 0; without (no spread yet): the mean.
  b0Rel = slope(k) ? my - k * (sx / sw) : my;
  return true;
}

bool TrackerPacer::allows() const {
  if (sinceProbe + 1 >= kPacerProbeFrames) {
    return false;  // this frame's successor measures the usual lateness
  }
  return sinceSlot + 1 >= gap;
}

void TrackerPacer::noteFrameStart(uint32_t lateUs, bool afterVoluntarySlot, bool afterForcedSlot) {
  const float late = static_cast<float>(lateUs > kPacerLateClampUs ? kPacerLateClampUs : lateUs);
  if (afterVoluntarySlot) {
    sinceSlot = 0;
    if (sinceProbe < 0xFFFF) {
      ++sinceProbe;
    }
    if (usualKnown && late > usualLateUs + static_cast<float>(kPacerMarginUs)) {
      gap = gap >= kPacerMaxGap / 2 ? kPacerMaxGap : static_cast<uint16_t>(gap * 2);
      ++backoffs;
    } else if (usualKnown && gap > 1) {
      --gap;
    }
    return;
  }
  if (sinceSlot < 0xFFFF) {
    ++sinceSlot;
  }
  if (afterForcedSlot) {
    if (sinceProbe < 0xFFFF) {
      ++sinceProbe;
    }
    return;  // not judged, and not a sample of the usual either
  }
  sinceProbe = 0;
  if (!usualKnown) {
    usualLateUs = late;
    usualKnown = true;
  } else {
    usualLateUs += (late - usualLateUs) / 16.0f;
  }
}

bool trackerSlotAllowed(uint32_t sinceStartUs, uint32_t costUs, uint8_t fpsFloor, bool overdue) {
  const uint32_t period = 1000000UL / (fpsFloor > 0 ? fpsFloor : 1);
  const uint32_t limit = overdue ? period + period / 3 : period;
  return sinceStartUs <= limit && costUs <= limit - sinceStartUs;
}

size_t encodeCellStatusTlv(uint8_t flags, const uint8_t* codes, size_t cells, uint8_t* out, size_t capacity) {
  const size_t codeBytes = (cells + 3) / 4;
  const size_t len = 1 + codeBytes;
  const size_t total = kPacketExtensionTlvHeaderLen + len;
  if (out == nullptr || codes == nullptr || len > 255 || capacity < total) {
    return 0;
  }
  out[0] = kPacketExtCellStatus;
  out[1] = static_cast<uint8_t>(len);
  out[2] = flags;
  for (size_t i = 0; i < codeBytes; ++i) {
    out[3 + i] = codes[i];
  }
  // The last byte's unused bits are 0.
  if (cells % 4 != 0) {
    out[3 + codeBytes - 1] = static_cast<uint8_t>(out[3 + codeBytes - 1] & ((1u << (2 * (cells % 4))) - 1u));
  }
  return total;
}

}  // namespace nhos
