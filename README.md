# Power Profiler

A Wi-Fi current meter for battery-powered devices, built from RAKwireless WisBlock parts: a **RAK3312** (ESP32-S3) core, a **RAK19007** base and a **RAK16000** (INA219) current sensor.

It sits in series with a device's battery lead, samples the current about 1,700 times a second, and sends one summary a second over Wi-Fi (or USB) to a computer, which logs it to CSV. It can also capture raw sample-by-sample waveforms ("bursts") to see individual events, such as a Bluetooth advertisement or a relay pulse, in detail.

![A 60 s burst from a sleeping Bluetooth sensor: advertising every 2 s and one relay pulse](docs/images/burst-60s-sensing-window.png)

## Contents

- [Why it exists](#why-it-exists)
- [What it measures](#what-it-measures)
- [Hardware](#hardware)
- [Wiring](#wiring)
- [Firmware: build and flash](#firmware-build-and-flash)
- [Wi-Fi setup](#wi-fi-setup)
- [Mac/PC tools](#macpc-tools)
- [Typical session](#typical-session)
- [Example: a sleeping Bluetooth sensor](#example-a-sleeping-bluetooth-sensor)
- [Accuracy, calibration and zero drift](#accuracy-calibration-and-zero-drift)
- [Protocol reference](#protocol-reference)
- [How it works inside](#how-it-works-inside)
- [Limitations and known issues](#limitations-and-known-issues)
- [Project layout](#project-layout)

## Why it exists

The project started with a solar-charged Bluetooth sensor that was losing about 15 mV a day on battery, even with its LoRa radio asleep. Its power budget was about 0.15 mA (3.6 mAh a day), and the question was simply: what is it actually drawing, and what is using it?

A multimeter couldn't answer that:

- On its µA range, the meter's own resistance (its "burden voltage") browned out the device when it woke up.
- On its mA range it only resolved 1 mA, and it can't show what happens in a 3 ms radio event at all.

Measuring from the device itself doesn't work either: a current sensor read by the device's own processor only takes readings while that processor is awake, so it never sees the sleep current.

So the profiler is a separate board with its own power. It measures continuously, whatever the device is doing, and answers two questions:

1. **What is the sleep current?**
2. **What does each kind of event (radio, sensor reading, relay) add per day?**

It runs untethered over Wi-Fi, so the device under test can be on the bench, on a window sill, or outdoors in range of the router, without a USB cable to the computer.

## What it measures

| | |
|---|---|
| Sample rate | ~1,700 samples/s, every INA219 conversion (12-bit, about 0.6 ms each) |
| Resolution per sample | 0.1 mA (10 µV across the 0.1 Ω shunt) |
| Resolution of averages | well below 0.01 mA (thousands of noisy samples average finer than one step) |
| Range | about ±390 mA with the stock 0.1 Ω shunt (the INA219's ±40 mV range) |
| Accuracy (after calibration) | within 0.5% of a handheld meter from 0.17 to 17 mA; ±0.01 mA zero drift (see [Accuracy](#accuracy-calibration-and-zero-drift)) |
| Battery voltage | read once a second, at the device side of the shunt |
| Output | one record a second (mean, baseline, min, max, 10th percentile, voltage, charge so far, data-quality counters) |
| Bursts | 1–60 s of raw samples, captured into memory first, then sent |
| Buffer | the last 24 h of 1 s records, kept on the profiler, so nothing is lost if the computer disconnects |
| Link | Wi-Fi (joins your router, or makes its own access point) and USB serial, same text protocol on both |

## Hardware

| Part | Notes |
|---|---|
| RAK3312 WisBlock Core | ESP32-S3 + SX1262. Only the ESP32-S3 is used; the LoRa radio is put to sleep at boot. Has 8 MB PSRAM, used for the buffers. |
| RAK19007 WisBlock Base | Any base with an IO slot should work. |
| RAK16000 WisBlock DC current sensor | INA219 at I2C address 0x41, with a 0.1 Ω shunt. Fits any sensor slot. |
| USB power | A USB-C power bank or charger into the base. With Wi-Fi on, the profiler draws about 80–150 mA, so a 24 h run needs about 2–4 Ah: use a power bank of 10 Ah or more, or a wall charger. |
| Battery adapter | A short male-female battery pigtail that breaks the device's battery + lead out to the RAK16000's screw terminals. |

The profiler's own supply current never flows through the shunt, so its Wi-Fi doesn't affect the reading.

## Wiring

The RAK16000 goes in the device's battery **positive** lead ("high side"):

```text
  Battery +  ─────────────────────► RAK16000 VIN+
                                         │  (0.1 Ω shunt)
  Device battery + pin ◄─────────── RAK16000 VIN−

  Battery −  ──┬──────────────────► Device battery − pin
               └──────────────────► Profiler GND
```

**Common ground is required.** The INA219 measures relative to its own GND, so the battery's negative terminal must connect to the profiler's GND as well as to the device. Without it, the readings are meaningless.

Before connecting:

- **Check the pigtail's polarity with a meter.** A reversed battery connector can destroy a WisBlock board.
- **Unplug any charging source** from the device (solar panel, charger), so no charge current mixes into the measurement.
- **Don't connect the device to USB** during a measurement. USB would power it (so it isn't running on the battery any more), and its USB ground would add a second ground path.
- **For a zero** (see below), leave VIN− disconnected from the device: battery + on VIN+, nothing on VIN−, battery − on GND.

For a quick test without a device, a resistor from VIN− to battery − makes a known load (current = battery voltage ÷ resistance). With 1/4 W resistors on a LiPo, don't go below about 150 Ω: at 4.2 V that's already about half the rating (P = V² / R).

## Firmware: build and flash

The firmware is an Arduino sketch, built with [`arduino-cli`](https://arduino.github.io/arduino-cli/) (the Arduino IDE works too).

**1. Install the ESP32 board package** (Espressif's, not RAK's own ESP32 package). Tested with version 3.3.8.

```bash
arduino-cli config add board_manager.additional_urls https://espressif.github.io/arduino-esp32/package_esp32_index.json
```

```bash
arduino-cli core update-index && arduino-cli core install esp32:esp32
```

The RAK3312 appears in this package as **RAKwireless RAK3112**, board ID `esp32:esp32:rakwireless_rak3112`. Its default options (PSRAM enabled, 16 MB flash, USB CDC on boot) are what the firmware expects. No extra libraries are needed: Wire, WiFi, ESPmDNS and Preferences all come with the board package.

**2. Check the calibration constant.** `SHUNT_OHMS` in [`firmware/PowerProfiler/config.h`](firmware/PowerProfiler/config.h) is 0.10175, which is the calibrated value for the author's RAK16000. **For a different RAK16000, set it to 0.1** and then [calibrate](#calibration) your own.

**3. Find the profiler's port.** It shows up as a `/dev/cu.usbmodem…` port on macOS, `/dev/ttyACM0` on Linux, or `COM5` (some number) on Windows, with Espressif's USB vendor ID `303a`. Windows 10 and 11 need no driver for it. If another board is plugged in too, make sure you pick the right one.

```bash
arduino-cli board list
```

**4. Compile and upload** (replace the port; on Windows, `-p COM5`). The RAK3312 needs no boot-button procedure.

```bash
arduino-cli compile --fqbn esp32:esp32:rakwireless_rak3112 --upload -p /dev/cu.usbmodemXXXX firmware/PowerProfiler
```

## Wi-Fi setup

The profiler has two Wi-Fi modes:

- **Router mode (`STA`, the default):** joins your 2.4 GHz network. Your computer stays on its usual network, and the profiler gets the time from the internet, so each record carries a UTC timestamp.
- **Access-point mode (`AP`):** makes its own password-protected network, `PowerProfiler-XXXX` (the last four hex digits of its MAC address), at `192.168.4.1`. Useful where there's no router. Your computer has to join that network, so it loses internet over Wi-Fi while logging.

With no router credentials stored, the profiler starts in AP mode, so it's always reachable.

**First-time setup, over USB.** Open a serial monitor at 115200 baud:

```bash
arduino-cli monitor -p /dev/cu.usbmodemXXXX -c baudrate=115200
```

Then type (quotes allow spaces):

```text
WIFI "your-router-ssid" "your-router-password"
APPASS "an-ap-password-of-8-or-more-characters"
STATUS
```

`STATUS` shows the mode, IP address and more; over USB it also shows the AP name and password. Settings are stored on the board and survive power-off. Passwords are never in the source code. Optionally, copy [`secrets.example.h`](firmware/PowerProfiler/secrets.example.h) to `secrets.h` (git-ignored) to give first-boot defaults.

Switch modes any time with `WIFIMODE STA` or `WIFIMODE AP`. If the router drops during a long log, the profiler stays in router mode, keeps buffering, and rejoins when the router is back; it never switches modes on its own mid-run.

**Finding it on the network.** The profiler listens on TCP port **4210** and advertises itself as `powerprofiler.local`. mDNS names only resolve on the same subnet, so if your computer and the profiler are on different subnets (an IoT VLAN, for example), use its IP address. A DHCP reservation on the router keeps that IP fixed. For a quick look:

```bash
nc <profiler-ip> 4210
```

On Windows, use PuTTY with connection type **Raw**, port 4210 (or `ncat` from Nmap). On Windows, mDNS names often don't resolve, so use the IP address.

## Mac/PC tools

Four Python scripts in [`tools/`](tools). Developed and tested on macOS with Python 3.12. They are written to run on Linux and Windows too, but **they have not been tested on Windows** (or Linux). `<profiler-ip>` below is the profiler's IP address, or `powerprofiler.local` on the same subnet.

The examples below use macOS/Linux syntax. **On Windows:**

| macOS / Linux | Windows (Command Prompt or PowerShell) |
|---|---|
| `python3 tools/pp_logger.py …` | `py tools\pp_logger.py …` |
| `tools/.venv/bin/python` | `tools\.venv\Scripts\python.exe` |
| `tools/.venv/bin/pip` | `tools\.venv\Scripts\pip.exe` |
| `--serial /dev/cu.usbmodemXXXX` | `--serial COM5` (see Device Manager → Ports, or `arduino-cli board list`) |
| `nc <profiler-ip> 4210` | PuTTY, connection type Raw, port 4210 |

Install Python from python.org (tick "Add python.exe to PATH") or the Microsoft Store. Windows Firewall doesn't get in the way: the scripts only make outgoing connections. A serial port can only be open in one program at a time on Windows, so close the Arduino serial monitor before using `--serial`.

| Script | What it does | Needs |
|---|---|---|
| [`pp_logger.py`](tools/pp_logger.py) | Logs the 1 s records to CSV, for hours. Reconnects and fills gaps. | Python 3 only (pyserial for `--serial`) |
| [`pp_report.py`](tools/pp_report.py) | Summarises a CSV: sleep current, events, mAh/day. | Python 3 only |
| [`pp_burst.py`](tools/pp_burst.py) | Captures a raw-sample burst; saves CSV and a PNG plot; lists each pulse. | matplotlib (and pyserial for `--serial`) |
| [`pp_check.py`](tools/pp_check.py) | Zero and known-load checks, with PASS/FAIL. | Python 3 only |

To set up matplotlib and pyserial in a virtual environment:

```bash
python3 -m venv tools/.venv && tools/.venv/bin/pip install -r tools/requirements.txt
```

On Windows:

```bash
py -m venv tools\.venv && tools\.venv\Scripts\pip.exe install -r tools\requirements.txt
```

### Log to CSV: `pp_logger.py`

```bash
python3 tools/pp_logger.py --host <profiler-ip> --out logs/run.csv
```

While it runs, the logger stops the computer going to sleep on its own: on macOS through `caffeinate`, on Windows through the system's power-request API. On Linux, run it under `systemd-inhibit` if needed. Closing a laptop's lid can still put it to sleep, so leave the lid open or set the lid action to do nothing. `--no-keep-awake` turns this off.

- Writes one row a second. Stops after `--hours`, or on Ctrl-C.
- If the link drops or stalls for 5 s, it reconnects and asks the profiler to replay what was missed (`SINCE`), so the CSV has every second, with no gaps or duplicates.
- Replayed rows have `replayed=1`, and their `time` is placed from the profiler's own uptime, not from when they arrived.
- Run it again with the same `--out` file to carry on where it stopped; it replays the gap. If the profiler restarted in the meantime, the `boot` column changes and `seq` starts again from 0.
- Events (connects, drops, gaps) print as lines starting `# ` and also go to `<out>.events.log`.
- `--serial /dev/cu.usbmodemXXXX` (Windows: `--serial COM5`) logs over USB instead of Wi-Fi.
- The profiler serves two TCP clients at once, so `pp_burst.py` can run alongside the logger without disturbing it. A third connection is refused with `ERR BUSY`; the logger then retries every 3 s.

CSV columns: `time`, `rx_time`, `replayed`, `boot`, `seq`, `up_s`, `utc`, `n`, `mean_ma`, `base_ma`, `min_ma`, `max_ma`, `p10_ma`, `vbus_v`, `mah`, `miss`, `ovf`, `i2cerr`, `qdrop`, `rssi`. Most are the record fields described under [Protocol reference](#protocol-reference). `time` is when the record was taken and `rx_time` when it arrived, both on this computer's clock. The files are UTF-8.

### Report: `pp_report.py`

```bash
python3 tools/pp_report.py logs/run.csv --from 14:00 --to 14:10
```

It gives:
- the average current and the equivalent mAh/day (cross-checked against the profiler's charge counter);
- the **sleep baseline**;
- a table of **events**: each second whose peak reached `--threshold` (default 5 mA), grouped into kinds by their peak current. For each kind: peak, how often, charge per event, estimated duration, and what it adds in mA and mAh/day;
- a breakdown of where the average goes: baseline + each kind of event + everything else below the threshold;
- the battery voltage at the start and end, and its rate of change.

Options:
- `--from`/`--to` take `HH:MM[:SS]` (on the log's first date) or a full ISO date-time.
- Event kinds are grouped automatically, or you can name them by peak range: `--bands "adv=5-30,relay=30-400"`.

From 1 s records alone, an event's duration is estimated as if it were flat-topped, and a second holding two kinds of event is counted under the higher peak. Use a burst to see real shapes.

### Bursts: `pp_burst.py`

```bash
tools/.venv/bin/python tools/pp_burst.py --host <profiler-ip> --seconds 10
```

- Captures 1–60 s of raw samples into the profiler's memory, then transfers them.
- Saves `logs/burst_<date>_<time>.csv` (`t_us,ma`) and a `.png`: the whole capture, plus a zoom on its biggest pulse.
- Prints every pulse at or above `--threshold`: start, duration, peak and charge above the baseline, grouped into kinds with typical spacing.
- `--file <csv>` re-plots a saved burst. `--log-y` shows the baseline underneath large pulses. `--title` sets the plot title.
- Over Wi-Fi it uses the profiler's second TCP connection, so a running logger isn't disturbed.

#### Reading the plots

Every plot is made by `pp_burst.py` with matplotlib, from the burst's raw samples. The two in this README came from these commands (the 60 s one needs a minute to be sure of catching a once-a-minute event):

```bash
tools/.venv/bin/python tools/pp_burst.py --host <profiler-ip> --seconds 10 --title "Battery Mode: 10 s burst"
```

```bash
tools/.venv/bin/python tools/pp_burst.py --host <profiler-ip> --seconds 60 --title "Battery Mode: 60 s burst"
```

Each plot has:

- **A heading:** the title, then the sample count, capture length and sample rate, the mean current over the whole burst, the highest sample, and how many pulses reached `--threshold`.
- **The top panel:** the whole burst, current against time since the burst started (ms). A **grey band** marks the stretch shown in the bottom panel.
- **The bottom panel** (only when there's at least one pulse): a zoom on the pulse with the most charge, with a margin either side. Its heading gives that pulse's duration, peak and charge above the baseline.
- **The dashed line:** the baseline, which is the mean of the middle 80% of samples (the same statistic as `BASE_MA`). Its value is labelled in the top panel.

The current is drawn as steps: each sample is a flat segment covering its own ~0.6 ms slot, because each INA219 reading is an average over that slot. So short events look blocky when zoomed in. A 3 ms Bluetooth advertisement is only about five samples.

When large pulses hide the sleep current, `--log-y` switches the y-axis to a scale that's linear near zero and logarithmic above 1 mA.

### Checks: `pp_check.py`

Averages 60 s of records and compares the result with what's expected:

```bash
python3 tools/pp_check.py --host <profiler-ip> --zero
```

```bash
python3 tools/pp_check.py --host <profiler-ip> --r-ohms 9970 --v 3.817
```

- `--zero` runs `ZERO` first, with VIN− disconnected, then checks the average is within ±0.02 mA of 0.
- `--r-ohms` is the load resistor's value as measured with your meter, and `--v` the battery voltage from your meter. Without `--v` it uses the profiler's own bus voltage.
- Passes if within 2% or 0.02 mA, whichever is larger.

## Typical session

1. **Power the profiler and let it warm up for about 30 minutes.** The zero drifts while the board warms (see [Zero drift](#zero-drift)).
2. **Wire battery + to VIN+ and battery − to GND, with VIN− open.** Run the zero:
   ```bash
   python3 tools/pp_check.py --host <profiler-ip> --zero
   ```
3. **Connect the device** (VIN− to its battery +, battery − to its battery −). Unplug its charger and keep it off USB.
4. **Start logging**:
   ```bash
   python3 tools/pp_logger.py --host <profiler-ip> --out logs/mydevice.csv
   ```
5. **Look at the events** with a burst or two:
   ```bash
   tools/.venv/bin/python tools/pp_burst.py --host <profiler-ip> --seconds 10
   ```
6. **Report** on a quiet stretch of the log:
   ```bash
   python3 tools/pp_report.py logs/mydevice.csv --from 14:30 --to 14:40
   ```

## Example: a sleeping Bluetooth sensor

The device the profiler was built for: an nRF52840-based sensor, running on its battery with no Bluetooth client connected. Once a minute it takes a reading, switching a relay for about 100 ms.

A 10 s burst shows its Bluetooth advertising every 2 s. Each event is about 2–3 ms long and peaks at 15–17 mA, with three peaks, one per advertising channel. In between, it sleeps at about 0.056 mA.

![A 10 s burst: Bluetooth advertising every 2 s, zoomed on one advertisement](docs/images/burst-10s-ble-advertising.png)

A 60 s burst (top of this page) catches the once-a-minute reading:
- about 20 ms at ~5 mA while the processor wakes;
- the relay coil ramping up to ~71 mA;
- about 80 ms at 71 mA;
- about 15 ms at ~4.5 mA, then back to sleep.

`pp_burst.py` summarised that minute:

| Event | How often | Duration | Peak | Charge each | Average it adds |
|---|---|---|---|---|---|
| Sleep baseline | continuous | | | | 0.056 mA |
| Bluetooth advertising | every 2.006 s | ~2.4 ms | ~16.8 mA | ~0.031 mAs | ~0.016 mA |
| Reading + relay | every 60 s | ~107 ms | 71.4 mA | 6.9 mAs | ~0.115 mA |
| **Whole minute** | | | | | **0.209 mA** |

So the relay alone used most of the 0.15 mA budget, and that's where to look first. That was the profiler's whole purpose.

## Accuracy, calibration and zero drift

### Calibration

The INA219 and the RAK16000's 1% shunt together can be off by a couple of percent. Calibrating corrects this with one constant, `SHUNT_OHMS` in [`config.h`](firmware/PowerProfiler/config.h). To calibrate:

1. Set `SHUNT_OHMS` to 0.1 and flash.
2. Zero (VIN− open): `pp_check.py --zero`.
3. Measure a resistor of about 1 kΩ (out of circuit) and the battery voltage with your meter. Connect the resistor from VIN− to battery −, and run `pp_check.py --r-ohms <R> --v <V>`.
4. New `SHUNT_OHMS` = 0.1 × measured ÷ expected. Flash again and recheck.

The author's unit read +1.75% high at 0.1 Ω and was set to 0.10175. After that, every known load read within 0.5% of a handheld meter:

| Load | Expected | Measured | Error |
|---|---|---|---|
| 22 kΩ (after a fresh zero) | 0.1738 mA | 0.1744 mA | +0.0006 mA (+0.34%) |
| 1 kΩ | 3.8323 mA | 3.8228 mA | −0.25% |
| 680 Ω | 5.6617 mA | 5.6429 mA | −0.33% |
| 220 Ω | 17.162 mA | 17.241 mA | +0.46% |

A handheld meter is itself good to roughly 0.5–1% on volts and ohms, so that's the practical limit of calibrating this way.

### Zero drift

The zero offset wanders slowly. In testing it moved by −0.012 mA over the first 1–2 hours after power-on. That made the low-current tests (22 kΩ, 10 kΩ, 1 kΩ) all read about 0.01 mA low until a fresh `ZERO`, after which the 22 kΩ test read within 0.0006 mA. Once the board had warmed up, the zero moved only 0.0008 mA in the next half hour.

**Why it drifts.** −0.012 mA across the shunt is only **1.2 µV** at the INA219's input, about an eighth of one 10 µV reading step. It's only visible because ~100,000 noisy readings a minute average out much finer than one step. Likely causes:

1. **Warm-up.** The ESP32 running Wi-Fi uses about half a watt on the same small base as the RAK16000, so the board warms by several degrees over the first 20–30 minutes. The INA219's offset typically drifts about 0.1 µV per °C, which would account for most of it.
2. **Thermocouple voltages at the joints.** Wherever two different metals meet (screw terminals, solder, resistor leads), a temperature difference makes a few µV per °C. Handling the wiring warms those joints and gives small, short-lived shifts of this size.

**How much it matters.** With the 0.1 Ω shunt, expect the zero to wander by about **±0.01 mA**:

| Current being measured | Possible error from drift |
|---|---|
| 0.15 mA | up to about 7% |
| 0.6 mA | under 2% |
| several mA and up | negligible |

**What to do:**

- **Warm up for about 30 minutes,** then run `ZERO` (battery connected, device lead open) **just before** an important low-current measurement.
- **Always zero with the battery connected.** The offset also depends on the voltage at the inputs: 0.003 mA with nothing connected, 0.043 mA with a LiPo on VIN+.
- **A long run can't re-zero itself** partway through, because that would mean disconnecting the device's battery. For a 24 h run, zero once warmed up and accept about ±0.01 mA.
- **Don't touch the terminals and wiring** during a measurement.
- **For µA-level work, fit a 1 Ω shunt** in place of the RAK16000's 0.1 Ω. The same 1.2 µV then means only 0.0012 mA, ten times less.
  - Each sample then resolves 10 µA. The firmware picks the INA219's input range from `MAX_CURRENT_MA` (400 mA) and `SHUNT_OHMS`, so with 1 Ω it switches to its widest range (±320 mV) by itself, which is about ±320 mA.
  - The shunt drops 1 mV per mA, so at a 120 mA radio peak the device sees 0.12 V less. Check it tolerates that.
  - Update `SHUNT_OHMS` and recalibrate afterwards.

## Protocol reference

The same plain-text protocol runs over TCP (port 4210) and USB serial (115200 baud): one line at a time, `KEY=value` fields separated by spaces. Lines starting `# ` are information, and `OK …` or `ERR …` answer commands.

### The 1 s record

```text
SEQ=812 UP_S=813.004 N=1686 MEAN_MA=0.6123 BASE_MA=0.5987 MIN_MA=0.40 MAX_MA=3.20 P10_MA=0.50 VBUS_V=3.912 MAH=0.138211 MISS=0 OVF=0 I2CERR=0 QDROP=0 RSSI=-58 UTC=2026-11-30T14:02:11Z
```

| Field | Meaning |
|---|---|
| `SEQ` | Record number, +1 every second from boot |
| `UP_S` | Profiler uptime, s |
| `N` | Samples in this second (about 1,680) |
| `MEAN_MA` | Mean current, weighted by each sample's actual time interval |
| `BASE_MA` | Baseline: the mean of the middle 80% of this second's samples. Ignores events shorter than about 100 ms, and isn't pulled low by noise the way a low percentile is. |
| `MIN_MA`, `MAX_MA` | Lowest and highest sample |
| `P10_MA` | 10th percentile. Reads low by about 1.3× the sample noise; prefer `BASE_MA`. |
| `VBUS_V` | Battery voltage at VIN−, read once a second (held during a burst) |
| `MAH` | Charge since boot, from every sample |
| `MISS` | Conversions that came and went unread (should be 0) |
| `OVF` | Samples at the edge of the INA219's range |
| `I2CERR` | Failed I2C reads this second |
| `QDROP` | Records dropped inside the profiler since boot (should be 0) |
| `RSSI` | Wi-Fi signal, dBm (router mode only) |
| `UTC` | Time from the internet (router mode, once synced) |

### Commands

| Command | What it does |
|---|---|
| `HELP` | Lists the commands |
| `STATUS` | Firmware, boot ID (`BOOT`), uptime (`UP_S`), Wi-Fi mode and IP, shunt, zero offset, buffer fill. Over USB, also the AP name and password. |
| `ZERO` | Averages 5 s with the device's battery lead **open**, stores the offset on the board, and subtracts it from then on |
| `BURST <s>` | Captures raw samples for 1–60 s, then sends `BURST_BEGIN …`, one `t_us,ma` line per sample, and `BURST_END` |
| `SINCE <seq>` | Replays buffered records from `<seq>`, then carries on live |
| `WIFIMODE STA` or `WIFIMODE AP` | Switches Wi-Fi mode and stores it. Over TCP, add `CONFIRM`, since it drops that connection. |
| `WIFI "<ssid>" "<pass>"` | Stores router credentials (USB only) |
| `APPASS "<pass>"` | Stores the access-point password, 8–63 characters (USB only) |

The profiler serves up to two TCP connections at once (`TCP_SLOTS` in `config.h`), for example the logger and the burst plotter. Each connection starts with a banner line and a `STATUS` line. A third connection gets `ERR BUSY` and is closed.

## How it works inside

- **Sampling (ESP32-S3 core 1, nothing else runs there):**
  - The INA219 runs continuously at 12-bit, shunt only. The firmware polls its conversion-ready flag over 400 kHz I2C and reads every conversion: about 1,686 a second on the author's chip (593 µs each).
  - Once a second, it switches briefly to read the bus voltage. That costs about 2 ms of shunt samples, so it's skipped during bursts, which keeps bursts gap-free.
  - The charge total and each second's mean are weighted by the actual time between samples, so short gaps don't bias them.
- **Records (core 0):** at the end of each second the sampler hands its samples to a small task on the other core. That task works out the baseline and the percentile, so the sampler never stalls.
- **Network (core 0):** Wi-Fi, the TCP server, USB serial and commands.
  - The last 24 h of 1 s records sit in a ring buffer in PSRAM, so a client that reconnects can `SINCE` its way back to where it left off.
  - Bursts are captured to PSRAM first and sent afterwards, so Wi-Fi delays can't drop samples.
  - Each boot gets a random `BOOT` ID, so clients can tell when the profiler has restarted.
- **Settings** (Wi-Fi mode and credentials, zero offset) are stored in the ESP32's flash (NVS) and survive power-off and reflashing.

## Limitations and known issues

- **Two TCP clients at most.** A third is turned away with `ERR BUSY`; the logger then retries every 3 s.
- **`powerprofiler.local`** doesn't resolve across subnets; use the IP address.
- **The first second after boot** shows some missed conversions while Wi-Fi starts up. It doesn't recur.
- **Zero drift** of about ±0.01 mA with the stock shunt (see above).
- **Not yet tested:** a full 24 h run, a link-drop test on the bench setup, and access-point mode end to end.

## Project layout

```text
firmware/PowerProfiler/   Arduino sketch for the RAK3312
  PowerProfiler.ino       setup: LoRa radio to sleep, sensor-slot power, start tasks
  config.h                shunt value, ranges, timing, port: the settings you might change
  sampler.cpp/.h          INA219 sampling (core 1), zero, burst capture, 1 s records
  net.cpp/.h              Wi-Fi, TCP, USB serial, commands, record buffer (core 0)
  settings.cpp/.h         stored settings (NVS)
  record.h                the 1 s record
  secrets.example.h       optional first-boot Wi-Fi defaults (copy to secrets.h)
tools/                    Python tools for the Mac/PC
  pp_logger.py            CSV logger
  pp_report.py            log summary
  pp_burst.py             burst capture and plot
  pp_check.py             zero and known-load checks
  requirements.txt        matplotlib, pyserial
docs/images/              plots used in this README
logs/                     your logs and bursts (git-ignored)
```

## License

MIT: see [LICENSE](LICENSE).
