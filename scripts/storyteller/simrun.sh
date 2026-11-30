#!/bin/bash
# Run the simulator with a scripted input and screenshots, then convert them to PNG.
# usage: simrun.sh <name> <input script> <"ms:shot;ms:shot"> [extra VAR=value ...]
# CROSSPOINT_SIM_SD (default ./sim-sd) and QA_DIR (default ./qa) locate the card and screenshots.
set -u
name=$1; script=$2; shots=$3; shift 3
repo=$(cd "$(dirname "$0")/../.." && pwd)
sd=${CROSSPOINT_SIM_SD:-$PWD/sim-sd}
out=${QA_DIR:-$PWD/qa}
mkdir -p "$out"
spec=""
IFS=';' read -ra parts <<< "$shots"
for p in "${parts[@]}"; do spec="$spec${p%%:*}:$out/${p#*:}.bmp;"; done
cd "$repo"
export DISPLAY=${DISPLAY:-:99}
env CROSSPOINT_SIM_SD="$sd" CROSSPOINT_SIM_INPUT_SCRIPT="$script" CROSSPOINT_SIM_SCREENSHOTS="${spec%;}" "$@" \
  timeout 120 .pio/build/simulator/program > "/tmp/sim-$name.log" 2>&1
echo "exit=$? log=/tmp/sim-$name.log"
python3 - "$out" <<'PY'
import sys, glob, os
from PIL import Image
for f in glob.glob(sys.argv[1] + "/*.bmp"):
    Image.open(f).save(f[:-4] + ".png"); os.remove(f)
PY
