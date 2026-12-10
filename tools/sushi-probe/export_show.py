#!/usr/bin/env python3
"""Ball tracks and the Animusic.pth camera for the mesh-frame DOL.

Ball centers follow the keyed bone transform of each instance at 30 Hz.
One sphere mesh is shared. The fly path is two lines per sample; song time 0
is path time 10, which is Sushi2.ini startTime.
"""
import math
import struct
import sys
import zipfile

import numpy as np
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from sushi_probe import parse_object
from movie_camera import FPS, movie_track
from instrument_motion import pack_tracks, bone_tracks, bone_bank, transform_keys

ROOT = Path(__file__).resolve().parents[2]
SUSHI = ROOT / "assets/pipedream/extracted/ATI Demos/PipeDream/Sushi.ati"
OUT_BALLS = ROOT / "demos/mesh-frame/data/balls.bin"
OUT_PATH = ROOT / "demos/mesh-frame/data/flypath.bin"
SCALE = 32.0  # s16; a center of 657 still fits, and 1/32 is fine for a 2.5-unit ball


def be_u32(v):
    return struct.pack(">I", v)


def be_f32(v):
    return struct.pack(">f", v)


def be_u16(v):
    return struct.pack(">H", v & 0xFFFF)


def be_s16(v):
    v = max(-32767, min(32767, int(v)))
    return struct.pack(">h", v)


def quat_forward(qx, qy, qz, qw):
    c2x = 2 * (qx * qz + qw * qy)
    c2y = 2 * (qy * qz - qw * qx)
    c2z = 1 - 2 * (qx * qx + qy * qy)
    return (-c2x, -c2y, -c2z)


def ball_trajectory(blob, center, samples):
    count, kind, _ = struct.unpack_from("<III", blob, 76)
    stride = {4: 16, 5: 32}[kind]
    keys = list(transform_keys(kind, blob[88:88+count*stride]))
    durations, rotations, translations = zip(*keys)
    ticks = np.rint(np.cumsum([0, *durations[:-1]])*30).astype(int)
    if np.any(np.diff(ticks) < 0):
        raise ValueError("Nonmonotonic ball transform keys")
    # Apply the bone to the center of this particular rest mesh. All six
    # spheres have the same radius, but their authored origins differ.
    q = np.asarray(rotations)
    q /= np.linalg.norm(q, axis=1)[:, None]
    v = 2*np.cross(q[:, :3], center)
    points = center + q[:, 3:]*v + np.cross(q[:, :3], v) + translations
    return np.column_stack([np.interp(samples, ticks, axis) for axis in points.T])


def main():
    archive = zipfile.ZipFile(SUSHI)
    ini = archive.read("Objects/animusic.ini").decode("latin1")
    anims = []
    mesh_name = None
    for line in ini.splitlines():
        parts = line.split()
        if len(parts) >= 4 and "Ball" in parts[2]:
            if mesh_name is None:
                mesh_name = parts[2]
            anims.append((parts[2], parts[3]))
    obj = parse_object(archive.read("Objects/" + mesh_name), keep_geom=True)
    geom = next(m["geom"] for m in obj["meshes"] if m["geom"] is not None)
    positions = geom["positions"]
    normals = geom["normals"]
    indices = geom["indices"]
    cx = sum(p[0] for p in positions) / len(positions)
    cy = sum(p[1] for p in positions) / len(positions)
    cz = sum(p[2] for p in positions) / len(positions)

    tracks = []
    visibility = bytearray()
    peak = 0.0
    origins = {}
    ticks = 6461  # 215 1/3 seconds of authored animation, including preroll.
    samples = np.arange(ticks)
    for mesh, name in anims:
        if mesh not in origins:
            obj = parse_object(archive.read("Objects/"+mesh), keep_geom=True)
            geometry = next(m["geom"] for m in obj["meshes"] if m["geom"])
            origins[mesh] = np.mean(geometry["positions"], axis=0)
        blob = archive.read("Objects/" + name)
        centers = ball_trajectory(blob, origins[mesh], samples)
        peak = max(peak, np.max(np.abs(centers)))
        tracks.append(centers)
        # SOLVisibility records hold their boolean for the leading duration.
        # Parked balls still have perfectly valid bounds outside these spans.
        prop = blob.index(b"SOLVisibility" + bytes(59))
        count = struct.unpack_from("<I", blob, prop+80)[0]
        bits = bytearray((ticks+7)//8)
        elapsed = 0.0
        for seconds, visible in struct.iter_unpack("<fI12x", blob[prop+88:prop+88+count*20]):
            start_tick = min(ticks, round(elapsed*30))
            elapsed += seconds if seconds >= 0 else ticks/30
            stop_tick = min(ticks, round(elapsed*30))
            if visible:
                for tick in range(start_tick, stop_tick):
                    bits[tick//8] |= 1 << (tick%8)
        # Hidden vertices never enter the draw or velocity calculation.
        # Canonical zero blocks keep the 30 Hz bank within GameCube MEM1.
        live = np.unpackbits(np.frombuffer(bits, dtype=np.uint8), bitorder="little")[:ticks]
        centers[live == 0] = 0
        visibility.extend(bits)
    if peak * SCALE > 32767:
        raise SystemExit(f"ball center {peak} does not fit s16 at scale {SCALE}")

    body = bytearray()
    body += be_u32(0x42414C34)
    body += be_u32(len(positions))
    body += be_u32(len(indices))
    body += be_u32(len(tracks))
    body += be_u32(len(tracks[0]))
    body += be_f32(cx) + be_f32(cy) + be_f32(cz)
    body += be_f32(1.0 / 30.0)
    body += be_f32(SCALE)
    for p, n in zip(positions, normals):
        for v in (*p, *n):
            body += be_f32(v)
    for ix in indices:
        body += be_u16(ix)
    if len(indices) & 1:
        body += be_u16(0)
    # Parked balls repeat the same 16 samples for long stretches. Share
    # identical blocks so the vertex arrays and audio buffers fit in MEM1.
    body += visibility
    body += pack_tracks([np.rint(track*SCALE).astype(np.int16).tolist() for track in tracks])
    OUT_BALLS.with_name("bones.bin").write_bytes(bone_bank(bone_tracks(archive)))
    OUT_BALLS.parent.mkdir(parents=True, exist_ok=True)
    OUT_BALLS.write_bytes(body)

    text = archive.read("FlyPaths/Animusic.pth").decode("latin1")
    lines = [ln.strip() for ln in text.splitlines() if ln.strip()]
    if abs(float(lines[1]) - 1/30) > 0.00001:
        raise ValueError("unexpected source fly-path sample rate")
    rows = []
    nums = []
    for ln in lines[2:]:
        nums.append([float(p) for p in ln.split()])
    for i in range(0, len(nums) - 1, 2):
        eye, quat = nums[i], nums[i + 1]
        rows.append(eye[:3] + quat[:4])
    rows, cuts = movie_track(rows)
    path = bytearray()
    path += be_u32(0x43414d32)
    path += be_u32(len(rows))
    path += be_f32(1/FPS)
    path += be_f32(10.0)  # Sushi2.ini startTime: song 0 plays this path time
    for row in rows:
        for v in row:
            path += be_f32(v)
    OUT_PATH.write_bytes(path + cuts)
    fwd = quat_forward(*rows[0][3:])
    print(
        f"balls {len(tracks)} samples {len(tracks[0])} verts {len(positions)} "
        f"tris {len(indices)//3} peak {peak:.1f} bytes {len(body)}"
    )
    print(f"movie camera {len(rows)} frames at {FPS:.6f} Hz, {sum(cuts)-1} cuts")
    print(f"t0 forward ({fwd[0]:.3f},{fwd[1]:.3f},{fwd[2]:.3f}) bytes {len(path)}")


if __name__ == "__main__":
    main()
