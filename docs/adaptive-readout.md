# Adaptive readout (v2.12, TIA-CTL v2.0.F)

`set_readout {"adaptive": true}` (`set_range` under its new name). Off by
default; with it off every reading is what v2.11.2 gave. Conductance modes
only (it needs the calibration table); raw mV is never touched.

## Why

A high-resistance cell (1–5 MΩ at 1–2 V Vref) gives a signal of a few mV above
the row's idle reading B. E1 of the auto-range paper (2026-12-20, 16D4) found
three errors of that size, none of which averaging removes:

1. **B drifts from the table.** The table's B is measured once by
   `rfb_measure`; in the scan B sat +0.3 … +1.7 mV above it hours later.
   Live B v1 (beta.1: one idle read per frame) caught about half of it:
   the idle read is 0.4–0.8 mV lower than B in the scan.
2. **Quantisation.** At a fixed Vref 98 % of single reads land on 1–2 whole
   mV values, so a mean over many frames keeps the rounding of one value.
3. **Local slope.** Over a few mV the readings jump by 3–4 mV (same shape on
   the ADC1 rows 2 and 5, another on ADC2 row 11). Found while writing this:
   IDF's ADC curve (`adc_cali_curve_fitting`) floors its first step and each
   of four error terms separately, which alone puts a code-dependent error of
   −1.7 … +3.2 mV on the curve, jumping between neighbouring codes
   (`tests_native/test_adc_curve_fit.cpp`). `fine_adc` evaluates the same
   curve without the integer steps.

At 1000 mV the B drift (+) and the local slope (−) nearly cancelled, which is
why live B v1 looked like it over-corrected there.

An emulation on 16D4 (4.7 MΩ, `paper_autorange/emu_dither.py`) took single
points at 16 Vrefs 1 mV apart: single points were −25 … +71 % off at 1000 mV;
their mean (a dither) +13 %; the mean divided by the local slope −3.4 %. At
2000 mV: −17 … +3.5 %, dithered −5.1 %, /k +4.2 %.

## What it does

- **Dither.** Each frame's Vref is the gear's DAC code plus an offset that
  walks a triangle 0 → +32 → −32 → 0 codes (±25.8 mV), one code a frame
  (128 frames a cycle, about 2 s at 60 fps). The span, 64 codes, is one
  period of the ESP32-S3 ADC's nonlinearity, which repeats every 64 ADC codes
  (about 50 mV): a cell's B and B + signal sit at different places in that
  period, and only a dither over a whole one averages both alike. At ±10 codes
  (until v2.12.0-beta.5) a 1M cell read −7…+13 % off depending on where its
  Vref put it (16D4, 2026-12-22); a single frame still carries that ripple,
  so an accurate value is a mean over a whole cycle (matrix_sample's 2 s is
  one). Every
  HDR re-read level of the frame takes the same offset. The next frame's
  offset is written at the end of a frame (one code: 400 µs to settle against
  the 100 µs Vref filter), so the scan itself waits for nothing. Each cell's
  conductance is computed at the Vref it was actually read at (the DAC code's
  unrounded value), never at the nominal one.
- **Background baseline tracker.** In the idle time after a frame, one slot:
  the DAC to a gear plus a tracker offset (its own triangle, 7 codes a visit),
  settle (800 µs on the frame's gear, 1 ms on another), each row read 3 times
  with no column driven (median), then the DAC back to the next frame's Vref.
  Per row and gear it keeps an exponentially weighted fit (time constant
  3 s, whatever the read rate; at least ≈16 reads when reads are sparse)
  `B_read = b0 + k · x`, x being the true change of B the DAC offset made
  (the offset times the table's dB/dVref there). b0 is live B (relative to
  the table's), k the ADC's local slope. In auto range every other slot goes
  to the gear read longest ago (never-read gears first), so every gear and
  HDR level stays fresh; otherwise all slots stay on the current Vref (an
  off-grid manual Vref gets an extra entry of its own).
- **A cell:** `B = table_B(gear) + b0 + k · x(actual Vref)`; signal = reading
  − B (after `adc_lin` and leak compensation, as before); below 4 mV the
  signal is divided by k, between 4 mV and the dither's amplitude (25.8 mV)
  the weight of 1/k falls linearly, above it k is not used (`adc_lin` covers
  that scale). k is the ADC's slope over the few mV the dither moves B, so it
  says nothing about a larger signal: until v2.12.0-beta.4 it was applied up
  to 64 mV and biased 20–60 mV signals by ±8–18 % (470k–1M at 550–1000 mV,
  2026-12-22). Then G = signal / (C − B) at the actual Vref, as before.
- **At the Vref ceiling** (the limit, or the strap guard's) the dither is not
  clipped: the whole ±32-code triangle moves down so it fits (likewise up at
  the floor). Clipped, the top gear only had offsets on one side, too little
  spread for k, and every small signal there read invalid (1M–4.7M at
  2000 mV, beta.4).
- **Auto range** compares de-dithered readings (`V · Vref_gear / Vref_actual`)
  with its thresholds (a clipped reading stays clipped), and predicts with
  the table's B plus each gear's live shift.
- **matrix_sample** reads its frames the same way (dither, actual Vref) and
  runs a tracker slot every other captured frame (or whenever a fit is
  getting old). Its reply carries each cell's worst status over the capture.

## No fallback

A cell whose row has no table, whose gear's fit is not filled (16 reads) or
older than `max_age_ms` (default 3000), whose small signal needs a k that is
not known yet, or whose ADC read failed, reads **invalid** — its value is 0
and must not be used. A DAC write that fails makes the whole frame invalid.
Nothing is latched: the next frame is judged anew, so a cell recovers as soon
as the tracker catches up. The other statuses: **over** (clipped even at the
lowest level it was read at: a lower bound) and **under** (signal below
`under_mv`, default 1 mV: the value is still the measurement). They go out in
the `cell_status` TLV (spec/PROTOCOL.md 3.1) and into the recordings'
`cell_status` column; a frame without the TLV is all ok.

The tracker never takes a frame's time on its own: a slot runs only when it
ends (with its settle) before the next frame is due, and only as often as the
pacer allows. The pacer (v2.12.0-beta.3 on 16D4: a slot nearly every frame
pushed the next frame late, 59 → 57 fps, because the cost check missed the
loop's other work) judges each slot by its effect: the next frame's start
lateness against that of frames after no slot. Within 0.3 ms: the gap between
slots shrinks by a frame; later: it doubles (up to 64 frames). One frame in 8
goes without a slot to keep that reference measured. So the tracker takes as
many slots as leave the frame rate where it would be without it (a 60 fps
target that runs at 59 stays at 59). Only when a fit is half
way to `max_age_ms` (or not filled) may it delay the next frame, and then only
so far that frames still start at least `fps_floor` (default 45) times a
second. If even that does not fit, the slot is skipped and counted.
v2.12.1: when the fit is one that frames use now (their own gear, or one HDR
re-reads at), the limit is a third longer (`trackerSlotAllowed`). A 14x13
matrix with four clipping columns fills 16 of the 22 ms, so it never got a
slot: 0.8 a second, up to a quarter of the cells of those columns invalid.

## Settings and status

`set_readout` keys (persisted, key `rng_rdo`): `adaptive`, `dither` (true),
`local_slope` (true), `fine_adc` (true), `max_age_ms` (3000), `fps_floor`
(45), `under_mv` (1.0; 0 = never), `diag_col` (−1). `{"detail": true}` adds
the tracker's whole table (`readout_detail`: per entry and row `shift_mv`,
`k`, `age_ms`, `n`). Turning `adaptive` or `fine_adc` over, `adc_lin`, a new
table and a reboot all empty the tracker.

**Auto range carries it (v2.12.0-beta.7).** `set_range`/`set_readout` with
`mode: "auto"` turns `adaptive` on; auto together with `adaptive: false` is
refused (`range_auto_requires_adaptive`), and a board saved in auto with
adaptive off by an earlier beta gets it at boot. The apps show one choice,
**Auto range**, whose hint lists what it turns on; `adaptive` on its own
(conductance, fixed Vref) is offered only in developer mode.

**Vref floor 50 mV (beta.7, was 100).** The calibration grid starts at
50 mV (125 dropped to stay within 12 points). Auto range goes no lower than
the table's first point, so a board calibrated before beta.7 stays at
100 mV until `rfb_measure` runs again. Near the floor the dither's amplitude
shrinks to the room left below the base (`ditherWindow`: at the floor
itself, none) instead of lifting the base, and
the local slope's blend tops out at that frame's real dither amplitude, not
25.8 mV.

`status.range.readout`: the settings; `active`; the frame just read
(`dither_offset_codes`, `frame_vref_actual_mv`); frame start-to-start time
(`frame_period_us`, `frame_period_max_us`, `floor_misses`); the tracker
(`tracker_slots`, `_forced`, `_skips`, `_fails`, `_last_us`, `_max_us`,
`_cost_us`, `_sum_ms`; the pacer's `tracker_gap`, `_backoffs`,
`_usual_late_us`); cell counts since boot (`invalid_frames`,
`invalid_cells`, `under_cells`, `over_cells`); per row at the current Vref
`live_b_shift_mv`, `local_slope_k`, `baseline_age_ms`.

`diag_col` (an open column): every 4th tracker slot on the current gear also
reads each row with that column driven, and keeps the mean of that read
minus the fit's B (`diag_driven_minus_idle_mv`). This is the open question of
live B v1: whether B in the scan (a column driven, no cell) differs from the
idle read. If it does, the tracker can read B that way instead.

## Still to check on hardware (16D4, pre-registered)

- fixed Vref, 470k–4.7M: median |error| of the high-R cells ≤ 5 %;
  10k: on − off ≤ 0.1 pp; frame rate at 60 fps target: loss ≤ 2 %;
- auto range 10k → 1M → 4.7M; HDR with 10k and 4.7M on one row together;
- overload: cells go invalid and recover;
- worst case (largest matrix, every HDR level): ≥ 45 fps, else 30 and say so;
- ADC1 rows (0–9) for the paper; ADC2 rows reported apart.

## v2.12.0-beta.8: HDR gears kept fresh, column series resistance

- **Tracker priority.** The tracker used to refresh, every other slot, whichever
  usable gear was read longest ago. With 12 gears that left a gear up to ~3.4 s
  old (A6DC, 2026-12-22) — past `max_age_ms` (3 s) — and HDR level 2, which is
  always the floor (50 mV), read invalid in most frames (330–2k cells: 150–460
  invalid frames in 10 s). A gear HDR used within the last 2 s now gets the odd
  slots once its B is a quarter of `max_age_ms` old (oldest first), and the even
  slots too while the frame's own gear is still fresh; the round robin over the
  rest runs when those are fresh.
- **Column series resistance** (`set_range {"col_series_ohm": 0..200}`,
  persisted, `range.col_series_ohm`; v2.0.F default 25 Ω, other boards 0). The
  column driver's on-resistance is in series with every cell and the calibration
  network (its own switch) does not see it, so a cell of R read 1/(R + Rs):
  A6DC 330 Ω–2k at 100–200 mV fit Rs = 23–31 Ω. Conductance is now
  G / (1 − G·Rs), in both the fixed-Vref and the adaptive path. 50 mV keeps a
  further ≈ −3 % gain error on cells far above the calibration resistor's
  signal (cause open).

## v2.12.0-beta.9: low-end ADC correction, Vref tail, one status shorter

- **Low-end correction.** `rfb_measure` adds a sweep of B and C from 50 to
  300 mV in 5 mV steps and fits, per row, a correction g of the ADC below the
  linearisation's reach, the network's ratio and the ADC's offset together
  (`adcLowFit`). Each table point is then the line through the readings around
  it (`lineAtZero`): the ADC's error is a fixed pattern a few mV wide, so other
  voltages average it and repeats do not. `range.adc_low`, `adc_low_rows`. The
  calibration takes 45-55 s and must be done again: a table without the
  correction works as before and reports `range.calibration_outdated: true`.
- **Vref tail.** The Vref node lacks about 0.17 % of a DAC step just after it,
  gone with 0.8 ms (`VrefTail`, constants fitted on 16D4). HDR's low levels
  follow a large step, so the actual Vref used for conductance includes it.
- **Repeating a calibration at once** reads 470 ohm at 50 mV 0.3-0.6 % lower;
  calibrations 3 to 25 min after start agree within about 0.2 % (16D4,
  2026-12-22). Leave a few minutes between two.
- **Known:** a 1.5 s `matrix_sample` now and then holds one frame of a
  connected cell marked "under"; the stream has not shown it. Cause open.
