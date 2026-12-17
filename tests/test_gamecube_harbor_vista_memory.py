"""The harbor horizon mesh belongs to one DoD map and must not cost other titles static memory."""
from pathlib import Path

SRC = (Path(__file__).resolve().parents[1] / "ref/gx/r_gx_world.c").read_text()


def test_vista_buffers_are_not_static_arrays():
	assert "ph_vista_vertices[PH_VISTA_MAX_TRIANGLES" not in SRC
	assert "ph_vista_fallback[" not in SRC


def test_vista_vertices_are_allocated_on_load_and_freed_on_reset():
	assert "ph_vista_vertices = (ph_vista_vertex_t *)memalign( 32, vertex_bytes )" in SRC
	assert "free( ph_vista_vertices );" in SRC


def test_raid_sprite_pool_is_not_a_static_array():
	src = (Path(__file__).resolve().parents[1] / "engine/client/cl_frame.c").read_text()
	assert "static cl_entity_t pool[28]" not in src
	assert "calloc( RAID_POOL, sizeof( *pool ))" in src
