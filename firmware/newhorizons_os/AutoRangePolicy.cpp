#include "AutoRangePolicy.h"

namespace nhos {

namespace {
// The calibration resistor's conductance: C - B is the reading of 100 uS.
constexpr float kCalUs = 1.0e6f / kCalResistorOhm;
}  // namespace

bool AutoPolicyConfig::sanitize() {
  const AutoPolicyConfig before = *this;
  auto clampF = [](float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); };
  targetMv = clampF(targetMv, 500.0f, 2900.0f);
  settleTargetMv = clampF(settleTargetMv, 500.0f, targetMv);
  if (earlyDropMv != 0.0f) {
    earlyDropMv = clampF(earlyDropMv, targetMv, 2990.0f);
  }
  holdMs = holdMs < 100 ? 100 : (holdMs > 60000 ? 60000 : holdMs);
  maxRaiseGears = maxRaiseGears < 1 ? 1 : (maxRaiseGears > 11 ? 11 : maxRaiseGears);
  hdrMaxCols = hdrMaxCols < 1 ? 1 : (hdrMaxCols > 14 ? 14 : hdrMaxCols);
  return before.targetMv == targetMv && before.settleTargetMv == settleTargetMv &&
         before.earlyDropMv == earlyDropMv && before.holdMs == holdMs && before.maxRaiseGears == maxRaiseGears &&
         before.hdrMaxCols == hdrMaxCols;
}

void AutoRangePolicy::setTable(const GearTable& table) {
  const float keepMv = ready() ? gearMv(gear_) : 0.0f;
  table_ = table;
  if (table_.pointsMv == nullptr || table_.off == nullptr || table_.on == nullptr ||
      table_.points > kCalTableMaxPoints) {
    table_.points = 0;
  }
  for (size_t i = 0; i < kAutoMaxCells; ++i) {
    lastKnown_[i] = false;
    lastG_[i] = 0.0f;
    winCur_[i] = winPrev_[i] = 0.0f;
  }
  haveWindow_ = false;
  settling_ = false;
  frameRows_ = frameCols_ = 0;
  setCeilingMv(ceilingMv_);
  gear_ = keepMv > 0.0f ? gearAtOrBelow(keepMv) : 0;
}

void AutoRangePolicy::setCeilingMv(float mv) {
  ceilingMv_ = mv;
  usable_ = 0;
  for (size_t g = 0; g < table_.points; ++g) {
    if (table_.pointsMv[g] <= mv + 0.5f) {
      usable_ = g + 1;
    }
  }
  if (usable_ == 0 && table_.points > 0) {
    usable_ = 1;  // a ceiling below the lowest point still leaves the floor
  }
  if (usable_ > 0 && gear_ >= usable_) {
    gear_ = usable_ - 1;
  }
}

size_t AutoRangePolicy::softFloorGear() const {
  for (size_t g = 0; g < usable_; ++g) {
    if (table_.pointsMv[g] >= kAutoRangeSoftFloorMv - 0.5f) {
      return g;
    }
  }
  return 0;
}

size_t AutoRangePolicy::gearAtOrBelow(float mv) const {
  size_t best = 0;
  for (size_t g = 0; g < usable_; ++g) {
    if (table_.pointsMv[g] <= mv + kGearToleranceMv) {
      best = g;
    }
  }
  return best;
}

bool AutoRangePolicy::onGear(float mv, size_t g) const {
  if (g >= usable_) {
    return false;
  }
  const float d = mv - table_.pointsMv[g];
  return d <= kGearToleranceMv && d >= -kGearToleranceMv;
}

void AutoRangePolicy::setGear(size_t g, uint32_t nowMs) {
  gear_ = usable_ == 0 ? 0 : (g < usable_ ? g : usable_ - 1);
  changedMs_ = nowMs;
  settling_ = false;
}

float AutoRangePolicy::predictMv(size_t row, size_t g, float gUs, size_t fromGear) const {
  if (row >= table_.rows || row >= 32 || (table_.rowMask & (1UL << row)) == 0 || g >= table_.points) {
    return 0.0f;
  }
  if (!(gUs < kAutoUnknownUs)) {
    return kAutoUnknownUs;
  }
  const float* off = table_.off[row];
  const float* on = table_.on[row];
  const float span = on[g] - off[g];
  if (config_.tablePredict || fromGear >= table_.points) {
    const float live = table_.shift != nullptr ? table_.shift[row][g] : 0.0f;
    return off[g] + live + gUs * span / kCalUs;
  }
  // Ablation: the reading at the gear it was taken, scaled by the Vref ratio.
  const float atFrom = off[fromGear] + gUs * (on[fromGear] - off[fromGear]) / kCalUs;
  return atFrom * table_.pointsMv[g] / table_.pointsMv[fromGear];
}

float AutoRangePolicy::estimateUs(size_t row, size_t g, float rawMv) const {
  if (!rowInTable(row) || g >= table_.points) {
    return 0.0f;
  }
  const float span = table_.on[row][g] - table_.off[row][g];
  const float live = table_.shift != nullptr ? table_.shift[row][g] : 0.0f;
  const float signal = rawMv - table_.off[row][g] - live;
  return span > 0.0f && signal > 0.0f ? signal / span * kCalUs : 0.0f;
}

bool AutoRangePolicy::wantsReread(float rawMv) const {
  if (!config_.hdr) {
    return false;
  }
  return isSaturatedMv(rawMv) || (config_.earlyDropMv > 0.0f && rawMv > config_.earlyDropMv);
}

size_t AutoRangePolicy::rereadGear(const AutoCell* cells, const uint8_t* want, size_t rows, size_t cols,
                                   size_t belowGear) const {
  if (belowGear == 0 || cells == nullptr || want == nullptr) {
    return belowGear;
  }
  size_t level = belowGear - 1;
  const size_t soft = softFloorGear();
  bool any = false;
  for (size_t i = 0; i < rows * cols && i < kAutoMaxCells; ++i) {
    if (!want[i]) {
      continue;
    }
    any = true;
    const size_t row = i / cols;
    float g = 0.0f;
    size_t from = cells[i].gear;
    bool known = false;
    if (!isSaturatedMv(cells[i].rawMv)) {
      g = cells[i].gUs;
      known = true;
    } else if (lastKnown_[i]) {
      g = lastG_[i];
      from = lastGear_[i];
      known = true;
    }
    size_t pick = 0;
    if (known) {
      for (size_t c = belowGear; c-- > 0;) {
        if (predictMv(row, c, g, from) <= config_.targetMv) {
          pick = c;
          break;
        }
      }
    } else {
      pick = soft < belowGear ? soft : belowGear - 1;
    }
    level = pick < level ? pick : level;
  }
  return any ? level : belowGear;
}

size_t AutoRangePolicy::widenClippedColumns(const AutoCell* cells, uint8_t* want, size_t rows, size_t cols,
                                            uint32_t colMask) const {
  size_t added = 0;
  if (cells == nullptr || want == nullptr || rows * cols > kAutoMaxCells) {
    return added;
  }
  for (size_t c = 0; c < cols && c < kAutoMaxCols; ++c) {
    if ((colMask & (1UL << c)) == 0) {
      continue;
    }
    bool clipped = false;
    for (size_t r = 0; r < rows && !clipped; ++r) {
      const size_t i = r * cols + c;
      clipped = want[i] != 0 && isSaturatedMv(cells[i].rawMv);
    }
    for (size_t r = 0; clipped && r < rows; ++r) {
      const size_t i = r * cols + c;
      if (want[i] == 0 && rowInTable(r)) {
        want[i] = 1;
        ++added;
      }
    }
  }
  return added;
}

uint32_t AutoRangePolicy::clippedColumns(size_t rows, size_t cols) const {
  if (!config_.hdr || !ready() || gear_ == 0 || rows == 0 || rows != frameRows_ || cols != frameCols_) {
    return 0;
  }
  const uint32_t mask = columnsAbove(gear_, kSaturationMv + kClipSureMv, frameG_, frameGear_, rows, cols);
  return static_cast<size_t>(__builtin_popcount(mask)) <= budget() ? mask : 0;
}

uint32_t AutoRangePolicy::columnsAbove(size_t g, float thresholdMv, const float* gUs, const uint8_t* fromGear,
                                       size_t rows, size_t cols) const {
  uint32_t mask = 0;
  for (size_t r = 0; r < rows; ++r) {
    for (size_t c = 0; c < cols && c < kAutoMaxCols; ++c) {
      const size_t i = r * cols + c;
      if (i >= kAutoMaxCells || (mask & (1UL << c)) != 0) {
        continue;
      }
      if (predictMv(r, g, gUs[i], fromGear[i]) > thresholdMv) {
        mask |= (1UL << c);
      }
    }
  }
  return mask;
}

bool AutoRangePolicy::fits(size_t g, float thresholdMv, const float* gUs, const uint8_t* fromGear, size_t rows,
                           size_t cols) const {
  return static_cast<size_t>(__builtin_popcount(columnsAbove(g, thresholdMv, gUs, fromGear, rows, cols))) <=
         budget();
}

size_t AutoRangePolicy::highestFitting(size_t top, float thresholdMv, const float* gUs, const uint8_t* fromGear,
                                       size_t rows, size_t cols) const {
  for (size_t g = top + 1; g-- > 0;) {
    if (fits(g, thresholdMv, gUs, fromGear, rows, cols)) {
      return g;
    }
  }
  return 0;
}

void AutoRangePolicy::rollWindow(uint32_t nowMs) {
  if (!haveWindow_) {
    windowStartMs_ = nowMs;
    haveWindow_ = true;
    return;
  }
  const uint32_t age = nowMs - windowStartMs_;
  if (age < config_.holdMs) {
    return;
  }
  const bool keep = age < 2 * config_.holdMs;
  for (size_t i = 0; i < kAutoMaxCells; ++i) {
    winPrev_[i] = keep ? winCur_[i] : 0.0f;
    winCur_[i] = 0.0f;
  }
  windowStartMs_ = nowMs;
}

AutoDecision AutoRangePolicy::endFrame(const AutoCell* cells, size_t rows, size_t cols, uint32_t nowMs) {
  if (!ready() || cells == nullptr || rows * cols > kAutoMaxCells || cols > kAutoMaxCols) {
    return AutoDecision::Hold;
  }
  const size_t n = rows * cols;
  rollWindow(nowMs);
  bool lost = false;
  for (size_t i = 0; i < n; ++i) {
    const AutoCell& cell = cells[i];
    if (!rowInTable(i / cols)) {
      frameG_[i] = 0.0f;  // no feedback: sits at the rail, says nothing
      frameGear_[i] = cell.gear;
      continue;
    }
    const bool out = cell.code == kCellOutOfRange || isSaturatedMv(cell.rawMv);
    lost = lost || out;
    frameG_[i] = out ? kAutoUnknownUs : (cell.gUs > 0.0f ? cell.gUs : 0.0f);
    frameGear_[i] = cell.gear;
    if (!out) {
      lastG_[i] = frameG_[i];
      lastGear_[i] = cell.gear;
      lastKnown_[i] = true;
    }
    if (frameG_[i] >= winCur_[i]) {
      winCur_[i] = frameG_[i];
      winGear_[i] = cell.gear;  // where the window's peak was read (proportional ablation)
    }
    winMax_[i] = winCur_[i] > winPrev_[i] ? winCur_[i] : winPrev_[i];
  }
  frameRows_ = rows;
  frameCols_ = cols;
  const size_t top = usable_ - 1;
  size_t next = gear_;
  AutoDecision why = AutoDecision::Hold;

  // 1. Cells lost (clipped where they were read last) beyond what re-reads can
  //    cover: straight down, to the soft floor first, then the floor.
  if (lost && !fits(gear_, kAutoUnknownUs * 0.5f, frameG_, frameGear_, rows, cols)) {
    const size_t soft = softFloorGear();
    next = gear_ > soft ? soft : 0;
    if (next < gear_) {
      why = AutoDecision::ClipDrop;
      settling_ = true;
    }
  } else if (settling_) {
    // 2. The frame after a clip drop read every cell: jump back at once.
    settling_ = false;
    const size_t best = highestFitting(top, config_.settleTargetMv, frameG_, frameGear_, rows, cols);
    if (best > gear_) {
      next = best;
      why = AutoDecision::Raise;
    }
  } else if (config_.earlyDropMv > 0.0f && !fits(gear_, config_.earlyDropMv, frameG_, frameGear_, rows, cols)) {
    // 3. Early drop: more cells near the rail than re-reads cover.
    const size_t best = gear_ > 0 ? highestFitting(gear_ - 1, config_.targetMv, frameG_, frameGear_, rows, cols) : 0;
    if (best < gear_) {
      next = best;
      why = AutoDecision::EarlyDrop;
    }
  } else if (static_cast<uint32_t>(nowMs - changedMs_) >= config_.holdMs &&
             (!haveDrop_ || static_cast<uint32_t>(nowMs - droppedMs_) >= config_.holdMs) && gear_ < top) {
    // 4. Raise on the window's highest conductances, a few gears at a time.
    const size_t best = highestFitting(top, config_.targetMv, winMax_, winGear_, rows, cols);
    const size_t cap = gear_ + config_.maxRaiseGears;
    const size_t to = best < cap ? best : cap;
    if (to > gear_) {
      next = to;
      why = AutoDecision::Raise;
    }
  }
  if (next != gear_) {
    if (next < gear_) {
      droppedMs_ = nowMs;
      haveDrop_ = true;
    }
    gear_ = next;
    changedMs_ = nowMs;
  }
  ++counts_[static_cast<size_t>(why)];
  return why;
}

}  // namespace nhos
