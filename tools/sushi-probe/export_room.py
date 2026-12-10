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
OUT_SHADOW = ROOT / "demos/mesh-frame/data/shadow.bin"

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


def solid_cmpr(r: int, g: int, b: int) -> bytes:
    """8x8 GX CMPR of one flat color. c0 > c1 and zero bits select c0."""
    def rgb565(rr: int, gg: int, bb: int) -> int:
        return ((rr >> 3) << 11) | ((gg >> 2) << 5) | (bb >> 3)

    c0 = rgb565(r, g, b)
    c1 = rgb565(max(0, r - 8), max(0, g - 8), max(0, b - 8))
    if c0 <= c1:
        c0 = min(0xFFFF, c1 + 1)
    block = dxt_block_to_gx(struct.pack("<HHI", c0, c1, 0))
    return block * 4


def build_dl(indices: list[int], vtxfmt: int, attributes: int = 3, index_records: list[bytes] | None = None) -> bytes:
    """Join adjacent triangles into GX strips without changing their winding."""
    from collections import defaultdict
    element = struct.Struct(">" + "H"*attributes)
    triangles = list(zip(indices[::3], indices[1::3], indices[2::3]))
    edges = defaultdict(list)
    for i, (a,b,c) in enumerate(triangles):
        for x,y,z in ((a,b,c), (b,c,a), (c,a,b)):
            edges[x,y].append((i,z))
    used = set()
    buf = bytearray()
    for i, (a,b,c) in enumerate(triangles):
        if i in used:
            continue
        used.add(i)
        for x,y,z in ((a,b,c), (b,c,a), (c,a,b)):
            if any(j not in used for j,_ in edges[z,y]):
                break
        strip = [x,y,z]
        while len(strip) < 65535:
            x,y = strip[-2:]
            edge = (y,x) if len(strip)%2 else (x,y)
            adjacent = next(((j,z) for j,z in edges[edge] if j not in used), None)
            if adjacent is None:
                break
            j,z = adjacent
            used.add(j)
            strip.append(z)
        buf.extend(struct.pack(">BH", 0x98 | vtxfmt, len(strip)))
        for index in strip:
            if index_records is None:
                buf.extend(element.pack(*([index]*attributes)))
            else:
                buf.extend(index_records[index])
    while len(buf) % 32:
        buf.append(0)
    return bytes(buf)


def light_palette(scene):
    """Quantize the authored D3DCOLOR ambient light to one GX index byte."""
    from PIL import Image
    source = bytearray()
    for gi in (1, 2, 3, 4):
        stream = scene.geometry[gi].chunk.streams[0]
        for _, raw in stream.buffers[0]:
            stride = stream.stride()
            for i in range(24, len(raw), stride):
                source.extend(raw[i:i+3][::-1])
    count = len(source)//3
    width = 1024
    height = (count+width-1)//width
    source.extend(bytes(width*height*3 - len(source)))
    image = Image.frombytes("RGB", (width, height), bytes(source)).quantize(colors=256)
    colors = bytes(image.getpalette())
    palette = b"".join(colors[i:i+3] + bytes([255]) for i in range(0, 768, 3))
    indices = {bytes(source[3*i:3*i+3][::-1]): index for i,index in enumerate(image.tobytes()[:count])}
    return palette, indices


def pipe_shadow_masks(scene, draws):
    """Cull a lamp from a pipe triangle when closer static metal blocks its rays."""
    import numpy as np
    from PIL import Image, ImageDraw

    geometry = scene.geometry[1].chunk
    stream = geometry.streams[0]
    vertices = {}
    triangles = {}
    for vb, (_, raw) in enumerate(stream.buffers[0]):
        vertices[vb] = np.ndarray((len(raw)//stream.stride(), 3), "<f4", buffer=raw,
                                  strides=(stream.stride(), 4))
    for (gi, vb, tex), batches in draws.items():
        if gi == 1:
            for mask, indices in batches.items():
                triangles[vb, tex, mask] = np.asarray(indices).reshape(-1, 3)
    result = {key: np.full(len(tri), key[2], dtype=int) for key, tri in triangles.items()}
    size = 512
    for lamp_id, bit in ((1, 1 << 3), (5, 1 << 4)):
        lamp = scene.lights[lamp_id]
        origin = np.asarray(lamp.position())
        aim = np.asarray(struct.unpack_from("<3f", lamp.raw, 0x9f))
        right = np.cross(aim, [0, 1, 0])
        right /= np.linalg.norm(right)
        up = np.cross(right, aim)
        focal = size / (2*np.tan(np.deg2rad(struct.unpack_from("<f", lamp.raw, 0x57)[0])))
        projected = {}
        polys, depths = [], []
        for vb, points in vertices.items():
            rays = points-origin
            depth = rays @ aim
            uv = size/2 + focal*(rays @ np.stack((right, up), axis=1))/np.maximum(1, depth[:, None])
            projected[vb] = (uv, depth)
        for (vb, tex, mask), tri in triangles.items():
            uv, depth = projected[vb]
            poly, z = uv[tri], depth[tri]
            live = (z.min(1)>1) & (poly.max(1)>=0).all(1) & (poly.min(1)<size).all(1)
            polys.append(poly[live])
            # The farthest vertex gives a conservative bound for sloped casters.
            depths.append(z[live].max(1))
        polys, depths = np.concatenate(polys), np.concatenate(depths)
        image = Image.new("F", (size, size), float("inf"))
        raster = ImageDraw.Draw(image)
        for idx in np.argsort(depths)[::-1]:
            raster.polygon(polys[idx].ravel().tolist(), fill=float(depths[idx]))
        nearest = np.asarray(image)
        for key, tri in triangles.items():
            vb, _, mask = key
            if not mask & bit:
                continue
            uv, depth = projected[vb]
            poly = uv[tri]
            # Sample three points inside the receiver so thin silhouettes do
            # not switch off a light across a long, partially exposed pipe.
            probes = (poly + poly.mean(1)[:, None]) * .5
            inside = ((probes>=0) & (probes<size)).all(axis=(1,2))
            x, y = np.clip(probes,0,size-1).astype(int).transpose(2,0,1)
            hidden = inside & (nearest[y,x].max(1)+2 < depth[tri].min(1))
            result[key][hidden] &= ~bit
    rebuilt = {}
    for (vb, tex, mask), tri in triangles.items():
        bins = rebuilt.setdefault((1, vb, tex), {})
        masks = result[vb, tex, mask]
        for selected in np.unique(masks):
            bins.setdefault(int(selected), []).extend(tri[masks==selected].ravel().tolist())
    draws.update(rebuilt)


def main() -> None:
    z = zipfile.ZipFile(SUSHI)
    scene = read_scene(z.read("Scenes/Animusic.ati"))
    palette, light_colors = light_palette(scene)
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
        # ATI stores a complete DXT1 chain. GX can use the authored levels down
        # to 8x8 directly, which keeps distant floor and metal detail stable.
        level_w, level_h, offset = w//2, h//2, mip0
        while min(level_w, level_h) >= 8:
            size = level_w*level_h//2
            payload = t.texels[offset:offset+size]
            if len(payload) != size:
                break
            cmpr += dxt1_to_cmpr(payload, level_w, level_h)
            offset += size
            level_w //= 2
            level_h //= 2
        packed_tex.append((w, h, cmpr))
        print(f"tex {WANT_TEX[src]} {w}x{h} {len(cmpr)} bytes")

    # Each material shares a vertex array across its differently lit lists.
    buckets = {}
    gx_light_slots = (0, 3, 7, 5, 6, 4, 2)
    for g in scene.groups:
        for draw, _a, vb, start, count in g.items:
            d = scene.draws[draw]
            gi = d.geometry()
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
            if len(chunk) >= 3:
                mask = 2  # Static blue room fill is GX light 1.
                for light in d.lights():
                    if light < len(gx_light_slots):
                        mask |= 1 << gx_light_slots[light]
                batches = buckets.setdefault((gi, vb, tex), {})
                if tex == 11:
                    raw = st.buffers[0][vb][1]
                    stride = st.stride()
                    for i in range(0, len(chunk)-2, 3):
                        tri = chunk[i:i+3]
                        back = all(abs(struct.unpack_from("<f", raw, v*stride+8)[0]+48) < 1 for v in tri)
                        batches.setdefault(mask | (0x100 if back else 0), []).extend(tri)
                else:
                    batches.setdefault(mask, []).extend(chunk[:len(chunk)//3*3])

    pipe_shadow_masks(scene, buckets)

    # Preserve the movie-matched brass on the ring. Elsewhere use the
    # authored D3DCOLOR base material, including the dark chrome tubing.
    metal_colors = ((118, 188, 191), (147, 129, 129))
    material_rgb = {100: (146, 143, 106), 101: (186, 196, 72)}
    for group in scene.groups:
        for draw, _, vb, start, count in group.items:
            item = scene.draws[draw]
            gi = item.geometry()
            if gi not in (2, 4):
                continue
            geometry = scene.geometry[gi].chunk
            stream = geometry.streams[0]
            ib = stream.index_buffer_of(vb)
            if ib is None:
                continue
            indices = geometry.indices[ib]
            raw = stream.buffers[0][vb][1]
            stride = stream.stride()
            lights = 2
            for light in item.lights():
                if light < len(gx_light_slots):
                    lights |= 1 << gx_light_slots[light]
            for t in range(start, min(start+count, len(indices))-2, 3):
                tri = indices[t:t+3]
                bgr = tuple(raw[tri[0]*stride+28:tri[0]*stride+31])
                key = 102 + int.from_bytes(bytes(bgr), "little")
                mask = lights
                if gi == 2:
                    points = [struct.unpack_from("<3f", raw, v*stride) for v in tri]
                    x, y, z = (sum(axis)/3 for axis in zip(*points))
                    if -180 < x < -50 and 6 < y < 60 and 20 < z < 145:
                        key = 100 + min(range(2), key=lambda c: sum(
                            (a-b)**2 for a, b in zip(bgr, metal_colors[c])))
                        mask = 255
                material_rgb.setdefault(key, bgr[::-1])
                buckets.setdefault((gi, vb, key), {}).setdefault(mask, []).extend(tri)
    for key, rgb in sorted(material_rgb.items()):
        tex_slot[key] = len(packed_tex)
        packed_tex.append((8, 8, solid_cmpr(*rgb)))

    # Project casters onto the wood floor along the purple key. The grid
    # matches the runtime constants in main.c. Balls are not in this mesh;
    # their discs are projected every frame.
    # The red spot over the west banks, not the purple wash. The runtime
    # ball shadows use this same point.
    key = scene.lights[12].position()
    shadow_cells: set[tuple[int, int]] = set()

    def shadow_fill(axz, bxz, cxz) -> None:
        xs = (axz[0], bxz[0], cxz[0])
        zs = (axz[1], bxz[1], cxz[1])
        if max(xs) - min(xs) > 12.0 or max(zs) - min(zs) > 12.0:
            return
        ix0 = max(0, int((min(xs) - (-336.0)) / 2.0))
        ix1 = min(223, int((max(xs) - (-336.0)) / 2.0))
        iz0 = max(0, int((min(zs) - (-80.0)) / 2.0))
        iz1 = min(179, int((max(zs) - (-80.0)) / 2.0))

        def edge(px, pz, p, q):
            return (q[0] - p[0]) * (pz - p[1]) - (q[1] - p[1]) * (px - p[0])

        area = edge(cxz[0], cxz[1], axz, bxz)
        for iz in range(iz0, iz1 + 1):
            for ix in range(ix0, ix1 + 1):
                px = -336.0 + (ix + 0.5) * 2.0
                pz = -80.0 + (iz + 0.5) * 2.0
                w0 = edge(px, pz, bxz, cxz)
                w1 = edge(px, pz, cxz, axz)
                w2 = edge(px, pz, axz, bxz)
                if area >= 0.0:
                    hit = w0 >= -2.0 and w1 >= -2.0 and w2 >= -2.0
                else:
                    hit = w0 <= 2.0 and w1 <= 2.0 and w2 <= 2.0
                if hit:
                    shadow_cells.add((ix, iz))

    parts = []
    uv_peak = 0.0
    for (gi, vb, tex), batches in sorted(buckets.items()):
        indices = [i for batch in batches.values() for i in batch]
        st = scene.geometry[gi].chunk.streams[0]
        raw = st.buffers[0][vb][1]
        stride = st.stride()
        attrs = {n: o for n, o, _s in st.attributes()}
        used = sorted(set(indices))
        remap = {old: new for new, old in enumerate(used)}
        if len(used) > 65535:
            raise SystemExit(f"part g{gi} vb{vb} has {len(used)} verts")
        verts = bytearray()
        colors = bytearray()
        for old in used:
            o = old * stride
            x, y, z = struct.unpack_from("<3f", raw, o)
            nx, ny, nz = struct.unpack_from("<3f", raw, o + attrs["nrm"])
            if "uv" in attrs:
                u, v = struct.unpack_from("<2f", raw, o + attrs["uv"])
                # The north steel wall (the opening backdrop) has the plate's
                # vertical axis running along world X. Turn it upright.
                if tex == 11 and 250.0 < z < 275.0:
                    u, v = -v, u
                uv_peak = max(uv_peak, abs(u), abs(v))
            else:
                u, v = 0.0, 0.0
            colors.append(light_colors[raw[o+24:o+27]])
            verts += struct.pack(
                ">3h3bx2h",
                q16(x, POS_SCALE), q16(y, POS_SCALE), q16(z, POS_SCALE),
                round(nx*64), round(ny*64), round(nz*64),
                q16(u, UV_SCALE), q16(v, UV_SCALE),
            )
        lx, ly, lz = key
        for t in range(0, len(indices) - 2, 3):
            proj = []
            ok = True
            for k in range(3):
                o = indices[t + k] * stride
                x, y, z = struct.unpack_from("<3f", raw, o)
                if y < 12.0 or y > 42.0:
                    ok = False
                    break
                dy = y - ly
                if dy > -1.0:
                    ok = False
                    break
                tt = (10.6 - ly) / dy
                if tt < 1.0:
                    ok = False
                    break
                proj.append((lx + tt * (x - lx), lz + tt * (z - lz)))
            if ok:
                shadow_fill(proj[0], proj[1], proj[2])
        # Multiple source vertices often become identical at GX precision.
        packed = {}
        unique = bytearray()
        vertex_colors = bytearray()
        for i, original in enumerate(used):
            vertex = (bytes(verts[i*14:i*14+14]), colors[i])
            if vertex not in packed:
                packed[vertex] = len(vertex_colors)
                unique.extend(vertex[0])
                vertex_colors.append(vertex[1])
            remap[original] = packed[vertex]
        # GX indexes each vertex attribute independently. Welding identical
        # attribute bytes retains seams without storing a whole vertex twice.
        arrays = [bytearray(), bytearray(), bytearray()]
        lookup = [{}, {}, {}]
        records = []
        for j, color in enumerate(vertex_colors):
            attr_indices = []
            for bank, (offset, width) in enumerate(((0, 6), (6, 3), (10, 4))):
                value = bytes(unique[14*j+offset:14*j+offset+width])
                table = lookup[bank]
                if value not in table:
                    table[value] = len(table)
                    arrays[bank].extend(value)
                attr_indices.append(table[value])
            pos, normal, uv = attr_indices
            records.append(struct.pack(">HHBH", pos, normal, color, uv))
        dl = bytearray()
        for mask, batch in sorted(batches.items()):
            commands = build_dl([remap[i] for i in batch], 1, index_records=records)
            if commands:
                # Reuse the aligned batch header for the BaseSpec light sample.
                specular = 2 if gi == 4 else int(gi == 1 and tex in (0, 7, 8))
                center = (0., 0., 0.)
                if specular:
                    points = [struct.unpack_from("<3f", raw, v*stride) for v in set(batch)]
                    center = tuple(sum(axis)/len(axis) for axis in zip(*points))
                dl.extend(struct.pack(">III3f8x", mask, len(commands), int(specular), *center))
                dl.extend(commands)
        parts.append((tex_slot[tex], arrays, dl))
        label = WANT_TEX.get(tex, "metal")
        print(f"part g{gi} vb{vb} {label:8} verts {len(used):6d} tris {len(indices)//3:6d} dl {len(dl)}")

    room = bytearray()
    room += struct.pack(">I", 0x524F4F33)
    room += struct.pack(">HH", POS_SCALE, UV_SCALE)
    room += struct.pack(">I", len(packed_tex))
    for w, h, cmpr in packed_tex:
        room += struct.pack(">HHI", w, h, len(cmpr))
        while len(room) % 32:
            room.append(0)
        room += cmpr
    room += struct.pack(">I", len(parts))
    for slot, (positions, normals, uvs), dl in parts:
        room += struct.pack(">5I", slot, len(positions)//6, len(dl), len(normals)//3, len(uvs)//4)
        for bank in (positions, normals, uvs):
            room.extend(bytes(-len(room) % 32))
            room.extend(bank)
        room.extend(bytes(-len(room) % 32))
        room += dl
    room.extend(palette)
    OUT_ROOM.parent.mkdir(parents=True, exist_ok=True)
    OUT_ROOM.write_bytes(room)
    print(f"room.bin {len(room)} bytes, uv peak {uv_peak:.2f}")
    runs = []
    for iz in range(180):
        ix = 0
        while ix < 224:
            if (ix, iz) not in shadow_cells:
                ix += 1
                continue
            start = ix
            while ix < 224 and (ix, iz) in shadow_cells:
                ix += 1
            runs.append((start, iz, ix-start))
    shadow = bytearray(struct.pack(">II", 0x53485232, len(runs)))
    for run in runs:
        shadow.extend(bytes(run))
    OUT_SHADOW.write_bytes(shadow)
    print(f"shadow.bin {len(shadow_cells)} cells")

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
        lite += struct.pack(">8fBBBB", x, y, z, *struct.unpack_from("<3f", L.raw, 0x9f),
                            struct.unpack_from("<f", L.raw, 0x57)[0],
                            struct.unpack_from("<f", L.raw, 0x6b)[0],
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
