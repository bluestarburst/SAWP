"""Build an ESP32-C6 Bees bench profile using the active ESP-IDF environment."""

import argparse
from pathlib import Path
import shutil
import subprocess


PROJECT = Path(__file__).resolve().parents[1]
MODES = {"drift": 0, "always-on": 1, "full-window": 2, "early-stop": 3}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=MODES)
    parser.add_argument("node", type=int, choices=range(3))
    parser.add_argument("--clock", choices=("rc", "xtal"), default="rc")
    parser.add_argument("--sync", type=int, choices=(10, 60), default=60)
    parser.add_argument("--rounds", type=int)
    parser.add_argument("--guard-us", type=int)
    parser.add_argument("--midpoint-us", type=int, default=2800)
    parser.add_argument("--no-padding", action="store_true")
    parser.add_argument("--no-group", action="store_true")
    parser.add_argument("--flash", metavar="SERIAL_PORT")
    args = parser.parse_args()
    rounds = args.rounds if args.rounds is not None else (360 if args.mode == "drift" else 60)
    guard = args.guard_us if args.guard_us is not None else (6000 if args.clock == "xtal" else 80000)
    if not 1 <= rounds <= 360:
        parser.error("--rounds must be between 1 and 360")
    if not 2000 <= guard <= 240000 or guard % 2:
        parser.error("--guard-us must be an even number between 2000 and 240000")
    if not 2000 <= args.midpoint_us <= 10000:
        parser.error("--midpoint-us must be between 2000 and 10000")
    if not shutil.which("idf.py"):
        parser.error("activate an ESP-IDF environment with ESP32-C6 tools first")

    pad = int(not args.no_padding)
    groups = int(not args.no_group)
    name = (f"build-{args.mode}-n{args.node}-{args.clock}-s{args.sync}-r{rounds}"
            f"-g{guard}-m{args.midpoint_us}-p{pad}-gm{groups}")
    build = PROJECT / name
    build.mkdir(exist_ok=True)
    override = build / "trial.defaults"
    clock = "EXT_CRYS" if args.clock == "xtal" else "INT_RC"
    override.write_text(
        f"CONFIG_RTC_CLK_SRC_{clock}=y\n"
        f"CONFIG_BEES_MODE={MODES[args.mode]}\n"
        f"CONFIG_BEES_NODE_ID={args.node}\n"
        f"CONFIG_BEES_ROUNDS={rounds}\n"
        f"CONFIG_BEES_SYNC_SECONDS={args.sync}\n"
        f"CONFIG_BEES_GUARD_US={guard}\n"
        f"CONFIG_BEES_LINK_MIDPOINT_US={args.midpoint_us}\n"
        f"CONFIG_BEES_PAD_RX={'y' if pad else 'n'}\n"
        f"CONFIG_BEES_GROUP_TRAFFIC={'y' if groups else 'n'}\n",
        encoding="utf-8",
    )
    command = [
        "idf.py", "-B", str(build), "-D", f"SDKCONFIG={build / 'sdkconfig'}",
        "-D", f"SDKCONFIG_DEFAULTS={PROJECT / 'sdkconfig.defaults'};{override}",
    ]
    if args.flash:
        command.extend(("-p", args.flash, "flash"))
    else:
        command.append("build")
    return subprocess.run(command, cwd=PROJECT, check=False).returncode


if __name__ == "__main__":
    raise SystemExit(main())
