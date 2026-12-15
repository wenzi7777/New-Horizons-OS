#!/usr/bin/env python3
"""Recovery time from a frames CSV of autorange_sim: after `release_s`, the
time until Vref first reaches the highest Vref seen in the last 5 s."""
import csv, sys
rows = list(csv.DictReader(open(sys.argv[1])))
rel = float(sys.argv[2]) * 1000
t = [float(r["t_ms"]) for r in rows]; v = [float(r["vref_mv"]) for r in rows]
final = max(x for tt, x in zip(t, v) if tt > t[-1] - 5000)
hit = next((tt for tt, x in zip(t, v) if tt >= rel and x >= final - 0.5), None)
print(f"final={final:.0f} recovery_s={(hit - rel) / 1000 if hit is not None else float('nan'):.2f}")
