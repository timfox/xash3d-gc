#!/bin/sh
# Compare a Dolphin screenshot with an ATI movie frame.
# usage: shot_diff.sh SHOT.png ATI.png OUT_PREFIX
# NOCROP=1 skips the crop (use with a 640x480 shot from SCREEN=640x480 dolphin_shot.sh, where the window is the whole picture).
# Crops the shot to its non-black picture area, scales both to 320x240, writes
# OUT_PREFIX_crop.png, OUT_PREFIX_diff.png, OUT_PREFIX_side.png and prints crop box and RMSE (0-1).
set -e
S=$1; A=$2; P=$3
if [ -n "$NOCROP" ]; then
  convert "$S" -resize 320x240! "${P}_crop.png"
else
  BOX=$(convert "$S" -fuzz 3% -trim -format '%wx%h%O' info:)
  echo "picture area: $BOX"
  convert "$S" -fuzz 3% -trim +repage -resize 320x240! "${P}_crop.png"
fi
convert "$A" -resize 320x240! "${P}_ati320.png"
RM=$(compare -metric RMSE "${P}_crop.png" "${P}_ati320.png" "${P}_diff.png" 2>&1 || true)
echo "RMSE: $RM"
convert "${P}_ati320.png" "${P}_crop.png" "${P}_diff.png" +append "${P}_side.png"
