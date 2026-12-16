"""New Game needs heap left over after the map load, for audio streams and file handles."""
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def test_reserve_is_taken_before_boot_allocations_and_released_with_a_running_server():
	src = (ROOT / "engine/common/host.c").read_text()
	take = src.index("GC_GameHeapReserveTake();")
	assert src.index('GC_MemSample( "pre-Con_Init" );') < take < src.index('GC_MemSample( "post-Con_Init" );')
	release = src.index("GC_GameHeapReserveRelease();")
	assert "SV_Active( )" in src[release - 160:release]


def test_music_and_movie_share_one_sample_ring():
	src = (ROOT / "engine/client/sound/s_main.c").read_text()
	assert "s_gc_bg_raw_store" not in src and "s_gc_movie_raw_store" not in src
	assert src.count("static byte s_gc_stream_raw_store[") == 1
	assert "reserved_free = false" in src
