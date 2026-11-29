#!/usr/bin/env python3
"""Ball tracks and the Animusic.pth camera for the mesh-frame DOL.

Ball centers are the 15 Hz bounds in each .sa2 (min, max, center, radius).
One sphere mesh is shared. The fly path is two lines per sample; song time 0
is path time 10, which is Sushi2.ini startTime.
"""
import math
import struct
import sys
import zipfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from sushi_probe import parse_object

SUSHI = Path("/home/tim/Desktop/animusic-gc/assets/pipedream/extracted/ATI Demos/PipeDream/Sushi.ati")
OUT_BALLS = Path("/home/tim/Desktop/animusic-gc/demos/mesh-frame/data/balls.bin")
OUT_PATH = Path("/home/tim/Desktop/animusic-gc/demos/mesh-frame/data/flypath.bin")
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
            anims.append(parts[3])
    obj = parse_object(archive.read("Objects/" + mesh_name), keep_geom=True)
    geom = next(m["geom"] for m in obj["meshes"] if m["geom"] is not None)
    positions = geom["positions"]
    normals = geom["normals"]
    indices = geom["indices"]
    cx = sum(p[0] for p in positions) / len(positions)
    cy = sum(p[1] for p in positions) / len(positions)
    cz = sum(p[2] for p in positions) / len(positions)

    tracks = []
    peak = 0.0
    for name in anims:
        blob = archive.read("Objects/" + name)
        # 3231 records of 40 bytes sit at the end of every ball clip.
        nsamp = 3231
        start = len(blob) - nsamp * 40
        centers = []
        for k in range(nsamp):
            x, y, z = struct.unpack_from("<3f", blob, start + k * 40 + 24)
            peak = max(peak, abs(x), abs(y), abs(z))
            centers.append((x, y, z))
        tracks.append(centers)
    if peak * SCALE > 32767:
        raise SystemExit(f"ball center {peak} does not fit s16 at scale {SCALE}")

    body = bytearray()
    body += be_u32(0x42414C4C)
    body += be_u32(len(positions))
    body += be_u32(len(indices))
    body += be_u32(len(tracks))
    body += be_u32(len(tracks[0]))
    body += be_f32(cx) + be_f32(cy) + be_f32(cz)
    body += be_f32(1.0 / 15.0)
    body += be_f32(SCALE)
    for p, n in zip(positions, normals):
        for v in (*p, *n):
            body += be_f32(v)
    for ix in indices:
        body += be_u16(ix)
    if len(indices) & 1:
        body += be_u16(0)
    for centers in tracks:
        for x, y, z in centers:
            body += be_s16(round(x * SCALE))
            body += be_s16(round(y * SCALE))
            body += be_s16(round(z * SCALE))
    OUT_BALLS.parent.mkdir(parents=True, exist_ok=True)
    OUT_BALLS.write_bytes(body)

    text = archive.read("FlyPaths/Animusic.pth").decode("latin1")
    lines = [ln.strip() for ln in text.splitlines() if ln.strip()]
    dt = float(lines[1])
    rows = []
    nums = []
    for ln in lines[2:]:
        nums.append([float(p) for p in ln.split()])
    for i in range(0, len(nums) - 1, 2):
        eye, quat = nums[i], nums[i + 1]
        rows.append(eye[:3] + quat[:4])
    moved = None
    for i, row in enumerate(rows):
        if abs(row[0] + 199.0) > 1.0 or abs(row[1] - 86.6) > 1.0 or abs(row[2] - 207.2) > 1.0:
            moved = i * dt
            break
    path = bytearray()
    path += be_u32(0x50415448)
    path += be_u32(len(rows))
    path += be_f32(dt)
    path += be_f32(10.0)  # Sushi2.ini startTime: song 0 plays this path time
    for row in rows:
        for v in row:
            path += be_f32(v)
    OUT_PATH.write_bytes(path)
    fwd = quat_forward(*rows[0][3:])
    print(
        f"balls {len(tracks)} samples {len(tracks[0])} verts {len(positions)} "
        f"tris {len(indices)//3} peak {peak:.1f} bytes {len(body)}"
    )
    print(f"path samples {len(rows)} dt {dt:.6f} first move path-t {moved} song {None if moved is None else moved - 10:.2f}")
    print(f"t0 forward ({fwd[0]:.3f},{fwd[1]:.3f},{fwd[2]:.3f}) bytes {len(path)}")


if __name__ == "__main__":
    main()
