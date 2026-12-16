#!/usr/bin/env python3
"""Write a mirrored copy of a GoldSrc BSP30 map: the -x or -y version of a level.

    python3 scripts/mirror_bsp_goldsrc.py maps/dod_charlie.bsp --axis x
        -> maps/dod_charlie_mx.bsp  (east and west swapped)
    python3 scripts/mirror_bsp_goldsrc.py maps/dod_charlie.bsp --axis y      -> dod_charlie_my.bsp
    python3 scripts/mirror_bsp_goldsrc.py maps/dod_charlie.bsp --axis xy     -> dod_charlie_mxy.bsp
        (both: the map turned half round, nothing is mirror-reversed)

The new map is a map like any other: the disc build bakes its world display lists, texture pack and prop pack
from it (scripts/build-gamecube-disc.py, dod-gc stage-lean-dod.sh), so it costs disc space only, never memory
at run time, and the engine needs no switch for it.

What is mirrored, and how the result stays a valid BSP:
  * vertices, node / leaf / model boxes and model origins: the axis is negated (a box's min and max swap);
  * planes: the normal's axis is negated; a plane whose normal then points down its own main axis is turned
    round (normal and dist negated) as qbsp would have stored it, and every node and clipnode on it swaps its
    two children and every face on it flips its side, so the tree and the hulls still split the same space;
  * faces: a mirror turns windings inside out, so each face's edge loop is reversed (front faces stay front);
  * texinfo: the s and t vectors' axis is negated, so every vertex keeps its exact texture and lightmap
    coordinates. The lighting and visibility lumps are therefore reused unchanged and the lightmaps line up
    luxel for luxel (textures are mirror images: a painted sign reads backwards);
  * entities: "origin" is mirrored, "angles"/"angle" yaw turns so everything still faces the same way relative
    to the mirrored level (spawns, guns, props, light_environment's sun), roll is negated, pitch kept. Studio
    props themselves are not mirror-reversed (a mirrored truck would drive on the wrong side of its own cab).

  * worldspawn gets "_mirror" "x" (or "y", "xy"): the GX renderer then draws the skybox mirrored the same way,
    so the sun in the sky still matches the mirrored light_environment and the baked shadows.

Not handled here (see docs/GAMECUBE_MAP_VARIANTS.md): a rotating door turns the other way round than the
mirrored frame would, and per-map side files (overview, briefing .txt, bot waypoints, film areas) are keyed
by map name and are made for the new name by their own tools.
"""
from __future__ import annotations

import argparse
import re
import struct
import sys
from pathlib import Path

BSP_VERSION = 30
LUMP_ENTITIES, LUMP_PLANES, LUMP_TEXTURES, LUMP_VERTEXES, LUMP_VISIBILITY, LUMP_NODES, LUMP_TEXINFO, \
	LUMP_FACES, LUMP_LIGHTING, LUMP_CLIPNODES, LUMP_LEAFS, LUMP_MARKSURFACES, LUMP_EDGES, LUMP_SURFEDGES, \
	LUMP_MODELS = range(15)
NUM_LUMPS = 15

PLANE = struct.Struct("<4fi")
VERTEX = struct.Struct("<3f")
NODE = struct.Struct("<i2h3h3hHH")
TEXINFO = struct.Struct("<8f2i")
FACE = struct.Struct("<2hih h4Bi".replace(" ", ""))
CLIPNODE = struct.Struct("<i2h")
LEAF = struct.Struct("<2i3h3hHH4B")
EDGE = struct.Struct("<2H")
SURFEDGE = struct.Struct("<i")
MODEL = struct.Struct("<9f4i3i")

SUFFIX = {"x": "_mx", "y": "_my", "xy": "_mxy"}


def _records(data: bytes, rec: struct.Struct) -> list:
	if len(data) % rec.size:
		raise ValueError(f"lump of {len(data)} bytes is not a whole number of {rec.size}-byte records")
	return [list(rec.unpack_from(data, i)) for i in range(0, len(data), rec.size)]


def _pack(rec: struct.Struct, rows) -> bytes:
	return b"".join(rec.pack(*r) for r in rows)


def read_lumps(data: bytes) -> list[bytes]:
	version, = struct.unpack_from("<i", data, 0)
	if version != BSP_VERSION:
		raise ValueError(f"not a GoldSrc BSP30 (version {version})")
	lumps = []
	for i in range(NUM_LUMPS):
		ofs, length = struct.unpack_from("<2i", data, 4 + 8 * i)
		if ofs < 0 or length < 0 or ofs + length > len(data):
			raise ValueError(f"lump {i} runs past the file")
		lumps.append(data[ofs:ofs + length])
	return lumps


def write_lumps(lumps: list[bytes]) -> bytes:
	out = bytearray(struct.pack("<i", BSP_VERSION) + b"\0" * (8 * NUM_LUMPS))
	for i, lump in enumerate(lumps):
		while len(out) % 4:
			out += b"\0"
		struct.pack_into("<2i", out, 4 + 8 * i, len(out), len(lump))
		out += lump
	while len(out) % 4:
		out += b"\0"
	return bytes(out)


def _flip_box(mins, maxs, axes):
	mins, maxs = list(mins), list(maxs)
	for a in axes:
		mins[a], maxs[a] = -maxs[a], -mins[a]
	return mins, maxs


def mirror_yaw(yaw: float, axes) -> float:
	"""The yaw that faces the same way relative to the level after mirroring the axes."""
	for a in axes:
		yaw = 180.0 - yaw if a == 0 else -yaw
	yaw %= 360.0
	return 0.0 if abs(yaw) < 1e-9 or abs(yaw - 360.0) < 1e-9 else yaw


def _num(v: float) -> str:
	if abs(v - round(v)) < 1e-6:
		return str(int(round(v)))
	return f"{v:.6g}"


def mirror_entities(text: str, axes) -> str:
	"""Mirror the origin / angles / angle values of an entity lump, leaving every other byte as it was."""
	odd = len(axes) % 2 == 1

	def vec(value: str):
		parts = value.split()
		if len(parts) != 3:
			return None
		try:
			return [float(p) for p in parts]
		except ValueError:
			return None

	def fix(match):
		key, value = match.group(1), match.group(2)
		low = key.lower()
		if low == "origin":
			v = vec(value)
			if v is None:
				return match.group(0)
			for a in axes:
				v[a] = -v[a]
			value = " ".join(_num(c) for c in v)
		elif low == "angles":
			v = vec(value)
			if v is None:
				return match.group(0)
			v[1] = mirror_yaw(v[1], axes)
			if odd:
				v[2] = -v[2]
			value = " ".join(_num(c) for c in v)
		elif low == "angle":
			try:
				yaw = float(value)
			except ValueError:
				return match.group(0)
			if yaw in (-1.0, -2.0):	# up / down
				return match.group(0)
			value = _num(mirror_yaw(yaw, axes))
		else:
			return match.group(0)
		return f'"{key}" "{value}"'

	text = re.sub(r'"([^"\n]*)"[ \t]+"([^"\n]*)"', fix, text)
	return _mark_worldspawn(text, axes)


def _mark_worldspawn(text: str, axes) -> str:
	"""Note the mirror in worldspawn ("_mirror" "x" / "y" / "xy"): the GX renderer draws the skybox mirrored
	the same way, so the sky's sun, clouds and horizon stay where the mirrored level expects them. A second
	mirror of the same axis takes the note away again."""
	start = text.find("{")
	end = text.find("}", start)
	if start < 0 or end < 0:
		return text
	block = text[start:end]
	have = set()
	m = re.search(r'\n?[ \t]*"_mirror"[ \t]+"([^"\n]*)"', block)
	if m:
		have = {c for c in m.group(1) if c in "xy"}
		block = block[:m.start()] + block[m.end():]
	now = have ^ {"xy"[a] for a in axes}
	if now:
		value = "".join(c for c in "xy" if c in now)
		nl = block.find("\n")
		line = f'\n"_mirror" "{value}"'
		block = block + line + "\n" if nl < 0 else block[:nl] + line + block[nl:]
	return text[:start] + block + text[end:]


def mirror_bsp(data: bytes, axes) -> bytes:
	axes = sorted({{"x": 0, "y": 1}[a] if isinstance(a, str) else a for a in axes})
	if not axes or any(a not in (0, 1) for a in axes):
		raise ValueError("mirror x, y or both")
	odd = len(axes) % 2 == 1
	lumps = read_lumps(data)

	# planes: negate the axis, then keep qbsp's form (an axial plane's normal points up its axis, a non-axial
	# one's largest component is positive); a plane turned round is remembered for its nodes and faces
	planes = _records(lumps[LUMP_PLANES], PLANE)
	turned = []
	for p in planes:
		for a in axes:
			p[a] = -p[a]
		ptype = p[4]
		main = ptype if ptype < 3 else ptype - 3
		flip = 0 <= main < 3 and p[main] < 0
		if flip:
			p[0], p[1], p[2], p[3] = -p[0], -p[1], -p[2], -p[3]
		for k in range(3):
			if p[k] == 0.0:
				p[k] = 0.0	# no negative zeros in the file
		turned.append(flip)
	lumps[LUMP_PLANES] = _pack(PLANE, planes)

	verts = _records(lumps[LUMP_VERTEXES], VERTEX)
	for v in verts:
		for a in axes:
			v[a] = -v[a] if v[a] != 0.0 else 0.0
	lumps[LUMP_VERTEXES] = _pack(VERTEX, verts)

	nodes = _records(lumps[LUMP_NODES], NODE)
	for n in nodes:
		if turned[n[0]]:
			n[1], n[2] = n[2], n[1]
		mins, maxs = _flip_box(n[3:6], n[6:9], axes)
		n[3:6], n[6:9] = mins, maxs
	lumps[LUMP_NODES] = _pack(NODE, nodes)

	clips = _records(lumps[LUMP_CLIPNODES], CLIPNODE)
	for c in clips:
		if turned[c[0]]:
			c[1], c[2] = c[2], c[1]
	lumps[LUMP_CLIPNODES] = _pack(CLIPNODE, clips)

	leafs = _records(lumps[LUMP_LEAFS], LEAF)
	for lf in leafs:
		mins, maxs = _flip_box(lf[2:5], lf[5:8], axes)
		lf[2:5], lf[5:8] = mins, maxs
	lumps[LUMP_LEAFS] = _pack(LEAF, leafs)

	texinfo = _records(lumps[LUMP_TEXINFO], TEXINFO)
	for t in texinfo:
		for a in axes:
			t[a] = -t[a] if t[a] != 0.0 else 0.0	# s vector
			t[4 + a] = -t[4 + a] if t[4 + a] != 0.0 else 0.0	# t vector
	lumps[LUMP_TEXINFO] = _pack(TEXINFO, texinfo)

	edges = _records(lumps[LUMP_EDGES], EDGE)
	surfedges = [s[0] for s in _records(lumps[LUMP_SURFEDGES], SURFEDGE)]
	faces = _records(lumps[LUMP_FACES], FACE)
	edge0_twin = None
	for f in faces:
		if turned[f[0]]:
			f[1] ^= 1
		if not odd:
			continue	# a half turn keeps every winding
		first, count = f[2], f[3]
		loop = surfedges[first:first + count]
		if 0 in loop:
			# edge 0 cannot be walked backwards (-0 is 0): walk a copy of it
			if edge0_twin is None:
				edge0_twin = len(edges)
				edges.append(list(edges[0]))
			loop = [edge0_twin if e == 0 else e for e in loop]
		surfedges[first:first + count] = [-e for e in reversed(loop)]
	lumps[LUMP_FACES] = _pack(FACE, faces)
	lumps[LUMP_EDGES] = _pack(EDGE, edges)
	lumps[LUMP_SURFEDGES] = _pack(SURFEDGE, [[e] for e in surfedges])

	models = _records(lumps[LUMP_MODELS], MODEL)
	for m in models:
		mins, maxs = _flip_box(m[0:3], m[3:6], axes)
		m[0:3], m[3:6] = mins, maxs
		for a in axes:
			m[6 + a] = -m[6 + a] if m[6 + a] != 0.0 else 0.0
	lumps[LUMP_MODELS] = _pack(MODEL, models)

	ent = lumps[LUMP_ENTITIES]
	nul = ent.endswith(b"\0")
	text = ent.rstrip(b"\0").decode("latin-1")
	lumps[LUMP_ENTITIES] = mirror_entities(text, axes).encode("latin-1") + (b"\0" if nul else b"")
	return write_lumps(lumps)


def main(argv=None) -> int:
	ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
	ap.add_argument("bsp", type=Path)
	ap.add_argument("--axis", choices=sorted(SUFFIX), default="x", help="mirror across x, y, or both (a half turn)")
	ap.add_argument("--out", type=Path, help="default: <map>_mx.bsp / _my / _mxy beside the input")
	args = ap.parse_args(argv)
	data = args.bsp.read_bytes()
	out = args.out or args.bsp.with_name(args.bsp.stem + SUFFIX[args.axis] + ".bsp")
	mirrored = mirror_bsp(data, list(args.axis))
	out.write_bytes(mirrored)
	print(f"mirrored {args.bsp.name} across {args.axis}: {out} ({len(mirrored)} bytes)")
	return 0


if __name__ == "__main__":
	sys.exit(main())
