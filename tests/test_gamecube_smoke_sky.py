"""Single-map discs bake their skybox from gfx/env like the retail disc."""
import importlib.util
import struct
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]


def _disc_builder():
	sys.path.insert(0, str(ROOT / "scripts"))
	spec = importlib.util.spec_from_file_location("gc_disc_sky", ROOT / "scripts/build-gamecube-disc.py")
	mod = importlib.util.module_from_spec(spec)
	sys.modules[spec.name] = mod
	spec.loader.exec_module(mod)
	return mod


def test_sky_faces_are_baked_from_env_images(tmp_path):
	Image = pytest.importorskip("PIL.Image")
	pytest.importorskip("numpy")
	mod = _disc_builder()
	source, output = tmp_path / "source", tmp_path / "output"
	(source / "gfx/env").mkdir(parents=True)
	for suffix in mod.GC_SKY_SUFFIXES:
		Image.new("RGB", (16, 16), (96, 148, 188)).save(source / f"gfx/env/desert{suffix}.tga")
	overlays = mod.build_sky_cmpr_overlays(source, output, {"desert"})
	assert len(overlays) == 6
	for suffix in mod.GC_SKY_SUFFIXES:
		assert (output / f"media/sky_desert{suffix}.cmp").stat().st_size == 128 * 128 // 2


def test_smoke_staging_bakes_missing_skies():
	text = (ROOT / "scripts/build-gamecube-disc.py").read_text()
	assert "build_sky_cmpr_overlays(source, output, unbaked)" in text
