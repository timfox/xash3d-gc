"""scripts/mirror_bsp_goldsrc.py: the -x / -y / half-turn copies of a GoldSrc BSP30 map stay valid maps.

A small synthetic BSP (axial and non-axial planes, a node tree, clip hull, faces with texinfo, edge 0 in a
loop, two models and an entity lump) is mirrored, and the checks are the ones the engine depends on:
every point lands in the same leaf and hull contents at its mirrored place, faces keep their front side,
every vertex keeps its texture coordinates (so the lightmaps are reused), and two mirrors give the map back.
"""
import importlib.util
import random
import struct
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("mirror_bsp_goldsrc", ROOT / "scripts/mirror_bsp_goldsrc.py")
mb = importlib.util.module_from_spec(spec)
sys.modules["mirror_bsp_goldsrc"] = mb
spec.loader.exec_module(mb)


def build_bsp() -> bytes:
	planes = [
		(1.0, 0.0, 0.0, 0.0, 0),        # x = 0
		(0.0, 1.0, 0.0, 10.0, 1),       # y = 10
		(0.8, 0.6, 0.0, 20.0, 3),       # non-axial, x main
		(0.0, 0.0, 1.0, 0.0, 2),        # z = 0
		(0.6, 0.8, 0.0, -5.0, 4),       # non-axial, y main
	]
	# node 0: x=0 -> front node 1, back node 2; node 1: y=10 -> leaf 1 / leaf 2; node 2: 0.8x+0.6y=20 -> leaf 3 / node 3
	# node 3: 0.6x+0.8y=-5 -> leaf 4 / leaf 5
	nodes = [
		(0, 1, 2, -64, -64, -64, 64, 64, 64, 0, 2),
		(1, -2, -3, 0, -64, -64, 64, 64, 64, 2, 1),
		(2, -4, 3, -64, -64, -64, 0, 64, 64, 0, 0),
		(4, -5, -6, -64, -64, -64, 0, 64, 64, 0, 0),
	]
	leafs = [(-2, -1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)]
	for i in range(5):
		leafs.append((-1, -1, -8 * i, -3, -1, 8 * i + 2, 5, 9, 0, 0, 0, 0, 0, 0))
	clips = [(0, 1, -2), (2, -1, 2), (4, -2, -1)]   # contents: -1 empty, -2 solid
	verts = [(0, 0, 0), (0, 32, 0), (0, 32, 32), (0, 0, 32), (16, 4, -8), (24, 4, -8), (24, 12, -8)]
	edges = [(0, 1), (1, 2), (2, 3), (3, 0), (4, 5), (5, 6), (6, 4)]
	surfedges = [0, 1, 2, 3, -6, -5, -4]   # face 0 walks edge 0; face 1 walks its loop backwards
	texinfo = [(0.5, 0.25, 0.0, 3.0, 0.0, 0.0, -1.0, 7.0, 0, 0), (1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0, 0)]
	faces = [(0, 0, 0, 4, 0, 0, 255, 255, 255, 0), (3, 1, 4, 3, 1, 0, 255, 255, 255, 96)]
	models = [(-64, -64, -64, 64, 64, 64, 0, 0, 0, 0, 0, 0, 0, 5, 0, 2), (8, 2, 0, 30, 6, 4, 19, 4, 2, 0, 0, 0, 0, 1, 1, 1)]
	ent = ('{\n"classname" "worldspawn"\n"skyname" "dod"\n"wad" "\\dod.wad"\n}\n'
		'{\n"classname" "info_player_allies"\n"origin" "100 -20 36"\n"angles" "0 30 0"\n}\n'
		'{\n"classname" "light_environment"\n"angles" "-60 135 0"\n"pitch" "-60"\n"_light" "255 240 200 300"\n}\n'
		'{\n"classname" "func_door"\n"model" "*1"\n"angle" "-1"\n}\n'
		'{\n"classname" "env_model"\n"origin" "-12.5 4 0"\n"angle" "90"\n"angles" "0 0 10"\n}\n').encode() + b"\0"
	lumps = [b""] * 15
	lumps[mb.LUMP_ENTITIES] = ent
	lumps[mb.LUMP_PLANES] = b"".join(mb.PLANE.pack(*p) for p in planes)
	lumps[mb.LUMP_TEXTURES] = b"\x00\x00\x00\x00"
	lumps[mb.LUMP_VERTEXES] = b"".join(mb.VERTEX.pack(*v) for v in verts)
	lumps[mb.LUMP_VISIBILITY] = b"\xff\x01\x02"
	lumps[mb.LUMP_NODES] = b"".join(mb.NODE.pack(*n) for n in nodes)
	lumps[mb.LUMP_TEXINFO] = b"".join(mb.TEXINFO.pack(*t) for t in texinfo)
	lumps[mb.LUMP_FACES] = b"".join(mb.FACE.pack(*f) for f in faces)
	lumps[mb.LUMP_LIGHTING] = bytes(range(200))
	lumps[mb.LUMP_CLIPNODES] = b"".join(mb.CLIPNODE.pack(*c) for c in clips)
	lumps[mb.LUMP_LEAFS] = b"".join(mb.LEAF.pack(*lf) for lf in leafs)
	lumps[mb.LUMP_MARKSURFACES] = struct.pack("<2H", 0, 1)
	lumps[mb.LUMP_EDGES] = b"".join(mb.EDGE.pack(*e) for e in edges)
	lumps[mb.LUMP_SURFEDGES] = b"".join(mb.SURFEDGE.pack(s) for s in surfedges)
	lumps[mb.LUMP_MODELS] = b"".join(mb.MODEL.pack(*m) for m in models)
	return mb.write_lumps(lumps)


class Map:
	def __init__(self, data):
		lumps = mb.read_lumps(data)
		self.lumps = lumps
		self.planes = mb._records(lumps[mb.LUMP_PLANES], mb.PLANE)
		self.nodes = mb._records(lumps[mb.LUMP_NODES], mb.NODE)
		self.clips = mb._records(lumps[mb.LUMP_CLIPNODES], mb.CLIPNODE)
		self.verts = mb._records(lumps[mb.LUMP_VERTEXES], mb.VERTEX)
		self.edges = mb._records(lumps[mb.LUMP_EDGES], mb.EDGE)
		self.surf = [s[0] for s in mb._records(lumps[mb.LUMP_SURFEDGES], mb.SURFEDGE)]
		self.faces = mb._records(lumps[mb.LUMP_FACES], mb.FACE)
		self.texinfo = mb._records(lumps[mb.LUMP_TEXINFO], mb.TEXINFO)
		self.models = mb._records(lumps[mb.LUMP_MODELS], mb.MODEL)

	def dist(self, planenum, p):
		pl = self.planes[planenum]
		if pl[4] < 3:   # the engine's fast path for an axial plane reads the coordinate itself
			return p[pl[4]] - pl[3]
		return pl[0] * p[0] + pl[1] * p[1] + pl[2] * p[2] - pl[3]

	def leaf(self, p):
		n = 0
		while n >= 0:
			node = self.nodes[n]
			n = node[1] if self.dist(node[0], p) >= 0 else node[2]
		return -1 - n

	def contents(self, p):
		n = 0
		while n >= 0:
			c = self.clips[n]
			n = c[1] if self.dist(c[0], p) >= 0 else c[2]
		return n

	def loop(self, f):
		face = self.faces[f]
		out = []
		for e in self.surf[face[2]:face[2] + face[3]]:
			out.append(self.verts[self.edges[e][0]] if e >= 0 else self.verts[self.edges[-e][1]])
		return out

	def facing(self, f):
		"""+1 when the loop's winding agrees with the face's plane normal and side, -1 when it does not."""
		pts = self.loop(f)
		n = [0.0, 0.0, 0.0]
		for i, a in enumerate(pts):
			b = pts[(i + 1) % len(pts)]
			n[0] += (a[1] - b[1]) * (a[2] + b[2])
			n[1] += (a[2] - b[2]) * (a[0] + b[0])
			n[2] += (a[0] - b[0]) * (a[1] + b[1])
		pl = self.planes[self.faces[f][0]]
		sign = -1 if self.faces[f][1] else 1
		d = sign * (n[0] * pl[0] + n[1] * pl[1] + n[2] * pl[2])
		return 1 if d > 0 else -1

	def st(self, f):
		t = self.texinfo[self.faces[f][4]]
		return [(round(v[0] * t[0] + v[1] * t[1] + v[2] * t[2] + t[3], 4),
			round(v[0] * t[4] + v[1] * t[5] + v[2] * t[6] + t[7], 4)) for v in self.loop(f)]


def flip(p, axes):
	p = list(p)
	for a in axes:
		p[a] = -p[a]
	return p


class MirrorBspTest(unittest.TestCase):
	def setUp(self):
		self.data = build_bsp()
		self.base = Map(self.data)

	def check(self, axis):
		axes = [{"x": 0, "y": 1}[a] for a in axis]
		mir = Map(mb.mirror_bsp(self.data, list(axis)))
		rng = random.Random(30)
		for _ in range(2000):
			p = [rng.uniform(-64, 64) for _ in range(3)]
			q = flip(p, axes)
			self.assertEqual(self.base.leaf(p), mir.leaf(q), (axis, p))
			self.assertEqual(self.base.contents(p), mir.contents(q), (axis, p))
		for pl in mir.planes:
			main = pl[4] if pl[4] < 3 else pl[4] - 3
			self.assertGreater(pl[main], 0.0, "plane not in qbsp's form")
		for f in range(len(self.base.faces)):
			self.assertEqual(self.base.facing(f), mir.facing(f), f"face {f} turned inside out")
			# the same texture / lightmap coordinates at the mirrored corners (in the reversed order)
			self.assertEqual(sorted(self.base.st(f)), sorted(mir.st(f)))
			self.assertEqual(sorted(tuple(flip(v, axes)) for v in self.base.loop(f)), sorted(tuple(v) for v in mir.loop(f)))
		for m0, m1 in zip(self.base.models, mir.models):
			for a in range(3):
				lo, hi = (-m0[3 + a], -m0[a]) if a in axes else (m0[a], m0[3 + a])
				self.assertEqual((m1[a], m1[3 + a]), (lo, hi))
		for lump in (mb.LUMP_LIGHTING, mb.LUMP_VISIBILITY, mb.LUMP_MARKSURFACES, mb.LUMP_TEXTURES):
			self.assertEqual(self.base.lumps[lump], mir.lumps[lump])
		return mir

	def test_mirror_x(self):
		mir = self.check("x")
		ent = mir.lumps[mb.LUMP_ENTITIES].decode()
		self.assertIn('"origin" "-100 -20 36"', ent)
		self.assertIn('"angles" "0 150 0"', ent)       # faced 30 degrees, now faces 150
		self.assertIn('"angles" "-60 45 0"', ent)      # the sun: pitch kept, yaw mirrored
		self.assertIn('"angle" "-1"', ent)             # up stays up
		self.assertIn('"origin" "12.5 4 0"', ent)
		self.assertIn('"angle" "90"', ent)             # north stays north across x
		self.assertIn('"angles" "0 180 -10"', ent)     # roll negated
		self.assertTrue(mir.lumps[mb.LUMP_ENTITIES].endswith(b"\0"))
		self.assertTrue(ent.startswith('{\n"_mirror" "x"\n"classname" "worldspawn"'))   # the sky is drawn mirrored too

	def test_mirror_y(self):
		mir = self.check("y")
		ent = mir.lumps[mb.LUMP_ENTITIES].decode()
		self.assertIn('"origin" "100 20 36"', ent)
		self.assertIn('"angles" "0 330 0"', ent)
		self.assertIn('"angle" "270"', ent)
		self.assertIn('"_mirror" "y"', ent)

	def test_half_turn(self):
		mir = self.check("xy")
		ent = mir.lumps[mb.LUMP_ENTITIES].decode()
		self.assertIn('"origin" "-100 20 36"', ent)
		self.assertIn('"angles" "0 210 0"', ent)
		self.assertIn('"angles" "0 180 10"', ent)      # no mirror: roll kept
		self.assertIn('"_mirror" "xy"', ent)
		# a half turn keeps every winding as it was
		self.assertEqual(self.base.surf, mir.surf)

	def test_twice_is_the_same_map(self):
		for axis in ("x", "y", "xy"):
			back = Map(mb.mirror_bsp(mb.mirror_bsp(self.data, list(axis)), list(axis)))
			for name in ("planes", "nodes", "clips", "verts", "faces", "texinfo", "models"):
				self.assertEqual(getattr(self.base, name), getattr(back, name), (axis, name))
			self.assertEqual(self.base.lumps[mb.LUMP_ENTITIES], back.lumps[mb.LUMP_ENTITIES])
			for f in range(len(self.base.faces)):
				self.assertEqual(self.base.loop(f), back.loop(f))

	def test_cli_names(self):
		import tempfile
		with tempfile.TemporaryDirectory() as tmp:
			src = Path(tmp) / "dod_test.bsp"
			src.write_bytes(self.data)
			self.assertEqual(mb.main([str(src), "--axis", "y"]), 0)
			self.assertTrue((Path(tmp) / "dod_test_my.bsp").is_file())


if __name__ == "__main__":
	unittest.main()
