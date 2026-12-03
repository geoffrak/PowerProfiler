#!/usr/bin/env python3
"""Log the Power Profiler's 1 s records to a CSV, over Wi-Fi (TCP) or USB serial.

Survives hours-long runs: if the link drops or stalls it reconnects and sends
SINCE <last seq + 1>, so the profiler replays what was missed from its buffer.
The CSV ends up with every second, with no gaps and no duplicates.

Run it again with the same --out file to carry on where it left off (it reads
the last row to find where to resume). If the profiler has restarted in the
meantime it notices (BOOT changes) and starts from the new boot's first record.

Usage (from the project folder):
    python3 tools/pp_logger.py --host <profiler-ip>
    python3 tools/pp_logger.py --host <profiler-ip> --out logs/sensor-sleep.csv --hours 24
    python3 tools/pp_logger.py --serial PORT

PORT is the profiler's USB serial port: COM5 (Windows), /dev/cu.usbmodem1101
(macOS), /dev/ttyACM0 (Linux). On Windows use `py` instead of `python3`.

While it runs it stops the computer going to sleep on its own (macOS:
caffeinate; Windows: the power-request API; Linux: not handled, use
systemd-inhibit). Closing a laptop lid can still sleep it. --no-keep-awake
turns this off.

Lines starting "# " on the terminal are events (connects, drops, gaps). They
also go to <out>.events.log next to the CSV.
"""

import argparse
import csv
import os
import re
import socket
import subprocess
import sys
import time
from datetime import datetime

DEFAULT_PORT = 4210
STALL_S = 5.0          # no line for this long -> assume the link is dead, reconnect
RETRY_S = 3.0          # wait between connection attempts
YIELD_S = 90.0         # after another client takes the connection (single-client firmware only)
PRINT_EVERY_S = 10     # terminal summary interval

CSV_FIELDS = [
    "time", "rx_time", "replayed", "boot", "seq", "up_s", "utc", "n",
    "mean_ma", "base_ma", "min_ma", "max_ma", "p10_ma", "vbus_v", "mah",
    "miss", "ovf", "i2cerr", "qdrop", "rssi",
]
RECORD_KEYS = {  # profiler key -> CSV column
    "SEQ": "seq", "UP_S": "up_s", "UTC": "utc", "N": "n", "MEAN_MA": "mean_ma", "BASE_MA": "base_ma",
    "MIN_MA": "min_ma", "MAX_MA": "max_ma", "P10_MA": "p10_ma", "VBUS_V": "vbus_v",
    "MAH": "mah", "MISS": "miss", "OVF": "ovf", "I2CERR": "i2cerr", "QDROP": "qdrop",
    "RSSI": "rssi",
}
KV = re.compile(r"(\w+)=(\S+)")


def now_iso():
    return datetime.now().isoformat(timespec="milliseconds")


def connect(host, port, timeout=5):
    """TCP connect, with a plain-language error if the host can't be found or reached."""
    try:
        return socket.create_connection((host, port), timeout=timeout)
    except socket.gaierror:
        hint = (" (.local names only work on the profiler's own subnet; use its IP address)"
                if host.endswith(".local") else "")
        raise OSError(f"can't find {host}{hint}") from None
    except OSError as e:
        raise OSError(f"can't reach {host}:{port} ({e.strerror or e}); check it's powered and on the network") from None


class Link:
    """A line-oriented connection to the profiler: TCP or USB serial."""

    def __init__(self, host=None, port=DEFAULT_PORT, serial_port=None):
        self.host, self.port, self.serial_port = host, port, serial_port
        self.sock = self.ser = None
        self.buf = b""

    def describe(self):
        return self.serial_port or f"{self.host}:{self.port}"

    def open(self):
        self.buf = b""
        if self.serial_port:
            import serial  # pyserial; only needed for --serial
            self.ser = serial.Serial(self.serial_port, 115200, timeout=0.5)
        else:
            self.sock = connect(self.host, self.port)
            self.sock.settimeout(0.5)
            self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)

    def close(self):
        for c in (self.sock, self.ser):
            try:
                if c:
                    c.close()
            except OSError:
                pass
        self.sock = self.ser = None

    def send(self, line):
        data = (line + "\n").encode()
        if self.ser:
            self.ser.write(data)
        else:
            self.sock.sendall(data)

    def lines(self):
        """Yield complete lines; yields None about every 0.5 s when idle."""
        while True:
            if self.ser:
                chunk = self.ser.read(4096)
            else:
                try:
                    chunk = self.sock.recv(65536)
                    if not chunk:
                        raise ConnectionError("closed by profiler")
                except socket.timeout:
                    chunk = b""
            if not chunk:
                yield None
                continue
            self.buf += chunk
            *done, self.buf = self.buf.split(b"\n")
            for raw in done:
                yield raw.decode(errors="replace").rstrip("\r")


class Logger:
    def __init__(self, args):
        self.args = args
        self.link = Link(args.host, args.port, args.serial)
        self.out_path = args.out
        self.events = open(self.out_path + ".events.log", "a", encoding="utf-8")
        self.boot = None       # profiler boot id we're logging
        self.last_seq = None   # last seq written for that boot
        self.clock_offset = None  # host clock - up_s, from live records
        self.rows = 0
        self.gaps = 0
        self.last_print = 0
        self._resume_from_csv()
        new = not os.path.exists(self.out_path) or os.path.getsize(self.out_path) == 0
        fields = CSV_FIELDS
        if not new:  # keep an existing file's columns (it may be from an older version)
            with open(self.out_path, newline="", encoding="utf-8") as f:
                fields = next(csv.reader(f))
        self.f = open(self.out_path, "a", newline="", encoding="utf-8")
        self.w = csv.DictWriter(self.f, fieldnames=fields, extrasaction="ignore")
        if new:
            self.w.writeheader()
            self.f.flush()

    def event(self, text):
        line = f"{now_iso()} # {text}"
        print(line, flush=True)
        self.events.write(line + "\n")
        self.events.flush()

    def _resume_from_csv(self):
        if not os.path.exists(self.out_path) or os.path.getsize(self.out_path) == 0:
            return
        with open(self.out_path, newline="", encoding="utf-8") as f:
            last = None
            for last in csv.DictReader(f):
                pass
        if last:
            self.boot, self.last_seq = last["boot"], int(last["seq"])
            self.event(f"Resuming {self.out_path}: last row BOOT={self.boot} SEQ={self.last_seq}")

    # --- connection ---

    def connect(self):
        """Open the link, read the banner's STATUS, and ask for what we're missing."""
        self.link.open()
        if self.link.ser:
            self.link.send("STATUS")  # USB may already be open, so no fresh banner
        status = None
        deadline = time.monotonic() + 8
        gen = self.link.lines()
        for line in gen:
            if line is None:
                if time.monotonic() > deadline:
                    raise TimeoutError("no STATUS from profiler")
                continue
            if line.startswith("ERR BUSY"):
                raise ConnectionError("profiler busy: both TCP slots in use")
            if line.startswith("STATUS "):
                status = dict(KV.findall(line))
                break
        boot, next_seq = status.get("BOOT"), int(status.get("NEXT_SEQ", 0))
        if "UP_S" in status:  # ties profiler uptime to this computer's clock, so replayed rows get real times
            self.clock_offset = time.time() - float(status["UP_S"])
        if self.boot is None:
            since = next_seq  # fresh log: start live
            self.event(f"Connected to {self.link.describe()} BOOT={boot}; logging live from SEQ={since}")
        elif boot != self.boot:
            since = 0
            self.event(f"Connected to {self.link.describe()}: profiler restarted "
                       f"(BOOT {self.boot} -> {boot}); logging the new boot from SEQ=0")
            self.last_seq = None
        else:
            since = self.last_seq + 1
            missing = next_seq - since
            self.event(f"Connected to {self.link.describe()} BOOT={boot}; "
                       f"replaying from SEQ={since} ({missing} s missed)")
        self.boot = boot
        self.link.send(f"SINCE {since}")
        return gen

    # --- records ---

    def handle_record(self, line):
        kv = dict(KV.findall(line))
        seq = int(kv["SEQ"])
        up = float(kv["UP_S"])
        rx = time.time()
        if self.last_seq is not None and seq <= self.last_seq:
            return  # duplicate (overlapping replay)
        if self.last_seq is not None and seq != self.last_seq + 1:
            self.gaps += 1
            self.event(f"GAP: SEQ {self.last_seq + 1}..{seq - 1} missing from the CSV")
        # Live records set the clock offset; replayed ones are placed with it.
        replayed = seq < self.newest_seq  # it was already in the profiler's buffer when we asked
        if not replayed:
            self.clock_offset = rx - up
        t = (self.clock_offset + up) if self.clock_offset is not None else rx
        row = {col: kv.get(key, "") for key, col in RECORD_KEYS.items()}
        row.update(
            time=datetime.fromtimestamp(t).isoformat(timespec="milliseconds"),
            rx_time=datetime.fromtimestamp(rx).isoformat(timespec="milliseconds"),
            mac_rx_time=datetime.fromtimestamp(rx).isoformat(timespec="milliseconds"),  # older CSVs
            replayed=int(replayed), boot=self.boot,
        )
        self.w.writerow(row)
        self.f.flush()
        self.rows += 1
        self.last_seq = seq
        if time.monotonic() - self.last_print >= PRINT_EVERY_S and not replayed:  # terminal summary
            self.last_print = time.monotonic()
            print(f"{row['time']} SEQ={seq} mean={kv.get('MEAN_MA')} base={kv.get('BASE_MA')} "
                  f"max={kv.get('MAX_MA')} mA  vbus={kv.get('VBUS_V')} V  mAh={kv.get('MAH')}  "
                  f"miss={kv.get('MISS')} rssi={kv.get('RSSI', '-')}", flush=True)

    # --- main loop ---

    def run(self):
        end = time.monotonic() + self.args.hours * 3600 if self.args.hours else None
        self.event(f"Logging to {self.out_path}")
        while end is None or time.monotonic() < end:
            wait = RETRY_S
            try:
                gen = self.connect()
                # Records sent before the profiler has handled SINCE are ignored: it
                # resends them from the SINCE point anyway, in order.
                self.newest_seq = None
                last_line = time.monotonic()
                for line in gen:
                    if end is not None and time.monotonic() >= end:
                        break
                    if line is None:
                        if time.monotonic() - last_line > STALL_S:
                            raise TimeoutError(f"no data for {STALL_S:.0f} s")
                        continue
                    last_line = time.monotonic()
                    if line.startswith("SEQ="):
                        if self.newest_seq is not None:
                            self.handle_record(line)
                    elif line.startswith("OK SINCE"):
                        kv = dict(KV.findall(line))
                        self.newest_seq = int(kv["NEXT"])  # records below this are replays
                        if self.last_seq is not None and int(kv["OLDEST"]) > self.last_seq + 1:
                            self.event(f"Profiler buffer no longer holds SEQ {self.last_seq + 1}.."
                                       f"{int(kv['OLDEST']) - 1}: those seconds are lost")
                    elif line.startswith("# Replaced"):
                        wait = self.args.yield_seconds
                        raise ConnectionError(f"another client took the connection; back in {wait:.0f} s")
                    elif line.startswith(("# ", "ERR", "ZERO ")):
                        self.event(f"profiler: {line.lstrip('# ')}")
                break  # reached --hours
            except KeyboardInterrupt:
                break
            except (OSError, TimeoutError, ConnectionError) as e:
                self.event(f"Link down ({e}); retrying in {wait:.0f} s")
            finally:
                self.link.close()
            try:
                time.sleep(wait)
            except KeyboardInterrupt:
                break
        self.event(f"Stopped. {self.rows} rows written this run, {self.gaps} gaps.")
        self.f.close()


def keep_awake():
    """Stop the computer idle-sleeping while the logger runs. Returns an undo function."""
    try:
        if sys.platform == "darwin":
            p = subprocess.Popen(["caffeinate", "-i", "-w", str(os.getpid())])
            return p.terminate
        if sys.platform == "win32":
            import ctypes
            ES_CONTINUOUS, ES_SYSTEM_REQUIRED = 0x80000000, 0x00000001
            k32 = ctypes.windll.kernel32
            k32.SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED)
            return lambda: k32.SetThreadExecutionState(ES_CONTINUOUS)
    except OSError as e:
        print(f"# Couldn't stop the computer sleeping ({e}); keep it awake yourself", flush=True)
    return lambda: None


def _term(signum, frame):
    raise KeyboardInterrupt  # stop cleanly on SIGTERM (kill, logout) as on Ctrl-C


def main():
    import signal
    signal.signal(signal.SIGTERM, _term)
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    src = ap.add_mutually_exclusive_group()
    src.add_argument("--host", default="powerprofiler.local", help="profiler IP or name (default %(default)s)")
    src.add_argument("--serial", metavar="PORT", help="use USB serial instead: COM5, /dev/cu.usbmodem1101, /dev/ttyACM0...")
    ap.add_argument("--port", type=int, default=DEFAULT_PORT, help="TCP port (default %(default)s)")
    ap.add_argument("--out", help="CSV file (default logs/pp_<date>_<time>.csv); an existing one is resumed")
    ap.add_argument("--yield-seconds", type=float, default=YIELD_S,
                    help="wait this long after another client takes the connection (default %(default)s)")
    ap.add_argument("--hours", type=float, help="stop after this long (default: run until Ctrl-C)")
    ap.add_argument("--no-keep-awake", action="store_true", help="don't stop the computer sleeping")
    args = ap.parse_args()
    if not args.out:
        logs = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "logs")
        os.makedirs(logs, exist_ok=True)
        args.out = os.path.normpath(os.path.join(logs, datetime.now().strftime("pp_%Y%m%d_%H%M%S.csv")))
    else:
        os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    undo = (lambda: None) if args.no_keep_awake else keep_awake()
    try:
        Logger(args).run()
    finally:
        undo()


if __name__ == "__main__":
    sys.exit(main())
