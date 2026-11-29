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
