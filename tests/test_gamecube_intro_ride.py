"""Lean New Game must keep stepping the intro tram after its one server frame."""

from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def test_host_steps_the_tram_after_the_bootstrap_server_frame():
	src = (ROOT / "engine/common/host.c").read_text()
	start = src.index("if( !gc_direct_map_server_tick )")
	block = src[start:src.index("else if( !( Sys_CheckParm( \"-gcmenuplaystart\" )", start)]
	assert "SV_GCIntroRideFrame();" in block


def test_ride_frame_only_moves_the_valve_c0a0_tram():
	src = (ROOT / "engine/server/sv_main.c").read_text()
	start = src.index("void SV_GCIntroRideFrame( void )\n{")
	body = src[start:src.index("\n}\n", start)]
	assert 'Q_stricmp( GI->gamefolder, "valve" )' in body
	assert 'Q_stricmp( sv.name, "c0a0" )' in body
	assert "SV_GCStepIntroTrain();" in body
	assert "SV_Physics" not in body
	assert "Host_ServerFrame" not in body
