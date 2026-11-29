#!/usr/bin/env python3
"""Pack the scene walls (fence, steel, drum house, pipes) and the light keys.

Scenes/Animusic.ati holds the room. Geometry 3 is the cedar fence, steel
plate and drum-house panels. Geometry 1 is the colored pipe shell around
the stage. Textures are DXT1; mip 0 is retiled into GX CMPR. The seven
FastRT lights carry a color key every 1/3 second for the whole song.
"""
from __future__ import annotations

import struct
import sys
import zipfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from scene_read import read_scene

ROOT = Path(__file__).resolve().parents[2]
SUSHI = ROOT / "assets/pipedream/extracted/ATI Demos/PipeDream/Sushi.ati"
OUT_ROOM = ROOT / "demos/mesh-frame/data/room.bin"
OUT_LITE = ROOT / "demos/mesh-frame/data/lights.bin"

# Geometry 1 chunks that sit on the stage. The far-left shells (vb 10-12)
# and the very top cap stay out so the DOL still fits in 24 MB.
# The center shells around the aisle. The far-left and upper copies are the
# same pipes again and they dropped the frame under 60 Hz.
KEEP_G1 = {0, 1, 2, 3, 4}
# Left half of the same stage. Only the triangles around the marimba ring
# are kept; the rest of these chunks repeats the pipes off the opening shot.
RING_VBS = {6, 7, 8}
WANT_TEX = {
    0: "pipes",
    7: "emitter",
    8: "house",
    10: "fence",
    11: "steel",
}
POS_SCALE = 1 << 6
NRM_SCALE = 1 << 14
UV_SCALE = 1 << 8


def q16(v: float, scale: int) -> int:
    q = int(round(v * scale))
    if q > 32767:
        q = 32767
    if q < -32768:
        q = -32768
    return q


def dxt_block_to_gx(block: bytes) -> bytes:
    """DXT1 is little-endian with pixel 0 in the low bits. GX CMPR is the
    same 4x4 block with big-endian endpoints and pixel 0 in the high bits."""
    c0, c1, bits = struct.unpack_from("<HHI", block)
    gx = 0
    for i in range(16):
        gx |= ((bits >> (2 * i)) & 3) << (30 - 2 * i)
    return struct.pack(">HHI", c0, c1, gx)


def dxt1_to_cmpr(src: bytes, w: int, h: int) -> bytes:
    """Retile linear DXT1 into GX 8x8 CMPR tiles and fix the block endian."""
    bw = w // 4
    out = bytearray()
    for ty in range(h // 8):
        for tx in range(w // 8):
            for sy, sx in ((0, 0), (0, 1), (1, 0), (1, 1)):
                i = ((ty * 2 + sy) * bw + (tx * 2 + sx)) * 8
                out += dxt_block_to_gx(src[i:i + 8])
    return bytes(out)


def build_dl(indices: list[int], vtxfmt: int) -> bytes:
    """Indexed GX triangles. One index is reused for position, normal, and UV."""
    buf = bytearray()
    i = 0
    n = len(indices)
    while i < n:
        count = min(65532, n - i)
        count -= count % 3
        if count == 0:
            break
        buf.append(0x90 | vtxfmt)
        buf += struct.pack(">H", count)
        for k in range(count):
            ix = indices[i + k]
            buf += struct.pack(">HHH", ix, ix, ix)
        i += count
    while len(buf) % 32:
        buf.append(0)
    return bytes(buf)


def main() -> None:
    z = zipfile.ZipFile(SUSHI)
    scene = read_scene(z.read("Scenes/Animusic.ati"))
    tex_slot = {src: i for i, src in enumerate(WANT_TEX)}
    packed_tex = []
    for src in WANT_TEX:
        t = scene.textures[src]
        w, h = t.width(), t.height()
        if t.format_code() != 6 or w % 8 or h % 8:
            raise SystemExit(f"texture {src} is not CMPR-ready ({w}x{h} fmt {t.format_code()})")
        mip0 = (w // 4) * (h // 4) * 8
        cmpr = dxt1_to_cmpr(t.texels[:mip0], w, h)
        if len(cmpr) != mip0:
            raise SystemExit(f"texture {src} CMPR size {len(cmpr)} != {mip0}")
        packed_tex.append((w, h, cmpr))
        print(f"tex {WANT_TEX[src]} {w}x{h} {len(cmpr)} bytes")

    buckets: dict[tuple[int, int, int], list[int]] = {}
    for g in scene.groups:
        for draw, _a, vb, start, count in g.items:
            d = scene.draws[draw]
            gi = d.geometry()
            if gi == 1 and vb not in KEEP_G1 and vb not in RING_VBS:
                continue
            if gi not in (1, 3):
                continue
            tex = d.texture(0)
            if tex not in tex_slot or count < 3:
                continue
            st = scene.geometry[gi].chunk.streams[0]
            ib = st.index_buffer_of(vb)
            if ib is None:
                continue
            idx = scene.geometry[gi].chunk.indices[ib]
            chunk = idx[start:start + count]
            if gi == 1 and vb in RING_VBS:
                raw = st.buffers[0][vb][1]
                stride = st.stride()
                kept = []
                for t in range(0, len(chunk) - 2, 3):
                    x = y = z = 0.0
                    for k in range(3):
                        px, py, pz = struct.unpack_from("<3f", raw, chunk[t + k] * stride)
                        x += px
                        y += py
                        z += pz
                    if -175.0 < x / 3 < -55.0 and 8.0 < y / 3 < 55.0 and 28.0 < z / 3 < 135.0:
                        kept.extend(chunk[t:t + 3])
                chunk = kept
            if len(chunk) >= 3:
                buckets.setdefault((gi, vb, tex), []).extend(chunk)

    parts = []
    uv_peak = 0.0
    for (gi, vb, tex), indices in sorted(buckets.items()):
        st = scene.geometry[gi].chunk.streams[0]
        raw = st.buffers[0][vb][1]
        stride = st.stride()
        attrs = {n: o for n, o, _s in st.attributes()}
        used = sorted(set(indices))
        remap = {old: new for new, old in enumerate(used)}
        if len(used) > 65535:
            raise SystemExit(f"part g{gi} vb{vb} has {len(used)} verts")
        verts = bytearray()
        for old in used:
            o = old * stride
            x, y, z = struct.unpack_from("<3f", raw, o)
            nx, ny, nz = struct.unpack_from("<3f", raw, o + attrs["nrm"])
            u, v = struct.unpack_from("<2f", raw, o + attrs["uv"])
            uv_peak = max(uv_peak, abs(u), abs(v))
            verts += struct.pack(
                ">8h",
                q16(x, POS_SCALE), q16(y, POS_SCALE), q16(z, POS_SCALE),
                q16(nx, NRM_SCALE), q16(ny, NRM_SCALE), q16(nz, NRM_SCALE),
                q16(u, UV_SCALE), q16(v, UV_SCALE),
            )
        order = [remap[i] for i in indices if i in remap]
        # Drop a trailing partial triangle if a range was short.
        order = order[: len(order) - (len(order) % 3)]
        dl = build_dl(order, 1)
        parts.append((tex_slot[tex], verts, dl, len(used), len(order) // 3))
        print(f"part g{gi} vb{vb} {WANT_TEX[tex]:8} verts {len(used):6d} tris {len(order)//3:6d} dl {len(dl)}")

    room = bytearray()
    room += struct.pack(">I", 0x524F4F4D)
    room += struct.pack(">HH", POS_SCALE, UV_SCALE)
    room += struct.pack(">I", len(packed_tex))
    for w, h, cmpr in packed_tex:
        room += struct.pack(">HHI", w, h, len(cmpr))
        while len(room) % 32:
            room.append(0)
        room += cmpr
    room += struct.pack(">I", len(parts))
    for slot, verts, dl, _nv, _nt in parts:
        room += struct.pack(">iII", slot, len(verts) // 16, len(dl))
        # 32-byte align the vertex array the GP will read in place.
        while len(room) % 32:
            room.append(0)
        room += verts
        while len(room) % 32:
            room.append(0)
        room += dl
    OUT_ROOM.parent.mkdir(parents=True, exist_ok=True)
    OUT_ROOM.write_bytes(room)
    print(f"room.bin {len(room)} bytes, uv peak {uv_peak:.2f}")

    # Seven FastRT lights, then the two static washes (purple over the
    # marimba, blue from the back left). Keys are rgb bytes, one every step.
    lite = bytearray()
    lite += struct.pack(">I", 0x4C495445)
    fast = [L for L in scene.lights if L.fast_rt()]
    static = [scene.lights[i] for i in (8, 13)]
    step = fast[0].step()
    nkeys = len(fast[0].keys)
    lite += struct.pack(">IIf", len(fast) + len(static), nkeys, step)
    for L in fast + static:
        x, y, z = L.position()
        cr, cg, cb = L.color()
        lite += struct.pack(">3fBBBB", x, y, z,
                            1 if L.animated() else 0,
                            max(0, min(255, int(round(cr * 255)))),
                            max(0, min(255, int(round(cg * 255)))),
                            max(0, min(255, int(round(cb * 255)))))
        if L.animated():
            for k in L.keys:
                r, g, b = (struct.unpack_from("<f", k, o)[0] for o in (0, 4, 8))
                lite += bytes(max(0, min(255, int(round(c * 255)))) for c in (r, g, b))
    OUT_LITE.write_bytes(lite)
    print(f"lights.bin {len(lite)} bytes, {len(fast)} animated step {step:.4f} keys {nkeys}")


if __name__ == "__main__":
    main()
