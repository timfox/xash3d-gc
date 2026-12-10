#!/usr/bin/env python3
"""Pack drum heads, pipe shells, and cymbals as CMPR display lists.

The flat material export skips these meshes. Each one samples a DXT base
map: drum heads and pipe color are DXT1, the cymbal color is DXT5. GX has
CMPR stores the color blocks. The cymbal gloss shares an IA8 map with its groove shading.
"""
from __future__ import annotations

import struct
import sys
import zipfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import sushi_probe as sp
from instrument_motion import bone_ids, bone_tracks, rigid_parts
from export_room import build_dl, dxt1_to_cmpr, q16

ROOT = Path(__file__).resolve().parents[2]
SUSHI = ROOT / "assets/pipedream/extracted/ATI Demos/PipeDream/Sushi.ati"
OUT = ROOT / "demos/mesh-frame/data/surface.bin"

POS_SCALE = 1 << 6
NRM_SCALE = 1 << 14
UV_SCALE = 1 << 8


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
    # Use the authored 128-pixel mip for these smaller kit surfaces in MEM1.
    if "highhat" in low or "housedirty" in low:
        edge = 256 if "highhat" in low else 512
        offset = 0
        while edge > 128:
            offset += edge * edge // 2
            edge //= 2
        return edge, edge, blob[offset:offset + edge * edge // 2]
    w = h = 512
    need = (w // 4) * (h // 4) * 8
    if len(blob) < need:
        raise SystemExit(f"{name} is {len(blob)} bytes, need {need} of DXT1")
    return w, h, blob[:need]


def reflection_map(cube: bytes) -> bytes:
    """Sample the six BGRA8 mip chains into a GX tiled normal lookup."""
    import math
    face_bytes = len(cube) // 6
    if face_bytes != 349524:
        raise ValueError("unexpected chrome cube dimensions")
    pixels = bytearray()
    for tile_y in range(0, 128, 4):
        for tile_x in range(0, 128, 4):
            for dy in range(4):
                for dx in range(4):
                    nx = (tile_x + dx + 0.5)/64 - 1
                    ny = 1 - (tile_y + dy + 0.5)/64
                    nz = math.sqrt(max(0, 1-nx*nx-ny*ny))
                    x, y, z = 2*nx*nz, 2*ny*nz, 2*nz*nz-1
                    axis = max(range(3), key=lambda i: abs((x,y,z)[i]))
                    component = (x,y,z)[axis]
                    face = 2*axis + int(component < 0)
                    u,v = ((-z,-y), (z,-y), (x,z), (x,-z), (x,-y), (-x,-y))[face]
                    ix,iy = [max(0,min(255,int((a/abs(component)+1)*128))) for a in (u,v)]
                    offset = face*face_bytes + (iy*256+ix)*4
                    b,g,r = cube[offset:offset+3]
                    pixels.extend(struct.pack(">H", (r>>3)<<11 | (g>>2)<<5 | b>>3))
    return pixels


def cymbal_shading(bump, base):
    import numpy as np
    from PIL import Image
    normal = np.frombuffer(bump, np.uint8, count=256*256*4).reshape(256,256,4)
    yy, xx = np.mgrid[:256,:256] - 127.5
    angle = np.arctan2(yy, xx)
    grain = (normal[:,:,2].astype(float)-128)/127
    # Anisotropic response of brushed brass, modulated by the source grooves.
    response = .36 + .57*np.cos(angle-.48)**2 + .68*grain
    tex = Image.fromarray(np.uint8(np.clip(response,0,1)*255)).resize((128,128),Image.Resampling.LANCZOS)
    # DXT5 uses one byte per texel across each complete mip. Use the
    # authored 128-pixel mip for gloss at the shading map's resolution.
    mip = base[256*256:256*256+128*128]
    gloss = Image.frombytes("RGBA", (128,128), mip, "bcn", 3).getchannel("A")
    ia8 = np.stack((np.asarray(gloss), np.asarray(tex)), axis=-1)
    return ia8.reshape(32,4,32,4,2).transpose(0,2,1,3,4).tobytes()


def floor_visibility(meshes, lamp):
    """Project the rest silhouettes of the percussion kit onto its wood receiver."""
    import numpy as np
    from PIL import Image, ImageDraw, ImageFilter
    size = 512
    mask = Image.new("L", (size, size), 255)
    draw = ImageDraw.Draw(mask)
    lamp = np.asarray(lamp)
    for _, _, geom, percussion, _ in meshes:
        if not percussion:
            continue
        xyz = np.asarray(geom["positions"])
        tri = np.asarray(geom["indices"], dtype=int).reshape(-1, 3)
        height = xyz[tri, 1]
        tri = tri[(height.min(1) > 10.6) & (height.max(1) < lamp[1]-1)]
        delta = xyz-lamp
        t = (10.6-lamp[1])/np.minimum(delta[:, 1:2], -1)
        xz = lamp[[0,2]] + t*delta[:, [0,2]]
        pixels = (xz + [336,80]) * [size/448,size/360]
        for polygon in pixels[tri]:
            draw.polygon(polygon.ravel().tolist(), fill=32)
    return mask.filter(ImageFilter.GaussianBlur(1)).resize((64,64), Image.Resampling.LANCZOS).tobytes()


def main() -> None:
    owned: dict[str, bytes] = {}
    meshes: list[tuple[str, int, dict, bool, int]] = []
    with zipfile.ZipFile(SUSHI) as z:
        bones = bone_ids(bone_tracks(z))
        for name in z.namelist():
            if not name.lower().endswith(".so2"):
                continue
            obj = sp.parse_object(z.read(name), keep_geom=True)
            names = [Path(tex).name for tex, _ in obj["textures"]]
            for mesh in obj["meshes"]:
                geom = mesh["geom"]
                if not sp.is_textured_surface(mesh) or not geom or not geom["uvs"]:
                    continue
                stage = 0 if Path(mesh["shader"]).name.lower() == "ocymbols_am.ssh" else 3
                base = bones.get(Path(name).name, 0)
                percussion = Path(name).name.startswith(("Cym-", "DrumCycle-", "BD-", "Tom-"))
                for draw, bindings in zip(geom["bone_draws"], geom["texture_draws"], strict=True):
                    first, stop, palette = draw
                    chosen = names[bindings[stage]]
                    subset = dict(geom, indices=geom["indices"][first:stop],
                                  bone_draws=[(0, stop-first, palette)])
                    for bone, part in rigid_parts(subset, base):
                        # Preserve the separate brass responses of the two crash cymbals.
                        crash = {"Cym-Crash01.so2": 1, "Cym-Crash02.so2": 2}.get(Path(name).name, 0) if chosen == "CymBase.bmp" else 0
                        meshes.append((chosen, bone, part, percussion, crash))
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

        from scene_read import read_scene
        lamp = read_scene(z.read("Scenes/Animusic.ati")).lights[3].position()
    OUT.with_name("chrome.bin").write_bytes(reflection_map(owned["Chrome00-c00.tga"])
                                           + floor_visibility(meshes, lamp)
                                           + cymbal_shading(owned["CymBump.tga"], owned["CymBase.bmp"])
                                           + reflection_map(owned["Water00-c00.tga"]))
    # Preserve the GX material slots used by the cymbal and drum-head stages.
    wanted = ["CymBase.bmp", "SL_DrumPipesCOLOR.bmp", "Tripple_Drum_head.bmp",
              "Tripple_Drum_head_Bass.bmp", "SL_ASHSEN_2_highhat.bmp", "SL_DrumHouseDIRTY.bmp"]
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
    groups = {}
    for name, pose, geom, percussion, crash in meshes:
        groups.setdefault((slot[name], pose, percussion, crash), []).append((name, geom))

    parts = []
    uv_peak = 0.0
    for (tex_i, pose, percussion, crash), group in sorted(groups.items()):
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
            parts.append((tex_i | (crash << 5) | (0x80 if percussion else 0) | pose << 8, verts, dl, used, len(order) // 3))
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
