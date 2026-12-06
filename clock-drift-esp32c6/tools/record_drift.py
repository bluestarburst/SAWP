#!/usr/bin/env python3

import argparse
import csv
from datetime import datetime, timezone
from pathlib import Path
import statistics
import sys
import time

import serial

SAMPLE_FIELDS = [
    "record",
    "sequence",
    "host_utc",
    "host_monotonic_ns",
    "device_timer_us",
    "rtt_us",
    "elapsed_host_utc_us",
    "elapsed_host_monotonic_us",
    "elapsed_device_us",
    "drift_vs_macos_us",
    "drift_vs_monotonic_us",
    "rate_vs_macos_ppm",
    "rate_vs_monotonic_ppm",
    "fit_samples",
]


def wait_for_ready(port: serial.Serial, timeout_seconds: float) -> None:
    deadline = time.monotonic() + timeout_seconds
    next_hello = 0.0
    while time.monotonic() < deadline:
        if time.monotonic() >= next_hello:
            port.write(b"HELLO\n")
            port.flush()
            next_hello = time.monotonic() + 0.5
        line = port.readline().decode("ascii", errors="replace").strip()
        if line == "READY":
            return
    raise TimeoutError("ESP32 did not send READY before the timeout")


def exchange_ping(port: serial.Serial, sequence: int, timeout_seconds: float) -> dict:
    sent_utc_ns = time.time_ns()
    sent_monotonic_ns = time.monotonic_ns()
    port.write(f"PING,{sequence}\n".encode("ascii"))
    port.flush()

    deadline = time.monotonic() + timeout_seconds
    while time.monotonic() < deadline:
        line = port.readline().decode("ascii", errors="replace").strip()
        fields = line.split(",")
        if len(fields) != 3 or fields[0] != "PONG":
            continue
        try:
            response_sequence = int(fields[1])
            device_timer_us = int(fields[2])
        except ValueError:
            continue
        if response_sequence != sequence:
            continue

        received_monotonic_ns = time.monotonic_ns()
        received_utc_ns = time.time_ns()
        return {
            "sequence": sequence,
            "host_utc_ns": (sent_utc_ns + received_utc_ns) // 2,
            "host_monotonic_ns": (sent_monotonic_ns + received_monotonic_ns) // 2,
            "device_timer_us": device_timer_us,
            "rtt_ns": received_monotonic_ns - sent_monotonic_ns,
        }

    raise TimeoutError(f"no response for ping {sequence}")


def estimate_rate_ppm(samples: list[dict], host_clock: str) -> tuple[float, int]:
    rtt_limit = statistics.median(sample["rtt_ns"] for sample in samples)
    points = [sample for sample in samples if sample["rtt_ns"] <= rtt_limit]
    origin = points[0]
    x_values = [(sample[host_clock] - origin[host_clock]) / 1000 for sample in points]
    y_values = [
        sample["device_timer_us"] - origin["device_timer_us"] for sample in points
    ]

    x_mean = statistics.mean(x_values)
    y_mean = statistics.mean(y_values)
    variance = sum((x - x_mean) ** 2 for x in x_values)
    if variance == 0:
        raise ValueError("not enough distinct host clock samples to estimate drift")
    covariance = sum(
        (x - x_mean) * (y - y_mean) for x, y in zip(x_values, y_values)
    )
    return (covariance / variance - 1) * 1_000_000, len(points)


def utc_string(epoch_ns: int) -> str:
    seconds, nanoseconds = divmod(epoch_ns, 1_000_000_000)
    timestamp = datetime.fromtimestamp(seconds, tz=timezone.utc)
    return f"{timestamp:%Y-%m-%dT%H:%M:%S}.{nanoseconds // 1000:06d}Z"


def sample_row(sample: dict, baseline: dict) -> dict:
    elapsed_utc_us = (sample["host_utc_ns"] - baseline["host_utc_ns"]) // 1000
    elapsed_monotonic_us = (
        sample["host_monotonic_ns"] - baseline["host_monotonic_ns"]
    ) // 1000
    elapsed_device_us = sample["device_timer_us"] - baseline["device_timer_us"]
    return {
        "record": "sample",
        "sequence": sample["sequence"],
        "host_utc": utc_string(sample["host_utc_ns"]),
        "host_monotonic_ns": sample["host_monotonic_ns"],
        "device_timer_us": sample["device_timer_us"],
        "rtt_us": f"{sample['rtt_ns'] / 1000:.1f}",
        "elapsed_host_utc_us": elapsed_utc_us,
        "elapsed_host_monotonic_us": elapsed_monotonic_us,
        "elapsed_device_us": elapsed_device_us,
        "drift_vs_macos_us": elapsed_device_us - elapsed_utc_us,
        "drift_vs_monotonic_us": elapsed_device_us - elapsed_monotonic_us,
        "rate_vs_macos_ppm": "",
        "rate_vs_monotonic_ppm": "",
        "fit_samples": "",
    }


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Record ESP32-C6 timer drift against the Mac clocks."
    )
    parser.add_argument("--port", required=True, help="USB serial port, e.g. /dev/cu.usbmodem1101")
    parser.add_argument("--baudrate", type=int, default=115200)
    parser.add_argument("--duration-seconds", type=int, default=3600)
    parser.add_argument("--interval-seconds", type=float, default=1.0)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    if (
        args.duration_seconds <= 0
        or args.interval_seconds <= 0
        or args.interval_seconds > args.duration_seconds
    ):
        parser.error("duration must be positive and interval must be within the duration")
    return args


def main() -> int:
    args = parse_args()
    output = args.output
    if output is None:
        stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")
        output = Path(__file__).resolve().parents[1] / f"clock-drift-{stamp}.csv"

    samples = []
    try:
        with serial.Serial(args.port, args.baudrate, timeout=0.2, write_timeout=5) as port:
            wait_for_ready(port, timeout_seconds=30)
            print("ESP32 ready; starting drift measurement.", file=sys.stderr)

            first = exchange_ping(port, 0, timeout_seconds=5)
            samples.append(first)
            end_ns = first["host_monotonic_ns"] + args.duration_seconds * 1_000_000_000
            interval_ns = int(args.interval_seconds * 1_000_000_000)
            next_sample_ns = first["host_monotonic_ns"] + interval_ns

            output.parent.mkdir(parents=True, exist_ok=True)
            with output.open("w", newline="", encoding="utf-8") as csv_file:
                writer = csv.DictWriter(csv_file, fieldnames=SAMPLE_FIELDS)
                writer.writeheader()
                writer.writerow(sample_row(first, first))
                csv_file.flush()

                sequence = 1
                while next_sample_ns <= end_ns:
                    remaining_ns = next_sample_ns - time.monotonic_ns()
                    if remaining_ns > 0:
                        time.sleep(remaining_ns / 1_000_000_000)
                    try:
                        sample = exchange_ping(port, sequence, timeout_seconds=5)
                    except TimeoutError as error:
                        print(error, file=sys.stderr)
                        sequence += 1
                        next_sample_ns += interval_ns
                        continue

                    samples.append(sample)
                    writer.writerow(sample_row(sample, first))
                    csv_file.flush()
                    sequence += 1
                    next_sample_ns += interval_ns

                utc_ppm, utc_fit_count = estimate_rate_ppm(samples, "host_utc_ns")
                monotonic_ppm, _ = estimate_rate_ppm(
                    samples, "host_monotonic_ns"
                )
                final_row = sample_row(samples[-1], first)
                final_row.update(
                    {
                        "record": "summary",
                        "sequence": "",
                        "rtt_us": "",
                        "rate_vs_macos_ppm": f"{utc_ppm:.6f}",
                        "rate_vs_monotonic_ppm": f"{monotonic_ppm:.6f}",
                        "fit_samples": utc_fit_count,
                    }
                )
                writer.writerow(final_row)
                csv_file.flush()
    except (serial.SerialException, TimeoutError, OSError, ValueError) as error:
        print(f"clock-drift recorder failed: {error}", file=sys.stderr)
        return 1

    print(f"Saved {len(samples)} samples to {output}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
