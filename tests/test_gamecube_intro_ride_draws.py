"""The intro ride adds -gcchangelevel itself; probe-only draw skips must ignore it."""
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def test_low_heap_probe_skip_does_not_apply_to_the_ride():
	src = (ROOT / "engine/platform/gamecube/vid_gamecube.c").read_text()
	body = src[src.index("qboolean GC_AllowFlipperCapFaces( void )"):]
	body = body[:body.index("\n}")]
	cond = body[body.index('Sys_CheckParm( "-gcchangelevel" )'):]
	assert "!GC_IntroRideChangelevel()" in cond[:cond.index("return false")]


def test_brush_mover_probe_skip_does_not_apply_to_the_ride():
	src = (ROOT / "ref/gx/r_main.c").read_text()
	start = src.index('cap_drawn <= 0 && gEngfuncs.Sys_CheckParm( "-gcchangelevel" )')
	assert "!GC_IntroRideChangelevel()" in src[start:start + 200]


def test_the_flag_is_reported_only_after_the_ride_armed_it():
	src = (ROOT / "engine/platform/gamecube/sys_gamecube.c").read_text()
	body = src[src.index("qboolean GC_IntroRideChangelevel( void )"):]
	assert "return gc_intro_cl_map[0] != '\\0';" in body[:body.index("\n}")]
