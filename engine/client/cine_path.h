/*
cine_path.h - keyframed camera paths for cinematic capture

A camera path is a list of keys, each a time in seconds, an eye position,
view angles (pitch yaw roll, degrees) and a horizontal field of view. The
camera between two keys follows the mode of the earlier key:

	smooth	cubic Hermite through the neighbouring keys (Catmull-Rom with
		the real key spacing), so a dolly bends through its keys
		without stopping. The first and last key of a run of smooth
		keys have zero tangents: the camera eases in and out.
	linear	straight line, constant speed
	hold	stays on this key until the next one, which is a cut

Angles are unwrapped key to key before interpolating, so a yaw going from
350 to 10 turns 20 degrees, not 340.

Text form (.cam), one statement per line, '#' starts a comment:

	cam 1
	key <t> <x> <y> <z> <pitch> <yaw> <roll> <fov> [smooth|linear|hold] [focus=<u>] [blur=<px>] [haze=<start>,<end>[,<r>,<g>,<b>]|haze=off]

Lens (optional, per key, inherited from the previous key when left out):
	focus	distance in world units that is sharp; 0 = autofocus on the
		middle of the frame. A pull between two keys eases in dioptres
		(1/distance), the way a focus puller turns the ring.
	blur	circle of confusion, in 640-wide pixels, of something at
		infinity; 0 = no depth of field. A long lens wants more.

Haze (optional, per key, inherited like the lens): distance fog from start to
end units in colour r g b (0..255, default 150 156 160), as r_haze takes it;
haze=off clears it. Between two hazy keys that are not "hold" it eases from
one to the other, so fog can roll in or lift during a shot.

Pure C with no engine headers, so the host tests can build it alone.
*/
#ifndef CINE_PATH_H
#define CINE_PATH_H

#include <stddef.h>

#define CINE_MAX_KEYS	64

typedef enum
{
	CINE_SMOOTH = 0,
	CINE_LINEAR,
	CINE_HOLD
} cine_mode_t;

typedef struct
{
	float	t;
	float	o[3];
	float	a[3];	// pitch yaw roll, unwrapped against the previous key at parse time
	float	fov;
	int	mode;
	float	focus;	// units; 0 = autofocus
	float	blur;	// px at infinity; 0 = no depth of field
	int	haze_set;	// 1: this key or an earlier one named haze= (on or off)
	int	haze_on;
	float	haze[5];	// start end r g b
} cine_key_t;

typedef struct
{
	cine_key_t	keys[CINE_MAX_KEYS];
	int		count;
} cine_path_t;

// Parses a .cam text. Returns 1 on success; on failure returns 0 and writes a
// one-line reason (with the line number) into err.
int Cine_ParsePath( cine_path_t *path, const char *text, char *err, size_t errlen );

// Time of the last key, the length of the shot.
float Cine_Duration( const cine_path_t *path );

// Camera at time t (clamped to the path). Returns 0 for an empty path.
int Cine_Sample( const cine_path_t *path, float t, float o[3], float a[3], float *fov );

// Lens at time t: focus distance (0 = autofocus) and blur at infinity
// (0 = none). A segment that is not "hold" pulls focus in dioptres with an
// ease in and out; an autofocus key on either side holds the earlier key's.
int Cine_SampleLens( const cine_path_t *path, float t, float *focus, float *blur );

// Haze at time t into start end r g b. Returns 1 when on, 0 when off or
// when no key names haze.
int Cine_SampleHaze( const cine_path_t *path, float t, float haze[5] );

// One "key ..." line for the given camera, the format Cine_ParsePath reads.
int Cine_FormatKey( char *buf, size_t len, float t, const float o[3], const float a[3], float fov, int mode );

// The frame stamp: a frame number drawn as CINE_STAMP_BITS black or white
// cells, so the assembler can drop frames an emulator dumped twice. Bit i of
// the returned word is cell i; cells 0 and CINE_STAMP_BITS-1 are always
// white and black so a reader can tell a stamp from picture.
#define CINE_STAMP_BITS	20
unsigned int Cine_StampWord( unsigned int frame );
// Inverse of Cine_StampWord. Returns -1 when the guard cells or parity are wrong.
int Cine_StampFrame( unsigned int word );

#endif // CINE_PATH_H
