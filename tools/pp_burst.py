#!/usr/bin/env python3
r"""Capture a raw-sample burst from the Power Profiler and plot it as a PNG.

Sends BURST <seconds>, saves the samples as CSV (t_us,ma), and writes a PNG:
the whole capture, plus a zoom on its biggest pulse. Prints each pulse above
--threshold: when, how long, how high, and its charge above the baseline.

Run it with the tools virtual environment's Python (it needs matplotlib):
macOS/Linux tools/.venv/bin/python, Windows tools\.venv\Scripts\python.exe.

    <venv-python> tools/pp_burst.py --host <profiler-ip> --seconds 10
    <venv-python> tools/pp_burst.py --serial PORT --seconds 5
    <venv-python> tools/pp_burst.py --file logs/burst_20261130_164500.csv   # re-plot

PORT is the profiler's USB serial port: COM5 (Windows), /dev/cu.usbmodem1101
(macOS), /dev/ttyACM0 (Linux).

The profiler takes two TCP clients at once, so this can run
alongside pp_logger.py without disturbing it.
"""

import argparse
import csv
import os
import socket
import statistics
import sys
import time
from datetime import datetime

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from pp_report import auto_bands  # noqa: E402
from pp_logger import connect  # noqa: E402

# Chart tokens (light surface)
SURFACE = "#fcfcfb"
INK = "#0b0b0b"
INK_2 = "#52514e"
MUTED = "#898781"
GRID = "#e1e0d9"
AXIS = "#c3c2b7"
SERIES = "#2a78d6"


# ---------------- capture ----------------

def capture(args):
    if args.serial:
        import serial
        ser = serial.Serial(args.serial, 115200, timeout=0.5)
        send = lambda s: ser.write((s + "\n").encode())  # noqa: E731
        recv = lambda: ser.read(65536)  # noqa: E731
        close = ser.close
    else:
        try:
            sock = connect(args.host, args.port)
        except OSError as e:
            sys.exit(f"Can't connect: {e}")
        sock.settimeout(0.5)

        def recv():
            try:
                d = sock.recv(65536)
                if not d:
                    raise ConnectionError("profiler closed the connection")
                return d
            except socket.timeout:
                return b""
        send = lambda s: sock.sendall((s + "\n").encode())  # noqa: E731
        close = sock.close

    buf = b""
    meta, samples = None, []
    state = "wait_status"
    if args.serial:
        send("STATUS")
    deadline = time.monotonic() + 10
    try:
        while True:
            chunk = recv()
            if not chunk and time.monotonic() > deadline:
                raise TimeoutError(f"timed out ({state})")
            buf += chunk
            *lines, buf = buf.split(b"\n")
            for raw in lines:
                line = raw.decode(errors="replace").strip()
                if line.startswith("ERR BUSY"):
                    raise RuntimeError("profiler busy: both TCP slots are in use (close another client, or use --serial)")
                if state == "wait_status" and line.startswith("STATUS "):
                    send(f"BURST {args.seconds}")
                    state = "wait_ok"
                    deadline = time.monotonic() + 10
                elif state == "wait_ok" and line.startswith("ERR"):
                    raise RuntimeError(f"profiler: {line}")
                elif state == "wait_ok" and line.startswith("OK BURST"):
                    print(f"Capturing {args.seconds} s...", flush=True)
                    state = "wait_begin"
                    deadline = time.monotonic() + args.seconds + 30
                elif state == "wait_begin" and line.startswith("BURST_BEGIN"):
                    meta = dict(kv.split("=", 1) for kv in line.split()[1:])
                    state = "data"
                    deadline = time.monotonic() + 60
                elif state == "data":
                    if line.startswith("BURST_END"):
                        return meta, samples
                    if line and line[0].isdigit():
                        t, ma = line.split(",")
                        samples.append((int(t), float(ma)))
                        deadline = time.monotonic() + 10
    finally:
        close()


def load(path):
    with open(path, newline="", encoding="utf-8") as f:
        r = csv.reader(f)
        next(r)
        return [(int(t), float(ma)) for t, ma in r]


# ---------------- analysis ----------------

def analyse(samples, threshold):
    t = [s[0] for s in samples]
    i = [s[1] for s in samples]
    dt = [0] + [b - a for a, b in zip(t, t[1:])]
    span_s = (t[-1] - t[0]) / 1e6
    mean = sum(x * d for x, d in zip(i, dt)) / max(1, sum(dt))
    srt = sorted(i)
    k = len(srt) // 10
    base = statistics.fmean(srt[k:len(srt) - k])  # interdecile mean, as the profiler's BASE_MA

    pulses, start, last_hi = [], None, None
    for idx, x in enumerate(i):
        if x >= threshold:
            if start is None:
                start = idx
            last_hi = idx
        elif start is not None and idx - last_hi > 2:  # allow 2-sample dips inside one pulse
            pulses.append((start, last_hi))
            start = None
    if start is not None:
        pulses.append((start, last_hi))

    out = []
    med_dt = statistics.median(dt[1:]) if len(dt) > 1 else 594
    for a, b in pulses:
        # charge over the pulse plus one sample either side, above the baseline
        lo, hi = max(1, a - 1), min(len(i) - 1, b + 1)
        q_mas = sum((i[j] - base) * dt[j] for j in range(lo, hi + 1)) / 1e6  # mA*s
        out.append({
            "start_ms": t[a] / 1000,
            "dur_ms": (t[b] - t[a] + med_dt) / 1000,
            "peak_ma": max(i[a:b + 1]),
            "charge_mas": q_mas,
        })
    return {"t": t, "i": i, "mean": mean, "base": base, "span_s": span_s, "pulses": out,
            "rate_hz": (len(t) - 1) / span_s if span_s else 0, "max_gap_us": max(dt[1:], default=0)}


def report(a, threshold):
    print(f"{len(a['t'])} samples over {a['span_s']:.3f} s ({a['rate_hz']:.0f} Hz, largest step {a['max_gap_us']} us)")
    print(f"mean {a['mean']:.4f} mA   baseline {a['base']:.4f} mA   max {max(a['i']):.2f} mA")
    ps = a["pulses"]
    if not ps:
        print(f"No pulses at or above {threshold:g} mA.")
        return
    print(f"\n{len(ps)} pulses at or above {threshold:g} mA:")
    print(f"  {'kind':<5} {'start ms':>10} {'dur ms':>8} {'peak mA':>9} {'charge mAs':>11}")
    bands = auto_bands([p["peak_ma"] for p in ps])
    for p in ps:
        p["kind"] = next(n for n, lo, hi in bands if lo <= p["peak_ma"] < hi or (p["peak_ma"] >= lo and hi == float("inf")))
        print(f"  {p['kind']:<5} {p['start_ms']:>10.1f} {p['dur_ms']:>8.2f} {p['peak_ma']:>9.2f} {p['charge_mas']:>11.4f}")
    print("\nBy kind (medians):")
    for name, _, _ in bands:
        kp = [p for p in ps if p["kind"] == name]
        if not kp:
            continue
        starts = [p["start_ms"] for p in kp]
        every = f"every {statistics.median([b - a for a, b in zip(starts, starts[1:])]) / 1000:.3f} s" if len(kp) > 1 else "once"
        print(f"  {name}: {len(kp)} pulses, {every}, {statistics.median(p['dur_ms'] for p in kp):.2f} ms, "
              f"peak {statistics.median(p['peak_ma'] for p in kp):.2f} mA, "
              f"{statistics.median(p['charge_mas'] for p in kp):.4f} mAs each")


# ---------------- plot ----------------

def style(ax):
    ax.set_facecolor(SURFACE)
    ax.grid(True, axis="y", color=GRID, linewidth=0.6)
    ax.set_axisbelow(True)
    for side in ("top", "right"):
        ax.spines[side].set_visible(False)
    for side in ("left", "bottom"):
        ax.spines[side].set_color(AXIS)
    ax.tick_params(colors=MUTED, labelsize=8.5)
    ax.yaxis.label.set_color(INK_2)
    ax.xaxis.label.set_color(INK_2)


def plot(a, png, title, threshold, log_y):
    t_ms = [x / 1000 for x in a["t"]]
    zoom = max(a["pulses"], key=lambda p: p["charge_mas"]) if a["pulses"] else None
    fig, axes = plt.subplots(2 if zoom else 1, 1, figsize=(11, 6.4 if zoom else 3.8),
                             gridspec_kw={"height_ratios": [1, 1]} if zoom else None)
    fig.patch.set_facecolor(SURFACE)
    axes = list(axes) if zoom else [axes]

    def draw(ax, x0=None, x1=None):
        style(ax)
        ax.step(t_ms, a["i"], where="pre", color=SERIES, linewidth=1.0)
        ax.axhline(a["base"], color=MUTED, linewidth=1, linestyle=(0, (4, 3)))
        ax.set_ylabel("current (mA)")
        if log_y:
            ax.set_yscale("symlog", linthresh=1)
        if x0 is not None:
            ax.set_xlim(x0, x1)

    ax = axes[0]
    draw(ax)
    ax.set_xlim(t_ms[0], t_ms[-1])
    ax.set_xlabel("time since burst start (ms)")
    ax.annotate(f"baseline {a['base']:.3f} mA", xy=(1, a["base"]), xycoords=("axes fraction", "data"),
                xytext=(-4, 4), textcoords="offset points", ha="right", va="bottom", fontsize=8.5, color=INK_2)
    stats = (f"{len(a['t'])} samples, {a['span_s']:.2f} s at {a['rate_hz']:.0f} Hz   "
             f"mean {a['mean']:.3f} mA   max {max(a['i']):.2f} mA   "
             f"{len(a['pulses'])} pulses ≥ {threshold:g} mA")
    ax.set_title(f"{title}\n", loc="left", fontsize=12, color=INK, fontweight="bold")
    ax.text(0, 1.02, stats, transform=ax.transAxes, fontsize=9, color=INK_2)

    if zoom:
        pad = max(10.0, zoom["dur_ms"] * 1.5)
        x0, x1 = zoom["start_ms"] - pad, zoom["start_ms"] + zoom["dur_ms"] + pad
        ax2 = axes[1]
        draw(ax2, x0, x1)
        ax2.set_xlabel("time since burst start (ms)")
        ax2.set_title(f"Biggest pulse: {zoom['dur_ms']:.1f} ms, peak {zoom['peak_ma']:.1f} mA, "
                      f"{zoom['charge_mas']:.3f} mAs above baseline",
                      loc="left", fontsize=10, color=INK)
        ax.axvspan(x0, x1, color=GRID, alpha=0.6, linewidth=0)

    fig.tight_layout()
    fig.savefig(png, dpi=150, facecolor=SURFACE)
    plt.close(fig)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    src = ap.add_mutually_exclusive_group()
    src.add_argument("--host", default="powerprofiler.local", help="profiler IP or name (default %(default)s)")
    src.add_argument("--serial", metavar="PORT", help="capture over USB instead")
    src.add_argument("--file", help="re-plot a saved burst CSV instead of capturing")
    ap.add_argument("--port", type=int, default=4210)
    ap.add_argument("--seconds", type=int, default=5, help="burst length, 1-60 (default 5)")
    ap.add_argument("--out", help="output path without extension (default logs/burst_<date>_<time>)")
    ap.add_argument("--threshold", type=float, default=5.0, help="pulse threshold, mA (default 5)")
    ap.add_argument("--title", default="Power Profiler burst")
    ap.add_argument("--log-y", action="store_true", help="log-like y axis, to see the baseline under big pulses")
    args = ap.parse_args()

    if args.file:
        samples = load(args.file)
        base_path = os.path.splitext(args.out or args.file)[0]
    else:
        if args.out:
            base_path = args.out
        else:
            logs = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "logs"))
            os.makedirs(logs, exist_ok=True)
            base_path = os.path.join(logs, datetime.now().strftime("burst_%Y%m%d_%H%M%S"))
        meta, samples = capture(args)
        if meta and int(meta.get("N", len(samples))) != len(samples):
            print(f"WARNING: profiler sent N={meta['N']} but {len(samples)} arrived", file=sys.stderr)
        with open(base_path + ".csv", "w", newline="", encoding="utf-8") as f:
            w = csv.writer(f)
            w.writerow(["t_us", "ma"])
            w.writerows(samples)
        print(f"Saved {base_path}.csv")
    if len(samples) < 2:
        sys.exit("Not enough samples to plot.")

    a = analyse(samples, args.threshold)
    report(a, args.threshold)
    plot(a, base_path + ".png", args.title, args.threshold, args.log_y)
    print(f"Saved {base_path}.png")


if __name__ == "__main__":
    main()
