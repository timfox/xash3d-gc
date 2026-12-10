#!/bin/sh
# Boot mesh-frame.dol in Dolphin (flatpak, OGL, HLE DSP) on a virtual X display
# and save full-window PNG screenshots at given demo seconds.
# usage: dolphin_shot.sh OUT_DIR SECONDS [SECONDS...]   (e.g. out 30 50)
# The flatpak sandbox cannot see the repo, so the dol folder is granted read-only per run.
set -e
OUT=$1; shift
DIR=$(cd "$(dirname "$0")/../../demos/mesh-frame" && pwd)
mkdir -p "$OUT"
export OUT DIR
export SHOTS="$*"
exec xvfb-run -a -s "-screen 0 800x600x24" sh -c '
flatpak run --filesystem="$DIR:ro" org.DolphinEmu.dolphin-emu -b -v OGL -C Core.Core.DSPHLE=True -e "$DIR/mesh-frame.dol" >"$OUT/dolphin.log" 2>&1 &
t0=$(date +%s)
for s in $SHOTS; do
  while [ $(( $(date +%s) - t0 )) -lt "$s" ]; do sleep 1; done
  import -display "$DISPLAY" -window root "$OUT/shot_${s}s.png"
done
flatpak kill org.DolphinEmu.dolphin-emu
'
