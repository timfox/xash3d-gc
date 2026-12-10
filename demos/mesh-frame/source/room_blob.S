/* 32-byte aligned copies of the room and light blobs.
 * GX reads these in place, so the base has to be aligned; bin2o does not
 * guarantee that. Paths are relative to the build directory. */
	.section .rodata
	.balign 32
	.global room_bin
	.global room_bin_end
room_bin:
	.incbin "../data/room.bin"
room_bin_end:

	.balign 32
	.global lights_bin
	.global lights_bin_end
lights_bin:
	.incbin "../data/lights.bin"
lights_bin_end:

	.balign 32
	.global surface_bin
	.global surface_bin_end
surface_bin:
	.incbin "../data/surface.bin"
surface_bin_end:

	.balign 32
	.global shadow_bin
	.global shadow_bin_end
shadow_bin:
	.incbin "../data/shadow.bin"
shadow_bin_end:

	.balign 32
	.global marimba_mesh_bin
	.global marimba_mesh_end
marimba_mesh_bin:
	.incbin "../data/marimba_mesh.bin"
marimba_mesh_end:

	.balign 32
	.global chrome_bin
chrome_bin:
	.incbin "../data/chrome.bin"

	.balign 32
	.global front_pool_bin
front_pool_bin:
	.incbin "../data/front_pool.bin"

	.balign 32
	.global ball_env_bin, ball_env_end
ball_env_bin:
	.incbin "../data/ball_env.bin"
ball_env_end:
