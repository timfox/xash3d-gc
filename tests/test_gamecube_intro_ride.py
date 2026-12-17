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
	assert 'Q_stricmp( sv.name, "c0a0c" )' in src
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
	assert '"lower88"' in body and '"lower89"' in body and '"c0a0d"' in body


def test_tram_reaching_the_end_of_c0a0c_changes_to_c0a0d():
	phys = (ROOT / "engine/server/sv_phys.c").read_text()
	assert 'return !Q_strcmp( node, "lower76" );' in phys
	assert 'return "*10";' in phys
	assert 'return "lower76";' in phys
	src = (ROOT / "engine/server/sv_main.c").read_text()
	assert 'Q_stricmp( sv.name, "c0a0d" )' in src
	assert 'next = "c0a0d";' in src
	assert 'landmark = "c0a0ctod";' in src


def test_tram_reaching_the_end_of_c0a0d_changes_to_c0a0e():
	phys = (ROOT / "engine/server/sv_phys.c").read_text()
	assert 'return !Q_strcmp( node, "lower110" );' in phys
	assert 'return "*1";' in phys
	src = (ROOT / "engine/server/sv_main.c").read_text()
	assert 'Q_stricmp( sv.name, "c0a0e" ))\n\t\treturn;' in src
	assert 'next = "c0a0e";' in src
	assert 'landmark = "c0a0dtoe";' in src


def test_world_texture_pack_can_open_while_the_bsp_holds_the_static_slot():
	src = (ROOT / "filesystem/sys.c").read_text()
	body = src[src.index("file_t *FS_OpenHandle( searchpath_t"):]
	body = body[:body.index("if( !file )\n\t\treturn NULL;")]
	assert '"media/wt_"' in body
	assert "FILE_GC_INTRO_STATIC" in body


def test_worlddl_bake_folds_switched_on_light_styles():
    import importlib.util
    import sys
    import types
    from pathlib import Path

    scripts = Path(__file__).resolve().parents[1] / "scripts"
    sys.path.insert(0, str(scripts))
    spec = importlib.util.spec_from_file_location("bake_wd_fold", scripts / "bake_worlddl_goldsrc.py")
    baker = importlib.util.module_from_spec(spec)
    sys.modules["bake_wd_fold"] = baker
    spec.loader.exec_module(baker)

    # one 16x16 face: 2x2 luxels, 12 bytes per style
    ti = ((1.0, 0.0, 0.0, 0.0), (0.0, 1.0, 0.0, 0.0), 0, 0)
    pts = [(0, 0, 0), (16, 0, 0), (16, 16, 0), (0, 16, 0)]
    lighting = bytes([10] * 12 + [40] * 12 + [99] * 12)
    face = (0, 0, 0, 4, 0, bytes((0, 36, 34, 255)), 0)
    bsp = types.SimpleNamespace(lighting=lighting, faces=[face, face], texinfos=[ti],
                                face_pts=lambda f: pts)
    assert baker.fold_light_styles(bsp, baker.RIDE_LIT_STYLES["c0a0c"]) == 1
    # style 36 is added once, style 34 stays off, the style blocks are untouched
    assert bsp.lighting == bytes([50] * 12) + lighting[12:]
    assert "c0a0" not in baker.RIDE_LIT_STYLES


def test_tram_draw_leaves_out_station_faces():
	vid = (ROOT / "engine/platform/gamecube/vid_gamecube.c").read_text()
	getter = vid.split("int GC_GetTramFaceVerts( int index, float out[][3], int maxverts )", 1)[1]
	getter = getter.split("\n}\n", 1)[0]
	assert "src->flags & GC_TRAM_FACE_WORLD" in getter


def test_parked_tram_is_drawn_turned_with_its_entity():
	vid = (ROOT / "engine/platform/gamecube/vid_gamecube.c").read_text()
	gx = (ROOT / "ref/gx/r_gx_world.c").read_text()
	assert "turn[YAW] = ent->v.angles[YAW] - 180.0f;" in vid
	assert "R_GXDrawTramBaked( ent->v.origin, turn )" in vid
	assert "lx * turn_cos - ly * turn_sin" in gx
	assert "lx * turn_sin + ly * turn_cos" in gx


def test_riding_tram_is_drawn_turned_on_the_fifth_map():
	vid = (ROOT / "engine/platform/gamecube/vid_gamecube.c").read_text()
	draw = vid.split("int GC_GXDrawIntroTrain( void )", 1)[1].split("\n}\n", 1)[0]
	turned = draw.split("turn[YAW] = ent->v.angles[YAW] - 180.0f;", 1)[0].rsplit("if(", 1)[1]
	assert '"c0a0d"' in turned
	assert '"c0a0e"' in turned


def test_tram_baked_from_raw_faces_keeps_its_texture_names():
	vid = (ROOT / "engine/platform/gamecube/vid_gamecube.c").read_text()
	raw = vid.split("void GC_CaptureIntroTrainFromRaw( model_t *wmodel, const dface_t *faces, int numfaces )\n{", 1)[1].split("\n}\n", 1)[0]
	assert raw.count("GC_TramStoreTexName( wmodel, df, &trial );") == 2
	get = vid.split("int GC_GetTramFaceTexnum( int index )", 1)[1].split("\n}\n", 1)[0]
	assert "GC_WorldTexnumByHash( gc_tram_tex_hash[named - 1] )" in get
