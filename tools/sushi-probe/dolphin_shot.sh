#!/bin/sh
# Boot mesh-frame.dol in Dolphin (flatpak, OGL, HLE DSP) on a virtual X display
# and save full-window PNG screenshots at given demo seconds.
# usage: dolphin_shot.sh OUT_DIR SECONDS [SECONDS...]   (e.g. out 30 50)
# The flatpak sandbox cannot see the repo, so the dol folder is granted read-only per run.
# Only this run's Dolphin is stopped at the end; other Dolphin windows on the machine are left alone.
set -e
OUT=$1; shift
DIR=$(cd "$(dirname "$0")/../../demos/mesh-frame" && pwd)
mkdir -p "$OUT"
export OUT DIR DOL
SCREEN=${SCREEN:-800x600}  # Xvfb size; SCREEN=640x480 gives a 4:3 screen
export SHOTS="$*"
exec xvfb-run -a -s "-screen 0 ${SCREEN}x24" sh -c '
flatpak run --filesystem="$DIR:ro" org.DolphinEmu.dolphin-emu -b -v OGL -C Core.Core.DSPHLE=True -C Logger.Logs.OSREPORT=True -C Logger.Options.WriteToConsole=True -e "$DIR/${DOL:-mesh-frame.dol}" >"$OUT/dolphin.log" 2>&1 &
FPID=$!
t0=$(date +%s)
for s in $SHOTS; do
  while [ $(( $(date +%s) - t0 )) -lt "$s" ]; do sleep 1; done
  import -display "$DISPLAY" -window root "$OUT/shot_${s}s.png"
  # demo time at the moment of the grab (last "t <sec> presents" log line), so wall-clock shots can be matched to demo seconds
  echo "wall ${s}s: $(grep -a presents "$OUT/dolphin.log" | tail -1)" >>"$OUT/demo_time.txt"
done
# flatpak run is the parent of this run only; stopping it ends this sandbox
kill $FPID 2>/dev/null
for p in $(pgrep -P $FPID 2>/dev/null); do kill $p 2>/dev/null; done
wait 2>/dev/null
true
'
