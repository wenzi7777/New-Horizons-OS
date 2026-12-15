#!/usr/bin/env python3
"""Inputs for autorange_sim (docs/auto-range-v2-hdr.md section 8).

prep.py table <cal.json> <out.txt>
    The board's calibration table, extended to the v2.9 grid (1000/1400/2000)
    the way the firmware does above its measured points: B linear in Vref, C - B
    proportional to Vref (fitted on the top 4 measured points).
prep.py recording <stream.csv> <out.txt>
    True conductances from a recording made in auto (unit uS): cells clipped in
    a frame (raw >= 3000 mV) are filled in by linear interpolation in time
    between that cell's unclipped readings.
prep.py synth <name> <rows> <cols> <out.txt>
    Synthetic loads: heavy1, ramp, multi6, light.
"""
import csv
import json
import random
import sys

GRID = [100, 125, 150, 200, 250, 330, 450, 550, 700, 1000, 1400, 2000]


def fit_line(xs, ys):
    n = len(xs)
    mx, my = sum(xs) / n, sum(ys) / n
    sxx = sum((x - mx) ** 2 for x in xs)
    k = sum((x - mx) * (y - my) for x, y in zip(xs, ys)) / sxx
    return k, my - k * mx


def table(cal_path, out_path):
    d = json.load(open(cal_path))
    pts = d["points_mv"]
    off_all, on_all = d["table"]["off_mv"], d["table"]["on_mv"]
    rows = len(off_all)
    with open(out_path, "w") as f:
        f.write(f"rows {rows}\npoints {len(GRID)}\npts {' '.join(map(str, GRID))}\n")
        for r in range(rows):
            off, on = off_all[r], on_all[r]
            ko, bo = fit_line(pts[-4:], off[-4:])
            span = [(c - b) / v for v, b, c in zip(pts[-4:], off[-4:], on[-4:])]
            ratio = sum(span) / len(span)
            o, c = [], []
            for v in GRID:
                if v in pts:
                    i = pts.index(v)
                    o.append(off[i])
                    c.append(on[i])
                else:
                    b = ko * v + bo
                    o.append(b)
                    c.append(b + ratio * v)
            f.write(f"row {r} {' '.join(f'{x:.2f}' for x in o)} {' '.join(f'{x:.2f}' for x in c)}\n")


def recording(stream_path, out_path):
    rd = csv.reader(open(stream_path))
    h = next(rd)
    pi, ri = h.index("p0"), h.index("r0")
    n = ri - pi
    frames = []
    for x in rd:
        if x[h.index("unit")] != "uS":
            continue
        t = float(x[0]) * 1000.0
        g = [float(v) for v in x[pi:pi + n]]
        raw = [float(v) for v in x[ri:ri + n]]
        frames.append((t, g, [v >= 3000.0 for v in raw]))
    # 14 rows x 10 cols on 16D4 (its layout); n = rows * cols.
    rows, cols = 14, n // 14
    for i in range(n):
        last = None
        k = 0
        while k < len(frames):
            if not frames[k][2][i]:
                last = k
                k += 1
                continue
            j = k
            while j < len(frames) and frames[j][2][i]:
                j += 1
            a = frames[last][1][i] if last is not None else 0.0
            b = frames[j][1][i] if j < len(frames) else a
            peak = max(a, b) * 1.3  # it clipped: at least a bit above its neighbours
            for m in range(k, j):
                frames[m][1][i] = peak
            k = j
    t0 = frames[0][0]
    with open(out_path, "w") as f:
        f.write(f"rows {rows} cols {cols}\n")
        for t, g, _ in frames:
            f.write(f"{t - t0:.0f} {' '.join(f'{v:.3f}' for v in g)}\n")


def synth(name, rows, cols, out_path, fps=60.0):
    rnd = random.Random(7)
    base = [rnd.uniform(0.6, 6.0) for _ in range(rows * cols)]
    dur = {"heavy1": 40, "ramp": 45, "multi6": 40, "light": 30}[name]
    heavy1 = (rows // 2) * cols + cols // 2
    multi = [((r * 2) % rows) * cols + c for r, c in zip(range(6), range(0, cols, max(1, cols // 6)))][:6]

    def press(t, t_on, t_off, peak, rise=0.2):
        if t < t_on or t > t_off + rise:
            return 0.0
        if t < t_on + rise:
            return peak * (t - t_on) / rise
        if t > t_off:
            return peak * (1 - (t - t_off) / rise)
        return peak

    with open(out_path, "w") as f:
        f.write(f"rows {rows} cols {cols}\n")
        k = 0
        while k / fps < dur:
            t = k / fps
            g = list(base)
            if name == "heavy1":
                g[heavy1] += press(t, 5, 15, 400) + press(t, 25, 26, 900)
            elif name == "ramp":
                if 5 <= t <= 20:
                    g[heavy1] += 600 * (t - 5) / 15
                elif 20 < t <= 35:
                    g[heavy1] += 600 * (35 - t) / 15
            elif name == "multi6":
                for i in multi:
                    g[i] += press(t, 5, 15, 300)
            # each cell wobbles a little (sensor noise / micro-motion)
            g = [v * (1 + 0.01 * rnd.gauss(0, 1)) for v in g]
            f.write(f"{t * 1000:.0f} {' '.join(f'{v:.3f}' for v in g)}\n")
            k += 1


if __name__ == "__main__":
    cmd = sys.argv[1]
    if cmd == "table":
        table(sys.argv[2], sys.argv[3])
    elif cmd == "recording":
        recording(sys.argv[2], sys.argv[3])
    elif cmd == "synth":
        synth(sys.argv[2], int(sys.argv[3]), int(sys.argv[4]), sys.argv[5])
