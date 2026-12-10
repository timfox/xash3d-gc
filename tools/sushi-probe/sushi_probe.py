#!/usr/bin/env python3
"""Strict host reader for the ATI Pipe Dream Sushi container.

Gamedir template (text only, no demo bytes): games/animusic/
Stage later with:
  python3 scripts/build-gamecube-disc.py --data games/animusic --gamedir animusic
The linked DOL name from scripts/build-gamecube.sh is OUT/bin/animusicgc.dol
(HLSDK_GAMECUBE_GAMEDIR=animusic). Boot roots stay gcdisc:/xash3d and sd:/xash3d.
The engine reads gamedir files with FS_LoadFile. Pipe Dream meshes stay a
parallel GX mesh type (ref/gx/r_gx_worlddl.c is the display-list pattern).
Do not turn them into GoldSrc MDL or BSP files.

Local demo (gitignored, not for commit): assets/pipedream/
  python3 tools/sushi-probe/sushi_probe.py assets/pipedream/extracted/ATI\\ Demos/PipeDream/Sushi.ati
  python3 tools/sushi-probe/sushi_probe.py .../Sushi.ati --mesh Objects/Marimba-00.so2
  python3 tools/sushi-probe/sushi_probe.py .../Sushi.ati --all-meshes

x86 demo files are little-endian. GameCube is big-endian; --export-gx
writes a big-endian AMSH blob for demos/mesh-frame (gitignored output).

  python3 tools/sushi-probe/sushi_probe.py .../Sushi.ati \\
      --mesh Objects/Marimba- --bars \\
      --export-gx demos/mesh-frame/data/marimba_mesh.bin

--bars writes Marimba-00 through Marimba-39 plus the four upper arms, in
file positions (one AMSC blob). The demo draws that with GX indexed display
lists from the movie's opening aisle. Those meshes have no UVs, so the look
is a warm hardware key, fill, and specular, not the .ssh materials.
"""

from __future__ import annotations

import argparse
import math
import re
import struct
import sys
import zipfile
from collections import Counter
from pathlib import Path

# SOL body, checked on every .so2 in Sushi.ati (101 files, 273 meshes).
# A count times its stride lands on the next chunk, the Position float3
# aabb matches the trailing 40-byte bounds, and reading indices as u32
# (or the vertex stride from byte +4 of the vertex-buffer record) does not.
SOL_MAGIC = b"SOL RUN00 v00.02.01\x00"
SOA_MAGIC = b"SOA RUN00 v00.02.01\x00"
FILE_MAGIC = b"* ATI Sushi 2.0 File v19 *"
MATERIAL_BANNER = b"* ATI Sushi 2.0 Material v18 *"
SHADER_MAGIC = b"* ATI Shader File v2 *"
SOL_MAGIC_BYTES = 0x18
MATERIAL_BYTES = 0x24
TEXTURE_COUNT_AT = 60
TEXTURE_RECORD = 0x1ED
TEXEL_BYTES_AT = 0x1C4
MESH_RECORD = 200
BOUNDS_BYTES = 0x28
SHADER_SLOT = 32
FILE_MATERIAL_AT = 32
# .sa2: the four bytes at this offset are the f32 duration. In this demo
# they are 215.33334, whose ASCII is "VUWC". Not a fourcc.
DURATION_AT = 64

# 200-byte mesh record. The small fields are counts. The u32 after each
# count is large and is not used as a size.
MESH_FRAMES_AT = 0x8C
MESH_STREAMS_AT = 0x98
MESH_INDEX_AT = 0xA0
MESH_COMMANDS_AT = 0xA8
MESH_STREAM_ARRAYS_AT = 0xB0
MESH_STREAM_MAPS_AT = 0xB8
MESH_PARAMS_AT = 0xC0
SHADER_PATH_AT = 4
SHADER_PATH_BYTES = 0x80

VB_RECORD = 0x18
VB_STRIDE_AT = 8
VB_COUNT_AT = 12
IB_RECORD = 0x10
IB_COUNT_AT = 4

# Byte width of a vertex element. Kind 2 is 12 because treating it as 16
# disagrees with the stride field on every stream. Kind 1/4/5 are whatever
# width makes the same sum equal that stride.
KIND_SIZE = {1: 8, 2: 12, 4: 4, 5: 4}
KIND_NAME = {1: "float2", 2: "float3", 4: "4-byte", 5: "u8x4"}

KIND_BY_EXT = {
    ".so2": "object (SOL)",
    ".sa2": "animation (SOA)",
    ".ssh": "shader (text)",
    ".ssi": "shader include (text)",
    ".sds": "script (text)",
    ".ini": "ini",
    ".pth": "camera path (text)",
    ".ati": "sushi file (scene or globals)",
}


class ProbeError(Exception):
    """The bytes do not match a check this reader is willing to make."""


def u32(buf: bytes, off: int) -> int:
    if off < 0 or off + 4 > len(buf):
        raise ProbeError(f"truncated u32 at {off} (size {len(buf)})")
    return struct.unpack_from("<I", buf, off)[0]


def f32(buf: bytes, off: int) -> float:
    return struct.unpack_from("<f", buf, off)[0]


def cstring(buf: bytes, off: int, limit: int) -> bytes | None:
    if off >= len(buf) or buf[off] == 0:
        return None
    end = buf.find(b"\x00", off, min(len(buf), off + limit))
    if end < 0:
        return None
    text = buf[off:end]
    if not text or any(b < 32 or b >= 127 for b in text):
        return None
    return text


def require(cond: bool, message: str) -> None:
    if not cond:
        raise ProbeError(message)


def hex_header(buf: bytes, off: int, nbytes: int = 48) -> str:
    end = min(len(buf), off + nbytes)
    return buf[off:end].hex()


def classify(name: str) -> str:
    if name.endswith("/"):
        return "directory"
    ext = Path(name).suffix.lower()
    return KIND_BY_EXT.get(ext, f"other ({ext or 'no extension'})")


def fmt3(v: tuple[float, float, float]) -> str:
    return f"({v[0]:.5f}, {v[1]:.5f}, {v[2]:.5f})"


class Reader:
    def __init__(self, data: bytes):
        self.data = data
        self.pos = 0

    def need(self, n: int) -> bytes:
        require(n >= 0, f"negative read {n}")
        end = self.pos + n
        require(end <= len(self.data), f"truncated at {self.pos} want {n} size {len(self.data)}")
        chunk = self.data[self.pos : end]
        self.pos = end
        return chunk

    def u32(self) -> int:
        return u32(self.need(4), 0)

    def u8(self) -> int:
        return self.need(1)[0]

    def bytes(self, n: int) -> bytes:
        return self.need(n)

    def records(self, n: int, stride: int) -> list[bytes]:
        require(n <= 1_000_000, f"implausible record count {n} at {self.pos}")
        raw = self.need(n * stride)
        return [raw[i : i + stride] for i in range(0, n * stride, stride)]

    def u32s(self, n: int) -> list[int]:
        return [u32(rec, 0) for rec in self.records(n, 4)]

    def u16s(self, n: int) -> list[int]:
        require(n <= 5_000_000, f"implausible index count {n}")
        raw = self.need(n * 2)
        return list(struct.unpack_from(f"<{n}H", raw)) if n else []

    def pstr(self) -> str:
        n = self.u32()
        require(n <= 10_000, f"pstring length {n} at {self.pos - 4}")
        raw = self.need(n)
        require(all(32 <= b < 127 for b in raw), f"non-ascii pstring at {self.pos - n}")
        return raw.decode("ascii")

    def magic(self, size: int, want: bytes) -> None:
        got = self.need(size)
        require(got.startswith(want), f"magic mismatch at {self.pos - size}: {got[:24]!r}")


def _count(raw: bytes, off: int, label: str) -> int:
    n = u32(raw, off)
    require(n <= 100_000, f"implausible {label} count {n}")
    return n


def parse_shader_header(r: Reader) -> dict:
    r.magic(SHADER_SLOT, SHADER_MAGIC)
    npairs = r.u32()
    require(npairs <= 64, f"shader pair count {npairs}")
    pairs: dict[str, str] = {}
    for _ in range(npairs):
        key, val = r.pstr(), r.pstr()
        pairs[key] = val
    streams = []
    nstreams = r.u32()
    require(nstreams <= 64, f"shader stream count {nstreams}")
    for _ in range(nstreams):
        name, usage = r.pstr(), r.pstr()
        nelem = r.u32()
        require(nelem <= 32, f"element count {nelem}")
        elements = []
        offset = 0
        for _ in range(nelem):
            source = r.pstr()
            kind = r.u32()
            usage_code = r.u32()
            usage_index = r.u8()
            require(kind in KIND_SIZE, f"unknown element kind {kind} on {source}")
            size = KIND_SIZE[kind]
            elements.append(
                {
                    "source": source,
                    "kind": kind,
                    "usage": usage_code,
                    "index": usage_index,
                    "offset": offset,
                    "size": size,
                }
            )
            offset += size
        # Two u32s follow the elements on every stream in this demo.
        # Their meaning is not identified; they are consumed so the next
        # chunk stays aligned.
        tail = (r.u32(), r.u32())
        streams.append(
            {
                "name": name,
                "usage": usage,
                "elements": elements,
                "stride": offset,
                "tail": tail,
            }
        )
    nmaps = r.u32()
    require(nmaps <= 64, f"decl map count {nmaps}")
    for _ in range(nmaps):
        r.pstr()
        r.u32s(r.u32())
    ntex = r.u32()
    require(ntex <= 64, f"shader texture count {ntex}")
    for _ in range(ntex):
        r.pstr()
        r.pstr()
    return {"pairs": pairs, "streams": streams}


def _walk_tail(r: Reader, raw: bytes) -> tuple[list, list]:
    """Command lists, stream arrays, stream maps, and param blocks.

    Opcode 1 assigns a skin palette slot. Opcode 0 draws an inclusive index range.
    Walking them is what puts the cursor on the next mesh or the bounds.
    """
    draws = []
    texture_draws = []
    for rec in r.records(_count(raw, MESH_COMMANDS_AT, "command"), 8):
        palette = {}
        textures = {}
        for word in r.records(_count(rec, 0, "command words"), 0x10):
            opcode, first, last, _ = struct.unpack("<4I", word)
            if opcode == 1:
                palette[first] = last
            elif opcode == 2:
                textures[first] = last
            elif opcode == 0:
                draws.append((first, last+1, palette.copy()))
                texture_draws.append(textures.copy())
    for rec in r.records(_count(raw, MESH_STREAM_ARRAYS_AT, "stream array"), 0x1C):
        n = _count(rec, 4, "stream-array entries")
        r.u32s(n)
        r.u32s(n)
        r.u32s(_count(rec, 0x14, "stream-array tail"))
    for rec in r.records(_count(raw, MESH_STREAM_MAPS_AT, "stream map"), 8):
        r.u32s(_count(rec, 0, "stream-map entries"))
    for rec in r.records(_count(raw, MESH_PARAMS_AT, "param"), 0x50):
        r.records(_count(rec, 0x48, "param values"), 0x10)
    return draws, texture_draws


def _positions(data: bytes, offset: int, stride: int, count: int) -> list[tuple[float, float, float]]:
    out = []
    for i in range(count):
        x, y, z = struct.unpack_from("<3f", data, i * stride + offset)
        require(
            math.isfinite(x) and math.isfinite(y) and math.isfinite(z) and max(abs(x), abs(y), abs(z)) < 1e6,
            "position is not a finite room-scale float",
        )
        out.append((x, y, z))
    return out


def _uvs(data: bytes, offset: int, stride: int, count: int) -> list[tuple[float, float]]:
    out = []
    for i in range(count):
        u, v = struct.unpack_from("<2f", data, i * stride + offset)
        require(math.isfinite(u) and math.isfinite(v), "uv is not finite")
        out.append((u, v))
    return out


def _normals(data: bytes, offset: int, stride: int, count: int) -> list[tuple[float, float, float]]:
    out = []
    for i in range(count):
        x, y, z = struct.unpack_from("<3f", data, i * stride + offset)
        length = math.sqrt(x * x + y * y + z * z)
        require(
            math.isfinite(length) and 0.2 <= length <= 2.0,
            f"normal length {length} is not unit-scale",
        )
        out.append((x, y, z))
    return out


def _face_normals(positions: list[tuple[float, float, float]], indices: list[int]) -> list[tuple[float, float, float]]:
    """Vertex lights store no normal. Average the face normals instead."""
    acc = [[0.0, 0.0, 0.0] for _ in positions]
    for i in range(0, len(indices), 3):
        a = positions[indices[i]]
        b = positions[indices[i + 1]]
        c = positions[indices[i + 2]]
        e1 = (b[0] - a[0], b[1] - a[1], b[2] - a[2])
        e2 = (c[0] - a[0], c[1] - a[1], c[2] - a[2])
        n = (
            e1[1] * e2[2] - e1[2] * e2[1],
            e1[2] * e2[0] - e1[0] * e2[2],
            e1[0] * e2[1] - e1[1] * e2[0],
        )
        for ix in indices[i:i + 3]:
            acc[ix][0] += n[0]
            acc[ix][1] += n[1]
            acc[ix][2] += n[2]
    out = []
    for x, y, z in acc:
        length = math.sqrt(x * x + y * y + z * z)
        if length < 1e-8:
            out.append((0.0, 1.0, 0.0))
        else:
            out.append((x / length, y / length, z / length))
    return out


def _aabb(points: list[tuple[float, float, float]]) -> tuple[tuple[float, float, float], tuple[float, float, float]]:
    xs, ys, zs = zip(*points)
    return (min(xs), min(ys), min(zs)), (max(xs), max(ys), max(zs))


def parse_object(buf: bytes, keep_geom: bool = False) -> dict:
    r = Reader(buf)
    r.magic(SOL_MAGIC_BYTES, SOL_MAGIC)
    r.magic(MATERIAL_BYTES, MATERIAL_BANNER)
    ntex = r.u32()
    require(ntex <= 10_000, f"implausible texture count {ntex}")
    tex_recs = r.records(ntex, TEXTURE_RECORD)
    textures = []
    for rec in tex_recs:
        name_b = cstring(rec, 0, 180)
        name = name_b.decode("ascii") if name_b else ""
        blob = u32(rec, TEXEL_BYTES_AT)
        require(blob <= 50_000_000, f"implausible texel blob {blob}")
        r.bytes(blob)
        textures.append((name, blob))
    nmesh = r.u32()
    require(nmesh <= 10_000, f"implausible mesh count {nmesh}")
    meshes = []
    all_points: list[tuple[float, float, float]] = []
    for _ in range(nmesh):
        raw = r.bytes(MESH_RECORD)
        path_b = cstring(raw, SHADER_PATH_AT, SHADER_PATH_BYTES)
        require(path_b is not None and path_b.lower().endswith(b".ssh"), "mesh shader path is not a .ssh C string")
        header = parse_shader_header(r)
        nframes = _count(raw, MESH_FRAMES_AT, "frame")
        nstreams = _count(raw, MESH_STREAMS_AT, "stream")
        require(
            nstreams == len(header["streams"]),
            f"stream count {nstreams} != shader declaration {len(header['streams'])}",
        )
        frame_keys = r.u32s(nframes)
        frames = []
        for _ in range(nframes):
            recs = r.records(nstreams, VB_RECORD)
            vbs = []
            for si, rec in enumerate(recs):
                stride = u32(rec, VB_STRIDE_AT)
                count = u32(rec, VB_COUNT_AT)
                require(stride <= 4096 and count <= 5_000_000, f"implausible vb stride {stride} count {count}")
                declared = header["streams"][si]["stride"]
                require(stride == declared, f"stride {stride} != element widths {declared}")
                data = r.bytes(stride * count)
                vbs.append({"stride": stride, "count": count, "data": data})
            frames.append(vbs)
        require(frames, "mesh has no vertex frame")
        # This demo stores one frame. Later frames must keep the same stride;
        # a differing count is reported rather than dropped.
        streams = []
        mesh_points: list[tuple[float, float, float]] = []
        for si, decl in enumerate(header["streams"]):
            counts = [frame[si]["count"] for frame in frames]
            streams.append(
                {
                    "name": decl["name"],
                    "usage": decl["usage"],
                    "elements": decl["elements"],
                    "stride": decl["stride"],
                    "counts": counts,
                }
            )
            pos = next((e for e in decl["elements"] if e["source"] == "Position"), None)
            require(pos is not None and pos["kind"] == 2, "stream has no Position float3")
            for frame in frames:
                pts = _positions(frame[si]["data"], pos["offset"], frame[si]["stride"], frame[si]["count"])
                mesh_points.extend(pts)
                all_points.extend(pts)
        ibs = []
        stream_counts = [s["counts"][0] for s in streams]
        fit_stream0: list[int] | None = None
        for rec in r.records(_count(raw, MESH_INDEX_AT, "index buffer"), IB_RECORD):
            n = u32(rec, IB_COUNT_AT)
            indices = r.u16s(n)
            mx = max(indices) if indices else -1
            fits = [i for i, c in enumerate(stream_counts) if mx < c]
            require(fits, f"u16 index {mx} is outside every stream vertex count {stream_counts}")
            ibs.append({"count": n, "max": mx, "fits": fits})
            if fit_stream0 is None and 0 in fits:
                fit_stream0 = indices
        require(ibs, "mesh has no index buffer")
        geom = None
        if keep_geom:
            decl = header["streams"][0]
            frame = frames[0][0]
            pos_e = next((e for e in decl["elements"] if e["source"] == "Position" and e["kind"] == 2), None)
            nrm_e = next((e for e in decl["elements"] if e["source"] == "Normal" and e["kind"] == 2), None)
            shader_name = path_b.decode("ascii").lower()
            # Shadow volumes are not a surface. Vertex-light keys have no normal;
            # the face normal is enough for those flat bars.
            if pos_e is not None and fit_stream0 is not None and "shadow" not in shader_name:
                positions = _positions(frame["data"], pos_e["offset"], frame["stride"], frame["count"])
                require(len(fit_stream0) % 3 == 0, "index count is not a triangle list")
                if nrm_e is not None:
                    normals = _normals(frame["data"], nrm_e["offset"], frame["stride"], frame["count"])
                    require(len(positions) == len(normals), "position and normal counts differ")
                else:
                    normals = _face_normals(positions, fit_stream0)
                uv_e = next((e for e in decl["elements"] if e["source"].startswith("UV")), None)
                uvs = None
                if uv_e is not None:
                    uvs = _uvs(frame["data"], uv_e["offset"], frame["stride"], frame["count"])
                    require(len(uvs) == len(positions), "position and uv counts differ")
                blend = next((e for e in decl["elements"] if e["source"] == "BlendIndex"), None)
                bone_indices = frame["data"][blend["offset"]::frame["stride"]] if blend else None
                geom = {"bones": bone_indices, "positions": positions, "normals": normals, "uvs": uvs, "indices": fit_stream0}
        draws, texture_draws = _walk_tail(r, raw)
        if geom is not None:
            geom["bone_draws"] = draws
            geom["texture_draws"] = texture_draws
        meshes.append(
            {
                "shader": path_b.decode("ascii"),
                "pairs": header["pairs"],
                "frame_keys": frame_keys,
                "streams": streams,
                "indices": ibs,
                "bbox": _aabb(mesh_points),
                "geom": geom,
            }
        )
    bounds = r.bytes(BOUNDS_BYTES)
    require(r.pos == len(buf), f"trailing {len(buf) - r.pos} bytes at {r.pos}")
    require(all_points, "object has no positions")
    got = _aabb(all_points)
    stored = tuple(f32(bounds, 4 * i) for i in range(10))
    for i in range(3):
        require(abs(stored[i] - got[0][i]) <= 1e-3, "bounds min does not match Position aabb")
        require(abs(stored[3 + i] - got[1][i]) <= 1e-3, "bounds max does not match Position aabb")
        mid = (got[0][i] + got[1][i]) / 2
        require(abs(stored[6 + i] - mid) <= 1e-3, "bounds center is not the aabb midpoint")
    center = stored[6:9]
    radius = 0.0
    for p in all_points:
        radius = max(radius, math.sqrt(sum((p[i] - center[i]) ** 2 for i in range(3))))
    require(abs(radius - stored[9]) <= 1e-3, "bounds radius is not the farthest Position")
    return {"textures": textures, "meshes": meshes, "bounds": stored}


def format_object(name: str, buf: bytes, obj: dict, summary: bool) -> list[str]:
    if summary:
        lines = []
        for i, mesh in enumerate(obj["meshes"]):
            parts = [f"{name} mesh {i} shader {Path(mesh['shader']).name}"]
            for s in mesh["streams"]:
                counts = "/".join(str(c) for c in s["counts"])
                attrs = ",".join(f"{e['source']}:{KIND_NAME[e['kind']]}" for e in s["elements"])
                parts.append(f"stream {s['name']} verts {counts} stride {s['stride']} [{attrs}]")
            ib = " ".join(f"{ib['count']}xu16" for ib in mesh["indices"])
            bb = mesh["bbox"]
            parts.append(f"indices {ib}")
            parts.append(f"bbox {fmt3(bb[0])} .. {fmt3(bb[1])}")
            lines.append(" ".join(parts))
        return lines

    lines = [
        f"mesh {name}",
        f"  size {len(buf)}",
        "  endian little",
        "  magic SOL RUN00 v00.02.01",
        f"  material {MATERIAL_BANNER.decode('ascii')!r} at {TEXTURE_COUNT_AT - MATERIAL_BYTES}",
        f"  texture count at {TEXTURE_COUNT_AT}: {len(obj['textures'])}",
        f"  texture record stride {TEXTURE_RECORD}, texel byte length at +{TEXEL_BYTES_AT}",
    ]
    for i, (tex_name, blob) in enumerate(obj["textures"]):
        label = tex_name if tex_name else "(none)"
        lines.append(f"    texture {i}: {label} ({blob} texel bytes)")
    b = obj["bounds"]
    lines.append(f"  meshes {len(obj['meshes'])}")
    lines.append(
        f"  bounds min {fmt3(b[0:3])} max {fmt3(b[3:6])} "
        f"center {fmt3(b[6:9])} radius {b[9]:.5f}"
    )
    for i, mesh in enumerate(obj["meshes"]):
        lines.append(f"  mesh {i} shader {mesh['shader']}")
        for key, val in mesh["pairs"].items():
            lines.append(f"    {key} = {val}")
        keys = " ".join(str(k) for k in mesh["frame_keys"])
        lines.append(f"    frames {len(mesh['frame_keys'])} keys {keys}")
        for s in mesh["streams"]:
            counts = "/".join(str(c) for c in s["counts"])
            lines.append(
                f"    stream {s['name']} {s['usage']!r}: vertices {counts} stride {s['stride']}"
            )
            for e in s["elements"]:
                lines.append(
                    f"      {e['source']} {KIND_NAME[e['kind']]} at {e['offset']} "
                    f"(usage {e['usage']} index {e['index']})"
                )
        for j, ib in enumerate(mesh["indices"]):
            tri = f", {ib['count'] // 3} triangles" if ib["count"] % 3 == 0 else ""
            fit = ",".join(str(s) for s in ib["fits"])
            lines.append(
                f"    index buffer {j}: {ib['count']} x u16{tri}, "
                f"max {ib['max']}, fits stream {fit}"
            )
        bb = mesh["bbox"]
        lines.append(f"    bbox min {fmt3(bb[0])} max {fmt3(bb[1])}")
    return lines


def parse_globals_records(buf: bytes) -> list[str]:
    """493-byte records with a leading C string. Stride is proven; fields after the name are not."""
    require(buf.startswith(FILE_MAGIC), "globals missing file v19 magic")
    require(
        buf[FILE_MATERIAL_AT : FILE_MATERIAL_AT + len(MATERIAL_BANNER)] == MATERIAL_BANNER,
        "globals missing material banner at 32",
    )
    base = buf.find(b"Text.tga\x00")
    lines = [
        "globals",
        f"  magic {FILE_MAGIC.decode('ascii')!r}",
        f"  material banner at {FILE_MATERIAL_AT}",
        "  record stride 493 (fixed; filename is a C string at byte 0 of each record)",
    ]
    if base < 0:
        lines.append("  Text.tga record not present")
        return lines
    names: list[str] = []
    off = base
    while off + 493 <= len(buf):
        text = cstring(buf, off, 180)
        if text is None:
            break
        names.append(text.decode("ascii"))
        off += 493
    lines.append(f"  records with a leading filename: {len(names)} starting at {base}")
    counts = Counter(Path(name).suffix.lower() or "(none)" for name in names)
    for ext, count in counts.most_common():
        lines.append(f"    {count:4} {ext}")
    return lines


def _sol_names(archive: zipfile.ZipFile) -> list[str]:
    return [i.filename for i in archive.infolist() if i.filename.endswith(".so2")]


def zip_directory(path: Path, mesh_filters: list[str], all_meshes: bool) -> list[str]:
    """Directory listing, or proven geometry for the selected objects."""
    try:
        archive = zipfile.ZipFile(path)
    except zipfile.BadZipFile as exc:
        raise ProbeError(f"zip rejected: {exc}") from exc
    infos = archive.infolist()
    require(infos, "zip has no entries")
    lines = [
        f"container zip {path}",
        f"size {path.stat().st_size}",
        "magic PK\\x03\\x04",
        "endian little (ZIP local headers and Sushi u32 lengths)",
        f"entries {len(infos)}",
    ]
    kinds: Counter[str] = Counter()
    exts: Counter[str] = Counter()
    for info in infos:
        kind = classify(info.filename)
        kinds[kind] += 1
        if not info.filename.endswith("/"):
            exts[Path(info.filename).suffix.lower() or "(none)"] += 1
    lines.append("counts by role:")
    for kind, count in kinds.most_common():
        lines.append(f"  {count:5} {kind}")
    lines.append("counts by extension:")
    for ext, count in exts.most_common():
        lines.append(f"  {count:5} {ext}")

    sol_names = _sol_names(archive)
    if mesh_filters or all_meshes:
        chosen = sol_names
        if mesh_filters:
            chosen = [n for n in sol_names if any(f in n for f in mesh_filters)]
            require(chosen, f"no .so2 matches {mesh_filters}")
        nobj = nmesh = nstream = nib = 0
        for name in chosen:
            blob = archive.read(name)
            try:
                obj = parse_object(blob)
            except ProbeError as exc:
                raise ProbeError(f"{name}: {exc}") from exc
            nobj += 1
            nmesh += len(obj["meshes"])
            nstream += sum(len(m["streams"]) for m in obj["meshes"])
            nib += sum(len(m["indices"]) for m in obj["meshes"])
            lines.append("")
            lines.extend(format_object(name, blob, obj, summary=all_meshes and not mesh_filters))
        if all_meshes and not mesh_filters:
            lines.append("")
            lines.append(
                f"checked {nobj} objects, {nmesh} meshes, {nstream} streams, {nib} index buffers; "
                "trailing bounds match the Position aabb on every object"
            )
        archive.close()
        return lines

    lines.append("directory:")
    for info in infos:
        lines.append(
            f"  {info.file_size:10} comp={info.compress_size:<10} "
            f"off={info.header_offset:<10} {classify(info.filename):28} {info.filename}"
        )
    chosen = None
    chosen_buf = b""
    for name in sorted(sol_names, key=lambda n: archive.getinfo(n).file_size):
        blob = archive.read(name)
        if SHADER_MAGIC in blob and blob.startswith(SOL_MAGIC):
            chosen = name
            chosen_buf = blob
            break
    require(chosen is not None, "no SOL object contains a shader slot")
    lines.append("")
    lines.extend(format_object(chosen, chosen_buf, parse_object(chosen_buf), summary=False))

    globals_info = next((i for i in infos if i.filename == "Globals.ati"), None)
    if globals_info is not None:
        lines.append("")
        lines.extend(parse_globals_records(archive.read(globals_info)))

    soa_info = next((i for i in infos if i.filename.endswith(".sa2")), None)
    if soa_info is not None:
        soa = archive.read(soa_info)
        require(soa.startswith(SOA_MAGIC), f"{soa_info.filename} is not SOA")
        require(
            soa[24 : 24 + len(MATERIAL_BANNER)] == MATERIAL_BANNER,
            "SOA material banner missing",
        )
        require(len(soa) >= DURATION_AT + 4, "SOA truncated before duration")
        duration = f32(soa, DURATION_AT)
        require(math.isfinite(duration), "SOA duration is not a finite f32")
        lines.append("")
        lines.append(
            f"animation sample {soa_info.filename}: SOA header, f32 duration at {DURATION_AT} "
            f"= {duration:.5f} (bytes {soa[DURATION_AT:DURATION_AT + 4]!r}; bone-track body not decoded)"
        )
    archive.close()
    return lines


BAR_NAME = re.compile(r"Marimba-(\d+)\.so2$")
ARM_NAME = re.compile(r"Marimba-UpperArm\d+\.so2$")


def _sols(path: Path, data: bytes, mesh_filters: list[str], bars: bool, scene: bool = False) -> list[tuple[str, bytes]]:
    if data.startswith(SOL_MAGIC):
        if mesh_filters and not any(f in path.name for f in mesh_filters):
            raise ProbeError(f"{path.name} does not match {mesh_filters}")
        return [(path.name, data)]
    if not (data.startswith(b"PK\x03\x04") or data.startswith(b"PK\x05\x06")):
        raise ProbeError("export input must be Sushi.ati or one SOL object")
    archive = zipfile.ZipFile(path)
    try:
        names = _sol_names(archive)
        if mesh_filters:
            names = [n for n in names if any(f in n for f in mesh_filters)]
        if scene:
            names = [n for n in names if "ball" not in Path(n).name.lower()]
        elif bars:
            bars_n = [n for n in names if BAR_NAME.search(Path(n).name)]
            arms_n = [n for n in names if ARM_NAME.search(Path(n).name)]
            bars_n.sort(key=lambda n: int(BAR_NAME.search(Path(n).name).group(1)))
            arms_n.sort()
            names = bars_n + arms_n
        require(names, "export matched no .so2")
        if not bars and not scene:
            require(len(names) == 1, f"export needs one .so2, matched {len(names)}: {names[:8]}")
        return [(n, archive.read(n)) for n in names]
    finally:
        archive.close()


# These shaders sample a DXT base map. They are drawn from surface.bin,
# not as a flat material color.
_SURFACE_SHADERS = {"obase_am.ssh", "obasespec_am.ssh", "ocymbols_am.ssh"}


def is_textured_surface(mesh: dict) -> bool:
    name = mesh["shader"].replace("\\", "/").rsplit("/", 1)[-1].lower()
    if name not in _SURFACE_SHADERS:
        return False
    return any(e["source"].startswith("UV") for stream in mesh["streams"] for e in stream["elements"])


def _material_id(shader: str, filename: str = "") -> int:
    name = shader.replace("\\", "/").rsplit("/", 1)[-1].lower()
    fn = filename.lower()
    if "ball" in fn or "ball" in name:
        return -1
    if name == "ocolorspec_am.ssh" and Path(fn).name.startswith("drumcycle-"):
        return 8
    if name == "ocolorspecenvmap_am.ssh" and Path(fn).name in ("tom-heads02.so2", "bd-heads.so2"):
        return 9
    if "rubber" in name:
        return 2
    if "marimbaarm" in name:
        return 7
    if "arm" in name:
        return 1
    if "cymbol" in name or "cymbal" in name:
        return 6
    if "vlight" in name:
        return 1
    if "glow" in name:
        return 0
    if "tubular" in fn:
        return 5
    if "string" in name or "monorail" in name:
        return 4
    return 3


def _opening_camera(target: tuple[float, float, float]) -> tuple[tuple[float, float, float], tuple[float, float, float], float]:
    """Aisle camera for the retail movie's opening marimba shot.

    Animusic.pth holds a high eye at (-199, 86.6, 207.2) for the first 35s.
    That shot looks across the room; it does not frame the bars. The movie
    opens low, in front of the ring, looking up through both banks.
    fov is the horizontal angle from Sushi2.ini.
    """
    eye = (target[0], 22.0, -18.0)
    look = (target[0], 48.0, 110.0)
    return eye, look, 35.0


def export_gx(path: Path, data: bytes, mesh_filters: list[str], mesh_index: int, out: Path, bars: bool = False, scene: bool = False) -> str:
    """Write lit meshes as big-endian AMSC v2 groups in world space, plus the opening camera."""
    sols = _sols(path, data, mesh_filters, bars, scene)
    # material -> (positions, normals, local indices)
    groups: dict[int, tuple[list, list, list]] = {}
    from instrument_motion import bone_ids, bone_tracks, rigid_parts
    bones = {}
    if scene and path.suffix.lower() == ".ati":
        with zipfile.ZipFile(path) as archive:
            bones = bone_ids(bone_tracks(archive))
    bar_pos: list[tuple[float, float, float]] = []
    for name, blob in sols:
        obj = parse_object(blob, keep_geom=True)
        arm = ARM_NAME.search(Path(name).name) is not None
        chosen = range(len(obj["meshes"])) if (arm or scene) else (mesh_index,)
        for mi in chosen:
            require(0 <= mi < len(obj["meshes"]), f"{name} mesh {mi} missing")
            mesh = obj["meshes"][mi]
            geom = mesh["geom"]
            if geom is None:
                continue
            if scene and mesh["shader"].lower().endswith("gvlight.ssh"):
                continue  # Prelit static proxy for the skinned surface.
            for bone, geom in rigid_parts(geom, bones.get(Path(name).name, 0)):
                positions = geom["positions"]
                normals = geom["normals"]
                if not positions or not normals or len(positions) != len(normals):
                    continue
                if is_textured_surface(mesh):
                    continue
                mat = _material_id(mesh["shader"], name)
                if mat < 0:
                    continue
                if scene and Path(name).name == "MonoRail-00.so2":
                    mat |= 0x80
                mat |= bone << 8
                if mat not in groups:
                    groups[mat] = ([], [], [])
                base = len(groups[mat][0])
                indices = [i + base for i in geom["indices"]]
                require(max(indices) < base + len(positions), f"{name} index exceeds its vertices")
                require(base + len(positions) <= 65535, f"material {mat} exceeds u16 vertices")
                groups[mat][0].extend(positions)
                groups[mat][1].extend(normals)
                groups[mat][2].extend(indices)
                if (mat & 255) == 0:
                    bar_pos.extend(positions)
    require(bar_pos, "export has no marimba bar positions")
    centroid = tuple(sum(p[i] for p in bar_pos) / len(bar_pos) for i in range(3))
    eye, target, fov = _opening_camera(centroid)
    order = sorted(groups)
    raw = bytearray()
    raw += struct.pack(">4sII", b"AMSC", 3 if scene else 2, len(order))
    raw += struct.pack(">7f", eye[0], eye[1], eye[2], target[0], target[1], target[2], fov)
    for mat in order:
        positions, normals, indices = groups[mat]
        if scene:
            from export_room import build_dl, q16
            dl = build_dl(indices, 0, 2)
            raw.extend(struct.pack(">III", mat, len(positions), len(dl)))
            raw.extend(bytes((-len(raw)) % 32))
            for pos, normal in zip(positions, normals):
                raw.extend(struct.pack(">6h", *(q16(x, 64) for x in pos),
                                       *(q16(x, 16384) for x in normal)))
            raw.extend(bytes((-len(raw)) % 32))
            raw.extend(dl)
            continue
        raw += struct.pack(">III", mat, len(positions), len(indices))
        for pos, nrm in zip(positions, normals):
            raw += struct.pack(">6f", pos[0], pos[1], pos[2], nrm[0], nrm[1], nrm[2])
        for index in indices:
            raw += struct.pack(">H", index)
    magic, version, ng = struct.unpack_from(">4sII", raw)
    require(magic == b"AMSC" and version == (3 if scene else 2) and ng == len(order), "export header failed readback")
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(raw)
    counts = " ".join(f"mat{mat}:{len(groups[mat][0])}v/{len(groups[mat][2])}i" for mat in order)
    return (
        f"exported {counts}, eye {fmt3(eye)} target {fmt3(target)} fov {fov:.1f} "
        f"-> {out} ({len(raw)} bytes)"
    )


def describe_raw(path: Path, data: bytes, mesh_filters: list[str], all_meshes: bool) -> list[str]:
    if data.startswith(b"PK\x03\x04") or data.startswith(b"PK\x05\x06"):
        return zip_directory(path, mesh_filters, all_meshes)
    if data.startswith(b"MZ"):
        raise ProbeError(
            "PE executable (installer), not Sushi.ati. "
            "The v1.1 demo is an MSCF cabinet at offset 284000; "
            "extract Sushi.ati and pass that path."
        )
    if data.startswith(SOL_MAGIC):
        if mesh_filters and not any(f in path.name for f in mesh_filters):
            raise ProbeError(f"{path.name} does not match {mesh_filters}")
        return format_object(path.name, data, parse_object(data), summary=all_meshes)
    lines = [
        f"unrecognized {path} size {len(data)}",
        f"hex {hex_header(data, 0, 64)}",
    ]
    return lines


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("path", type=Path, help="Sushi.ati, or one extracted SOL/SOA file")
    parser.add_argument(
        "--mesh",
        action="append",
        default=[],
        help="object name or substring (repeatable). Skips the zip directory listing.",
    )
    parser.add_argument(
        "--all-meshes",
        action="store_true",
        help="one summary line per mesh; checks every .so2 when given Sushi.ati",
    )
    parser.add_argument(
        "--inventory",
        type=Path,
        help="also write the report here (use a gitignored path)",
    )
    parser.add_argument(
        "--export-gx",
        type=Path,
        help="write lit meshes as a big-endian AMSC blob (gitignored data dir)",
    )
    parser.add_argument(
        "--bars",
        action="store_true",
        help="with --export-gx, keep only Marimba-00 .. Marimba-39 (not arms or the ball)",
    )
    parser.add_argument(
        "--scene",
        action="store_true",
        help="with --export-gx, export every lit mesh except the resting balls",
    )
    parser.add_argument(
        "--mesh-index",
        type=int,
        default=0,
        help="mesh inside the selected object for --export-gx (default 0, the lit surface)",
    )
    args = parser.parse_args(argv)
    path = args.path
    if not path.is_file():
        print(f"missing {path}", file=sys.stderr)
        return 2
    data = path.read_bytes()
    if len(data) < 32:
        print(f"truncated {path}: {len(data)} bytes", file=sys.stderr)
        return 2
    try:
        if args.export_gx is not None:
            lines = [export_gx(path, data, args.mesh, args.mesh_index, args.export_gx, args.bars, args.scene)]
        else:
            lines = describe_raw(path, data, args.mesh, args.all_meshes)
    except ProbeError as exc:
        print(f"reject {path}: {exc}", file=sys.stderr)
        return 2
    except zipfile.BadZipFile as exc:
        print(f"reject {path}: {exc}", file=sys.stderr)
        return 2
    text = "\n".join(lines) + "\n"
    sys.stdout.write(text)
    if args.inventory is not None:
        args.inventory.parent.mkdir(parents=True, exist_ok=True)
        args.inventory.write_text(text, encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
