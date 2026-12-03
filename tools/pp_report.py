#!/usr/bin/env python3
"""Summarise a Power Profiler CSV (from pp_logger.py) between two times.

Answers: what is the sleep current, and what does each kind of event add per day?

    python3 tools/pp_report.py logs/run.csv
    python3 tools/pp_report.py logs/run.csv --from 14:00 --to 14:10
    python3 tools/pp_report.py logs/run.csv --threshold 5 --bands "adv=5-30,relay=30-400"

On Windows use `py` instead of `python3`.

How it works, from the 1 s records alone:
- Average current: the mean of every second's time-weighted mean (each one
  covers ~1700 samples). Cross-checked against the profiler's charge counter.
- Sleep baseline: the median of each second's BASE (the mean of its middle
  80% of samples, which ignores events shorter than ~100 ms and, unlike a
  low percentile, isn't biased low by noise). Older logs without BASE fall
  back to P10, which reads low by about 1.3x the noise.
- Events: a second whose MAX is at or above --threshold holds an event. Its
  charge is (that second's mean - that second's BASE) x 1 s, so the baseline
  isn't counted twice. Seconds are grouped into bands by their peak:
  automatically (peaks that cluster together), or with --bands.
- Duration is estimated as charge / (peak - baseline), i.e. as if the pulse
  were flat-topped. Use pp_burst.py to see an event's real shape.
- A second holding two kinds of event is counted under the higher peak.
"""

import argparse
import csv
import math
import statistics
import sys
from datetime import datetime, timedelta


def fnum(v):
    try:
        x = float(v)
        return None if math.isnan(x) else x
    except (TypeError, ValueError):
        return None


def parse_when(text, ref):
    """ISO datetime, or HH:MM[:SS] on the date of `ref` (the first row)."""
    try:
        return datetime.fromisoformat(text)
    except ValueError:
        pass
    parts = [int(p) for p in text.split(":")]
    while len(parts) < 3:
        parts.append(0)
    return ref.replace(hour=parts[0], minute=parts[1], second=parts[2], microsecond=0)


def load(path):
    rows = []
    with open(path, newline="", encoding="utf-8") as f:
        for r in csv.DictReader(f):
            r["_t"] = datetime.fromisoformat(r["time"])
            for k in ("mean_ma", "base_ma", "min_ma", "max_ma", "p10_ma", "vbus_v", "mah", "up_s", "rssi"):
                r[k] = fnum(r.get(k))
            r["_base"] = r["base_ma"] if r["base_ma"] is not None else r["p10_ma"]
            for k in ("seq", "n", "miss", "ovf", "i2cerr", "qdrop", "replayed"):
                r[k] = int(r[k]) if r.get(k) not in (None, "") else 0
            rows.append(r)
    return rows


def auto_bands(peaks, ratio=1.6):
    """Split sorted peaks wherever the next one is `ratio` times bigger."""
    if not peaks:
        return []
    ps = sorted(peaks)
    bands, lo, prev = [], ps[0], ps[0]
    for p in ps[1:]:
        if p > prev * ratio:
            bands.append((lo, prev))
            lo = p
        prev = p
    bands.append((lo, prev))
    # Edges halfway (in log terms) between clusters, so every peak lands in one.
    out = []
    for i, (lo, hi) in enumerate(bands):
        lo_edge = 0 if i == 0 else math.sqrt(bands[i - 1][1] * lo)
        hi_edge = math.inf if i == len(bands) - 1 else math.sqrt(hi * bands[i + 1][0])
        out.append((chr(ord("A") + i) if i < 26 else f"B{i}", lo_edge, hi_edge))
    return out


def parse_bands(text):
    out = []
    for part in text.split(","):
        name, rng = part.split("=")
        lo, hi = rng.split("-")
        out.append((name.strip(), float(lo), float(hi) if hi.strip() not in ("", "inf") else math.inf))
    return out


def fmt_interval(seqs_by_boot):
    diffs = []
    for seqs in seqs_by_boot.values():
        diffs += [b - a for a, b in zip(seqs, seqs[1:])]
    if not diffs:
        return "once"
    m = statistics.median(diffs)
    return "every second" if m <= 1 else f"every {m:g} s"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("csv")
    ap.add_argument("--from", dest="t_from", help="start: HH:MM[:SS] or ISO datetime (default: first row)")
    ap.add_argument("--to", dest="t_to", help="end: HH:MM[:SS] or ISO datetime (default: last row)")
    ap.add_argument("--threshold", type=float, default=5.0, help="event threshold on a second's MAX, mA (default 5)")
    ap.add_argument("--bands", help='name the event kinds by peak, e.g. "adv=5-30,relay=30-400" (mA)')
    args = ap.parse_args()

    rows = load(args.csv)
    if not rows:
        sys.exit("No rows in CSV.")
    t0 = parse_when(args.t_from, rows[0]["_t"]) if args.t_from else rows[0]["_t"]
    t1 = parse_when(args.t_to, rows[0]["_t"]) if args.t_to else rows[-1]["_t"]
    rows = [r for r in rows if t0 <= r["_t"] <= t1 and r["mean_ma"] is not None]
    if not rows:
        sys.exit("No rows in that time range.")
    n = len(rows)

    # --- data quality ---
    by_boot = {}
    for r in rows:
        by_boot.setdefault(r["boot"], []).append(r)
    gaps = 0
    for rs in by_boot.values():
        gaps += sum(b["seq"] - a["seq"] - 1 for a, b in zip(rs, rs[1:]) if b["seq"] - a["seq"] > 1)
    missed = sum(r["miss"] for r in rows)
    samples = sum(r["n"] for r in rows)
    ovf = sum(r["ovf"] for r in rows)
    i2c = sum(r["i2cerr"] for r in rows)
    replayed = sum(r["replayed"] for r in rows)

    # --- average and baseline ---
    avg = statistics.fmean(r["mean_ma"] for r in rows)
    has_base = any(r["base_ma"] is not None for r in rows)
    base = statistics.median(r["_base"] for r in rows if r["_base"] is not None)
    # Charge-counter cross-check (per boot, since the counter restarts)
    q_mah = dt_h = 0.0
    for rs in by_boot.values():
        if len(rs) > 1 and rs[0]["mah"] is not None and rs[-1]["mah"] is not None:
            q_mah += rs[-1]["mah"] - rs[0]["mah"]
            dt_h += (rs[-1]["up_s"] - rs[0]["up_s"]) / 3600
    avg_q = q_mah / dt_h if dt_h > 0 else None

    # --- events ---
    ev = [r for r in rows if r["max_ma"] is not None and r["max_ma"] >= args.threshold]
    bands = parse_bands(args.bands) if args.bands else auto_bands([r["max_ma"] for r in ev])
    band_rows = {name: [] for name, _, _ in bands}
    unbanded = []
    for r in ev:
        for name, lo, hi in bands:
            if lo <= r["max_ma"] < hi or (hi == math.inf and r["max_ma"] >= lo):
                band_rows[name].append(r)
                break
        else:
            unbanded.append(r)

    # --- print ---
    span_s = (rows[-1]["_t"] - rows[0]["_t"]).total_seconds() + 1
    print(f"Power Profiler report: {args.csv}")
    print(f"Range: {rows[0]['_t']:%Y-%m-%d %H:%M:%S} to {rows[-1]['_t']:%H:%M:%S}  "
          f"({timedelta(seconds=round(span_s))}, {n} rows)")
    q = f"{gaps} missing seconds, {missed} missed conversions of {samples}, {ovf} over-range, {i2c} I2C errors"
    if replayed:
        q += f", {replayed} rows replayed after link drops"
    if len(by_boot) > 1:
        q += f", {len(by_boot)} profiler boots"
    print(f"Data:  {q}")
    print()
    print(f"Average current   {avg:8.4f} mA   = {avg * 24:7.2f} mAh/day", end="")
    print(f"   (charge counter: {avg_q:.4f} mA)" if avg_q is not None else "")
    how = "median of each second's BASE" if has_base else "median of each second's P10: old log, reads low"
    print(f"Sleep baseline    {base:8.4f} mA   = {base * 24:7.2f} mAh/day   ({how})")
    print()

    added_total = 0.0
    if ev:
        print(f"Events (seconds with MAX >= {args.threshold:g} mA):")
        print(f"  {'band':<8} {'peak mA':>13} {'seconds':>8} {'how often':>14} {'charge/event':>13} "
              f"{'~duration':>10} {'adds mA':>9} {'mAh/day':>8}")
        for name, lo, hi in bands:
            rs = band_rows[name]
            if not rs:
                continue
            peaks = [r["max_ma"] for r in rs]
            excess = [max(0.0, r["mean_ma"] - r["_base"]) for r in rs]  # mA x 1 s = mAs
            per_ev = statistics.median(excess)
            pk = statistics.median(peaks)
            pbase = statistics.median(r["_base"] for r in rs)
            dur_ms = per_ev / (pk - pbase) * 1000 if pk > pbase else float("nan")
            adds = sum(excess) / span_s
            added_total += adds
            seqs = {}
            for r in rs:
                seqs.setdefault(r["boot"], []).append(r["seq"])
            rng = f"{min(peaks):.1f}-{max(peaks):.1f}" if len(peaks) > 1 else f"{peaks[0]:.1f}"
            print(f"  {name:<8} {rng:>13} {len(rs):>8} {fmt_interval(seqs):>14} {per_ev:>9.3f} mAs "
                  f"{dur_ms:>7.0f} ms {adds:>9.4f} {adds * 24:>8.2f}")
        if unbanded:
            print(f"  ({len(unbanded)} event seconds fell outside the --bands ranges)")
        print()
    else:
        print(f"No seconds reached {args.threshold:g} mA.\n")

    resid = avg - base - added_total
    print("Where the average goes:")
    print(f"  sleep baseline        {base:8.4f} mA  {base * 24:7.2f} mAh/day")
    for name, lo, hi in bands:
        rs = band_rows[name]
        if rs:
            adds = sum(max(0.0, r["mean_ma"] - r["_base"]) for r in rs) / span_s
            print(f"  events {name:<14} {adds:8.4f} mA  {adds * 24:7.2f} mAh/day")
    print(f"  {'other (below ' + format(args.threshold, 'g') + ' mA)':<21} {resid:8.4f} mA  {resid * 24:7.2f} mAh/day")
    print(f"  total                 {avg:8.4f} mA  {avg * 24:7.2f} mAh/day")

    vb = [(r["_t"], r["vbus_v"]) for r in rows if r["vbus_v"] is not None and r["vbus_v"] > 0.5]
    if len(vb) > 1:
        (ta, va), (tb, vb_) = vb[0], vb[-1]
        days = (tb - ta).total_seconds() / 86400
        rate = f", {(vb_ - va) / days * 1000:+.1f} mV/day" if days > 0.02 else ""
        print(f"\nBattery: {va:.3f} V -> {vb_:.3f} V{rate}")


if __name__ == "__main__":
    main()
