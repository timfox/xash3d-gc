"""The intro tram ride draws no placeholder weapon."""
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class IntroRideUnarmed(unittest.TestCase):
	def test_viewmodel_is_clipped_not_skipped(self):
		src = (ROOT / "ref/gx/r_gx_world.c").read_text()
		self.assertEqual(src.count("R_GXStudioClipIntro( viewmodel );"), 2)
		self.assertIn("viewmodel && CL_GCIntroRideUnarmed( )", src)
		end = src[src.index("void R_GXStudioEnd( void )"):]
		self.assertIn("r_gx_studio_clipped = false;", end[:900])


if __name__ == "__main__":
	unittest.main()
