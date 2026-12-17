import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class SmokeTexturePacks(unittest.TestCase):
	def test_every_staged_level_change_map_gets_a_texture_pack(self):
		src = (ROOT / "scripts/build-gamecube-disc.py").read_text()
		start = src.index("pack_stems = {Path(smoke_map).stem.lower()}")
		block = src[start:src.index("build_world_texture_packs(", start)]
		for hop in ("changelevel", "changelevel2", "changelevel3"):
			self.assertRegex(block, rf"pack_stems\.add\(Path\({hop}\)\.stem\.lower\(\)\)")


if __name__ == "__main__":
	unittest.main()
