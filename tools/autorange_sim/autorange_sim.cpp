// Offline auto-range simulator (docs/auto-range-v2-hdr.md section 8).
//
// Replays a trace of true per-cell conductances through a model of the v2.0.F
// read-out and one auto-range policy, using the firmware's own code: RangeMath
// (v2.10.1's rule, "legacy") and AutoRangePolicy (v2).
//
//   autorange_sim <table.txt> <trace.txt> <policy> <out_frames.csv> [target_mv] [early_drop_mv]
//   policy: legacy | v2 | v2-prop | v2-hdr | v2-hdr-prop
//
// table.txt:  "rows R" / "points P" / "pts v1..vP" / per row "row r off1..offP on1..onP"
// trace.txt:  "rows R cols C" then per frame "t_ms g0 .. g(RC-1)" (uS, row-major)
//
// Read-out model: Vout = B(Vref) + G (C(Vref) - B(Vref)) / 100 uS + noise
// (sigma kNoiseMv), clipped at the ADC rail. B, C between table points:
// linear (legacy's continuous Vref); conversion uses the same table, so the
// table's own interpolation error is not modelled here.
// Prints one summary line (key=value) to stdout.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "AutoRangePolicy.h"
#include "RangeMath.h"

using namespace nhos;

namespace {

constexpr float kNoiseMv = 1.0f;
constexpr float kRailMv = 3108.0f;
// HDR cost, measured on 16D4 with v2.11.0-beta.0's timing fields (2026-12-15):
// per level the RC settle (kVrefSettleUs) and one MCP4725 write over 400 kHz
// I2C, one more write to restore, about 70 us per re-read cell.
constexpr float kCellReadUs = 70.0f;
constexpr float kColSettleUs = 20.0f;  // the scanner's settle_us
constexpr float kDacWriteUs = 190.0f;
constexpr float kLightMinUs = 0.5f, kLightMaxUs = 20.0f;

struct Table {
  size_t rows = 0, points = 0;
  float pts[kCalTableMaxPoints] = {};
  float off[32][kCalTableMaxPoints] = {};
  float on[32][kCalTableMaxPoints] = {};
};

bool loadTable(const char* path, Table& t) {
  std::ifstream f(path);
  std::string key;
  while (f >> key) {
    if (key == "rows") f >> t.rows;
    else if (key == "points") f >> t.points;
    else if (key == "pts") for (size_t i = 0; i < t.points; ++i) f >> t.pts[i];
    else if (key == "row") {
      size_t r;
      f >> r;
      for (size_t i = 0; i < t.points; ++i) f >> t.off[r][i];
      for (size_t i = 0; i < t.points; ++i) f >> t.on[r][i];
    }
  }
  return t.rows > 0 && t.points > 1;
}

void bcAt(const Table& t, size_t r, float vref, float& b, float& c) {
  calTableAt(vref, t.pts, t.off[r], t.on[r], t.points, b, c);
}

struct Reader {
  const Table& t;
  std::mt19937 rng{12345};
  std::normal_distribution<float> noise{0.0f, kNoiseMv};
  explicit Reader(const Table& table) : t(table) {}
  // One cell read at vref: the ADC mV and the conductance the firmware reports.
  float readMv(size_t r, float vref, float g) {
    float b, c;
    bcAt(t, r, vref, b, c);
    float v = b + g * (c - b) / 100.0f + noise(rng);
    return v > kRailMv ? kRailMv : v;
  }
  float toUs(size_t r, float vref, float mv) {
    return conductanceFromTableUs(mv, vref, t.pts, t.off[r], t.on[r], t.points);
  }
  float noiseUs(size_t r, float vref) {
    float b, c;
    bcAt(t, r, vref, b, c);
    return kNoiseMv * 100.0f / (c - b);
  }
};

// v2.10.1's RangeCompensator::endFrame/service, around RangeMath.
struct Legacy {
  float vref = 330.0f, ceiling = 2000.0f;
  uint32_t lastSatMask = 0, lastSatMs = 0, windowStartMs = 0, lastStepMs = 0, framesAtVref = 0,
           settleUntil = 0;
  bool settling = false;
  AutoRangePeakWindow win;
  void endFrame(uint32_t sat, float peak, uint32_t now) {
    lastSatMask = sat;
    if (sat) lastSatMs = now;
    win.add(peak, now);
    ++framesAtVref;
  }
  int service(uint32_t now) {  // 0 hold, 1 drop, 3 raise
    if (settling && static_cast<int32_t>(now - settleUntil) > 0) settling = false;
    const bool fast = lastSatMask != 0 || settling;
    if (!fast && now - lastStepMs < 400) return 0;
    AutoRangeInput in;
    in.currentVrefMv = vref;
    in.saturatedRows = static_cast<size_t>(__builtin_popcount(lastSatMask));
    in.quietMs = now - lastSatMs;
    in.windowPeakMv = win.peakMv();
    in.windowMs = now - windowStartMs;
    in.floorMv = 100.0f;
    in.softFloorMv = kAutoRangeSoftFloorMv;
    in.ceilingMv = ceiling;
    in.framesAtVref = framesAtVref;
    in.settling = settling;
    const float next = std::round(autoRangeNextVrefMv(in));
    if (std::fabs(next - vref) < 0.5f) return 0;
    const bool down = next < vref;
    vref = next;
    win.reset(now);
    windowStartMs = now;
    framesAtVref = 0;
    lastStepMs = now;
    settling = down;
    if (down) settleUntil = now + kAutoRangeSettleMs;
    return down ? 1 : 3;
  }
};

}  // namespace

int main(int argc, char** argv) {
  if (argc < 5) {
    std::fprintf(stderr, "usage: autorange_sim table.txt trace.txt policy out.csv\n");
    return 2;
  }
  static Table table;
  if (!loadTable(argv[1], table)) {
    std::fprintf(stderr, "bad table\n");
    return 2;
  }
  const std::string policy = argv[3];
  std::ifstream tf(argv[2]);
  std::string word;
  size_t rows = 0, cols = 0;
  tf >> word >> rows >> word >> cols;
  const size_t n = rows * cols;
  if (n == 0 || n > kAutoMaxCells || rows > table.rows) {
    std::fprintf(stderr, "bad trace\n");
    return 2;
  }
  FILE* out = std::fopen(argv[4], "w");
  std::fprintf(out, "t_ms,vref_mv,decision,lost,reread,extra_us,l1_mv,l2_mv,light_noise_rel\n");

  Reader rd(table);
  Legacy legacy;
  static AutoRangePolicy pol;
  AutoPolicyConfig cfg;
  const bool isLegacy = policy == "legacy";
  cfg.tablePredict = policy.find("prop") == std::string::npos;
  cfg.hdr = policy.find("hdr") != std::string::npos;
  if (argc > 5) cfg.targetMv = std::strtof(argv[5], nullptr);
  if (argc > 6) cfg.earlyDropMv = std::strtof(argv[6], nullptr);
  pol.configure(cfg);
  GearTable gt;
  gt.pointsMv = table.pts;
  gt.points = table.points;
  gt.off = table.off;
  gt.on = table.on;
  gt.rows = table.rows;
  gt.rowMask = (table.rows >= 32) ? 0xFFFFFFFFu : ((1u << table.rows) - 1u);
  pol.setTable(gt);
  pol.setCeilingMv(2000.0f);
  pol.setGear(pol.gearAtOrBelow(330.0f), 0);

  std::vector<float> g(n);
  std::vector<AutoCell> cells(n);
  uint64_t frames = 0, cellFrames = 0, lostCells = 0, lostFrames = 0, rereadCells = 0, hdrFrames = 0;
  uint64_t lightFrames = 0, lightLow = 0;
  double extraUsSum = 0, extraUsMax = 0, vrefSum = 0;
  uint32_t counts[4] = {};
  std::vector<double> lightRel;
  double t;
  while (tf >> t) {
    for (size_t i = 0; i < n; ++i) tf >> g[i];
    const uint32_t now = static_cast<uint32_t>(t);
    const float vref = isLegacy ? legacy.vref : pol.gearMv(pol.gear());
    ++frames;
    vrefSum += vref;
    uint32_t satMask = 0;
    float peak = 0.0f;
    size_t lost = 0, reread = 0;
    double extraUs = 0;
    float l1mv = 0, l2mv = 0;
    // Main pass.
    std::vector<size_t> want;
    for (size_t i = 0; i < n; ++i) {
      const size_t r = i / cols;
      const float mv = rd.readMv(r, vref, g[i]);
      cells[i].rawMv = mv;
      cells[i].gUs = rd.toUs(r, vref, mv);
      cells[i].code = kCellMain;
      cells[i].gear = static_cast<uint8_t>(pol.gear());
      if (isSaturatedMv(mv)) satMask |= 1u << r;
      peak = std::max(peak, mv);
      if (!isLegacy && pol.wantsReread(mv)) want.push_back(i);
    }
    // HDR re-reads: at most hdrMaxCols columns, two levels.
    if (!isLegacy && !want.empty()) {
      std::vector<size_t> colsWanted;
      for (size_t i : want) {
        const size_t c = i % cols;
        if (std::find(colsWanted.begin(), colsWanted.end(), c) == colsWanted.end()) colsWanted.push_back(c);
      }
      if (colsWanted.size() > cfg.hdrMaxCols) colsWanted.resize(cfg.hdrMaxCols);
      std::vector<size_t> todo;
      for (size_t i : want)
        if (std::find(colsWanted.begin(), colsWanted.end(), i % cols) != colsWanted.end()) todo.push_back(i);
      size_t below = pol.gear();
      std::vector<uint8_t> wantMask(n, 0);
      for (size_t i : todo) wantMask[i] = 1;
      for (int level = 1; level <= 2 && !todo.empty() && below > 0; ++level) {
        size_t lg = level == 1 ? pol.rereadGear(cells.data(), wantMask.data(), rows, cols, below) : 0;
        if (lg >= below) break;
        const float lv = pol.gearMv(lg);
        (level == 1 ? l1mv : l2mv) = lv;
        std::vector<size_t> c2;
        for (size_t i : todo) {
          const size_t c = i % cols;
          if (std::find(c2.begin(), c2.end(), c) == c2.end()) c2.push_back(c);
        }
        extraUs += kVrefSettleUs + kDacWriteUs;
        if (level == 1) extraUs += kDacWriteUs;  // the restore after the last level
        std::vector<size_t> next;
        for (size_t c : c2) {
          extraUs += kColSettleUs;
          for (size_t i : todo) {
            if (i % cols != c) continue;
            extraUs += kCellReadUs;
            const size_t r = i / cols;
            const float mv = rd.readMv(r, lv, g[i]);
            cells[i].rawMv = mv;
            cells[i].gUs = rd.toUs(r, lv, mv);
            cells[i].code = static_cast<uint8_t>(level);
            cells[i].gear = static_cast<uint8_t>(lg);
            ++reread;
            if (isSaturatedMv(mv)) next.push_back(i);
          }
        }
        todo.swap(next);
        std::fill(wantMask.begin(), wantMask.end(), 0);
        for (size_t i : todo) wantMask[i] = 1;
        below = lg;
      }
    }
    for (size_t i = 0; i < n; ++i) {
      const size_t r = i / cols;
      const bool out = isSaturatedMv(cells[i].rawMv);
      if (out) {
        cells[i].code = kCellOutOfRange;
        ++lost;
      }
      if (g[i] >= kLightMinUs && g[i] <= kLightMaxUs && !out) {
        const float readAt = isLegacy ? vref : pol.gearMv(cells[i].gear);
        const double rel = rd.noiseUs(r, readAt) / g[i];
        ++lightFrames;
        lightRel.push_back(rel);
        if (readAt < 330.0f - 0.5f) ++lightLow;
      }
    }
    cellFrames += n;
    lostCells += lost;
    lostFrames += lost > 0;
    rereadCells += reread;
    hdrFrames += reread > 0;
    extraUsSum += extraUs;
    extraUsMax = std::max(extraUsMax, extraUs);
    int decision = 0;
    if (isLegacy) {
      legacy.endFrame(satMask, peak, now);
      decision = legacy.service(now);
    } else {
      decision = static_cast<int>(pol.endFrame(cells.data(), rows, cols, now));
    }
    ++counts[decision];
    std::fprintf(out, "%.0f,%.0f,%d,%zu,%zu,%.0f,%.0f,%.0f,%.4f\n", t, vref, decision, lost, reread, extraUs, l1mv,
                 l2mv, 0.0);
  }
  std::fclose(out);
  std::sort(lightRel.begin(), lightRel.end());
  auto pct = [&](double p) { return lightRel.empty() ? 0.0 : lightRel[static_cast<size_t>(p * (lightRel.size() - 1))]; };
  std::printf(
      "policy=%s frames=%llu lost_cell_frac=%.6f lost_frames=%llu hdr_frames=%llu reread_cells=%llu "
      "extra_us_mean=%.1f extra_us_max=%.0f mean_vref=%.0f light_low_frac=%.4f light_noise_rel_med=%.5f "
      "light_noise_rel_p90=%.5f drops=%u early=%u raises=%u\n",
      policy.c_str(), (unsigned long long)frames, cellFrames ? double(lostCells) / cellFrames : 0.0,
      (unsigned long long)lostFrames, (unsigned long long)hdrFrames, (unsigned long long)rereadCells,
      frames ? extraUsSum / frames : 0.0, extraUsMax, frames ? vrefSum / frames : 0.0,
      lightFrames ? double(lightLow) / lightFrames : 0.0, pct(0.5), pct(0.9), counts[1], counts[2], counts[3]);
  return 0;
}
