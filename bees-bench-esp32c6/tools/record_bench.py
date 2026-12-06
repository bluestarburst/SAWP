"""Capture Bees UART results or convert a saved log into a CSV report."""

import argparse
import csv
from datetime import datetime, timezone
from math import isfinite
from pathlib import Path
import sys
from time import monotonic


SUMMARY = (
    "mode", "node", "slow_clock", "rounds", "sync_seconds", "guard_us", "padded_rx_slots",
    "elapsed_us", "tx_us", "rx_data_us", "rx_guard_us", "cpu_us", "sleep_us",
    "tx_packets", "tx_failures", "rx_packets", "duplicates", "sync_seen", "sync_missed",
    "max_abs_skew_us", "max_wake_error_us", "sleep_errors",
)
DETAILS = ("rx_overruns", "group_rounds", "group_mask")
MODES = {"clock_drift", "always_on_rx", "bees_full_window", "bees_early_stop"}
STATE_CURRENTS = {
    "tx_us": 119.0, "rx_data_us": 74.0, "rx_guard_us": 74.0, "cpu_us": 19.0,
    "sleep_us": 0.180,
}
DERIVED = ("awake_percent", "estimated_module_ma", "estimated_node_ma", "meter_module_ma",
           "projected_days", "guard_observation")


def parse_capture(lines, *, local=False, regulator_ma=0.05, capacity_mah=1600, meter=None):
    summaries = {}
    details = {}
    errors = []
    done = False
    for line in lines:
        marker, _, rest = line.strip().partition(",")
        if marker == "BEES_DONE":
            done = True
        elif marker == "BEES_ERROR":
            errors.append(rest)
        elif marker == "BEES_MISSING":
            errors.append(f"root did not receive a complete report from node {rest}")
        elif marker == "BEES_SUMMARY":
            row = dict(zip(SUMMARY, rest.split(","), strict=True))
            row.update((key, int(value)) for key, value in row.items()
                       if key not in ("mode", "slow_clock"))
            node = row["node"]
            if node not in range(3) or node in summaries or row["mode"] not in MODES:
                raise ValueError(f"unexpected summary for node {node}")
            if any(value < 0 for value in row.values() if isinstance(value, int)):
                raise ValueError(f"negative counters in summary for node {node}")
            if not (1 <= row["rounds"] <= 360 and row["sync_seconds"] in (10, 60)
                    and row["guard_us"] >= 2000 and row["guard_us"] % 2 == 0):
                raise ValueError(f"invalid trial settings for node {node}")
            if not row["elapsed_us"] or sum(row[key] for key in STATE_CURRENTS) != row["elapsed_us"]:
                raise ValueError(f"state timers do not add up to elapsed time for node {node}")
            summaries[node] = row
        elif marker == "BEES_DETAILS":
            node, *values = map(int, rest.split(","))
            if node not in range(3) or node in details or any(v < 0 for v in values):
                raise ValueError(f"unexpected details for node {node}")
            details[node] = dict(zip(DETAILS, values, strict=True))

    if not done:
        errors.append("capture ended before BEES_DONE")
    if not summaries:
        errors.append("capture has no summaries")
    modes = {row["mode"] for row in summaries.values()}
    if len(modes) > 1:
        raise ValueError("capture contains multiple trial modes")
    expected = {0, 1, 2} if not local and modes != {"always_on_rx"} else set(summaries)
    if expected - summaries.keys():
        errors.append(f"missing summaries from nodes {sorted(expected - summaries.keys())}")
    if not expected <= details.keys():
        errors.append(f"missing trial details for nodes {sorted(expected - details.keys())}")

    rows = []
    for node, row in sorted(summaries.items()):
        detail = details.get(node, {})
        row.update(detail)
        elapsed = row["elapsed_us"]
        estimate = sum(row[key] * current for key, current in STATE_CURRENTS.items()) / elapsed
        observation = "not_applicable"
        if node != 0 and row["mode"] != "always_on_rx":
            interval = row["sync_seconds"] // 10
            expected_syncs = (row["rounds"] + interval - 1) // interval
            if (row["sync_seen"] != expected_syncs or row["sync_missed"]
                    or row["sleep_errors"] or not row["sleep_us"] or detail.get("rx_overruns") != 0):
                observation = "incomplete"
            elif 2 * row["max_abs_skew_us"] >= row["guard_us"]:
                observation = "outside_guard"
            else:
                observation = "within_guard_observed"
        row.update(
            awake_percent=f"{100 * (elapsed - row['sleep_us']) / elapsed:.3f}",
            estimated_module_ma=f"{estimate:.6f}",
            estimated_node_ma=f"{estimate + regulator_ma:.6f}",
            meter_module_ma=(meter or {}).get(node, ""),
            projected_days=f"{capacity_mah / (24 * (estimate + regulator_ma)):.3f}",
            guard_observation=observation,
        )
        rows.append(row)
    return rows, errors


def serial_lines(port, timeout):
    import serial

    with serial.Serial(port, baudrate=115200, timeout=1) as device:
        deadline = monotonic() + timeout
        while monotonic() < deadline:
            line = device.readline().decode("utf-8", errors="replace")
            if line:
                yield line
                if line.strip() == "BEES_DONE" or line.startswith("BEES_ERROR,"):
                    return


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--log", type=Path)
    source.add_argument("--port")
    parser.add_argument("--timeout", type=int, default=3800)
    parser.add_argument("--local", action="store_true", help="accept a standalone relay log")
    parser.add_argument("--output", type=Path)
    parser.add_argument("--regulator-ma", type=float, default=0.05)
    parser.add_argument("--capacity-mah", type=float, default=1600)
    parser.add_argument("--meter", action="append", default=[], metavar="NODE=MA",
                        help="external mean module current over the same trial")
    args = parser.parse_args()
    if (args.timeout <= 0 or not isfinite(args.regulator_ma) or args.regulator_ma < 0
            or not isfinite(args.capacity_mah) or args.capacity_mah <= 0):
        parser.error("timeout and capacity must be positive and regulator current nonnegative")
    meter = {}
    for reading in args.meter:
        try:
            key, value = reading.split("=")
            node, current = int(key), float(value)
            if node not in range(3) or node in meter or not isfinite(current) or current < 0:
                raise ValueError
            meter[node] = current
        except ValueError:
            parser.error("--meter needs a distinct node 0–2 and a nonnegative current in mA")
    opts = dict(local=args.local, regulator_ma=args.regulator_ma, capacity_mah=args.capacity_mah,
                meter=meter)
    try:
        if args.log:
            with args.log.open(encoding="utf-8") as handle:
                rows, errors = parse_capture(handle, **opts)
        else:
            print(f"Recording {args.port}. Reset the root after starting the recorder.", file=sys.stderr)
            rows, errors = parse_capture(serial_lines(args.port, args.timeout), **opts)
        if rows:
            timestamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")
            output = args.output or Path(f"bees-bench-{timestamp}.csv")
            with output.open("x", newline="", encoding="utf-8") as handle:
                writer = csv.DictWriter(handle, fieldnames=(*SUMMARY, *DETAILS, *DERIVED))
                writer.writeheader()
                writer.writerows(rows)
            print(output)
    except (ValueError, OSError, ImportError) as e:
        print(f"Capture failed: {e}", file=sys.stderr)
        return 1
    for error in errors:
        print(error, file=sys.stderr)
    return int(bool(errors))


if __name__ == "__main__":
    raise SystemExit(main())
