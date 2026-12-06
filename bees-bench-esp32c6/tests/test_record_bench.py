from pathlib import Path
import csv
import subprocess
import sys
import tempfile
import unittest


PROJECT = Path(__file__).resolve().parents[1]
RECORDER = PROJECT / "tools" / "record_bench.py"


class RecordBenchTests(unittest.TestCase):
    def capture(self, lines, *options):
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "serial.log"
            output = Path(directory) / "report.csv"
            log.write_text("\n".join(lines), encoding="utf-8")
            result = subprocess.run(
                [sys.executable, str(RECORDER), "--log", str(log), "--output", str(output), *options],
                check=False, text=True, capture_output=True,
            )
            if output.exists():
                with output.open(newline="", encoding="utf-8") as stream:
                    return result, list(csv.DictReader(stream))
            return result, []

    def test_always_on_does_not_treat_meter_current_as_a_model_input(self):
        result, rows = self.capture([
            "BEES_SUMMARY,always_on_rx,0,RC_SLOW,1,60,80000,0,"
            "10000000,0,10000000,0,0,0,0,0,0,0,0,0,0,0,0",
            "BEES_DETAILS,0,0,0,0",
            "BEES_DONE",
        ], "--meter", "0=72.8")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(rows[0]["estimated_module_ma"], "74.000000")
        self.assertEqual(rows[0]["estimated_node_ma"], "74.050000")
        self.assertEqual(rows[0]["meter_module_ma"], "72.8")
        self.assertEqual(rows[0]["guard_observation"], "not_applicable")

    def test_unreceived_sync_cannot_pass_guard_check(self):
        result, rows = self.capture([
            "BEES_SUMMARY,clock_drift,2,XTAL32K,2,10,6000,0,"
            "20000000,0,10000,10000,30000,19950000,0,0,1,0,1,1,200,10,0",
            "BEES_DETAILS,2,0,0,0",
            "BEES_DONE",
        ], "--local")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(rows[0]["guard_observation"], "incomplete")

    def test_partial_root_capture_keeps_data_and_exits_nonzero(self):
        result, rows = self.capture([
            "BEES_SUMMARY,bees_full_window,0,RC_SLOW,1,60,80000,2,"
            "10000000,10000,20000,30000,40000,9900000,4,0,2,1,0,0,0,20,0",
            "BEES_DETAILS,0,0,1,3",
            "BEES_MISSING,2",
            "BEES_DONE",
        ])
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("missing summaries from nodes [1, 2]", result.stderr)
        self.assertEqual(rows[0]["node"], "0")

    def test_overlapping_state_timers_are_rejected(self):
        result, rows = self.capture([
            "BEES_SUMMARY,always_on_rx,0,RC_SLOW,1,60,80000,0,"
            "10000000,0,10000000,1,0,0,0,0,0,0,0,0,0,0,0",
            "BEES_DETAILS,0,0,0,0",
            "BEES_DONE",
        ])
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("state timers do not add up", result.stderr)
        self.assertEqual(rows, [])


if __name__ == "__main__":
    unittest.main()
