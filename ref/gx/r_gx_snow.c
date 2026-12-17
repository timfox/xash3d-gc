/*
r_gx_snow.c - GameCube-era snow cover laid over any map (winter variants)

Snow settles where it would fall: on the tops of the world, props and brush
entities that the sky can see, and fades a short way down their sides. It is
done the way a 2002 game would have done it on Flipper, with no new data in
the map packs and no per-vertex work:

 * At map load (lazily, the first frame r_snow is on) a top-down "snow line"
   heightmap is built from the world's hull 0: for each column the walk goes
   down from above the map, through the sky brushes and the open air under
   them, to the first thing a falling flake would land on. A column whose air
   is not under the sky (inside a building, a tunnel) is marked covered, so
   floors there stay bare. The map is one IA8 texture (256x256 = 128 KiB,
   or 128x128 when memory is short), its 8 bits spread over the height range
   the tops actually use: alpha is the snow line, intensity the ground line
   (lowest of the 3x3 around, plus a band) that takes the street up to a
   wall's foot.

 * The TEV compares each pixel's own height with that column's snow line:
   two planar texgens from the vertex position (x,y into the heightmap, z
   into a 256-texel ramp) and a subtract. A pixel at the snow line is white;
   one below it fades out over r_snow_fade units, so a crate, a wall or a
   sandbag has a white cap that runs a little way down its sides, and a
   floor under a roof gets none. A third planar texgen (x,y skewed by z, the
   cheap stand-in for triplanar) reads a grain texture that breaks up the
   edge and keeps side faces from streaking.

 * The snow is lit by the same light as the surface under it (lightmap page
   on the world, vertex light on CPU studios, the light grid on DL props and
   brush entities) and then lerped over the lit colour, before fog.

Props and brush entities are not in the heightmap (it is built from the
world hull only). Their snow line is the higher of the column's and their own
bounding-box top, so an outdoor crate gets a cap and the same crate under a
roof gets none. Players, film soldiers (any Biped skeleton) and attachments never get
snow.

Cvars: r_snow <0..1> amount (0 = off), r_snow_fade <units>, r_snow_color
"r g b", r_snow_res 128|256, r_snow_props 0|1, r_snow_debug 1 (log once).
*/

#include "r_local.h"

#if XASH_GAMECUBE

#include <gccore.h>
#include <ogc/gx.h>
#include <ogc/lwp_watchdog.h>
#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <malloc.h>

extern size_t GC_MemHeapFreeBytes( void );

extern void *Mod_GCWorldArraySpillTryAlloc( size_t bytes, const char *what );
extern size_t Mod_GCWorldArraySpillFreeLasting( void );
extern qboolean Mod_GCWorldArraySpillHolds( const void *ptr, size_t bytes );
extern unsigned Mod_GCWorldArraySpillGeneration( void );
qboolean R_GXCaptureMode( void );

/* The snow line map goes in the world-array spill when it has room (the
 * world DL has already taken its tables and cache by the first snowy frame),
 * leaving SNOW_SPILL_KEEP there for temp ents and the anim ring. Else the
 * heap, leaving SNOW_HEAP_KEEP for the rest of the run (cast files,
 * filesystem pools): a dod_kalt capture had only 82 KiB of heap there, and a
 * 64 KiB map on the heap killed one 783 frames in. */
#define SNOW_SPILL_KEEP ( 64u * 1024u )
#define SNOW_HEAP_KEEP ( 48u * 1024u )

/* A rise between neighbouring snow line columns at least this tall is a
 * wall (dilated over), less is a slope or a step (left to the filter). */
#define SNOW_WALL_JUMP 56.0f
#include "r_gx_snow.h"

CVAR_DEFINE_AUTO( r_snow, "0", 0, "snow cover on the tops of everything the sky sees: 0 off, up to 1 full; 2 adds the map's snowpack model maps/<map>_snow.mdl" );
CVAR_DEFINE_AUTO( r_snow_fade, "24", FCVAR_ARCHIVE, "how far (units) the snow fades down the sides below the top" );
CVAR_DEFINE_AUTO( r_snow_color, "232 238 248", FCVAR_ARCHIVE, "snow colour r g b (lit by the surface's own light)" );
CVAR_DEFINE_AUTO( r_snow_res, "256", FCVAR_ARCHIVE, "snow line map resolution: 128 or 256 texels across the map" );
CVAR_DEFINE_AUTO( r_snow_props, "1", FCVAR_ARCHIVE, "snow on studio props and brush entities too" );
CVAR_DEFINE_AUTO( r_snow_shade, "0.25", FCVAR_ARCHIVE, "lift the snow in shade toward the light: 0 off, 0.125, 0.25, 0.375 or 0.5 (shaded streets read as grey slush)" );
CVAR_DEFINE_AUTO( r_snow_peak, "1", FCVAR_ARCHIVE, "brightest the lit snow gets: 1, 0.875 or 0.75 (headroom for r_snowglint)" );
CVAR_DEFINE_AUTO( r_snow_prop_normals, "1", 0, "up-facing faces of prop-pack props (a tank's deck) snow at any height; 1 = faces within ~25 degrees of up, or the lowest up-component 0.55-0.95" );
CVAR_DEFINE_AUTO( r_snow_debug, "0", 0, "1: log the snow line build and per-entity decisions" );
CVAR_DEFINE_AUTO( r_snowfall, "0", 0, "falling snow where the sky is overhead: flakes around the camera (0 off, up to 768); needs r_snow" );
CVAR_DEFINE_AUTO( r_snowfall_wind, "10 4", FCVAR_ARCHIVE, "falling snow drift x y, units a second" );
CVAR_DEFINE_AUTO( r_snowglint, "0", 0, "sparkles on the snow that catch the light as the view moves: most drawn a frame (0 off, up to 256); needs r_snow" );
CVAR_DEFINE_AUTO( r_snowglint_sun, "0.4 0.3 0.87", FCVAR_ARCHIVE, "direction the glints' light comes from, x y z" );

#define SNOW_TEXMAP_H		GX_TEXMAP5
#define SNOW_TEXMAP_Z		GX_TEXMAP6
#define SNOW_TEXMAP_N		GX_TEXMAP7
#define SNOW_TEXMTX_H		GX_TEXMTX3
#define SNOW_TEXMTX_Z		GX_TEXMTX5
#define SNOW_TEXMTX_N		GX_TEXMTX9
#define SNOW_NOISE		64
#define SNOW_NOISE_SCALE	192.0f	/* units a grain tile covers */
#define SNOW_COVERED		255	/* column with no sky above its air */
#define SNOW_MAX_STAGES		16
#define SNOW_MAX_GENS		8

/* Taken from the heap the first time snow is turned on: nothing in BSS. */
static u8 *snow_ramp;		/* 256x4 I8 */
static u8 *snow_noise;		/* SNOW_NOISE^2 I8 */
static u8 *snow_h;		/* heightmap, I8 tiled, snow_n x snow_n */
static qboolean snow_h_spill;	/* snow_h is in the world-array spill (dies with the map) */
static unsigned snow_h_gen;	/* spill generation it was taken in */
static int snow_n;
static GXTexObj snow_h_obj, snow_z_obj, snow_n_obj;
static qboolean snow_static_ready;

static int snow_state;		/* 0 not built, 1 ready, -1 failed for this map */
static const model_t *snow_world;
static char snow_map[64];
static int snow_built_res;
static float snow_x0, snow_y0, snow_cell;	/* column (i,j) centre = x0 + ( i + 0.5 ) * cell */
static float snow_z0, snow_zr;		/* tops quantised over [z0, z0 + zr] */

/* Per-draw state */
static qboolean snow_nrm_now;		/* this draw's vertices carry normals: up-facing faces snow too */
static float snow_fade_now = -1.0f;	/* fade for this draw, <= 0 = r_snow_fade */
static GXColor snow_k3;			/* r margin, g entity top, b amount, a entity top - margin */

/* ------------------------------------------------------------------ */
/* Textures                                                           */
/* ------------------------------------------------------------------ */

static inline u32 SnowI8Offset( int x, int y, int w )
{
	/* I8: 8x4 texel tiles, 32 bytes each, row-major tiles. */
	return (u32)((( y >> 2 ) * ( w >> 3 ) + ( x >> 3 )) * 32 + (( y & 3 ) << 3 ) + ( x & 7 ));
}

/* IA8: 4x4 texel tiles, 32 bytes each; a texel is two bytes, alpha then
 * intensity. Returns the alpha byte (the roof line), +1 is the ground line. */
static inline u32 SnowIA8Offset( int x, int y, int w )
{
	return (u32)((( y >> 2 ) * ( w >> 2 ) + ( x >> 2 )) * 32 + ((( y & 3 ) << 2 ) + ( x & 3 )) * 2 );
}

static u32 SnowHash( u32 x, u32 y )
{
	u32 h = x * 374761393u + y * 668265263u;

	h = ( h ^ ( h >> 13 )) * 1274126177u;
	return h ^ ( h >> 16 );
}

static float SnowValueNoise( int x, int y, int period, int cell )
{
	const int cx = x / cell, cy = y / cell;
	const float fx = (float)( x % cell ) / (float)cell, fy = (float)( y % cell ) / (float)cell;
	const int n = period / cell;
	const float sx = fx * fx * ( 3.0f - 2.0f * fx ), sy = fy * fy * ( 3.0f - 2.0f * fy );
	float a, b, c, d;

	a = ( SnowHash( cx % n, cy % n ) & 0xffff ) / 65535.0f;
	b = ( SnowHash(( cx + 1 ) % n, cy % n ) & 0xffff ) / 65535.0f;
	c = ( SnowHash( cx % n, ( cy + 1 ) % n ) & 0xffff ) / 65535.0f;
	d = ( SnowHash(( cx + 1 ) % n, ( cy + 1 ) % n ) & 0xffff ) / 65535.0f;
	return ( a + ( b - a ) * sx ) + (( c + ( d - c ) * sx ) - ( a + ( b - a ) * sx )) * sy;
}

static qboolean R_GXSnowStaticInit( void )
{
	int x, y;

	if( snow_static_ready )
		return true;
	if( !snow_ramp )
		snow_ramp = memalign( 32, 256 * 4 );
	if( !snow_noise )
		snow_noise = memalign( 32, SNOW_NOISE * SNOW_NOISE );
	if( !snow_ramp || !snow_noise )
		return false;
	/* Height ramp: texel x holds x, so the filtered read at s = ( v + 0.5 ) / 256 is v. */
	for( y = 0; y < 4; y++ )
		for( x = 0; x < 256; x++ )
			snow_ramp[SnowI8Offset( x, y, 256 )] = (u8)x;
	/* Grain: two octaves of tiling value noise, mostly high (full cover on
	 * tops), with soft lows that thin the snow at the fade edge. */
	for( y = 0; y < SNOW_NOISE; y++ )
		for( x = 0; x < SNOW_NOISE; x++ )
		{
			float v = 0.65f * SnowValueNoise( x, y, SNOW_NOISE, 16 ) + 0.35f * SnowValueNoise( x, y, SNOW_NOISE, 4 );
			int b = (int)(( 0.42f + 0.58f * v ) * 255.0f );

			snow_noise[SnowI8Offset( x, y, SNOW_NOISE )] = (u8)bound( 0, b, 255 );
		}
	DCFlushRange( snow_ramp, 256 * 4 );
	DCFlushRange( snow_noise, SNOW_NOISE * SNOW_NOISE );
	GX_InitTexObj( &snow_z_obj, snow_ramp, 256, 4, GX_TF_I8, GX_CLAMP, GX_CLAMP, GX_FALSE );
	GX_InitTexObjFilterMode( &snow_z_obj, GX_LINEAR, GX_LINEAR );
	GX_InitTexObj( &snow_n_obj, snow_noise, SNOW_NOISE, SNOW_NOISE, GX_TF_I8, GX_REPEAT, GX_REPEAT, GX_FALSE );
	GX_InitTexObjFilterMode( &snow_n_obj, GX_LINEAR, GX_LINEAR );
	snow_static_ready = true;
	return true;
}

/* ------------------------------------------------------------------ */
/* Snow line: walk a vertical ray down hull 0                         */
/* ------------------------------------------------------------------ */

typedef struct
{
	const hull_t	*hull;
	qboolean	qbsp2;
	float		x, y;
	int		state;	/* 0 looking for open air under the sky, 1 in it, 2 landed, 3 covered */
	qboolean	sky;	/* last non-empty leaf above was sky (or nothing yet) */
	float		top;
	int		depth;
	int		prev;	/* contents of the leaf just above (0 none yet) */
} snow_walk_t;

static void SnowVisitLeaf( snow_walk_t *w, int contents, float z_enter )
{
	const int prev = w->prev;

	w->prev = contents;
	if( prev == contents )
		return;	/* the same contents split by a plane */
	if( w->state == 0 )
	{
		if( contents == CONTENTS_SKY )
			w->sky = true;
		else if( contents == CONTENTS_EMPTY )
			w->state = w->sky ? 1 : 3;
		else if( prev == CONTENTS_SKY && contents == CONTENTS_SOLID )
		{
			/* A roof built right up against the sky brush, no air between:
			 * it was left bare (a dod_kalt roof at z 400). */
			w->top = z_enter;
			w->state = 2;
		}
		else
			w->sky = false;	/* the void above the map */
	}
	else if( w->state == 1 && contents != CONTENTS_EMPTY )
	{
		w->top = z_enter;	/* first thing a flake lands on (water included) */
		w->state = 2;
	}
}

static void SnowWalk( snow_walk_t *w, int num, float z1, float z2 )
{
	const mplane_t *plane;
	float d1, d2, zm;
	int c0, c1, side;

	if( w->state >= 2 )
		return;
	if( num < 0 )
	{
		SnowVisitLeaf( w, num, z1 );
		return;
	}
	if( num < w->hull->firstclipnode || num > w->hull->lastclipnode || ++w->depth > 4096 )
	{
		w->state = 3;
		return;
	}
	if( w->qbsp2 )
	{
		plane = &w->hull->planes[w->hull->clipnodes32[num].planenum];
		c0 = w->hull->clipnodes32[num].children[0];
		c1 = w->hull->clipnodes32[num].children[1];
	}
	else
	{
		plane = &w->hull->planes[w->hull->clipnodes16[num].planenum];
		c0 = w->hull->clipnodes16[num].children[0];
		c1 = w->hull->clipnodes16[num].children[1];
	}
	if( plane->type == PLANE_Z )
	{
		d1 = z1 - plane->dist;
		d2 = z2 - plane->dist;
	}
	else if( plane->type < 3 )
	{
		d1 = d2 = ( plane->type == PLANE_X ? w->x : w->y ) - plane->dist;
	}
	else
	{
		const float xy = plane->normal[0] * w->x + plane->normal[1] * w->y - plane->dist;

		d1 = xy + plane->normal[2] * z1;
		d2 = xy + plane->normal[2] * z2;
	}
	if( d1 >= 0.0f && d2 >= 0.0f )
	{
		SnowWalk( w, c0, z1, z2 );
		return;
	}
	if( d1 < 0.0f && d2 < 0.0f )
	{
		SnowWalk( w, c1, z1, z2 );
		return;
	}
	zm = z1 + ( z2 - z1 ) * ( d1 / ( d1 - d2 ));
	side = d1 < 0.0f;
	SnowWalk( w, side ? c1 : c0, z1, zm );
	SnowWalk( w, side ? c0 : c1, zm, z2 );
}

/* Returns true with *top for a column under the sky; false for a covered one. */
static qboolean SnowColumn( const model_t *world, float x, float y, float *top )
{
	snow_walk_t w;
	const float ztop = world->maxs[2] + 16.0f, zbot = world->mins[2] - 16.0f;

	memset( &w, 0, sizeof( w ));
	w.hull = &world->hulls[0];
	w.qbsp2 = ( world->flags & MODEL_QBSP2 ) != 0;
	w.x = x;
	w.y = y;
	w.sky = false;
	SnowWalk( &w, w.hull->firstclipnode, ztop, zbot );
	if( w.state == 1 )
	{
		w.top = zbot;
		w.state = 2;
	}
	if( w.state != 2 )
		return false;
	*top = w.top;
	return true;
}

/* Let go of the snow line map. A heap map is freed; a spill map is left
 * where it is (the spill only rewinds from its tail, with the map). */
static void SnowDropMap( void )
{
	if( snow_h && !snow_h_spill )
		free( snow_h );
	snow_h = NULL;
	snow_h_spill = false;
	snow_n = 0;
}

/* How far above the lowest line of its neighbours a pixel still takes
 * ground cover: the street right up to a wall, and a drift up its foot. */
static float SnowGroundBand( void )
{
	const float fade = r_snow_fade.value < 4.0f ? 4.0f : r_snow_fade.value;

	return 0.5f * fade + 8.0f;
}

static void R_GXSnowBuild( const model_t *world )
{
	const u64 t0 = gettime();
	float ext, zmin = 1e9f, zmax = -1e9f, top;
	int want, i, j, n_open = 0, n_cov = 0;
	size_t heap0, spill0;
	const char *where = "heap";

	if( !R_GXSnowStaticInit())
	{
		gEngfuncs.Con_Reportf( "Xash3D GameCube: snow off: no heap for its textures\n" );
		snow_state = -1;
		return;
	}
	if( !world || !world->hulls[0].planes || ( !world->hulls[0].clipnodes16 ))
	{
		gEngfuncs.Con_Reportf( "Xash3D GameCube: snow off: %s has no hull 0\n", world ? world->name : "(no world)" );
		snow_state = -1;
		return;
	}
	want = r_snow_res.value >= 192.0f ? 256 : 128;
	SnowDropMap();
	heap0 = GC_MemHeapFreeBytes();
	spill0 = Mod_GCWorldArraySpillFreeLasting();
	for( ; !snow_h && want >= 64; want >>= 1 )
	{
		const size_t bytes = (size_t)want * want * 2;

		if( spill0 >= bytes + SNOW_SPILL_KEEP )
		{
			snow_h = Mod_GCWorldArraySpillTryAlloc( bytes, "snow line" );
			if( snow_h )
			{
				snow_h_spill = true;
				snow_h_gen = Mod_GCWorldArraySpillGeneration();
				where = "spill";
				break;
			}
		}
		if( heap0 >= bytes + SNOW_HEAP_KEEP )
		{
			snow_h = memalign( 32, bytes );
			if( snow_h )
			{
				where = "heap";
				break;
			}
		}
	}
	if( !snow_h )
	{
		gEngfuncs.Con_Reportf( "Xash3D GameCube: snow off: heap free %u KiB, spill free %u KiB, too little for even a 64x64 snow line\n",
			(unsigned)( heap0 >> 10 ), (unsigned)( spill0 >> 10 ));
		snow_state = -1;
		return;
	}
	snow_n = want;
	ext = world->maxs[0] - world->mins[0];
	if( world->maxs[1] - world->mins[1] > ext )
		ext = world->maxs[1] - world->mins[1];
	if( ext < 64.0f )
		ext = 64.0f;
	snow_cell = ext / (float)snow_n;
	snow_x0 = world->mins[0];
	snow_y0 = world->mins[1];

	/* Pass 1, coarse: the height range the tops use, so the 8 bits spread over it. */
	for( j = 0; j < 32; j++ )
		for( i = 0; i < 32; i++ )
		{
			const float x = snow_x0 + ( i + 0.5f ) * ext / 32.0f;
			const float y = snow_y0 + ( j + 0.5f ) * ext / 32.0f;

			if( SnowColumn( world, x, y, &top ))
			{
				zmin = Q_min( zmin, top );
				zmax = Q_max( zmax, top );
			}
		}
	if( zmin > zmax )
	{
		zmin = world->mins[2];
		zmax = world->maxs[2];
	}
	/* Margin: tops the coarse pass missed, and a walk of fade below the lowest. */
	snow_z0 = zmin - 64.0f - r_snow_fade.value;
	snow_zr = ( zmax - zmin ) + 128.0f + r_snow_fade.value;
	if( snow_zr < 128.0f )
		snow_zr = 128.0f;

	/* Pass 2, every column. */
	for( j = 0; j < snow_n; j++ )
		for( i = 0; i < snow_n; i++ )
		{
			const float x = snow_x0 + ( i + 0.5f ) * snow_cell;
			const float y = snow_y0 + ( j + 0.5f ) * snow_cell;
			int v;

			if( SnowColumn( world, x, y, &top ))
			{
				v = (int)floorf(( top - snow_z0 ) * 255.0f / snow_zr );
				v = bound( 0, v, 254 );
				n_open++;
			}
			else
			{
				v = SNOW_COVERED;
				n_cov++;
			}
			snow_h[SnowIA8Offset( i, j, snow_n )] = (u8)v;
		}
	/* Walls stand on the edge between a roof's column and the street's, and
	 * the filtered read there took the street's line: a wall stood above its
	 * own snow line and went white from eave to footing (dod_kalt test).
	 * Each open column takes the highest open line of its 3x3 neighbours
	 * (the roof line, alpha), so a wall reads its roof's line and only its
	 * top fades white.
	 * Only a jump of a wall's height counts: on a roof slope the next cell
	 * up is a cell's width higher, and taking it put the whole slope under
	 * its line, bare tiles with hard-edged white blocks (dod_kalt v4).
	 * That left the street a one-cell bare strip at the foot of every wall
	 * and narrow alleys bare (Tim, dod_kalt v5). So each column also keeps
	 * the lowest open line of its 3x3 (the ground line, intensity), raised
	 * by a band: the TEV adds cover for any pixel at or a little above it,
	 * which reaches the street right up to the wall and drifts a hand's
	 * height up its foot. A covered column's ground line is 0 (none). */
	/* In place, three saved rows of the raw lines (no second map on the heap). */
	{
		u8 rows[3][256];
		const int wall_jump = (int)ceilf( SNOW_WALL_JUMP * 255.0f / snow_zr );
		const int band = (int)ceilf( SnowGroundBand() * 255.0f / snow_zr );

		for( i = 0; i < snow_n; i++ )
		{
			rows[1][i] = snow_h[SnowIA8Offset( i, 0, snow_n )];
			rows[2][i] = snow_n > 1 ? snow_h[SnowIA8Offset( i, 1, snow_n )] : SNOW_COVERED;
		}
		for( j = 0; j < snow_n; j++ )
		{
			if( j > 0 )
			{
				memcpy( rows[0], rows[1], snow_n );
				memcpy( rows[1], rows[2], snow_n );
				for( i = 0; i < snow_n; i++ )
					rows[2][i] = j + 1 < snow_n ? snow_h[SnowIA8Offset( i, j + 1, snow_n )] : SNOW_COVERED;
			}
			else
				memset( rows[0], SNOW_COVERED, snow_n );
			for( i = 0; i < snow_n; i++ )
			{
				const u32 o = SnowIA8Offset( i, j, snow_n );
				int best = rows[1][i], low = rows[1][i], di, dj;

				if( best == SNOW_COVERED )
				{
					snow_h[o + 1] = 0;
					continue;
				}
				for( dj = 0; dj < 3; dj++ )
					for( di = -1; di <= 1; di++ )
					{
						const int x = i + di;
						int v;

						if( x < 0 || x >= snow_n )
							continue;
						v = rows[dj][x];
						if( v == SNOW_COVERED )
							continue;
						if( v > best && v - rows[1][i] >= wall_jump )
							best = v;
						if( v < low )
							low = v;
					}
				snow_h[o] = (u8)best;
				snow_h[o + 1] = (u8)Q_min( low + band, 254 );
			}
		}
	}
	DCFlushRange( snow_h, (u32)snow_n * snow_n * 2 );
	GX_InitTexObj( &snow_h_obj, snow_h, snow_n, snow_n, GX_TF_IA8, GX_CLAMP, GX_CLAMP, GX_FALSE );
	GX_InitTexObjFilterMode( &snow_h_obj, GX_LINEAR, GX_LINEAR );
	GX_InvalidateTexAll();
	snow_state = 1;
	snow_built_res = (int)r_snow_res.value;
	gEngfuncs.Con_Reportf( "Xash3D GameCube: snow line %s %dx%d cell=%.1f z=%.0f..%.0f (%.1f units a step) open=%d covered=%d in %u ms in %s (heap free %u KiB, spill free %u -> %u KiB)\n",
		world->name, snow_n, snow_n, snow_cell, snow_z0, snow_z0 + snow_zr, snow_zr / 255.0f,
		n_open, n_cov, (unsigned)ticks_to_millisecs( gettime() - t0 ),
		where, (unsigned)( GC_MemHeapFreeBytes() >> 10 ), (unsigned)( spill0 >> 10 ),
		(unsigned)( Mod_GCWorldArraySpillFreeLasting() >> 10 ));
}

void R_GXSnowInit( void )
{
	gEngfuncs.Cvar_RegisterVariable( &r_snow );
	gEngfuncs.Cvar_RegisterVariable( &r_snow_fade );
	gEngfuncs.Cvar_RegisterVariable( &r_snow_color );
	gEngfuncs.Cvar_RegisterVariable( &r_snow_res );
	gEngfuncs.Cvar_RegisterVariable( &r_snow_props );
	gEngfuncs.Cvar_RegisterVariable( &r_snow_debug );
	gEngfuncs.Cvar_RegisterVariable( &r_snow_peak );
	gEngfuncs.Cvar_RegisterVariable( &r_snow_shade );
	gEngfuncs.Cvar_RegisterVariable( &r_snow_prop_normals );
	gEngfuncs.Cvar_RegisterVariable( &r_snowfall );
	gEngfuncs.Cvar_RegisterVariable( &r_snowfall_wind );
	gEngfuncs.Cvar_RegisterVariable( &r_snowglint );
	gEngfuncs.Cvar_RegisterVariable( &r_snowglint_sun );
}

/* Once a frame, before the world: (re)build on a new map or a new resolution. */
void R_GXSnowFrame( void )
{
	const model_t *world = WORLDMODEL;
	char base[64];

	/* A spill map dies when the spill rewinds (new map): build again. */
	if( snow_h && snow_h_spill && ( snow_h_gen != Mod_GCWorldArraySpillGeneration()
		|| !Mod_GCWorldArraySpillHolds( snow_h, (size_t)snow_n * snow_n * 2 )))
	{
		snow_h = NULL;
		snow_h_spill = false;
		snow_state = 0;
		snow_world = NULL;
	}
	if( r_snow.value <= 0.0f && snow_h )
	{
		/* Off again: give a heap map back; the next r_snow > 0 rebuilds. */
		SnowDropMap();
		snow_state = 0;
		snow_world = NULL;
		gEngfuncs.Con_Reportf( "Xash3D GameCube: snow line dropped (r_snow 0)\n" );
	}
	if( r_snow.value <= 0.0f || !world || !world->name[0] )
		return;
	COM_FileBase( world->name, base, sizeof( base ));
	if( world != snow_world || Q_stricmp( base, snow_map ) || ( snow_state == 1 && (int)r_snow_res.value != snow_built_res ))
	{
		snow_world = world;
		Q_strncpy( snow_map, base, sizeof( snow_map ));
		snow_state = 0;
	}
	if( snow_state == 0 )
		R_GXSnowBuild( world );
}

qboolean R_GXSnowActive( void )
{
	return r_snow.value > 0.0f && snow_state == 1 && snow_world == WORLDMODEL;
}

/* Snow line under a point, in world units (CPU read of the map, nearest). */
static float R_GXSnowLineAt( float x, float y )
{
	int i = (int)(( x - snow_x0 ) / snow_cell ), j = (int)(( y - snow_y0 ) / snow_cell );
	int v;

	i = bound( 0, i, snow_n - 1 );
	j = bound( 0, j, snow_n - 1 );
	v = snow_h[SnowIA8Offset( i, j, snow_n )];
	if( v == SNOW_COVERED )
		return 1e9f;
	return snow_z0 + v * snow_zr / 255.0f;
}

/* ------------------------------------------------------------------ */
/* Per draw                                                           */
/* ------------------------------------------------------------------ */

static u8 SnowQuant( float z )
{
	const int v = (int)floorf(( z - snow_z0 ) * 255.0f / snow_zr );

	return (u8)bound( 0, v, 255 );
}

static void SnowSetK3( float ent_top )
{
	const u8 margin = 1;
	float amount = r_snow.value;

	if( amount > 1.0f )
		amount = 1.0f;
	snow_k3.r = margin;
	snow_k3.g = ent_top > -1e8f ? SnowQuant( ent_top ) : 0;
	/* Never quite opaque: a tenth of the surface's own texture shows through,
	 * so a snowed roof keeps its tile courses instead of flat plastic. */
	snow_k3.b = (u8)( amount * 0.9f * 255.0f );
	snow_k3.a = snow_k3.g > margin ? (u8)( snow_k3.g - margin ) : 0;
	GX_SetTevKColor( GX_KCOLOR3, snow_k3 );
}

static void SnowSetK2( const byte *light_rgb )
{
	float c[3] = { 232.0f, 238.0f, 248.0f };
	GXColor k;
	int i;

	sscanf( r_snow_color.string, "%f %f %f", &c[0], &c[1], &c[2] );
	for( i = 0; i < 3; i++ )
	{
		float v = c[i];

		if( light_rgb )
			v = v * light_rgb[i] / 255.0f;
		( &k.r )[i] = (u8)bound( 0, (int)v, 255 );
	}
	k.a = 255;
	GX_SetTevKColor( GX_KCOLOR2, k );
}

/* Load the three planar projections for geometry whose positions are in a
 * space that model (3x4, rows) takes to world; NULL = already world. */
void R_GXSnowLoadMtx( Mtx model )
{
	Mtx h, z, n, out;
	static const float sk_x = 0.37f, sk_y = -0.29f;
	const float hs = 1.0f / ( snow_cell * snow_n );

	memset( h, 0, sizeof( h ));
	memset( z, 0, sizeof( z ));
	memset( n, 0, sizeof( n ));
	/* Heightmap: column (i, j) centre maps to texel centre. */
	h[0][0] = hs; h[0][3] = -snow_x0 * hs;
	h[1][1] = hs; h[1][3] = -snow_y0 * hs;
	h[2][2] = 1.0f;
	/* Height ramp: v = ( z - z0 ) * 255 / zr, s = ( v + 0.5 ) / 256; t on the middle rows. */
	z[0][2] = 255.0f / ( snow_zr * 256.0f );
	z[0][3] = ( 0.5f - snow_z0 * 255.0f / snow_zr ) / 256.0f;
	z[1][3] = 0.5f;
	z[2][2] = 1.0f;
	/* Grain: top-down, skewed by height so walls do not streak. */
	n[0][0] = 1.0f / SNOW_NOISE_SCALE; n[0][2] = sk_x / SNOW_NOISE_SCALE;
	n[1][1] = 1.0f / SNOW_NOISE_SCALE; n[1][2] = sk_y / SNOW_NOISE_SCALE;
	n[2][2] = 1.0f;
	if( model )
	{
		guMtxConcat( h, model, out ); GX_LoadTexMtxImm( out, SNOW_TEXMTX_H, GX_MTX2x4 );
		guMtxConcat( z, model, out ); GX_LoadTexMtxImm( out, SNOW_TEXMTX_Z, GX_MTX2x4 );
		guMtxConcat( n, model, out ); GX_LoadTexMtxImm( out, SNOW_TEXMTX_N, GX_MTX2x4 );
	}
	else
	{
		GX_LoadTexMtxImm( h, SNOW_TEXMTX_H, GX_MTX2x4 );
		GX_LoadTexMtxImm( z, SNOW_TEXMTX_Z, GX_MTX2x4 );
		GX_LoadTexMtxImm( n, SNOW_TEXMTX_N, GX_MTX2x4 );
	}
}

/*
 * For a draw whose vertices carry normals (the prop pack): faces pointing up
 * take snow whatever their height, so a tank's deck snows under its turret's
 * cap (one top per prop left the hull bare, dod_kalt v11). model: the
 * instance's model-to-world rotation. The model-space normal goes through
 * one 2x4 texture matrix (TEXMTX7, which the water pass loads afresh for
 * each draw): s = ( world n.z - lo ) / ( hi - lo ) into the height ramp,
 * clamped. A post-transform (DTT) matrix was tried first and washed the
 * tank's sides pale (v12). With 0.55..0.85 (none at 57 degrees from up, full
 * at 30) the sides still went pale in v13: MDL vertex normals are smoothed,
 * so a side's top row shares the deck's corner normals (n.z about 0.7) and
 * the cover ran down the whole side. r_snow_prop_normals N sets lo = N
 * (1 = 0.80; 0.55..0.95 kept), hi = lo + 0.12: only faces within ~25 degrees
 * of up take it, and a deck fades out at its smoothed edge. NULL: off.
 */
void R_GXSnowSetNormalCover( Mtx model )
{
	Mtx d;
	int c;

	snow_nrm_now = model != NULL && r_snow_prop_normals.value > 0.0f;
	if( !snow_nrm_now )
		return;
	memset( d, 0, sizeof( d ));
	{
		const float lo = r_snow_prop_normals.value >= 0.999f ? 0.80f
			: Q_min( 0.95f, Q_max( 0.55f, r_snow_prop_normals.value ));
		const float span = Q_min( 0.12f, 1.0f - lo );

		for( c = 0; c < 3; c++ )
			d[0][c] = model[2][c] / span;
		d[0][3] = -lo / span;
	}
	d[1][3] = 0.5f;
	GX_LoadTexMtxImm( d, GX_TEXMTX7, GX_MTX2x4 );
}

void R_GXSnowBindTextures( void )
{
	GX_LoadTexObj( &snow_h_obj, SNOW_TEXMAP_H );
	GX_LoadTexObj( &snow_z_obj, SNOW_TEXMAP_Z );
	GX_LoadTexObj( &snow_n_obj, SNOW_TEXMAP_N );
}

/* World draws: margin and no entity top, snow colour lit by the TEV. */
void R_GXSnowWorldBegin( void )
{
	snow_nrm_now = false;
	snow_fade_now = -1.0f;
	SnowSetK3( -1e9f );
	SnowSetK2( NULL );
	R_GXSnowLoadMtx( NULL );
	R_GXSnowBindTextures();
}

/* Fade for the draw being set up: r_snow_fade on the world, at most a
 * quarter of the thing's height on a prop, so a present or a snowball gets a
 * snowy lid instead of going white all over (Christmas Mail Reel). */

static void SnowSetFadeFor( float height )
{
	const float step = snow_zr / 255.0f;
	float f = r_snow_fade.value;

	if( height > 0.0f && f > 0.25f * height )
		f = 0.25f * height;
	snow_fade_now = Q_max( f, Q_max( 2.0f, step ));
}

static int SnowFadeScale( void )
{
	const float want = snow_fade_now > 0.0f ? snow_fade_now : r_snow_fade.value;
	float fade = want < 2.0f ? 2.0f : want;
	float k = snow_zr / fade;
	int p = 1;

	while( p < 256 && p * 1.41421356f < k )
		p <<= 1;
	return p;
}

/*
 * Append the snow stages after `stage` TEV stages and `gens` texgens.
 * The coverage is computed in TEVREG1's alpha, the lit snow colour in
 * TEVREG2's colour; the previous colour and alpha pass through untouched
 * until the last stage lerps the colour over to the snow.
 *
 * light: SNOW_LIGHT_LMAP (lightmap on TEXCOORD1 / TEXMAP2), SNOW_LIGHT_RAS
 * (COLOR0A0), SNOW_LIGHT_KONST (K2 already holds the lit snow colour).
 * ent: true when K3 carries an entity top (props, brush entities).
 * overlay: no surface under it in this pass: output the snow colour with the
 * coverage as alpha, for a blended draw over the surface already drawn.
 *
 * Returns the new stage count, or `stage` unchanged when it does not fit.
 */
int R_GXSnowAppend( int stage, int gens, int light, int light_scale, qboolean ent, qboolean overlay )
{
	const u8 tch = (u8)( GX_TEXCOORD0 + gens ), tcz = (u8)( tch + 1 ), tcn = (u8)( tch + 2 );
	int prod = SnowFadeScale();
	/* Ground line (the street up to a wall's foot): world only. Props and
	 * brush entities have their own top, and their ground is the world's. */
	const qboolean ground = !ent && !overlay;
	const qboolean nrm = ent && !overlay && snow_nrm_now;
	int need = 1 + ( ent ? 1 : 0 ) + 1 + 1 + 2 + ( ground ? 1 : 0 ) + ( nrm ? 1 : 0 );
	int st = stage, p;
	u8 s;

	qboolean peak, lift;
	u8 lift_k = GX_TEV_KCSEL_1_4;

	for( p = prod; p > 4; p >>= 2 )
		need++;
	if( gens + 3 + ( nrm ? 1 : 0 ) > SNOW_MAX_GENS || stage + need > SNOW_MAX_STAGES )
		return stage;
	/* Lit snow clipped to white in sunlight, so the glints had nothing to
	 * add (dod_kalt v9). Scale it down a step when a stage is to spare. */
	peak = !overlay && r_snow_peak.value < 0.99f && stage + need + 1 <= SNOW_MAX_STAGES;
	/* Snow in shade is the snow colour times a dark lightmap: grey slush on a
	 * shaded street (Christmas Dinner Reel, dod_kalt south wall). Lift the
	 * light toward full before the colour: L' = L + lift x ( 1 - L ). */
	lift = !overlay && light != SNOW_LIGHT_KONST && r_snow_shade.value > 0.06f
		&& stage + need + 1 + ( peak ? 1 : 0 ) <= SNOW_MAX_STAGES;
	if( r_snow_shade.value < 0.19f ) lift_k = GX_TEV_KCSEL_1_8;
	else if( r_snow_shade.value < 0.31f ) lift_k = GX_TEV_KCSEL_1_4;
	else if( r_snow_shade.value < 0.44f ) lift_k = GX_TEV_KCSEL_3_8;
	else lift_k = GX_TEV_KCSEL_1_2;

	GX_SetTexCoordGen( tch, GX_TG_MTX2x4, GX_TG_POS, SNOW_TEXMTX_H );
	GX_SetTexCoordGen( tcz, GX_TG_MTX2x4, GX_TG_POS, SNOW_TEXMTX_Z );
	GX_SetTexCoordGen( tcn, GX_TG_MTX2x4, GX_TG_POS, SNOW_TEXMTX_N );
	if( nrm )
	{
		GX_SetTexCoordGen( (u16)( tch + 3 ), GX_TG_MTX2x4, GX_TG_NRM, GX_TEXMTX7 );
		GX_SetNumTexGens( (u8)( gens + 4 ));
	}
	else
		GX_SetNumTexGens( (u8)( gens + 3 ));

#define SNOW_COLOR_PASS( s ) do { \
		GX_SetTevColorIn( s, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, overlay ? GX_CC_ZERO : GX_CC_CPREV ); \
		GX_SetTevColorOp( s, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV ); } while( 0 )

	/* Ground cover rides in TEVREG1's colour beside the roof line's in its
	 * alpha, step for step: C1 = ground line, then ( C1 - z ) scaled, then
	 * x grain. The colour output goes to REG1, so CPREV is left as it was. */
#define SNOW_GROUND_PASS( s, a, b, c, d, op, scale ) do { \
		if( ground ) { \
			GX_SetTevColorIn( s, a, b, c, d ); \
			GX_SetTevColorOp( s, op, GX_TB_ZERO, scale, GX_TRUE, GX_TEVREG1 ); \
		} else SNOW_COLOR_PASS( s ); } while( 0 )

	/* A1 = H - margin (world) or H - E (entity), clamped. C1 = ground line. */
	s = (u8)( GX_TEVSTAGE0 + st++ );
	GX_SetTevDirect( s );
	GX_SetTevOrder( s, tch, SNOW_TEXMAP_H, GX_COLORNULL );
	GX_SetTevKAlphaSel( s, ent ? GX_TEV_KASEL_K3_G : GX_TEV_KASEL_K3_R );
	SNOW_GROUND_PASS( s, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_TEXC, GX_TEV_ADD, GX_CS_SCALE_1 );
	GX_SetTevAlphaIn( s, GX_CA_KONST, GX_CA_ZERO, GX_CA_ZERO, GX_CA_TEXA );
	GX_SetTevAlphaOp( s, GX_TEV_SUB, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVREG1 );
	if( ent )
	{
		/* A1 = max( H, E ) - margin = ( H - E )+ + ( E - margin ). */
		s = (u8)( GX_TEVSTAGE0 + st++ );
		GX_SetTevDirect( s );
		GX_SetTevOrder( s, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLORNULL );
		GX_SetTevKAlphaSel( s, GX_TEV_KASEL_K3_A );
		SNOW_COLOR_PASS( s );
		GX_SetTevAlphaIn( s, GX_CA_KONST, GX_CA_ZERO, GX_CA_ZERO, GX_CA_A1 );
		GX_SetTevAlphaOp( s, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVREG1 );
	}
	/* A1 = ( line - z ) * first scale: how far below the snow line, 0 at or above it.
	 * C1 = ( ground line - z ) * the same: how far under the ground band's top. */
	p = prod;
	s = (u8)( GX_TEVSTAGE0 + st++ );
	GX_SetTevDirect( s );
	GX_SetTevOrder( s, tcz, SNOW_TEXMAP_Z, GX_COLORNULL );
	SNOW_GROUND_PASS( s, GX_CC_TEXC, GX_CC_ZERO, GX_CC_ZERO, GX_CC_C1, GX_TEV_SUB,
		p >= 4 ? GX_CS_SCALE_4 : p >= 2 ? GX_CS_SCALE_2 : GX_CS_SCALE_1 );
	GX_SetTevAlphaIn( s, GX_CA_TEXA, GX_CA_ZERO, GX_CA_ZERO, GX_CA_A1 );
	GX_SetTevAlphaOp( s, GX_TEV_SUB, GX_TB_ZERO, p >= 4 ? GX_CS_SCALE_4 : p >= 2 ? GX_CS_SCALE_2 : GX_CS_SCALE_1, GX_TRUE, GX_TEVREG1 );
	p = p >= 4 ? p / 4 : 1;
	while( p > 1 )
	{
		s = (u8)( GX_TEVSTAGE0 + st++ );
		GX_SetTevDirect( s );
		GX_SetTevOrder( s, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLORNULL );
		SNOW_GROUND_PASS( s, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_C1, GX_TEV_ADD,
			p >= 4 ? GX_CS_SCALE_4 : GX_CS_SCALE_2 );
		GX_SetTevAlphaIn( s, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_A1 );
		GX_SetTevAlphaOp( s, GX_TEV_ADD, GX_TB_ZERO, p >= 4 ? GX_CS_SCALE_4 : GX_CS_SCALE_2, GX_TRUE, GX_TEVREG1 );
		p = p >= 4 ? p / 4 : 1;
	}
	if( nrm )
	{
		/* A1 -= up-facing: a face that looks at the sky is not "below the line". */
		s = (u8)( GX_TEVSTAGE0 + st++ );
		GX_SetTevDirect( s );
		GX_SetTevOrder( s, (u8)( tch + 3 ), SNOW_TEXMAP_Z, GX_COLORNULL );
		SNOW_COLOR_PASS( s );
		GX_SetTevAlphaIn( s, GX_CA_TEXA, GX_CA_ZERO, GX_CA_ZERO, GX_CA_A1 );
		GX_SetTevAlphaOp( s, GX_TEV_SUB, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVREG1 );
	}
	/* A1 = grain * ( 1 - A1 ) * 2: full on the tops, broken up down the fade.
	 * C1 = grain * C1 * 2: ground cover is already "more = whiter". */
	s = (u8)( GX_TEVSTAGE0 + st++ );
	GX_SetTevDirect( s );
	GX_SetTevOrder( s, tcn, SNOW_TEXMAP_N, GX_COLORNULL );
	SNOW_GROUND_PASS( s, GX_CC_ZERO, GX_CC_TEXC, GX_CC_C1, GX_CC_ZERO, GX_TEV_ADD, GX_CS_SCALE_2 );
	GX_SetTevAlphaIn( s, GX_CA_TEXA, GX_CA_ZERO, GX_CA_A1, GX_CA_ZERO );
	GX_SetTevAlphaOp( s, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_2, GX_TRUE, GX_TEVREG1 );

	if( overlay )
	{
		/* Snow colour, coverage x amount as alpha. */
		s = (u8)( GX_TEVSTAGE0 + st++ );
		GX_SetTevDirect( s );
		GX_SetTevOrder( s, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLORNULL );
		GX_SetTevKColorSel( s, GX_TEV_KCSEL_K2 );
		GX_SetTevKAlphaSel( s, GX_TEV_KASEL_K3_B );
		GX_SetTevColorIn( s, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_KONST );
		GX_SetTevColorOp( s, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
		GX_SetTevAlphaIn( s, GX_CA_ZERO, GX_CA_KONST, GX_CA_A1, GX_CA_ZERO );
		GX_SetTevAlphaOp( s, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
		GX_SetNumTevStages( (u8)st );
		return st;
	}

	if( lift )
	{
		/* C2 = lerp( lift, 1, light ): the shade lifted, the sun kept. */
		s = (u8)( GX_TEVSTAGE0 + st++ );
		GX_SetTevDirect( s );
		if( light == SNOW_LIGHT_LMAP )
			GX_SetTevOrder( s, GX_TEXCOORD1, GX_TEXMAP2, GX_COLORNULL );
		else
			GX_SetTevOrder( s, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0 );
		GX_SetTevKColorSel( s, lift_k );
		GX_SetTevColorIn( s, GX_CC_KONST, GX_CC_ONE, light == SNOW_LIGHT_LMAP ? GX_CC_TEXC : GX_CC_RASC, GX_CC_ZERO );
		GX_SetTevColorOp( s, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVREG2 );
		GX_SetTevAlphaIn( s, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_A1 );
		GX_SetTevAlphaOp( s, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVREG1 );
	}

	/* C2 = snow colour x the surface's light; A1 *= amount. */
	s = (u8)( GX_TEVSTAGE0 + st++ );
	GX_SetTevDirect( s );
	if( light == SNOW_LIGHT_LMAP )
		GX_SetTevOrder( s, GX_TEXCOORD1, GX_TEXMAP2, GX_COLORNULL );
	else if( light == SNOW_LIGHT_RAS )
		GX_SetTevOrder( s, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLOR0A0 );
	else
		GX_SetTevOrder( s, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLORNULL );
	GX_SetTevKColorSel( s, GX_TEV_KCSEL_K2 );
	GX_SetTevKAlphaSel( s, GX_TEV_KASEL_K3_B );
	if( lift )
		GX_SetTevColorIn( s, GX_CC_ZERO, GX_CC_C2, GX_CC_KONST, GX_CC_ZERO );
	else if( light == SNOW_LIGHT_LMAP )
		GX_SetTevColorIn( s, GX_CC_ZERO, GX_CC_TEXC, GX_CC_KONST, GX_CC_ZERO );
	else if( light == SNOW_LIGHT_RAS )
		GX_SetTevColorIn( s, GX_CC_ZERO, GX_CC_RASC, GX_CC_KONST, GX_CC_ZERO );
	else
		GX_SetTevColorIn( s, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_KONST );
	GX_SetTevColorOp( s, GX_TEV_ADD, GX_TB_ZERO, light == SNOW_LIGHT_KONST ? GX_CS_SCALE_1 : (u8)light_scale, GX_TRUE, GX_TEVREG2 );
	GX_SetTevAlphaIn( s, GX_CA_ZERO, GX_CA_KONST, GX_CA_A1, GX_CA_ZERO );
	GX_SetTevAlphaOp( s, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVREG1 );

	if( peak )
	{
		/* C2 *= 7/8 or 3/4: the lit snow stops short of white. */
		s = (u8)( GX_TEVSTAGE0 + st++ );
		GX_SetTevDirect( s );
		GX_SetTevOrder( s, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLORNULL );
		GX_SetTevKColorSel( s, r_snow_peak.value < 0.8f ? GX_TEV_KCSEL_3_4 : GX_TEV_KCSEL_7_8 );
		GX_SetTevColorIn( s, GX_CC_ZERO, GX_CC_C2, GX_CC_KONST, GX_CC_ZERO );
		GX_SetTevColorOp( s, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVREG2 );
		GX_SetTevAlphaIn( s, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_A1 );
		GX_SetTevAlphaOp( s, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVREG1 );
	}

	if( ground )
	{
		/* C1 = A1 + C1 x amount, clamped: roof-line and ground cover together. */
		s = (u8)( GX_TEVSTAGE0 + st++ );
		GX_SetTevDirect( s );
		GX_SetTevOrder( s, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLORNULL );
		GX_SetTevKColorSel( s, GX_TEV_KCSEL_K3_B );
		GX_SetTevColorIn( s, GX_CC_ZERO, GX_CC_C1, GX_CC_KONST, GX_CC_A1 );
		GX_SetTevColorOp( s, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVREG1 );
		GX_SetTevAlphaIn( s, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_A1 );
		GX_SetTevAlphaOp( s, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVREG1 );
	}

	/* Colour = lerp( lit surface, lit snow, cover ); alpha untouched. */
	s = (u8)( GX_TEVSTAGE0 + st++ );
	GX_SetTevDirect( s );
	GX_SetTevOrder( s, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLORNULL );
	GX_SetTevColorIn( s, GX_CC_CPREV, GX_CC_C2, ground ? GX_CC_C1 : GX_CC_A1, GX_CC_ZERO );
	GX_SetTevColorOp( s, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
	GX_SetTevAlphaIn( s, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_APREV );
	GX_SetTevAlphaOp( s, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV );
#undef SNOW_GROUND_PASS
#undef SNOW_COLOR_PASS
	GX_SetNumTevStages( (u8)st );
	return st;
}

/*
 * Decide snow for an entity and set K2/K3 for it. Returns false when it gets
 * none: off, a player or soldier, an attachment, see-through, or standing
 * under a roof. light_rgb: NULL when the TEV lights the snow itself.
 */
static qboolean SnowIsCharacter( const studiohdr_t *hdr )
{
	const mstudiobone_t *b = (const mstudiobone_t *)((const byte *)hdr + hdr->boneindex );
	int i;

	for( i = 0; i < hdr->numbones; i++ )
		if( !Q_strnicmp( b[i].name, "Bip01", 5 ) || Q_stristr( b[i].name, "pelvis" ) || Q_stristr( b[i].name, "spine" ))
			return true;
	return false;
}

/* r_snow_debug: one line per model (the first 48 models), whatever the answer. */
static void SnowDebugOnce( const model_t *mod, const char *what, float line, float top )
{
	static const model_t *seen[48];
	static int n;
	int i;

	if( r_snow_debug.value <= 0.0f || !mod )
		return;
	for( i = 0; i < n; i++ )
		if( seen[i] == mod )
			return;
	if( n >= 48 )
		return;
	seen[n++] = mod;
	gEngfuncs.Con_Reportf( "Xash3D GameCube: snow %s %s (line %.0f top %.0f)\n", what, mod->name, line, top );
}

qboolean R_GXSnowEntityBegin( cl_entity_t *e, qboolean konst_light )
{
	model_t *mod;
	float top, line, cx, cy;
	byte rgb[3];

	snow_nrm_now = false;
	if( !R_GXSnowActive() || r_snow_props.value <= 0.0f || !e || !e->model )
		return false;
	mod = e->model;
	if( e == tr.viewent || e->player || e->curstate.movetype == MOVETYPE_FOLLOW )
	{
		SnowDebugOnce( mod, "skips (player, view or attachment)", 0.0f, 0.0f );
		return false;
	}
	/* The r_snow 2 snowpack is snow already, with its own baked light. */
	if( Q_stristr( mod->name, "_snow.mdl" ))
		return false;
	/* Cloth: a flag snowed white along its top read as a tint (Tim, dod_kalt). */
	if( Q_stristr( mod->name, "flag" ))
	{
		SnowDebugOnce( mod, "skips (flag)", 0.0f, 0.0f );
		return false;
	}
	if( e->curstate.rendermode != kRenderNormal && e->curstate.rendermode != kRenderTransAlpha )
	{
		SnowDebugOnce( mod, "skips (see-through rendermode)", 0.0f, (float)e->curstate.rendermode );
		return false;
	}
	if( mod->type == mod_studio )
	{
		const studiohdr_t *hdr = (const studiohdr_t *)gEngfuncs.Mod_Extradata( mod_studio, mod );

		/* Soldiers and other characters: they move, snow on them reads wrong.
		 * Told by their skeleton (a Biped's pelvis or spine), not by bone count:
		 * dod_kalt's Sherman has track and wheel bones and went bare (Tim). */
		if( !hdr || SnowIsCharacter( hdr ))
		{
			SnowDebugOnce( mod, "skips (character)", 0.0f, hdr ? (float)hdr->numbones : -1.0f );
			return false;
		}
	}
	else if( mod->type != mod_brush )
		return false;
	top = e->origin[2] + mod->maxs[2];
	cx = e->origin[0] + 0.5f * ( mod->mins[0] + mod->maxs[0] );
	cy = e->origin[1] + 0.5f * ( mod->mins[1] + mod->maxs[1] );
	line = R_GXSnowLineAt( cx, cy );
	/* Under a roof: the column's snow line is well above the whole thing. */
	if( line > top + r_snow_fade.value * 2.0f + snow_zr / 255.0f * 2.0f )
	{
		SnowDebugOnce( mod, "skips (under cover)", line, top );
		return false;
	}
	{
		const float sc = ( mod->type == mod_studio && e->curstate.scale > 0.0f ) ? e->curstate.scale : 1.0f;

		SnowSetFadeFor(( mod->maxs[2] - mod->mins[2] ) * sc );
	}
	SnowSetK3( top );
	if( konst_light )
	{
		vec3_t org;

		VectorSet( org, cx, cy, top + 8.0f );
		if( !R_GXLightGridSample( org, rgb ))
			rgb[0] = rgb[1] = rgb[2] = 200;
		/* DL props draw their texture unlit: keep the snow from going grey there. */
		rgb[0] = Q_max( rgb[0], 150 );
		rgb[1] = Q_max( rgb[1], 150 );
		rgb[2] = Q_max( rgb[2], 150 );
		SnowSetK2( rgb );
	}
	else
		SnowSetK2( NULL );
	SnowDebugOnce( mod, konst_light ? "on (lists or overlay)" : "on (cpu)", line, top );
	return true;
}

/*
 * Snow for something known only by its world box (a baked map prop: the
 * prop pack's instances have no entity). light_rgb: the light the prop is
 * drawn with, for the snow. Same under-cover rule as entities.
 */
qboolean R_GXSnowBoxBegin( const float *mins, const float *maxs, const byte *light_rgb )
{
	float top, line;
	byte rgb[3];
	static int logged;

	snow_nrm_now = false;
	if( !R_GXSnowActive() || r_snow_props.value <= 0.0f )
		return false;
	top = maxs[2];
	line = R_GXSnowLineAt( 0.5f * ( mins[0] + maxs[0] ), 0.5f * ( mins[1] + maxs[1] ));
	if( line > top + r_snow_fade.value * 2.0f + snow_zr / 255.0f * 2.0f )
		return false;
	SnowSetFadeFor( maxs[2] - mins[2] );
	SnowSetK3( top );
	rgb[0] = Q_max( light_rgb[0], 150 );
	rgb[1] = Q_max( light_rgb[1], 150 );
	rgb[2] = Q_max( light_rgb[2], 150 );
	SnowSetK2( rgb );
	if( r_snow_debug.value > 0.0f && logged < 8 )
	{
		logged++;
		gEngfuncs.Con_Reportf( "Xash3D GameCube: snow on prop pack instance at %.0f %.0f %.0f (line %.0f top %.0f)\n",
			0.5f * ( mins[0] + maxs[0] ), 0.5f * ( mins[1] + maxs[1] ), mins[2], line, top );
	}
	return true;
}

/* ------------------------------------------------------------------ */
/* Falling snow (r_snowfall)                                          */
/* ------------------------------------------------------------------ */

/*
 * Flakes fill a box around the camera: SNOWFALL_RADIUS each way across,
 * SNOWFALL_ABOVE over the eye and SNOWFALL_BELOW under it. They hold no
 * state and take no memory (a dod_kalt capture had 41 KiB of heap, too
 * little for a flake array): the box is cut into columns on a grid that
 * drifts with the wind, one flake to a column, its place across the column,
 * fall speed and sway hashed from the column, its height the time wrapped
 * over a SNOWFALL_SPAN tall repeat. The same time gives the same frame, so
 * a capture repeats. A flake draws only while it is above its column's snow
 * line in a column under the sky, so none fall inside a building, under a
 * roof or through an arcade (Tim: snow particles wherever the sky brush is
 * directly above), and it fades in and out at the box's top, bottom and
 * edge. Small blended dots with the particle texture, the way the era did it.
 */
#define SNOWFALL_MAX		768
#define SNOWFALL_RADIUS		448.0f
#define SNOWFALL_ABOVE		320.0f
#define SNOWFALL_BELOW		192.0f
#define SNOWFALL_SPAN		( SNOWFALL_ABOVE + SNOWFALL_BELOW )

/* A soft round dot on the white texture: a six-sided fan, full colour at
 * the centre, nothing at the rim. Its own shape, so it never depends on the
 * particle texture's alpha (flakes came out as flat grey squares, v9). */
static void SnowSoftDot( const vec3_t p, float size, float r, float g, float b, float a )
{
	static const float ring[7][2] = {
		{ 1.0f, 0.0f }, { 0.5f, 0.866f }, { -0.5f, 0.866f }, { -1.0f, 0.0f },
		{ -0.5f, -0.866f }, { 0.5f, -0.866f }, { 1.0f, 0.0f } };
	int i;

	for( i = 0; i < 6; i++ )
	{
		vec3_t q0, q1;

		VectorMA( p, ring[i][0] * size, RI.cull_vright, q0 );
		VectorMA( q0, ring[i][1] * size, RI.cull_vup, q0 );
		VectorMA( p, ring[i + 1][0] * size, RI.cull_vright, q1 );
		VectorMA( q1, ring[i + 1][1] * size, RI.cull_vup, q1 );
		_TriColor4f( r, g, b, a );
		TriTexCoord2f( 0.5f, 0.5f );
		TriVertex3f( p[0], p[1], p[2] );
		_TriColor4f( r, g, b, 0.0f );
		TriTexCoord2f( 0.5f, 0.5f );
		TriVertex3f( q0[0], q0[1], q0[2] );
		TriTexCoord2f( 0.5f, 0.5f );
		TriVertex3f( q1[0], q1[1], q1[2] );
	}
}

/* A glint: a bright core and four thin rays (the star of a sparkle). */
static void SnowStar( const vec3_t p, float size, float a )
{
	int i;

	SnowSoftDot( p, size, 1.0f, 1.0f, 1.0f, a );
	for( i = 0; i < 4; i++ )
	{
		const float *ax = ( i & 1 ) ? RI.cull_vup : RI.cull_vright;
		const float *wx = ( i & 1 ) ? RI.cull_vright : RI.cull_vup;
		const float sgn = ( i & 2 ) ? -1.0f : 1.0f;
		vec3_t tip, w0, w1;

		VectorMA( p, sgn * size * 4.0f, ax, tip );
		VectorMA( p, size * 0.25f, wx, w0 );
		VectorMA( p, -size * 0.25f, wx, w1 );
		_TriColor4f( 1.0f, 1.0f, 1.0f, a );
		TriTexCoord2f( 0.5f, 0.5f );
		TriVertex3f( w0[0], w0[1], w0[2] );
		TriTexCoord2f( 0.5f, 0.5f );
		TriVertex3f( w1[0], w1[1], w1[2] );
		_TriColor4f( 1.0f, 1.0f, 1.0f, 0.0f );
		TriTexCoord2f( 0.5f, 0.5f );
		TriVertex3f( tip[0], tip[1], tip[2] );
	}
}

/* Called from the transparent effects pass, after the lights. */
void R_GXSnowfallDraw( void )
{
	const float *cam = RI.rvp.vieworigin;
	const float *fw = RI.cull_vforward;
	const float t = gp_cl ? (float)fmod( gp_cl->time, 3600.0 ) : 0.0f;
	const qboolean capture = R_GXCaptureMode();
	float wind[2] = { 10.0f, 4.0f }, c[3] = { 232.0f, 238.0f, 248.0f };
	float cell, ox, oy;
	int want, span, cx0, cy0, gi, gj, drawn = 0;
	static qboolean logged;

	want = (int)r_snowfall.value;
	if( want <= 0 || !R_GXSnowActive() || !tr.whiteTexture )
		return;
	want = Q_min( want, SNOWFALL_MAX );
	sscanf( r_snowfall_wind.string, "%f %f", &wind[0], &wind[1] );
	sscanf( r_snow_color.string, "%f %f %f", &c[0], &c[1], &c[2] );
	/* One flake a column: the columns' size sets how many fill the box. */
	cell = 2.0f * SNOWFALL_RADIUS / sqrtf((float)want );
	span = (int)( SNOWFALL_RADIUS / cell ) + 1;
	/* The grid drifts with the wind (kept small so floats hold their place). */
	ox = fmodf( wind[0] * t, cell * 4096.0f );
	oy = fmodf( wind[1] * t, cell * 4096.0f );
	cx0 = (int)floorf(( cam[0] - ox ) / cell );
	cy0 = (int)floorf(( cam[1] - oy ) / cell );

	GL_SetRenderMode( kRenderTransTexture );
	GL_Bind( XASH_TEXTURE0, tr.whiteTexture );
	TriBegin( TRI_TRIANGLES );
	for( gj = -span; gj <= span; gj++ )
		for( gi = -span; gi <= span; gi++ )
		{
			const int ci = cx0 + gi, cj = cy0 + gj;
			const u32 h = SnowHash( (u32)ci * 3u + 5u, (u32)cj * 3u + 11u );
			const float k = ( h >> 24 ) / 255.0f;
			const float ph = ( h & 1023u ) * ( 6.2831853f / 1024.0f );
			const float sway = 9.0f * sinf( t * ( 0.9f + 0.6f * k ) + ph );
			const float speed = 38.0f + 30.0f * k;
			float z, base, line, depth, dist, a, size, dx, dy;
			vec3_t p;

			p[0] = ( ci + ( h >> 8 & 255u ) / 256.0f ) * cell + ox + sway;
			p[1] = ( cj + ( h >> 16 & 255u ) / 256.0f ) * cell + oy + 0.6f * sway;
			dx = p[0] - cam[0];
			dy = p[1] - cam[1];
			dist = sqrtf( dx * dx + dy * dy );
			if( dist > SNOWFALL_RADIUS || dx * fw[0] + dy * fw[1] < -48.0f )
				continue;
			/* Height: falls at its speed, wrapped over the box's span in world space. */
			base = cam[2] - SNOWFALL_BELOW;
			z = fmodf( k * SNOWFALL_SPAN * 7.0f - speed * t - base, SNOWFALL_SPAN );
			if( z < 0.0f )
				z += SNOWFALL_SPAN;
			p[2] = base + z;
			line = R_GXSnowLineAt( p[0], p[1] );
			if( line > 1e8f || p[2] <= line )
				continue;	/* no sky over this air, or landed */
			depth = dx * fw[0] + dy * fw[1] + ( p[2] - cam[2] ) * fw[2];
			/* Inches from the lens a flake is a smear across the frame. */
			if( depth < 16.0f )
				continue;
			a = 0.85f;
			if( depth < 48.0f )
				a *= ( depth - 16.0f ) / 32.0f;
			if( dist > SNOWFALL_RADIUS * 0.7f )
				a *= ( SNOWFALL_RADIUS - dist ) / ( SNOWFALL_RADIUS * 0.3f );
			if( z < 48.0f )
				a *= z / 48.0f;
			if( z > SNOWFALL_SPAN - 48.0f )
				a *= ( SNOWFALL_SPAN - z ) / 48.0f;
			if( a <= 0.02f )
				continue;
			/* World-size flakes (about an inch), never under a pixel or so far off. */
			size = ( 0.6f + 0.5f * k ) * ( 1.0f + depth * 0.003f ) * ( capture ? 1.25f : 1.0f );
			SnowSoftDot( p, size, c[0] / 255.0f, c[1] / 255.0f, c[2] / 255.0f, a );
			drawn++;
		}
	TriEnd();
	R_GXEffectsTriEnd();
	GL_SetRenderMode( kRenderNormal );
	if( !logged && drawn > 0 )
	{
		logged = true;
		gEngfuncs.Con_Reportf( "Xash3D GameCube: snowfall %d flakes in the box, %d drawn (no heap)\n", want, drawn );
	}
}

/* ------------------------------------------------------------------ */
/* Snow glints (r_snowglint)                                          */
/* ------------------------------------------------------------------ */

/*
 * Sparkles on lying snow, the way SSX3 caught the light on Flipper: a fixed
 * scatter of tiny ice facets over the snow near the camera, each with its own
 * tilt. A facet flashes when it mirrors the light into the lens (its normal
 * close to the half vector of the light and view directions), so the glints
 * come and go as the camera moves, and a slow twinkle keeps a still frame
 * alive. The scatter is hashed from a world grid (GLINT_CELL), so a glint
 * stays put on the ground. Only columns under the sky whose roof and ground
 * lines agree (open snow, not the foot of a wall) take them, at the snow
 * line's height. No heap, no state: a few hundred cell hashes a frame.
 */
#define GLINT_CELL		20.0f
#define GLINT_RADIUS		360.0f
#define GLINT_MAX		256

/* Ground line under a point (CPU read, nearest), or 1e9 for a covered column. */
static float R_GXSnowGroundAt( float x, float y )
{
	int i = (int)(( x - snow_x0 ) / snow_cell ), j = (int)(( y - snow_y0 ) / snow_cell );
	u32 o;

	i = bound( 0, i, snow_n - 1 );
	j = bound( 0, j, snow_n - 1 );
	o = SnowIA8Offset( i, j, snow_n );
	if( snow_h[o] == SNOW_COVERED )
		return 1e9f;
	return snow_z0 + snow_h[o + 1] * snow_zr / 255.0f - SnowGroundBand();
}

void R_GXSnowGlintDraw( void )
{
	const float *cam = RI.rvp.vieworigin;
	const float *fw = RI.cull_vforward;
	const double t = gp_cl ? gp_cl->time : 0.0;
	const float step = snow_zr / 255.0f;
	const int span = (int)( GLINT_RADIUS / GLINT_CELL );
	const int cx0 = (int)floorf( cam[0] / GLINT_CELL ), cy0 = (int)floorf( cam[1] / GLINT_CELL );
	vec3_t sun = { 0.4f, 0.3f, 0.87f };
	int want, gi, gj, drawn = 0;
	static qboolean logged;

	want = (int)r_snowglint.value;
	if( want <= 0 || !R_GXSnowActive() || !tr.whiteTexture )
		return;
	want = Q_min( want, GLINT_MAX );
	sscanf( r_snowglint_sun.string, "%f %f %f", &sun[0], &sun[1], &sun[2] );
	if( VectorNormalizeLength( sun ) <= 0.0f )
		VectorSet( sun, 0.0f, 0.0f, 1.0f );

	GL_SetRenderMode( kRenderTransTexture );
	GL_Bind( XASH_TEXTURE0, tr.whiteTexture );
	TriBegin( TRI_TRIANGLES );
	for( gj = -span; gj <= span && drawn < want; gj++ )
		for( gi = -span; gi <= span && drawn < want; gi++ )
		{
			const int ci = cx0 + gi, cj = cy0 + gj;
			const u32 h = SnowHash( (u32)ci * 2u + 77u, (u32)cj * 2u + 13u );
			const u32 h2 = SnowHash( h, 0x9e37u );
			float px, py, line, ground, depth, dist, sp, a, size;
			vec3_t p, v, half, n;

			/* About one cell in three holds a facet. */
			if(( h & 3u ) == 0u )
				continue;
			px = ( ci + ( h >> 8 & 255u ) / 256.0f ) * GLINT_CELL;
			py = ( cj + ( h >> 16 & 255u ) / 256.0f ) * GLINT_CELL;
			v[0] = cam[0] - px;
			v[1] = cam[1] - py;
			dist = sqrtf( v[0] * v[0] + v[1] * v[1] );
			if( dist > GLINT_RADIUS || ( -v[0] * fw[0] - v[1] * fw[1] ) < -32.0f )
				continue;
			line = R_GXSnowLineAt( px, py );
			if( line > 1e8f )
				continue;
			ground = R_GXSnowGroundAt( px, py );
			/* The foot of a wall: the roof line, not this ground, is the line here. */
			if( line - ground > step * 4.0f + 4.0f )
				continue;
			VectorSet( p, px, py, line + step + 1.5f );
			VectorSubtract( cam, p, v );
			depth = -DotProduct( v, fw );
			if( depth < 24.0f )
				continue;
			VectorNormalize( v );
			VectorAdd( v, sun, half );
			VectorNormalize( half );
			/* The facet: up, tilted up to ~25 degrees by its hash. */
			n[0] = (( h2 & 1023u ) / 511.5f - 1.0f ) * 0.45f;
			n[1] = (( h2 >> 10 & 1023u ) / 511.5f - 1.0f ) * 0.45f;
			n[2] = 1.0f;
			VectorNormalize( n );
			sp = DotProduct( n, half );
			if( sp < 0.985f )
				continue;
			a = ( sp - 0.985f ) / 0.015f;
			a *= 0.65f + 0.35f * sinf((float)t * ( 5.0f + ( h2 >> 20 & 7u )) + ( h2 >> 23 ) * 0.01f );
			if( dist > GLINT_RADIUS * 0.7f )
				a *= ( GLINT_RADIUS - dist ) / ( GLINT_RADIUS * 0.3f );
			a *= Q_min( r_snow.value, 1.0f );
			if( a <= 0.05f )
				continue;
			size = 0.5f * ( 1.0f + depth * 0.004f ) * ( 0.6f + 0.8f * a ) * ( R_GXCaptureMode() ? 1.5f : 1.0f );
			SnowStar( p, size, Q_min( a, 1.0f ));
			drawn++;
		}
	TriEnd();
	R_GXEffectsTriEnd();
	GL_SetRenderMode( kRenderNormal );
	if( !logged && drawn > 0 )
	{
		logged = true;
		gEngfuncs.Con_Reportf( "Xash3D GameCube: snow glints drew %d\n", drawn );
	}
}

#else /* !XASH_GAMECUBE */
void R_GXSnowGlintDraw( void ) {}

#include "r_gx_snow.h"
void R_GXSnowfallDraw( void ) {}

void R_GXSnowInit( void ) {}
void R_GXSnowFrame( void ) {}
qboolean R_GXSnowActive( void ) { return false; }

#endif
