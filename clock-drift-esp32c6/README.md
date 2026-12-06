# ESP32-C6 Clock Drift Measurement

This standalone ESP-IDF project measures the ESP32-C6 `esp_timer` against the
Mac's clock over one hour. A small host script sends serial pings, records
round-trip timing, and saves raw samples and drift estimates to CSV. No Wi-Fi
or NTP is used. The existing SAWP firmware is not used or modified by this
project.

## Configure and run

With the EIM-managed Espressif ESP-IDF 6.1.1 environment available, run the
script from this directory (or pass the script's full path). It loads the
ESP-IDF environment from the standard EIM install path if `idf.py` is not
already available, creates the host Python environment, builds and flashes
the firmware, then starts the recorder:

```sh
./run_clock_drift.sh PORT
```

Replace `PORT` with the ESP32-C6 serial port, for example
`/dev/cu.usbmodem1101` on macOS. The script records for one hour by default;
pass a duration in seconds for a shorter test, such as
`./run_clock_drift.sh PORT 60`. Close `idf.py monitor` before running it so the
recorder can exclusively open the serial port.

The script uses the current ESP-IDF environment if active. Otherwise it tries
`$IDF_PATH/export.sh` and then
`~/.espressif/v6.1.1/esp-idf/export.sh`.

The host script waits for the board's `READY` message and writes a timestamped
CSV in the project directory. To change the sample interval or output path,
run `tools/record_drift.py --help` from the project's `.venv`.

## CSV fields

- Each `sample` row includes Mac UTC and monotonic timestamps, the ESP timer
  reading, serial round-trip time, and elapsed-time differences from both Mac
  clocks.
- The final `summary` row includes the fitted clock-rate difference in ppm
  against Mac UTC and Mac monotonic time. Positive ppm means the ESP32 timer
  ran faster.

Serial latency creates uncertainty in each individual sample. The host fits
the rate using the lower-latency half of samples; keeping the USB connection
stable improves repeatability. Mac UTC may be adjusted by system time
synchronization during the run, so compare both rate estimates.
