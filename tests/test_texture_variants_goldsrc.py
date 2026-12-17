"""scripts/texture_variants_goldsrc.py: maps/<map>.tvr make lines extend a world texture pack, swap lines parse."""
import importlib.util
import struct
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("texture_variants_goldsrc", ROOT / "scripts/texture_variants_goldsrc.py")
tv = importlib.util.module_from_spec(spec)
sys.modules["texture_variants_goldsrc"] = tv
spec.loader.exec_module(tv)


def miptex(name: str, w: int, h: int, colour: tuple) -> bytes:
	"""A WAD3/BSP miptex of one colour (index 1), its palette with that colour at 1."""
	head = struct.pack("<16sIIIIII", name.encode(), w, h, 40, 40 + w * h, 40 + w * h * 5 // 4, 40 + w * h * 21 // 16)
	pixels = bytes([1]) * (w * h + w * h // 4 + w * h // 16 + w * h // 64)
	palette = bytearray(768)
	palette[3:6] = bytes(colour)
	return head + pixels + struct.pack("<H", 256) + bytes(palette)


def fake_encode(w, h, pixels, palette, alpha, texgamma):
	# the first palette colour used, so a test can read back the recolour
	idx = pixels[0]
	return w, h, 1, bytes(palette[3 * idx:3 * idx + 3]) + bytes(29)


TVR = """// dod_test variants
variant market
make roof~r from roof hue 120 bright 0.5   // a recoloured roof
make brick~k from kalt:brick
swap roof roof~r box -100 -100 -100 100 100 100
swap wall brick~k
variant ruined
swap wall rubble
"""


class TextureVariantsTest(unittest.TestCase):
	def setUp(self):
		self.mips = {"roof": (miptex("roof", 16, 16, (200, 40, 40)), 0)}
		self.wads = {"dod_kalt": {"brick": (miptex("brick", 32, 16, (90, 90, 90)), 0)}}
		self.pack = tv.write_pack([(b"roof", 16, 16, 2, 0, 7, 0)], bytes(64))

	def test_parse(self):
		variants, makes = tv.parse_tvr(TVR)
		self.assertEqual(list(variants), ["market", "ruined"])
		self.assertEqual(len(variants["market"]), 2)
		self.assertEqual([m.name for m in makes], ["roof~r", "brick~k"])
		self.assertEqual(makes[1].wad, "kalt")
		for bad in ("swap a b", "variant v\nswap a b box 1 2 3", "variant v\nmake x from", "variant v\nmake x from y tint 3",
				"variant v\nswap averyveryverylongname b", "colour a b"):
			with self.assertRaises(ValueError, msg=bad):
				tv.parse_tvr(bad)

	def test_extend(self):
		out = tv.extend_pack(self.pack, TVR, self.mips, self.wads, encode=fake_encode, read_miptex=self.read, log=lambda *_: None)
		entries, blob = tv.read_pack(out)
		names = [e[0].split(b"\0")[0].decode() for e in entries]
		self.assertEqual(names, ["roof", "roof~r", "brick~k"])
		self.assertEqual(blob[:64], bytes(64))   # the map's own texture is untouched
		r = entries[1]
		self.assertEqual(r[6] % 32, 0)
		# hue +120 turns red to green, at half brightness
		rgb = blob[r[6]:r[6] + 3]
		self.assertLess(rgb[0], 40)
		self.assertGreater(rgb[1], 80)
		self.assertLess(rgb[1], 110)
		self.assertEqual(blob[entries[2][6]:entries[2][6] + 3], bytes((90, 90, 90)))
		# building again over the built pack replaces the made textures, it does not add them twice
		again = tv.extend_pack(out, TVR, self.mips, self.wads, encode=fake_encode, read_miptex=self.read, log=lambda *_: None)
		self.assertEqual(tv.read_pack(again)[0], entries)

	def test_missing_source(self):
		with self.assertRaises(ValueError):
			tv.extend_pack(self.pack, "variant v\nmake x from nothere\n", self.mips, self.wads, encode=fake_encode,
				read_miptex=self.read, log=lambda *_: None)

	def test_real_encoder(self):
		try:
			import numpy  # noqa: F401
			from PIL import Image  # noqa: F401
		except ImportError:
			self.skipTest("numpy / Pillow")
		out = tv.extend_pack(self.pack, TVR, self.mips, self.wads, log=lambda *_: None)
		entries, blob = tv.read_pack(out)
		self.assertEqual(entries[2][1:3], (32, 16))
		self.assertGreater(entries[2][3], 1)   # a mip chain

	def test_picture(self):
		try:
			from PIL import Image
		except ImportError:
			self.skipTest("Pillow")
		import tempfile
		with tempfile.TemporaryDirectory() as tmp:
			Image.new("RGB", (300, 200), (30, 160, 60)).save(Path(tmp) / "roof_flux.png")
			text = "variant v\nmake roof~f from image:roof_flux.png size 64\nswap roof roof~f\n"
			self.assertEqual(tv.parse_tvr(text)[1][0].wad, "image")
			out = tv.extend_pack(self.pack, text, self.mips, self.wads, encode=fake_encode, read_miptex=self.read,
				log=lambda *_: None, base=Path(tmp))
			entries, blob = tv.read_pack(out)
			self.assertEqual(entries[1][1:3], (64, 64))
			self.assertEqual(blob[entries[1][6]:entries[1][6] + 3], bytes((30, 160, 60)))
			with self.assertRaises(ValueError):
				tv.parse_tvr("variant v\nmake a from image:x.png size 100\n")

	@staticmethod
	def read(data, offset):
		return tv._disc_module().wt_read_miptex(data, offset)


if __name__ == "__main__":
	unittest.main()
