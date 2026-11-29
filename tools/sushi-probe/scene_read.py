"""Read Scenes/Animusic.ati the way the Sushi scene reader does.

Layout follows the open reconstruction of the v19 scene file: fixed records,
then the variable chunks those records count.
"""
from __future__ import annotations

import struct
from dataclasses import dataclass, field


class SceneError(Exception):
    pass


class Reader:
    def __init__(self, data: bytes):
        self.data = data
        self.pos = 0

    def bytes(self, n: int) -> bytes:
        end = self.pos + n
        if n < 0 or end > len(self.data):
            raise SceneError(f"eof at {self.pos} want {n}")
        out = self.data[self.pos:end]
        self.pos = end
        return out

    def u32(self) -> int:
        return struct.unpack_from("<I", self.bytes(4))[0]

    def count(self) -> int:
        n = struct.unpack_from("<i", self.bytes(4))[0]
        return max(n, 0)

    def records(self, n: int, stride: int) -> list[bytes]:
        if n > 100_000:
            raise SceneError(f"implausible record count {n} stride {stride} at {self.pos}")
        blob = self.bytes(n * stride)
        return [blob[i * stride:(i + 1) * stride] for i in range(n)]

    def u16s(self, n: int) -> list[int]:
        if n > 5_000_000:
            raise SceneError(f"implausible u16 count {n}")
        blob = self.bytes(n * 2)
        return list(struct.unpack_from(f"<{n}H", blob))

    def u32s(self, n: int) -> list[int]:
        if n > 5_000_000:
            raise SceneError(f"implausible u32 count {n}")
        blob = self.bytes(n * 4)
        return list(struct.unpack_from(f"<{n}I", blob))

    def magic(self, size: int, want: str) -> None:
        got = cstr(self.bytes(size))
        if got != want:
            raise SceneError(f"magic {got!r} expected {want!r}")

    def finish(self) -> None:
        if self.pos != len(self.data):
            raise SceneError(f"trailing {len(self.data) - self.pos} bytes at {self.pos}")


def u32_at(b: bytes, o: int) -> int:
    return struct.unpack_from("<I", b, o)[0]


def f32_at(b: bytes, o: int) -> float:
    return struct.unpack_from("<f", b, o)[0]


def count_at(b: bytes, o: int) -> int:
    return max(struct.unpack_from("<i", b, o)[0], 0)


def count8(b: int) -> int:
    v = b if b < 128 else b - 256
    return max(v, 0)


def cstr(b: bytes) -> str:
    i = b.find(b"\x00")
    raw = b if i < 0 else b[:i]
    return raw.decode("latin1", "replace")


def table(r: Reader, raw: bytes, at: int, stride: int) -> list[bytes]:
    return r.records(count_at(raw, at), stride)


def lst(r: Reader, raw: bytes, at: int) -> list[int]:
    return r.u32s(count_at(raw, at))


@dataclass
class Group:
    raw: bytes
    items: list[tuple[int, int, int, int, int]]


@dataclass
class ChunkStream:
    raw: bytes
    elements: list[bytes]
    buffers: list[list[tuple[bytes, bytes]]]

    def stride(self) -> int:
        return u32_at(self.raw, 0x42)

    def attributes(self) -> list[tuple[str, int, int]]:
        names = {1: "pos", 2: "nrm", 7: "uv", 10: "vlight", 14: "base"}
        offset = 0
        out = []
        for e in self.elements:
            size = u32_at(e, 12)
            kind = u32_at(e, 0)
            out.append((names.get(kind, f"k{kind}"), offset, size))
            offset += size
        return out

    def index_buffer_of(self, i: int) -> int | None:
        if not self.buffers or i >= len(self.buffers[0]):
            return None
        return u32_at(self.buffers[0][i][0], 0x14)


@dataclass
class Chunk:
    streams: list[ChunkStream] = field(default_factory=list)
    indices: list[list[int]] = field(default_factory=list)


@dataclass
class Geometry:
    raw: bytes
    chunk: Chunk

    def transparent(self) -> bool:
        return self.raw[0] == 1

    def shader(self) -> int:
        return u32_at(self.raw, 1)


@dataclass
class Draw:
    raw: bytes

    def geometry(self) -> int:
        return u32_at(self.raw, 0)

    def texture(self, slot: int) -> int | None:
        v = struct.unpack_from("<i", self.raw, 4 + slot * 4)[0]
        return v if v >= 0 else None

    def lights(self) -> list[int]:
        n = min(count_at(self.raw, 0x104), 4)
        out = []
        for i in range(n):
            v = struct.unpack_from("<i", self.raw, 0x108 + i * 4)[0]
            if v >= 0:
                out.append(v)
        return out


@dataclass
class Texture:
    name: str
    raw: bytes
    texels: bytes

    def format_code(self) -> int:
        return u32_at(self.raw, 0x100)

    def width(self) -> int:
        return struct.unpack_from("<H", self.raw, 0x1D0)[0]

    def height(self) -> int:
        return struct.unpack_from("<H", self.raw, 0x1D2)[0]

    def faces(self) -> int:
        return self.raw[0x1D4]


@dataclass
class Light:
    raw: bytes
    keys: list[bytes]

    def name(self) -> str:
        return cstr(self.raw[0x3D:0x3D + 64])

    def color(self) -> tuple[float, float, float]:
        return (f32_at(self.raw, 0x36), f32_at(self.raw, 0x3A), f32_at(self.raw, 0x3E))

    def position(self) -> tuple[float, float, float]:
        return (f32_at(self.raw, 0x5F), f32_at(self.raw, 0x63), f32_at(self.raw, 0x67))

    def animated(self) -> bool:
        return self.raw[0x46] == 1 and len(self.keys) > 0

    def step(self) -> float:
        return f32_at(self.raw, 0x47)

    def fast_rt(self) -> bool:
        return self.raw[0x2B] == 1

    def object_ambient(self) -> bool:
        return self.raw[0x2A] == 1


@dataclass
class Scene:
    geometry: list[Geometry]
    draws: list[Draw]
    lights: list[Light]
    textures: list[Texture]
    shaders: list[bytes]
    groups: list[Group]


def _visibility(r: Reader, raw: bytes, at: tuple[int, int, int]) -> None:
    recs = r.records(count_at(raw, at[0]), 0x14)
    lst(r, raw, at[1])
    lst(r, raw, at[2])
    for rec in recs:
        r.records(count_at(rec, 4), 0x14)


def _read_chunk(r: Reader) -> Chunk:
    raw = r.bytes(0x20)
    for rec in r.records(count_at(raw, 0), 0x15):
        r.bytes(count8(rec[4]))
    streams = []
    for rec in r.records(count_at(raw, 8), 0x46):
        elements = table(r, rec, 0x2E, 0x18)
        buffers = []
        for sub in r.records(count_at(rec, 0x3A), 8):
            bufs = []
            for vb in r.records(count_at(sub, 0), 0x18):
                bufs.append((vb, r.bytes(count_at(vb, 4))))
            buffers.append(bufs)
        streams.append(ChunkStream(rec, elements, buffers))
    indices = []
    for rec in r.records(count_at(raw, 0x10), 0x10):
        indices.append(r.u16s(count_at(rec, 0)))
    for rec in r.records(count_at(raw, 0x18), 6):
        r.bytes(count8(rec[1]))
    return Chunk(streams, indices)


def read_scene(data: bytes) -> Scene:
    r = Reader(data)
    r.magic(0x20, "* ATI Sushi 2.0 File v19 *")
    r.magic(0x20, "* ATI Sushi 2.0 Material v18 *")
    h = r.bytes(0x19A)
    r.records(count_at(h, 0x9A), 0x98)
    cells = r.records(count_at(h, 0xA2), 0x11A)
    group_recs = r.records(count_at(h, 0xB2), 0x14)
    lst(r, h, 0xBE)
    lst(r, h, 0xC6)
    geometry_recs = r.records(count_at(h, 0xCE), 0x31)
    draw_recs = r.records(count_at(h, 0xDA), 0x12C)
    light_recs = r.records(count_at(h, 0xE2), 0x1C5)
    tex_recs = r.records(count_at(h, 0xEA), 0x1ED)
    shader_recs = r.records(count_at(h, 0xF2), 0x90)
    mirror_recs = r.records(count_at(h, 0xFA), 0x290)
    if count_at(h, 0x10A) != 0:
        raise SceneError("unsupported 0x310 table")
    table_112 = table(r, h, 0x112, 0x24)
    shaders_17a = r.records(count_at(h, 0x17A), 0x33A)
    tex_182 = r.records(count_at(h, 0x182), 0x1ED)
    table(r, h, 0x18A, 0x32C)
    table(r, h, 0x192, 0xD0)

    for raw in cells:
        lst(r, raw, 0xEE)
        lst(r, raw, 0xFE)
        lst(r, raw, 0x106)
        table(r, raw, 0x10E, 0x32C)
    groups = []
    for raw in group_recs:
        items_b = r.records(count_at(raw, 4), 0x14)
        items = [struct.unpack_from("<5I", b) for b in items_b]
        groups.append(Group(raw, items))
    geometry = []
    for raw in geometry_recs:
        geometry.append(Geometry(raw, _read_chunk(r)))
        table(r, raw, 0x25, 0x32C)
    draws = []
    for raw in draw_recs:
        table(r, raw, 0x118, 0x85)
        table(r, raw, 0x120, 0x32C)
        draws.append(Draw(raw))
    lights = []
    for raw in light_recs:
        keys = table(r, raw, 0x4B, 0x10)
        _visibility(r, raw, (0x163, 0x16F, 0x177))
        _visibility(r, raw, (0x17F, 0x18B, 0x193))
        table(r, raw, 0x1B9, 0x32C)
        lights.append(Light(raw, keys))
    textures = []
    for raw in tex_recs:
        blob = r.bytes(u32_at(raw, 0x1C4))
        textures.append(Texture(cstr(raw), raw, blob))
    for raw in shader_recs:
        # Shader header is the same pascal-string form as object meshes.
        # Consume it by walking pairs/streams the object parser already knows,
        # but a scene shader header is read by read_shader_header. We only
        # need the name in the record, so skip by reusing a tolerant walk.
        _skip_shader_header(r)
        table(r, raw, 0x88, 0x91)
    for raw in mirror_recs:
        _visibility(r, raw, (0x218, 0x224, 0x22C))
        _visibility(r, raw, (0x234, 0x240, 0x248))
        _visibility(r, raw, (0x250, 0x25C, 0x264))
    for raw in shaders_17a:
        _skip_shader_header(r)
    for raw in tex_182:
        r.bytes(u32_at(raw, 0x1C4))
    # table_112 is records only; quads are identified by name.
    del table_112
    r.finish()
    return Scene(geometry, draws, lights, textures, shader_recs, groups)


def _skip_shader_header(r: Reader) -> None:
    """read_shader_header: magic, pairs, streams, maps, texture names."""
    r.magic(0x20, "* ATI Shader File v2 *")
    for _ in range(r.count()):
        r.bytes(r.count())
        r.bytes(r.count())
    for _ in range(r.count()):
        r.bytes(r.count())
        r.bytes(r.count())
        for _e in range(r.count()):
            r.bytes(r.count())
            r.u32()
            r.u32()
            r.bytes(1)
        r.u32()
        r.u32()
    for _ in range(r.count()):
        r.bytes(r.count())
        r.u32s(r.count())
    for _ in range(r.count()):
        r.bytes(r.count())
        r.bytes(r.count())
