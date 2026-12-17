"""The world-data canary must not compare a new map against the old one."""
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class WorldCanary(unittest.TestCase):
    def test_forget_clears_the_armed_model(self):
        src = (ROOT / "engine/common/mod_bmodel.c").read_text()
        body = re.search(r"void Mod_GCWorldCanaryForget\( void \)\n\{(.*?)\n\}", src, re.S)
        self.assertIsNotNone(body)
        self.assertIn("gc_world_canary_mod = NULL;", body.group(1))

    def test_every_new_world_load_forgets_first(self):
        src = (ROOT / "engine/common/model.c").read_text()
        fn = src[src.index("model_t *Mod_LoadWorld( const char *name, qboolean preload )"):]
        fn = fn[: fn.index("\n}")]
        forget = fn.index("Mod_GCWorldCanaryForget();")
        self.assertLess(fn.index("return mod_known;"), forget)
        self.assertLess(forget, fn.index("Mod_LoadModel( pworld"))


if __name__ == "__main__":
    unittest.main()
