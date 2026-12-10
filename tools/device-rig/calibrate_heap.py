#!/usr/bin/env python3
"""Turn a real X3/X4 serial log into a simulator heap profile.

The simulator's X3 heap model (src/simulator/DeviceLimits.cpp) ships with
figures from public X3/X4 logs. This script replaces them with your reader's:

  1. Capture a log on the reader (device-rig firmware or any build that logs
     [MEM] lines): boot, wait on the home screen for 25 s, then connect to
     Wi-Fi (e.g. open the Storyteller library) and wait another 25 s.
        rig.py run scenarios/calibrate.txt --out rig-out
  2. Run this script with that log and the simulator binary:
        calibrate_heap.py rig-out/serial.log --sim .pio/build/simulator/program
     It runs the simulator to its home screen, compares the two, and writes
     simulator-device-profile.env.
  3. Use the profile:
        CROSSPOINT_SIM_DEVICE_PROFILE=simulator-device-profile.env pio run -e simulator -t run_simulator

What is measured (all from the firmware's own "[MEM] ... heap free= total=
min= maxAlloc=" lines):
  * heap total             -> CROSSPOINT_SIM_HEAP_MAIN (total minus the small second region)
  * free on the home screen -> CROSSPOINT_SIM_HEAP_RESERVE, the part of the
    device heap the simulator does not allocate itself (ESP-IDF tasks, Wi-Fi
    driver tables, SdFat and display driver buffers)
  * free / maxAlloc after "STA event: got IP" -> CROSSPOINT_SIM_WIFI_HEAP and
    CROSSPOINT_SIM_WIFI_MAX_ALLOC
"""

from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

MEM = re.compile(r"\[MEM\] (\w+): heap free=(\d+) total=(\d+) min=(\d+) maxAlloc=(\d+)")
GOT_IP = re.compile(r"STA event: got IP|\[WIFI\].*[Cc]onnected")
SECOND_REGION = 8192
DEFAULT_RESERVE = 83968


def samples(lines):
    wifi = False
    for line in lines:
        if GOT_IP.search(line):
            wifi = True
        m = MEM.search(line)
        if m:
            yield {"phase": m[1], "free": int(m[2]), "total": int(m[3]), "min": int(m[4]),
                   "maxAlloc": int(m[5]), "wifi": wifi}


def home_figures(rows):
    """Free/maxAlloc on the home screen: the first Periodic sample before Wi-Fi."""
    idle = [r for r in rows if r["phase"] == "Periodic" and not r["wifi"]]
    if not idle:
        sys.exit("No idle [MEM] Periodic line before Wi-Fi; wait 25 s on the home screen while logging.")
    return idle[0]


def run_simulator(binary: Path, profile: dict[str, int]) -> list[str]:
    env = dict(os.environ)
    env.update({k: str(v) for k, v in profile.items()})
    env.setdefault("SDL_VIDEODRIVER", "dummy")
    env["CROSSPOINT_SIM_INPUT_SCRIPT"] = "12000:QUIT"
    with tempfile.TemporaryDirectory() as sd:
        env["CROSSPOINT_SIM_SD"] = sd
        out = subprocess.run([str(binary)], env=env, capture_output=True, text=True, timeout=120,
                             cwd=sd)
    return (out.stdout + out.stderr).splitlines()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("device_log", type=Path)
    ap.add_argument("--sim", type=Path, required=True, help="simulator binary (.pio/build/simulator/program)")
    ap.add_argument("--out", type=Path, default=Path("simulator-device-profile.env"))
    args = ap.parse_args()

    rows = list(samples(args.device_log.read_text(errors="replace").splitlines()))
    if not rows:
        sys.exit("No [MEM] lines in the device log.")
    total = rows[0]["total"]
    device_home = home_figures(rows)
    profile = {"CROSSPOINT_SIM_HEAP_MAIN": total - SECOND_REGION,
               "CROSSPOINT_SIM_HEAP_SECOND": SECOND_REGION,
               "CROSSPOINT_SIM_HEAP_RESERVE": DEFAULT_RESERVE}

    sim_home = home_figures(list(samples(run_simulator(args.sim, profile))))
    # Whatever the simulator leaves free beyond the device is heap the device
    # spends on things the simulator does not model: add it to the reserve.
    profile["CROSSPOINT_SIM_HEAP_RESERVE"] = max(0, DEFAULT_RESERVE + sim_home["free"] - device_home["free"])

    wifi_rows = [r for r in rows if r["wifi"] and r["phase"] == "Periodic"]
    if wifi_rows:
        profile["CROSSPOINT_SIM_WIFI_HEAP"] = max(0, device_home["free"] - wifi_rows[0]["free"])
        profile["CROSSPOINT_SIM_WIFI_MAX_ALLOC"] = min(r["maxAlloc"] for r in wifi_rows)
    else:
        print("note: no Wi-Fi samples (no 'STA event: got IP' line); Wi-Fi figures keep their defaults")

    check = home_figures(list(samples(run_simulator(args.sim, profile))))
    lines = [f"# From {args.device_log} (device home: free={device_home['free']} maxAlloc={device_home['maxAlloc']}; "
             f"simulator with this profile: free={check['free']} maxAlloc={check['maxAlloc']})"]
    lines += [f"{k}={v}" for k, v in profile.items()]
    args.out.write_text("\n".join(lines) + "\n")
    print("\n".join(lines))
    print(f"\nWrote {args.out}. Use it with CROSSPOINT_SIM_DEVICE_PROFILE={args.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
