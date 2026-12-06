# ESP32-C6 Bees bench

Standalone ESP-IDF firmware for testing two-hop clock updates and the power
cost of scheduled 802.15.4 listening. Build the same source for each board role.

## Modes

| Profile | Default run | Behavior |
| --- | --- | --- |
| `drift` | 360 × 10 s (1 hour) | Root stays awake. Nodes 1 and 2 sleep between sync beacons. |
| `always-on` | 60 × 10 s | One board listens continuously to isolate the receiver baseline. |
| `full-window` | 60 × 10 s | Each receiver listens for the full data window. |
| `early-stop` | 60 × 10 s | Each receiver ends its data window after the first accepted packet. |

Node 0 is the reference clock. The radio path is 0 → 1 → 2 on channels 15,
20 and 25, with each node transmitting on its own channel. Each board has
one data transmit slot per round and sends two attempts, 3.5 ms apart. The
MAC payload is 64 bytes. The full PSDU is 75 bytes with header and FCS.
The receive guard is the **total** extra window, split before and after
the two attempts.

Power modes pad **idle** receive slots on a separate channel to reach three
slots per board. Node 1 has two real neighbors and one padded slot. The
end nodes have one neighbor and two padded slots. The CSV identifies padded
slots. Use `--no-padding` on all boards to measure only the three-board line.
Every ten minutes, starting at round 0, the power modes include a request,
survey, announcement and optional late joins with a three-bit bench roster.
Use `--no-group` on all boards to isolate sync and data traffic.

## Build and run

With an active ESP-IDF 6.1.1 environment and Python 3.10 or newer, run these
commands from this directory. Each trial profile has its own build directory.

~~~sh
python3 tools/build_bench.py drift 0 --sync 60 --guard-us 80000
python3 tools/build_bench.py drift 1 --sync 60 --guard-us 80000
python3 tools/build_bench.py drift 2 --sync 60 --guard-us 80000
~~~

Append `--flash PORT` to flash the corresponding role. Use `--sync 10` for
the shorter interval or `--rounds 180` for a 30-minute run. Select
`--clock xtal` only with a working external 32.768 kHz crystal. The firmware
reports the actual RTC clock source. For a mixed-clock trial, set the guard
explicitly so the schedule matches on all boards.

Repeat with `full-window` and `early-stop` on all three roles. For the
continuous RX control, load `always-on` on the board under test. Keep voltage,
placement, guard and duration fixed when comparing scheduled modes.

Connect the recorder to the root's USB-to-UART port at 115200 baud. For a
three-board trial, reset nodes 2 and 1 before resetting node 0. The relays
buffer metrics during the trial and send them back after timing ends. The
root prints one summary per node. Each relay can also print its local
summary after the run.

~~~sh
python3 -m venv .venv
.venv/bin/python -m pip install -r requirements.txt
.venv/bin/python tools/record_bench.py --port PORT
~~~

Open the recorder before resetting the boards. A saved serial log needs
no extra Python package:

~~~sh
python3 tools/record_bench.py --log trial.log --output trial.csv
~~~

Use `--local` for a relay-only log. Add `--meter 1=0.72` to record an external
mean module current of 0.72 mA for node 1 alongside the software estimate.

## Interpret the measurements

- Node 1 corrects its clock from the root's timestamp plus the configured
  midpoint, then stamps a new beacon. Node 2 updates from that fresh
  timestamp. The reported skew is the largest pre-correction disagreement
  with the parent's estimate. Calibrate the send-call to receive-callback
  midpoint on the bench. Use an independent reference to measure absolute
  root-to-node-2 clock error.
- The recorder compares the observed skew with half the total guard.
  Missing syncs or sleep failures make the guard observation incomplete.
  Allow for unobserved delay, timestamp error and temperature changes
  when choosing a production guard.
- TX, RX data, RX guard and sleep durations are software timings. The CPU
  bucket is the remaining elapsed time. The recorder weights these by
  119 mA TX, 74 mA RX, 19 mA CPU and 0.18 mA Light-sleep. It adds a
  configurable regulator current (default 0.05 mA) for the node estimate
  and uses 1,600 mAh usable capacity for projected days. A meter provides
  the independent current measurement.
- For physical current measurements, use Espressif's documented series
  connection at J5 for the exact board revision. Follow the separate
  instructions for external 3.3 V power and use only one supply path.
  Align current measurement with the trial and exclude startup and final
  reports. Firmware clears the addressable GPIO8 LED once at boot.
  The board power LED and USB bridge are outside the module power model.

Hardware references:
[ESP32-C6-DevKitC-1 current measurement](https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32c6/esp32-c6-devkitc-1/user_guide.html#current-measurement),
[ESP32-C6 current tables](https://documentation.espressif.com/esp32-c6_datasheet_en.pdf#page=66),
and [ESP32-C6 RTC sources](https://docs.espressif.com/projects/esp-idf/en/release-v6.1/esp32c6/api-reference/system/system_time.html#rtc-timer-clock-sources).

## Host tests

~~~sh
python3 -m unittest discover -s tests -v
~~~

The tests check CSV accounting, meter separation, missing syncs and partial
reports. Run the radio and power tests on the physical bench.
