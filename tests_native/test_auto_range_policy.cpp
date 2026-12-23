// Auto range v2 (AutoRangePolicy, docs/auto-range-v2-hdr.md) and the range
// TLVs it fills.
#include <cassert>
#include <cmath>
#include <cstdint>
#include <iostream>

#include "AutoRangePolicy.h"
#include "RangeMath.h"

using namespace nhos;

namespace {

constexpr size_t kR = 3, kC = 4, kN = kR * kC;
float gPts[kCalTableMaxPoints] = {100, 125, 150, 200, 250, 330, 450, 550, 700, 1000, 1400, 2000};
float gOff[kR][kCalTableMaxPoints];
float gOn[kR][kCalTableMaxPoints];

// Rfb 20k on every row: C - B = 2 Vref; B a little under Vref.
void makeTable() {
  for (size_t r = 0; r < kR; ++r) {
    for (size_t i = 0; i < 12; ++i) {
      gOff[r][i] = 0.99f * gPts[i] - 8.0f;
      gOn[r][i] = gOff[r][i] + 2.0f * gPts[i];
    }
  }
}

GearTable table(uint32_t rowMask = 0x7) {
  GearTable t;
  t.pointsMv = gPts;
  t.points = 12;
  t.off = gOff;
  t.on = gOn;
  t.rowMask = rowMask;
  t.rows = kR;
  return t;
}

// One cell of conductance g read at gear `gear`, as the scanner would hand it over.
AutoCell read(size_t row, size_t gear, float g) {
  AutoCell c;
  const float b = gOff[row][gear], span = gOn[row][gear] - gOff[row][gear];
  float mv = b + g * span / 100.0f;
  if (mv > 3108.0f) mv = 3108.0f;
  c.rawMv = mv;
  c.gUs = (mv - b) / span * 100.0f;
  c.gear = static_cast<uint8_t>(gear);
  c.code = kCellMain;
  return c;
}

void frame(AutoCell* cells, const float* g, size_t gear) {
  for (size_t i = 0; i < kN; ++i) cells[i] = read(i / kC, gear, g[i]);
}

AutoRangePolicy* fresh(bool hdr, float ceiling = 2000.0f) {
  static AutoRangePolicy p;
  p = AutoRangePolicy();
  AutoPolicyConfig cfg;
  cfg.hdr = hdr;
  p.configure(cfg);
  p.setTable(table());
  p.setCeilingMv(ceiling);
  return &p;
}

void testGears() {
  AutoRangePolicy& p = *fresh(false);
  assert(p.ready() && p.usableGears() == 12);
  p.setCeilingMv(700.0f);
  assert(p.usableGears() == 9);
  p.setCeilingMv(2000.0f);
  assert(p.gearAtOrBelow(124.6f) == 1);  // DAC rounding: still the 125 gear
  assert(p.gearAtOrBelow(340.0f) == 5);
  assert(p.gearAtOrBelow(50.0f) == 0);
  assert(p.onGear(329.0f, 5) && !p.onGear(334.0f, 5));
  assert(p.softFloorGear() == 2);
}

void testPredict() {
  AutoRangePolicy& p = *fresh(false);
  // 10 uS at the 1000 gear: B 982 + 10 * 2000 / 100 = 1182.
  assert(std::fabs(p.predictMv(0, 9, 10.0f, 5) - 1182.0f) < 0.01f);
  assert(p.predictMv(0, 9, kAutoUnknownUs, 5) >= kAutoUnknownUs);
  // Proportional (ablation): the reading at its own gear scaled by the Vref ratio.
  AutoPolicyConfig cfg;
  cfg.tablePredict = false;
  p.configure(cfg);
  const float at330 = gOff[0][5] + 10.0f * 2.0f * 330.0f / 100.0f;
  assert(std::fabs(p.predictMv(0, 9, 10.0f, 5) - at330 * 1000.0f / 330.0f) < 0.05f);
}

void testRaiseInSteps() {
  AutoRangePolicy& p = *fresh(false);
  p.setGear(5, 0);  // 330
  float g[kN];
  for (size_t i = 0; i < kN; ++i) g[i] = 2.0f;  // light everywhere
  AutoCell cells[kN];
  uint32_t t = 0;
  // Nothing within holdMs.
  frame(cells, g, p.gear());
  assert(p.endFrame(cells, kR, kC, t += 16) == AutoDecision::Hold);
  // After it: two gears at a time up to the top (2 uS at 2000: 1972 + 80 < 2400).
  size_t raises = 0;
  while (t < 10000) {
    frame(cells, g, p.gear());
    if (p.endFrame(cells, kR, kC, t += 16) == AutoDecision::Raise) ++raises;
  }
  assert(p.gear() == 11 && raises == 3);  // 330 -> 550 -> 1000 -> 2000
}

void testRaiseStopsAtTarget() {
  AutoRangePolicy& p = *fresh(false);
  p.setGear(5, 0);
  float g[kN] = {};
  g[5] = 40.0f;  // at 1000: 982 + 800 = 1782; at 1400: 1378 + 1120 = 2498 > 2400
  AutoCell cells[kN];
  for (uint32_t t = 16; t < 20000; t += 16) {
    frame(cells, g, p.gear());
    p.endFrame(cells, kR, kC, t);
  }
  assert(p.gearMv(p.gear()) == 1000.0f);
}

void testClipDropThenSettle() {
  AutoRangePolicy& p = *fresh(false);
  p.setGear(11, 0);  // 2000
  float g[kN] = {};
  g[6] = 300.0f;  // clips at 2000; at 150: 140.5 + 900 = 1040.5
  AutoCell cells[kN];
  frame(cells, g, p.gear());
  assert(isSaturatedMv(cells[6].rawMv));
  assert(p.endFrame(cells, kR, kC, 16) == AutoDecision::ClipDrop);
  assert(p.gear() == p.softFloorGear());
  // The next frame reads it: one jump to where it sits at <= 1600 mV.
  frame(cells, g, p.gear());
  assert(p.endFrame(cells, kR, kC, 32) == AutoDecision::Raise);
  // 200: 190 + 1200 = 1390 ok; 250: 239.5 + 1500 = 1739.5 > 1600.
  assert(p.gearMv(p.gear()) == 200.0f);
  assert(p.decisions(AutoDecision::ClipDrop) == 1);
}

// Adaptive readout has no value yet for the first frames at a new gear. With
// the estimate from the raw reading a heavy cell settles; taken as 0 the gear
// went up into the rail and down again every frame.
void testUnmeasuredCellSettles(bool hdr, size_t heavy) {
  AutoRangePolicy& p = *fresh(hdr);
  p.setGear(10, 0);  // 1400
  float g[kN] = {};
  for (size_t c = 0; c < heavy; ++c) g[kC + c] = 500.0f;  // 2 kOhm
  AutoPolicyConfig cfg = p.config();
  cfg.hdrMaxCols = 2;
  p.configure(cfg);
  AutoCell cells[kN];
  size_t last = p.gear(), sameFor = 0, moves = 0;
  for (uint32_t t = 16; t < 5000; t += 16) {
    const size_t gear = p.gear();
    sameFor = gear == last ? sameFor + 1 : 0;
    last = gear;
    frame(cells, g, gear);
    if (sameFor < 8) {  // no live B at this gear yet
      for (size_t i = 0; i < kN; ++i) cells[i].gUs = p.estimateUs(i / kC, gear, cells[i].rawMv);
    }
    p.endFrame(cells, kR, kC, t);
    moves += p.gear() != gear;
  }
  // 200: 190 + 2000 = 2190 <= 2400; 250 reads 2740.
  assert(p.gearMv(p.gear()) == 200.0f);
  assert(moves <= 3);
}

void testEstimate() {
  AutoRangePolicy& p = *fresh(false);
  for (size_t gear : {0, 3, 9}) {
    assert(std::fabs(p.estimateUs(1, gear, read(1, gear, 30.0f).rawMv) - 30.0f) < 0.01f);
  }
  assert(p.estimateUs(1, 3, 10.0f) == 0.0f);  // below B
  p.setTable(table(0x3));
  assert(p.estimateUs(2, 3, 1000.0f) == 0.0f);  // no table
}

void testEarlyDrop() {
  AutoRangePolicy& p = *fresh(false);
  p.setGear(9, 0);  // 1000
  float g[kN] = {};
  g[2] = 90.0f;  // at 1000: 982 + 1800 = 2782 > 2700, not clipped
  AutoCell cells[kN];
  frame(cells, g, p.gear());
  assert(!isSaturatedMv(cells[2].rawMv));
  assert(p.endFrame(cells, kR, kC, 16) == AutoDecision::EarlyDrop);
  // 700: 685 + 1260 = 1945 <= 2400.
  assert(p.gearMv(p.gear()) == 700.0f);
}

void testHdrKeepsTheGear() {
  AutoRangePolicy& p = *fresh(true);
  p.setGear(11, 0);
  float g[kN];
  for (size_t i = 0; i < kN; ++i) g[i] = 2.0f;
  g[6] = 300.0f;
  AutoCell cells[kN];
  frame(cells, g, p.gear());
  assert(p.wantsReread(cells[6].rawMv) && !p.wantsReread(cells[5].rawMv));
  uint8_t want[kN] = {};
  want[6] = 1;
  // Clipped and never seen unclipped: the soft floor.
  const size_t l1 = p.rereadGear(cells, want, kR, kC, p.gear());
  assert(l1 == p.softFloorGear());
  cells[6] = read(1, l1, g[6]);
  cells[6].code = kCellLevel1;
  assert(p.endFrame(cells, kR, kC, 16) == AutoDecision::Hold);
  assert(p.gear() == 11);
  // Next frame: its conductance is known, so the re-read gear is the highest
  // that keeps it at <= 2400 mV: 330 (325 + 1980 = 2305); 450 -> 3137.
  frame(cells, g, p.gear());
  assert(p.rereadGear(cells, want, kR, kC, p.gear()) == 5);
  // No re-read wanted: nothing to do.
  uint8_t none[kN] = {};
  assert(p.rereadGear(cells, none, kR, kC, p.gear()) == p.gear());
}

void testClippedColumnIsReadAgainWhole() {
  AutoRangePolicy& p = *fresh(true);
  p.setGear(11, 0);
  float g[kN];
  for (size_t i = 0; i < kN; ++i) g[i] = 2.0f;
  g[6] = 300.0f;  // clips at the frame's gear
  AutoCell cells[kN];
  frame(cells, g, p.gear());
  uint8_t want[kN] = {};
  want[6] = 1;
  const uint32_t column = 1UL << (6 % kC);
  // Not a column the frame re-reads (over budget): left alone.
  assert(p.widenClippedColumns(cells, want, kR, kC, 0) == 0);
  assert(p.widenClippedColumns(cells, want, kR, kC, column) == kR - 1);
  for (size_t i = 0; i < kN; ++i) assert(want[i] == (i % kC == 6 % kC ? 1 : 0));
  // The light rows do not move the gear the heavy cell asks for.
  uint8_t heavy[kN] = {};
  heavy[6] = 1;
  assert(p.rereadGear(cells, want, kR, kC, p.gear()) == p.rereadGear(cells, heavy, kR, kC, p.gear()));
  // Near the rail but not clipped: the row still holds, its column is right.
  cells[6].rawMv = 2800.0f;
  assert(p.wantsReread(cells[6].rawMv));
  assert(p.widenClippedColumns(cells, heavy, kR, kC, column) == 0);
}

void testColumnSureToClipIsReadOnce() {
  AutoRangePolicy& p = *fresh(true);
  p.setGear(11, 0);
  assert(p.clippedColumns(kR, kC) == 0);  // no frame yet
  float g[kN];
  for (size_t i = 0; i < kN; ++i) g[i] = 2.0f;
  g[6] = 300.0f;
  AutoCell cells[kN];
  frame(cells, g, p.gear());
  cells[6] = read(1, p.softFloorGear(), g[6]);  // re-read, so its conductance is known
  cells[6].code = kCellLevel1;
  assert(p.endFrame(cells, kR, kC, 16) == AutoDecision::Hold);
  assert(p.clippedColumns(kR, kC) == 1UL << (6 % kC));
  assert(p.clippedColumns(kR, kC - 1) == 0);  // another layout
  // Released: read at the frame's gear again.
  g[6] = 2.0f;
  cells[6] = read(1, p.softFloorGear(), g[6]);
  cells[6].code = kCellLevel1;
  p.endFrame(cells, kR, kC, 32);
  assert(p.clippedColumns(kR, kC) == 0);
}

void testHdrOverBudget() {
  AutoRangePolicy& p = *fresh(true);
  AutoPolicyConfig cfg;
  cfg.hdrMaxCols = 2;
  p.configure(cfg);
  p.setGear(9, 0);
  float g[kN] = {};
  g[0] = g[1] = g[2] = 90.0f;  // three columns near the rail, budget 2
  AutoCell cells[kN];
  frame(cells, g, p.gear());
  assert(p.endFrame(cells, kR, kC, 16) == AutoDecision::EarlyDrop);
  assert(p.gearMv(p.gear()) == 700.0f);
}

void testRowsWithoutTableIgnored() {
  AutoRangePolicy& p = *fresh(false);
  p.setTable(table(0x3));  // row 2 has no table (no Rfb: sits at the rail)
  p.setGear(9, 0);
  float g[kN] = {};
  AutoCell cells[kN];
  frame(cells, g, p.gear());
  for (size_t c = 0; c < kC; ++c) cells[2 * kC + c].rawMv = 3108.0f;
  assert(p.endFrame(cells, kR, kC, 16) == AutoDecision::Hold);
  assert(p.gear() == 9);
}

void testSanitize() {
  AutoPolicyConfig cfg;
  assert(cfg.sanitize());  // the defaults are valid
  cfg.targetMv = 9000.0f;
  cfg.earlyDropMv = 100.0f;
  cfg.holdMs = 1;
  cfg.maxRaiseGears = 0;
  cfg.hdrMaxCols = 99;
  assert(!cfg.sanitize());
  assert(cfg.targetMv == 2900.0f && cfg.earlyDropMv == 2900.0f && cfg.holdMs == 100);
  assert(cfg.maxRaiseGears == 1 && cfg.hdrMaxCols == 14);
  AutoPolicyConfig off;
  off.earlyDropMv = 0.0f;
  off.sanitize();
  assert(off.earlyDropMv == 0.0f);  // 0 = off stays off
}

void testTlvs() {
  uint8_t buf[80] = {};
  // Flags: auto + hdr + decision 2 (early drop).
  const uint8_t extra = static_cast<uint8_t>(kRangeFlagHdr | (2u << kRangeDecisionShift));
  assert(encodeRangeTlv(true, true, 2000, 0, buf, sizeof(buf), extra) == 10);
  assert(buf[3] == (kRangeFlagAuto | kRangeFlagHdr | 0x08));
  // Bits outside hdr/decision are not passed through.
  assert(encodeRangeTlv(true, false, 2000, 0, buf, sizeof(buf), 0xFF) == 10);
  assert(buf[3] == (kRangeFlagHdr | kRangeDecisionMask));
  // range_cells: 2 levels, 5 cells -> 2 code bytes.
  const uint16_t levels[2] = {330, 100};
  const uint8_t codes[2] = {0x24, 0x03};  // cell1 = 1, cell2 = 2, cell4 = 3
  assert(encodeRangeCellsTlv(levels, 2, codes, 5, buf, sizeof(buf)) == 2 + 1 + 4 + 2);
  const uint8_t want[9] = {kPacketExtRangeCells, 7, 2, 0x4A, 0x01, 100, 0, 0x24, 0x03};
  for (int i = 0; i < 9; ++i) assert(buf[i] == want[i]);
  assert(encodeRangeCellsTlv(levels, 3, codes, 5, buf, sizeof(buf)) == 0);
  assert(encodeRangeCellsTlv(levels, 2, codes, 5, buf, 8) == 0);
  // v2.0.F's 14 x 14 with both levels fits the extension budget beside the range TLV.
  uint8_t big[49] = {};
  assert(encodeRangeCellsTlv(levels, 2, big, 196, buf, sizeof(buf)) == 56);
  assert(10 + 56 <= kPacketExtensionBudget);
}

}  // namespace

int main() {
  makeTable();
  testGears();
  testPredict();
  testRaiseInSteps();
  testRaiseStopsAtTarget();
  testClipDropThenSettle();
  testUnmeasuredCellSettles(false, 1);
  testUnmeasuredCellSettles(true, 3);  // more columns than HDR re-reads
  testEstimate();
  testEarlyDrop();
  testHdrKeepsTheGear();
  testClippedColumnIsReadAgainWhole();
  testColumnSureToClipIsReadOnce();
  testHdrOverBudget();
  testRowsWithoutTableIgnored();
  testSanitize();
  testTlvs();
  std::cout << "test_auto_range_policy: ok\n";
  return 0;
}
