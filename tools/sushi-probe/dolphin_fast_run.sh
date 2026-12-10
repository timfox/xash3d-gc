#!/bin/sh
# Play ${DOL:-mesh-frame.dol} in Dolphin with the Null video backend at unlimited speed, so the whole
# 204 s demo runs in a few minutes. No image is produced; the log gets "t <seconds> presents <n>"
# every 2 s of demo time, which shows stalls and crashes.
# usage: [AUDIO_SINK=pulse-sink-name to send the demo audio to that sink so it can be recorded] [SPEED=1.0 for real-time pacing, default 0 = unlimited] [DOL=name] dolphin_fast_run.sh LOG_FILE [True|False for HLE DSP] [MAX_SECONDS]
LOG=$(realpath -m "$1"); HLE=${2:-True}; MAX=${3:-420}
DIR=$(cd "$(dirname "$0")/../../demos/mesh-frame" && pwd)
export LOG HLE DIR
timeout "$MAX" xvfb-run -a -s "-screen 0 800x600x24" sh -c 'flatpak run ${AUDIO_SINK:+--env=PULSE_SINK=$AUDIO_SINK} --filesystem="$DIR:ro" org.DolphinEmu.dolphin-emu -b -v Null -C Core.Core.DSPHLE=$HLE -C Core.Core.EmulationSpeed=${SPEED:-0} -C Logger.Logs.OSREPORT=True -C Logger.Options.WriteToConsole=True -e "$DIR/${DOL:-mesh-frame.dol}" >"$LOG" 2>&1'
grep -a "presents" "$LOG" | tail -1
