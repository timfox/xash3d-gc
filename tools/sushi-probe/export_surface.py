#!/usr/bin/env python3
"""Pack drum heads, pipe shells, and cymbals as CMPR display lists.

The flat material export skips these meshes. Each one samples a DXT base
map: drum heads and pipe color are DXT1, the cymbal color is DXT5. GX has
CMPR for the color block, so the DXT5 alpha (gloss) is left behind and the
color endpoints are kept.
"""
from __future__ import annotations

import struct
import sys
import zipfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import sushi_probe as sp
from export_room import build_dl, dxt1_to_cmpr, q16

ROOT = Path(__file__).resolve().parents[2]
SUSHI = ROOT / "assets/pipedream/extracted/ATI Demos/PipeDream/Sushi.ati"
OUT = ROOT / "demos/mesh-frame/data/surface.bin"

POS_SCALE = 1 << 6
NRM_SCALE = 1 << 14
UV_SCALE = 1 << 8


def texture_name(shader: str, names: list[str]) -> str | None:
    files = [Path(n).name for n in names if n]

    def find(*subs: str) -> str | None:
        for sub in subs:
            for filename in files:
                if sub in filename.lower():
                    return filename
        return None

    kind = Path(shader).name.lower()
    if kind == "ocymbols_am.ssh":
        return find("cymbase")
    if kind == "obase_am.ssh":
        return find("head_bass", "drum_head", "head", "pipescolor", "housedirty")
    if kind == "obasespec_am.ssh":
        return find("pipescolor", "housedirty", "cymbase", "head")
    return None


def color_mip(blob: bytes, name: str) -> tuple[int, int, bytes]:
    """Mip 0 as linear DXT1 color blocks. DXT5 keeps its color half."""
    low = name.lower()
    if "cymbase" in low:
        w = h = 256
        blocks = (w // 4) * (h // 4)
        need = blocks * 16
        if len(blob) < need:
            raise SystemExit(f"{name} is {len(blob)} bytes, need {need} of DXT5")
        dxt1 = bytearray()
        for i in range(blocks):
            dxt1 += blob[i * 16 + 8 : i * 16 + 16]
        return w, h, bytes(dxt1)
    w = h = 512
    need = (w // 4) * (h // 4) * 8
    if len(blob) < need:
        raise SystemExit(f"{name} is {len(blob)} bytes, need {need} of DXT1")
    return w, h, blob[:need]


def main() -> None:
    owned: dict[str, bytes] = {}
    meshes: list[tuple[str, dict]] = []
    with zipfile.ZipFile(SUSHI) as z:
        for name in z.namelist():
            if not name.lower().endswith(".so2"):
                continue
            obj = sp.parse_object(z.read(name), keep_geom=True)
            named = []
            for tex_name, nbytes in obj["textures"]:
                if not tex_name:
                    continue
                filename = Path(tex_name).name
                named.append(filename)
                if nbytes and filename not in owned:
                    # Texel bytes were consumed by the parser. Re-read below.
                    pass
            for mesh in obj["meshes"]:
                if not sp.is_textured_surface(mesh) or not mesh["geom"] or not mesh["geom"]["uvs"]:
                    continue
                chosen = texture_name(mesh["shader"], named)
                if chosen is None:
                    continue
                meshes.append((chosen, mesh["geom"]))
        # Own the texel bytes. parse_object does not keep them.
        for name in z.namelist():
            if not name.lower().endswith(".so2"):
                continue
            buf = z.read(name)
            r = sp.Reader(buf)
            r.magic(sp.SOL_MAGIC_BYTES, sp.SOL_MAGIC)
            r.magic(sp.MATERIAL_BYTES, sp.MATERIAL_BANNER)
            ntex = r.u32()
            for rec in r.records(ntex, sp.TEXTURE_RECORD):
                raw_name = sp.cstring(rec, 0, 180)
                nbytes = sp.u32(rec, sp.TEXEL_BYTES_AT)
                blob = r.bytes(nbytes)
                if not raw_name or not nbytes:
                    continue
                filename = Path(raw_name.decode()).name
                owned.setdefault(filename, blob)

    wanted = sorted({name for name, _geom in meshes})
    missing = [n for n in wanted if n not in owned]
    if missing:
        raise SystemExit(f"no texels for {missing}")

    slot = {name: i for i, name in enumerate(wanted)}
    packed = []
    for name in wanted:
        w, h, mip = color_mip(owned[name], name)
        cmpr = dxt1_to_cmpr(mip, w, h)
        packed.append((w, h, cmpr))
        print(f"tex {name} {w}x{h} {len(cmpr)}")

    # One GX part per texture, split only if the index would exceed u16.
    groups: list[list[tuple[str, dict]]] = [[] for _ in wanted]
    for name, geom in meshes:
        groups[slot[name]].append((name, geom))

    parts = []
    uv_peak = 0.0
    for tex_i, group in enumerate(groups):
        pending = list(group)
        while pending:
            verts = bytearray()
            order: list[int] = []
            used = 0
            nxt = []
            for name, geom in pending:
                count = len(geom["positions"])
                if used and used + count > 60000:
                    nxt.append((name, geom))
                    continue
                base = used
                for pos, nrm, uv in zip(geom["positions"], geom["normals"], geom["uvs"]):
                    uv_peak = max(uv_peak, abs(uv[0]), abs(uv[1]))
                    verts += struct.pack(
                        ">8h",
                        q16(pos[0], POS_SCALE), q16(pos[1], POS_SCALE), q16(pos[2], POS_SCALE),
                        q16(nrm[0], NRM_SCALE), q16(nrm[1], NRM_SCALE), q16(nrm[2], NRM_SCALE),
                        q16(uv[0], UV_SCALE), q16(uv[1], UV_SCALE),
                    )
                order.extend(base + i for i in geom["indices"])
                used += count
            order = order[: len(order) - (len(order) % 3)]
            dl = build_dl(order, 1)
            parts.append((tex_i, verts, dl, used, len(order) // 3))
            print(f"part {wanted[tex_i]:28} verts {used:6d} tris {len(order)//3:6d}")
            pending = nxt

    blob = bytearray()
    blob += struct.pack(">I", 0x524F4F4D)
    blob += struct.pack(">HH", POS_SCALE, UV_SCALE)
    blob += struct.pack(">I", len(packed))
    for w, h, cmpr in packed:
        blob += struct.pack(">HHI", w, h, len(cmpr))
        while len(blob) % 32:
            blob.append(0)
        blob += cmpr
    blob += struct.pack(">I", len(parts))
    for tex_i, verts, dl, _nv, _nt in parts:
        blob += struct.pack(">iII", tex_i, len(verts) // 16, len(dl))
        while len(blob) % 32:
            blob.append(0)
        blob += verts
        while len(blob) % 32:
            blob.append(0)
        blob += dl
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_bytes(blob)
    print(f"surface.bin {len(blob)} bytes, {len(parts)} parts, uv peak {uv_peak:.2f}")


if __name__ == "__main__":
    main()
