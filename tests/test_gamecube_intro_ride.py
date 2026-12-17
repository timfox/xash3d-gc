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


def test_tram_reaching_the_exit_stop_changes_to_c0a0a():
	phys = (ROOT / "engine/server/sv_phys.c").read_text()
	assert 'return !Q_strcmp( node, "trainstop17" );' in phys
	src = (ROOT / "engine/server/sv_main.c").read_text()
	start = src.index("void SV_GCIntroRideFrame( void )\n{")
	body = src[start:src.index("\n}\n", start)]
	assert 'next = "c0a0b";' in body
	arm = body.index('GC_SetIntroChangelevelTarget( next, landmark, true )')
	assert arm < body.index('Cbuf_AddText( va( "changelevel2 %s %s')


def test_ride_continues_with_the_c0a0a_tram():
	phys = (ROOT / "engine/server/sv_phys.c").read_text()
	assert 'return !Q_stricmp( sv.name, "c0a0a" ) ? "*24" : "*12";' in phys
	assert 'return "trainstop17";' in phys
	src = (ROOT / "engine/server/sv_main.c").read_text()
	assert 'Q_stricmp( sv.name, "c0a0" ) && Q_stricmp( sv.name, "c0a0a" )' in src


def test_tram_reaching_the_end_of_c0a0a_changes_to_c0a0b():
	phys = (ROOT / "engine/server/sv_phys.c").read_text()
	assert 'return !Q_strcmp( node, "trainstop55" );' in phys
	assert 'return "*15";' in phys
	assert 'return "trainstop55";' in phys
	src = (ROOT / "engine/server/sv_main.c").read_text()
	assert 'landmark = "c0a0tob";' in src


def test_tram_reaching_the_end_of_c0a0b_changes_to_c0a0c():
	phys = (ROOT / "engine/server/sv_phys.c").read_text()
	assert 'return !Q_strcmp( node, "lower36" );' in phys
	assert 'return "*74";' in phys
	assert 'return "lower37";' in phys
	src = (ROOT / "engine/server/sv_main.c").read_text()
	assert 'Q_stricmp( sv.name, "c0a0c" ))\n\t\treturn;' in src
	assert 'next = "c0a0c";' in src
	assert 'landmark = "c0a0btoc";' in src


def test_later_level_changes_rename_the_armed_destination():
	src = (ROOT / "engine/server/sv_game.c").read_text()
	start = src.index("void SV_QueueChangeLevel( const char *level, const char *landname )\n{")
	body = src[start:src.index("\n}\n", start)]
	assert "GC_SetIntroChangelevelTarget( mapname, landname, false );" in body


def test_intro_tram_takes_the_elevator_at_upper1():
	src = (Path(__file__).resolve().parents[1] / "engine/server/sv_phys.c").read_text()
	start = src.index("static edict_t *SV_GCIntroLiftStart")
	body = src[start:src.index("\n}", start)]
	assert '"upper1"' in body and '"c0a0b"' in body
	assert "func_trackautochange" in body
	step = src[src.index("void SV_GCStepIntroTrain( void )\n{"):]
	assert "lifting = SV_GCIntroLiftStep( train );" in step
	assert "SV_GCIntroLiftStart( train, node_name" in step
