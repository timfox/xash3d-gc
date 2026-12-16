"""A world with a display list opens its texture pack even with no heap left."""
import unittest
from pathlib import Path

SRC = (Path(__file__).resolve().parents[1] / "engine/common/mod_bmodel.c").read_text()


class WorldDLTextureTable(unittest.TestCase):
    def setUp(self):
        start = SRC.index("static void Mod_LoadTextures( model_t *mod, dbspmodel_t *bmod )\n{")
        self.body = SRC[start:SRC.index("Mod_LoadAllTextures( mod, bmod );", start)]

    def test_stub_is_skipped_for_display_list_worlds(self):
        self.assertIn("world_dl = bmod->isworld && Mod_GCWorldDLPackPresent( mod );", self.body)
        self.assertIn("!gc_capfaces_lean_surfaces && !world_dl )", self.body)

    def test_guard_runs_before_the_pack_is_opened(self):
        self.assertLess(self.body.index("!world_dl )"), self.body.index("Mod_GCWorldPackLoad("))


if __name__ == "__main__":
    unittest.main()
