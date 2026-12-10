#!/usr/bin/env python3
"""Compare a recorded Dolphin audio run with the ATI reference soundtrack.
usage: audio_offset.py RECORDING REFERENCE_MP4 [step_seconds]
Prints, for each window, how far the recording lags the reference. A constant value means the music plays
without drift or gaps; a jump means samples were lost or inserted at that point. Needs ffmpeg and numpy."""
import subprocess, sys
import numpy as np
from numpy.fft import rfft, irfft

SR = 8000

def load(path, limit=None):
    cmd = ["ffmpeg", "-v", "error", "-i", path] + (["-t", str(limit)] if limit else []) + ["-ac", "1", "-ar", str(SR), "-f", "f32le", "-"]
    return np.frombuffer(subprocess.run(cmd, check=True, capture_output=True).stdout, dtype="f4")

rec = load(sys.argv[1], 230); ref = load(sys.argv[2], 215)
step = float(sys.argv[3]) if len(sys.argv) > 3 else 4.0
n = 1 << int(np.ceil(np.log2(len(ref) + 4 * SR)))
R = rfft(ref, n)
s = 4.0
while (s + 2) * SR <= len(rec):
    seg = rec[int(s * SR):int((s + 2) * SR)]
    c = irfft(R * np.conj(rfft(seg, n)), n)
    lo, hi = max(0, int((s - 4) * SR)), int((s + 4) * SR)
    k = lo + int(np.argmax(c[lo:hi]))
    print("rec %6.2f-%6.2f s  lag behind reference %.4f s" % (s, s + 2, s - k / SR))
    s += step
