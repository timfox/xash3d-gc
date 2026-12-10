#!/usr/bin/env python3
"""Save a full Dolphin playback, shot sheet, and timing evidence as a new revision."""
import argparse
import csv
import hashlib
import json
import re
import shutil
import subprocess
import tempfile
from io import BytesIO
from pathlib import Path

from PIL import Image, ImageChops, ImageDraw, ImageStat

from movie_camera import FPS, FRAME_COUNT, SHOTS


def ffmpeg(*args):
    return subprocess.run(
        ["ffmpeg", "-nostdin", "-xerror", "-v", "error", *map(str, args)],
        check=True, stdout=subprocess.PIPE,
    ).stdout


def cut_times(movie, duration=FRAME_COUNT / FPS):
    log = subprocess.run(
        ["ffmpeg", "-hide_banner", "-i", str(movie), "-t", str(duration), "-vf",
         "scale=120:90,select='gt(scene,0.09)',showinfo", "-an", "-f", "null", "-"],
        check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True,
    ).stderr
    return [float(t) for t in re.findall(r"pts_time:([\d.]+)", log)]


def still(movie, seconds):
    data = ffmpeg("-ss", f"{seconds:.6f}", "-i", movie, "-frames:v", 1,
                  "-f", "image2pipe", "-vcodec", "png", "-")
    return Image.open(BytesIO(data)).convert("RGB")


def audit_cut_frames(folder):
    """Classify the five displayed frames around each cut against its two ATI cameras."""
    cuts = [cut for cut, _, _ in SHOTS[1:]]
    selected = "+".join(f"between(n,{cut-2},{cut+2})" for cut in cuts)
    data = ffmpeg("-i", folder / "comparison.mp4", "-an", "-vf",
                  f"select='{selected}',scale=320:120:flags=area,crop=320:104:0:0",
                  "-fps_mode", "passthrough", "-pix_fmt", "rgb24", "-f", "rawvideo", "-")
    frame_size = 320 * 104 * 3
    if len(data) != len(cuts) * 5 * frame_size:
        raise ValueError("Incomplete camera comparison around cuts")
    wrong = 0
    with (folder / "cut-camera-frames.csv").open("w", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow(["cut_frame", "frame_offset", "previous_camera_error",
                         "incoming_camera_error", "wrong_camera"])
        for index, cut in enumerate(cuts):
            first = index * 5 * frame_size
            frames = [Image.frombytes("RGB", (320, 104), data[i:i + frame_size])
                      for i in range(first, first + 5 * frame_size, frame_size)]
            refs = [frame.crop((0, 0, 160, 104)) for frame in frames[1:3]]
            for offset, frame in enumerate(frames, -2):
                gc = frame.crop((160, 0, 320, 104))
                errors = [sum(ImageStat.Stat(ImageChops.difference(gc, ref)).mean) / 3
                          for ref in refs]
                mismatch = (errors[1] < errors[0]) != (offset >= 0)
                wrong += int(mismatch)
                writer.writerow([cut, offset, *[round(value, 4) for value in errors], int(mismatch)])
    return wrong


def playback_durations(capture, expected_frames=None):
    probe = subprocess.check_output([
        "ffprobe", "-v", "error", "-show_entries", "stream=codec_type,duration,nb_frames",
        "-of", "json", str(capture),
    ])
    streams = json.loads(probe)["streams"]
    if expected_frames is not None:
        video = next(s for s in streams if s["codec_type"] == "video")
        if int(video["nb_frames"]) != expected_frames:
            raise ValueError(f"Expected {expected_frames} frames in {capture.name}, found {video['nb_frames']}")
    durations = {s["codec_type"]: float(s["duration"]) for s in streams}
    # Allow one frame at the native capture boundary.
    for kind in ("audio", "video"):
        if durations.get(kind, 0) < (FRAME_COUNT - 1) / FPS:
            raise ValueError(f"Incomplete {kind} track in {capture.name}: {durations.get(kind, 0)} s")
    return durations


def save(args, folder):
    # Copy inputs before encoding so subsequent emulator runs or rebuilds
    # cannot alter the saved revision.
    raw = folder / "raw"
    raw.mkdir()
    video = raw / args.video.name
    audio = raw / args.audio.name
    for source, target in [(args.video, video), (args.audio, audio), (args.dol, folder / "pipe-dream.dol")]:
        subprocess.run(["cp", "--reflink=auto", "--", str(source), str(target)], check=True)
    if args.log:
        shutil.copy2(args.log, folder / "dolphin.log")

    # Keep the native retrace cadence. Rate-converting an NTSC capture to
    # PAL before the comparison can move a cut by an entire reference frame.
    # Dolphin omits repeated presents in some AVI dumps. Fill those holds
    # at the recorded rate so the final comparison also has continuous PTS.
    capture_fps = subprocess.check_output([
        "ffprobe", "-v", "error", "-select_streams", "v:0",
        "-show_entries", "stream=avg_frame_rate", "-of", "csv=p=0", str(video),
    ], text=True).strip()
    capture = folder / "capture.mp4"
    ffmpeg("-ss", args.capture_start, "-i", video, "-ss", args.capture_start, "-i", audio, "-map", "0:v:0", "-map", "1:a:0",
           "-t", FRAME_COUNT / FPS, "-vf", f"fps={capture_fps},scale=640:480,setsar=1", "-c:v", "libx264",
           "-preset", "veryfast", "-crf", 18, "-c:a", "aac", "-b:a", "192k",
           "-movflags", "+faststart", capture)
    durations = playback_durations(capture)
    # Check the cut in the saved video too: seeking rounds to a display frame.
    aligned_times = cut_times(capture)
    times = cut_times(video, FRAME_COUNT / FPS + args.capture_start)
    matches = []
    for frame, _, _ in SHOTS[1:]:
        reference_time = frame / FPS
        raw_time = reference_time + args.capture_start
        candidates = [t for t in times if abs(t - raw_time) < 0.5]
        observed = min(candidates, key=lambda t: abs(t-raw_time)) if candidates else None
        aligned = min((t for t in aligned_times if abs(t-reference_time) < 0.5),
                      key=lambda t: abs(t-reference_time), default=None)
        matches.append((frame, reference_time, observed, aligned))
    with (folder / "cuts.csv").open("w", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow(["reference_frame", "reference_seconds", "capture_seconds", "difference_in_reference_frames",
                         "audio_aligned_difference_in_reference_frames"])
        for frame, expected, observed, aligned in matches:
            writer.writerow([frame, f"{expected:.6f}", observed,
                             "" if observed is None else f"{(observed-expected)*FPS:.3f}",
                             "" if aligned is None else f"{(aligned-expected)*FPS:.3f}"])

    # Round each captured presentation timestamp up to the first ATI frame
    # that could actually display it. Earlier samples still show the prior pose.
    capture_sampler = "fps=30000/1001:start_time=0:round=up"
    ffmpeg("-i", args.reference, "-i", capture, "-filter_complex",
           "[0:v]fps=30000/1001,scale=480:360,setsar=1[a];"
           f"[1:v]{capture_sampler},scale=480:360,setsar=1[b];[a][b]hstack=shortest=1[v]",
           "-map", "[v]", "-map", "1:a:0", "-c:v", "libx264", "-preset", "veryfast",
           "-crf", 18, "-c:a", "copy", "-movflags", "+faststart", folder / "comparison.mp4")

    ffmpeg("-i", args.reference, "-i", capture, "-filter_complex",
           "[0:v]fps=30000/1001,scale=640:480,setsar=1[a];"
           f"[1:v]{capture_sampler},scale=640:480,setsar=1[b];"
           "[a][b]blend=all_mode=average:shortest=1[v]",
           "-map", "[v]", "-map", "1:a:0", "-c:v", "libx264", "-preset", "veryfast",
           "-crf", 17, "-c:a", "copy", "-movflags", "+faststart", folder / "overlay.mp4")

    overlay_durations = playback_durations(folder / "overlay.mp4", FRAME_COUNT)

    # Compare in RGB so matching pixels produce neutral black in every channel.
    ffmpeg("-i", args.reference, "-i", capture, "-filter_complex",
           "[0:v]fps=30000/1001,scale=320:240,setsar=1,format=gbrp[a];"
           f"[1:v]{capture_sampler},scale=320:240,setsar=1,format=gbrp[b];"
           "[a][b]blend=all_mode=difference:shortest=1,"
           "lutrgb=r='min(255,2*val)':g='min(255,2*val)':b='min(255,2*val)',"
           "scale=640:480,format=yuv420p[v]",
           "-map", "[v]", "-map", "1:a:0", "-c:v", "libx264", "-preset", "veryfast",
           "-crf", 17, "-c:a", "copy", "-movflags", "+faststart", folder / "difference.mp4")

    board = Image.new("RGB", (960, 6*138), (20, 20, 22))
    draw = ImageDraw.Draw(board)
    frames = [shot[0] for shot in SHOTS] + [FRAME_COUNT]
    stills = folder / "stills"
    stills.mkdir()
    for i, (start, end) in enumerate(zip(frames, frames[1:])):
        second = (start+end)/(2*FPS)
        ref, gc = still(args.reference, second), still(capture, second)
        gc.save(stills / f"shot-{i+1:02d}.png")
        x, y = i%3*320, i//3*138
        board.paste(ref.resize((160, 120), Image.Resampling.LANCZOS), (x, y))
        board.paste(gc.resize((160, 120), Image.Resampling.LANCZOS), (x+160, y))
        draw.text((x+2, y+121), f"{i+1:02d}   {second:.2f} s   ATI / GameCube")
    board.save(folder / "shots.jpg", quality=93)
    manifest = {
        "title": args.title,
        "dol_sha256": hashlib.sha256((folder/"pipe-dream.dol").read_bytes()).hexdigest(),
        "reference": args.reference.name,
        "reference_sha256": hashlib.sha256(args.reference.read_bytes()).hexdigest(),
        "capture_lead_in_seconds": args.capture_start,
        "playback_seconds": durations,
        "overlay_seconds": overlay_durations,
        "reference_fps": "30000/1001",
        "capture_fps": capture_fps,
        "detected_cuts": sum(aligned is not None for _, _, _, aligned in matches),
        "expected_cuts": len(matches),
        "wrong_camera_frames_near_cuts": audit_cut_frames(folder),
    }
    (folder / "capture.json").write_text(json.dumps(manifest, indent=2) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("reference", "video", "audio", "dol", "output"):
        parser.add_argument("--" + name, required=True, type=Path)
    parser.add_argument("--capture-start", type=float, default=0.0,
                        help="measured emulator lead-in in seconds")
    parser.add_argument("--log", type=Path)
    parser.add_argument("--title", required=True)
    args = parser.parse_args()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    if args.output.exists():
        parser.error(f"revision already exists: {args.output}")
    with tempfile.TemporaryDirectory(dir=args.output.parent) as stage:
        revision = Path(stage) / "revision"
        revision.mkdir()
        save(args, revision)
        revision.rename(args.output)


if __name__ == "__main__":
    main()
