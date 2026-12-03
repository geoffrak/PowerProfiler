#!/usr/bin/env python3
"""Acceptance checks for the Power Profiler (see Calibration and Acceptance tests in README.md).

Averages N seconds of live 1 s records and compares them with what's expected.

Zero (device battery lead open):
    python3 tools/pp_check.py --host <profiler-ip> --zero
Known load (resistor from VIN- to battery -), resistor measured with a meter:
    python3 tools/pp_check.py --host <profiler-ip> --r-ohms 9960 --v 3.912

PORT is the profiler's USB serial port: COM5 (Windows), /dev/cu.usbmodem1101
(macOS), /dev/ttyACM0 (Linux). On Windows use `py` instead of `python3`.

Expected current = V / R. V is the battery voltage you measured with the meter
(--v); without it, the profiler's own VBUS (measured at VIN-, i.e. right across
the resistor) is used. Both are shown when you give --v.

Pass: within 2% or 0.02 mA of expected, whichever is larger (zero: 0.02 mA).
"""

import argparse
import re
import statistics
import sys
import time

sys.path.insert(0, __import__("os").path.dirname(__import__("os").path.abspath(__file__)))
from pp_logger import Link  # noqa: E402

KV = re.compile(r"(\w+)=(\S+)")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    src = ap.add_mutually_exclusive_group()
    src.add_argument("--host", default="powerprofiler.local")
    src.add_argument("--serial", metavar="PORT", help="USB serial port: COM5, /dev/cu.usbmodem1101...")
    ap.add_argument("--port", type=int, default=4210)
    ap.add_argument("--seconds", type=int, default=60)
    ap.add_argument("--zero", action="store_true", help="run ZERO first, then check the average is ~0")
    ap.add_argument("--r-ohms", type=float, help="load resistor, as measured with a meter")
    ap.add_argument("--v", type=float, help="battery voltage, as measured with a meter")
    args = ap.parse_args()

    link = Link(args.host, args.port, args.serial)
    try:
        link.open()
    except OSError as e:
        sys.exit(f"Can't connect: {e}")
    if link.ser:
        link.send("STATUS")
    lines = link.lines()
    status = None
    for line in lines:
        if line and line.startswith("STATUS "):
            status = dict(KV.findall(line))
            break
    print(f"Profiler FW={status.get('FW')} offset={status.get('OFFSET_MA')} mA  shunt={status.get('SHUNT_OHMS')} ohm")

    if args.zero:
        print("Zeroing (5 s): the device's battery lead must be OPEN...", flush=True)
        link.send("ZERO")
        for line in lines:
            if line and line.startswith("ERR"):
                sys.exit(f"profiler: {line}")
            if line and line.startswith("ZERO "):
                print(f"  {line}")
                break
        time.sleep(1.5)  # let the second that straddled the zero pass

    print(f"Averaging {args.seconds} s of records...", flush=True)
    recs, skip_first = [], True
    for line in lines:
        if not line or not line.startswith("SEQ="):
            continue
        if skip_first:  # may straddle the zero or the connection
            skip_first = False
            continue
        kv = dict(KV.findall(line))
        recs.append(kv)
        if len(recs) % 10 == 0:
            print(f"  {len(recs):3d} s  mean so far {statistics.fmean(float(r['MEAN_MA']) for r in recs):.4f} mA", flush=True)
        if len(recs) >= args.seconds:
            break
    link.close()

    mean = statistics.fmean(float(r["MEAN_MA"]) for r in recs)
    base = statistics.median(float(r["BASE_MA"]) for r in recs)
    sd = statistics.stdev(float(r["MEAN_MA"]) for r in recs)
    vb = [float(r["VBUS_V"]) for r in recs if r.get("VBUS_V") not in (None, "NA")]
    vbus = statistics.fmean(vb) if vb else None
    miss = sum(int(r["MISS"]) for r in recs)
    n = sum(int(r["N"]) for r in recs)

    print()
    print(f"Measured:  mean {mean:.4f} mA  (baseline {base:.4f}, 1 s spread {sd:.4f})  over {len(recs)} s, "
          f"{n} samples, {miss} missed")
    if vbus is not None:
        print(f"           VBUS {vbus:.3f} V")

    if args.zero or args.r_ohms is None:
        expected, how = 0.0, "zero"
    else:
        v = args.v if args.v is not None else vbus
        expected, how = v / args.r_ohms * 1000, f"{v:.3f} V / {args.r_ohms:g} ohm"
        if args.v is not None and vbus is not None:
            print(f"           (with VBUS instead of the meter: expected {vbus / args.r_ohms * 1000:.4f} mA)")
    tol = 0.02 if expected == 0 else max(0.02 * expected, 0.02)
    err = mean - expected
    ok = abs(err) <= tol
    print(f"Expected:  {expected:.4f} mA  ({how})")
    print(f"Error:     {err:+.4f} mA ({err / expected * 100:+.2f}%)" if expected else f"Error:     {err:+.4f} mA")
    print(f"Tolerance: +/-{tol:.4f} mA")
    print(f"RESULT:    {'PASS' if ok else 'FAIL'}")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
