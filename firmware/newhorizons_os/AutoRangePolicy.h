#pragma once

// Auto range v2 (v2.0.F, conductance output): gears, table prediction, an early
// drop before the rail and same-frame re-reads of the heavy cells (HDR).
// Design: docs/auto-range-v2-hdr.md. Plain C++ (no Arduino): the firmware's
// RangeCompensator and the native simulator (tests_native/autorange_sim.cpp)
// run this same code.

#include <cstddef>
#include <cstdint>

#include "RangeMath.h"

namespace nhos {

// What a cell's value in a frame is (2 bits each in the range_cells TLV).
enum : uint8_t {
  kCellMain = 0,      // read at the frame's gear
  kCellLevel1 = 1,    // re-read at the first lower gear
  kCellLevel2 = 2,    // re-read again at the floor
  kCellOutOfRange = 3 // clipped where it was read last: the value is a lower bound
};

// What the policy did after a frame (range TLV flags bits 2-3).
enum class AutoDecision : uint8_t { Hold = 0, ClipDrop = 1, EarlyDrop = 2, Raise = 3 };

// Gear Vrefs come back from the DAC rounded to a code (< 1 mV off): a Vref
// within this of a table point is that gear.
static constexpr float kGearToleranceMv = 2.0f;

struct AutoPolicyConfig {
  bool legacy = false;           // RangeCompensator keeps v2.10.1's rule; this class is not used
  bool tablePredict = true;      // false: Vout scales with Vref (v2.10.1's assumption), for ablation
  float targetMv = 2400.0f;      // the peak a raise aims for (sim 2026-12-15: 2000 never reaches the top gear)
  float settleTargetMv = 1600.0f;// the jump back after a clip drop
  float earlyDropMv = 2700.0f;   // a cell above this: drop or re-read before it clips (0 = off)
  uint32_t holdMs = 1000;        // quiet time before a raise, and between raises
  uint8_t maxRaiseGears = 2;     // gears a raise may climb at once
  bool hdr = true;               // re-read the heavy cells in the same frame
  uint8_t hdrMaxCols = 4;        // columns a frame may re-read; more and the frame's gear drops

  // Out-of-range values back to something usable; false when anything changed.
  bool sanitize();
};

// The calibration table the gears come from: one Vref per gear, ascending, and
// per row the readings off (B) and on (C) at each. Rows outside rowMask have no table.
struct GearTable {
  const float* pointsMv = nullptr;
  size_t points = 0;
  const float (*off)[kCalTableMaxPoints] = nullptr;
  const float (*on)[kCalTableMaxPoints] = nullptr;
  uint32_t rowMask = 0;
  size_t rows = 0;
  // Adaptive readout: per row and gear, live B minus the table's B (mV), which
  // predictions add to the table's B. Null (or all 0): the table as measured.
  const float (*shift)[kCalTableMaxPoints] = nullptr;
};

// One cell at the end of a frame, after any re-reads.
struct AutoCell {
  float gUs = 0.0f;      // the conductance it reported
  float rawMv = 0.0f;    // the ADC reading that conductance came from
  uint8_t code = kCellMain;
  uint8_t gear = 0;      // the gear it was read at last
};

// How far past clipping a prediction must be to skip the read at the frame's
// gear: more than the dither (+-26 mV of Vref) moves a reading at the rail.
static constexpr float kClipSureMv = 150.0f;

static constexpr size_t kAutoMaxCells = 196;  // v2.0.F: 14 x 14
static constexpr size_t kAutoMaxCols = 32;
static constexpr float kAutoUnknownUs = 1e30f;  // clipped: no upper bound on G

class AutoRangePolicy {
 public:
  void configure(const AutoPolicyConfig& config) { config_ = config; }
  const AutoPolicyConfig& config() const { return config_; }

  // A new table (or none). Keeps the gear if it still exists, else the nearest
  // below. Forgets every cell's history.
  void setTable(const GearTable& table);
  // The highest Vref auto may use (strap ceiling / table top).
  void setCeilingMv(float mv);
  bool ready() const { return usable_ > 0; }

  size_t gear() const { return gear_; }
  size_t usableGears() const { return usable_; }
  float gearMv(size_t g) const { return g < table_.points ? table_.pointsMv[g] : 0.0f; }
  size_t softFloorGear() const;  // the lowest gear at or above kAutoRangeSoftFloorMv
  // The highest usable gear at or below mv (0 when mv is below every gear);
  // within kGearToleranceMv counts as on it.
  size_t gearAtOrBelow(float mv) const;
  // True when mv is that usable gear's Vref (within kGearToleranceMv).
  bool onGear(float mv, size_t g) const;
  // Jump to a gear (set_vref while in auto, entering auto): clears the timers.
  void setGear(size_t g, uint32_t nowMs);

  // Where a cell of `row` with conductance gUs, read at gear `fromGear`, would
  // read at gear `g`. kAutoUnknownUs predicts above any rail.
  float predictMv(size_t row, size_t g, float gUs, size_t fromGear) const;
  // The other way round: the conductance a reading at gear `g` stands for, by
  // the table alone. For a cell that could not be measured (adaptive readout
  // has no live B for a gear it just moved to): its value is 0, which taken as
  // "nothing on it" sent auto range straight back up into the rail, every
  // frame, so the live B never filled (16D4 with 2 kOhm, 2026-12-23).
  float estimateUs(size_t row, size_t g, float rawMv) const;

  // HDR, during a frame. A cell read at the frame's gear wants a re-read when
  // it clipped or sits above earlyDropMv.
  bool wantsReread(float rawMv) const;
  // The gear to re-read the cells marked in `want` at (row-major, rows x
  // cols): the highest gear below `belowGear` where each one's predicted
  // reading stays at or below targetMv. A cell's conductance comes from its
  // read in `cells` when that did not clip, else from its last unclipped frame;
  // with neither, the soft floor. Returns belowGear when there is no lower gear.
  size_t rereadGear(const AutoCell* cells, const uint8_t* want, size_t rows, size_t cols, size_t belowGear) const;
  // A row that clips no longer holds its input at Vref, and through the
  // calibration resistors (one per row, all on one node that floats outside a
  // calibration) it pulls every other row read in the same column: an empty
  // cell beside 10 kOhm at 2000 mV read 2 uS (16D4, 2026-12-23). So in the
  // columns of colMask where a wanted cell clipped, marks every row in `want`:
  // read again at a Vref where nothing clips. Returns the cells it added.
  size_t widenClippedColumns(const AutoCell* cells, uint8_t* want, size_t rows, size_t cols, uint32_t colMask) const;
  // The columns (bit per column) the coming frame need not read at its own gear:
  // by the last frame's conductances a cell there would clip, so every row of
  // it is read once, at the re-read's Vref (reading it twice cost 1 ms a
  // column, which the baseline tracker needs). 0 when nothing is known, there is no lower gear, or
  // they are more than a frame may re-read.
  uint32_t clippedColumns(size_t rows, size_t cols) const;
  // Rows the table covers (rows outside it have no feedback and never count).
  bool rowInTable(size_t row) const { return row < table_.rows && row < 32 && (table_.rowMask & (1UL << row)); }

  // After the frame: the next gear and why. cells row-major, rows x cols.
  AutoDecision endFrame(const AutoCell* cells, size_t rows, size_t cols, uint32_t nowMs);

  // Counters since boot (status).
  uint32_t decisions(AutoDecision d) const { return counts_[static_cast<size_t>(d)]; }

 private:
  // Columns that would hold a cell above thresholdMv at gear g (bit per column);
  // a cell with kAutoUnknownUs counts at every gear.
  uint32_t columnsAbove(size_t g, float thresholdMv, const float* gUs, const uint8_t* fromGear, size_t rows,
                        size_t cols) const;
  bool fits(size_t g, float thresholdMv, const float* gUs, const uint8_t* fromGear, size_t rows,
            size_t cols) const;
  // The highest gear <= top that fits; 0 when none does.
  size_t highestFitting(size_t top, float thresholdMv, const float* gUs, const uint8_t* fromGear, size_t rows,
                        size_t cols) const;
  uint8_t budget() const { return config_.hdr ? config_.hdrMaxCols : 0; }
  void rollWindow(uint32_t nowMs);

  AutoPolicyConfig config_;
  GearTable table_;
  float ceilingMv_ = 0.0f;
  size_t usable_ = 0;
  size_t gear_ = 0;
  bool settling_ = false;     // dropped on a clip: the next frame jumps back at once
  uint32_t changedMs_ = 0;    // the gear last moved
  uint32_t droppedMs_ = 0;    // the last drop
  bool haveDrop_ = false;
  uint32_t windowStartMs_ = 0;
  bool haveWindow_ = false;
  // Per cell: the last unclipped conductance and the gear it was read at, and
  // the highest conductance of this and the previous holdMs bucket.
  float lastG_[kAutoMaxCells] = {};
  uint8_t lastGear_[kAutoMaxCells] = {};
  bool lastKnown_[kAutoMaxCells] = {};
  float winCur_[kAutoMaxCells] = {};
  float winPrev_[kAutoMaxCells] = {};
  float winMax_[kAutoMaxCells] = {};
  uint8_t winGear_[kAutoMaxCells] = {};
  float frameG_[kAutoMaxCells] = {};
  uint8_t frameGear_[kAutoMaxCells] = {};
  size_t frameRows_ = 0;      // the layout frameG_ is of; 0 = no frame yet
  size_t frameCols_ = 0;
  uint32_t counts_[4] = {};
};

}  // namespace nhos
