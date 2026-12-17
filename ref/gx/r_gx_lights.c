/*
r_gx_lights.c - strings of Christmas lights hung on a map (film dressing)

A string runs between two points with a sag, its bulbs spaced along it in
the period colours of 1940s C7/C9 strings (red, green, gold, blue, orange,
white). Each bulb is a small bright core and a soft halo, both additive
billboards drawn with the particle dot through TriAPI after the opaque
scene, depth tested so walls and soldiers hide them.

Steady by default: nothing in here changes from frame to frame unless
r_lights_twinkle is set, and then each bulb follows its own slow sine of the
film clock (cine time), never a random number, so two captures of the same
shot are identical.

Session cfg:
  gc_lights_add x1 y1 z1 x2 y2 z2 [spacing 16] [sag 10] [size 2.5] [palette 0]
  gc_lights_clear
  gc_lights_list
  r_lights 1            draw them (0 hides, strings are kept)
  r_lights_glow 4       halo size as a multiple of the bulb
  r_lights_halo 0.35    halo strength
  r_lights_twinkle 0    0 steady, else the depth of a slow sine (0..1)
Palette 0 mixes all six colours, 1 is red and green, 2 is all white, 3 all
gold.
*/

#include "r_local.h"

#define GC_LIGHTS_MAX_STRINGS	96
#define GC_LIGHTS_MAX_BULBS	96	/* a string */

typedef struct
{
	vec3_t	a, b;
	float	spacing, sag, size;
	int	palette;
} gc_light_string_t;

static gc_light_string_t gc_lights[GC_LIGHTS_MAX_STRINGS];
static int gc_lights_n;

CVAR_DEFINE_AUTO( r_lights, "1", 0, "draw the Christmas light strings added with gc_lights_add" );
CVAR_DEFINE_AUTO( r_lights_glow, "4", 0, "Christmas light halo size, a multiple of the bulb" );
CVAR_DEFINE_AUTO( r_lights_halo, "0.35", 0, "Christmas light halo strength" );
CVAR_DEFINE_AUTO( r_lights_twinkle, "0", 0, "0 steady; else the depth (0..1) of each bulb's slow deterministic sine" );

static const float gc_lights_colors[6][3] =
{
	{ 1.00f, 0.16f, 0.10f },	/* red */
	{ 0.15f, 0.95f, 0.25f },	/* green */
	{ 1.00f, 0.78f, 0.22f },	/* gold */
	{ 0.25f, 0.45f, 1.00f },	/* blue */
	{ 1.00f, 0.45f, 0.08f },	/* orange */
	{ 1.00f, 0.95f, 0.85f },	/* warm white */
};

static void R_GXLightsColor( int palette, int i, float *out )
{
	int c;

	switch( palette )
	{
	case 1: c = ( i & 1 ) ? 1 : 0; break;
	case 2: c = 5; break;
	case 3: c = 2; break;
	default: c = i % 6; break;
	}
	VectorCopy( gc_lights_colors[c], out );
}

static void R_GXLightsAdd_f( void )
{
	gc_light_string_t *s;
	int i;

	if( gEngfuncs.Cmd_Argc() < 7 )
	{
		gEngfuncs.Con_Printf( "usage: gc_lights_add x1 y1 z1 x2 y2 z2 [spacing] [sag] [size] [palette]\n" );
		return;
	}
	if( gc_lights_n >= GC_LIGHTS_MAX_STRINGS )
	{
		gEngfuncs.Con_Printf( "gc_lights_add: %d strings already\n", gc_lights_n );
		return;
	}
	s = &gc_lights[gc_lights_n];
	for( i = 0; i < 3; i++ )
	{
		s->a[i] = Q_atof( gEngfuncs.Cmd_Argv( 1 + i ));
		s->b[i] = Q_atof( gEngfuncs.Cmd_Argv( 4 + i ));
	}
	s->spacing = gEngfuncs.Cmd_Argc() > 7 ? Q_atof( gEngfuncs.Cmd_Argv( 7 )) : 16.0f;
	s->sag = gEngfuncs.Cmd_Argc() > 8 ? Q_atof( gEngfuncs.Cmd_Argv( 8 )) : 10.0f;
	s->size = gEngfuncs.Cmd_Argc() > 9 ? Q_atof( gEngfuncs.Cmd_Argv( 9 )) : 2.5f;
	s->palette = gEngfuncs.Cmd_Argc() > 10 ? Q_atoi( gEngfuncs.Cmd_Argv( 10 )) : 0;
	if( s->spacing < 4.0f )
		s->spacing = 4.0f;
	if( s->size < 0.5f )
		s->size = 0.5f;
	gc_lights_n++;
	gEngfuncs.Con_Reportf( "Xash3D GameCube: lights string %d %.0f %.0f %.0f -> %.0f %.0f %.0f spacing=%.0f sag=%.0f size=%.1f palette=%d\n",
		gc_lights_n, s->a[0], s->a[1], s->a[2], s->b[0], s->b[1], s->b[2], s->spacing, s->sag, s->size, s->palette );
}

static void R_GXLightsClear_f( void )
{
	gc_lights_n = 0;
}

static void R_GXLightsList_f( void )
{
	int i;

	for( i = 0; i < gc_lights_n; i++ )
		gEngfuncs.Con_Printf( "%d: %.0f %.0f %.0f -> %.0f %.0f %.0f\n", i, gc_lights[i].a[0], gc_lights[i].a[1],
			gc_lights[i].a[2], gc_lights[i].b[0], gc_lights[i].b[1], gc_lights[i].b[2] );
	gEngfuncs.Con_Printf( "%d light strings\n", gc_lights_n );
}

void R_GXLightsInit( void )
{
	gEngfuncs.Cvar_RegisterVariable( &r_lights );
	gEngfuncs.Cvar_RegisterVariable( &r_lights_glow );
	gEngfuncs.Cvar_RegisterVariable( &r_lights_halo );
	gEngfuncs.Cvar_RegisterVariable( &r_lights_twinkle );
	gEngfuncs.Cmd_AddCommand( "gc_lights_add", R_GXLightsAdd_f, "hang a string of Christmas lights between two points" );
	gEngfuncs.Cmd_AddCommand( "gc_lights_clear", R_GXLightsClear_f, "remove every Christmas light string" );
	gEngfuncs.Cmd_AddCommand( "gc_lights_list", R_GXLightsList_f, "list the Christmas light strings" );
}

/* A round soft bulb: a six-triangle fan on the white texture, full colour
 * at the centre fading to nothing at the rim. The particle texture on a
 * square quad drew each bulb as a ~30 px trapezoid at 170 units, so a
 * string read as bunting (Christmas Nuts s13). TriColor4f folds the alpha
 * into the colour, which is what an additive draw wants. */
static void R_GXLightsDot( const float *org, float half, float r, float g, float b, float a )
{
	static const float ring[7][2] = {
		{ 1.0f, 0.0f }, { 0.5f, 0.866f }, { -0.5f, 0.866f }, { -1.0f, 0.0f },
		{ -0.5f, -0.866f }, { 0.5f, -0.866f }, { 1.0f, 0.0f } };
	vec3_t c, to;
	float d;
	int i;

	/* Pull the disc toward the eye by its radius: a string hangs against a
	 * wall, and a flat disc facing the camera cut into that wall, so every
	 * bulb lost a slice along the same straight diagonal (798b8fed2, Nuts). */
	VectorSubtract( RI.rvp.vieworigin, org, to );
	d = VectorLength( to );
	if( d > half * 2.0f )
		VectorMA( org, half / d, to, c );
	else
		VectorCopy( org, c );
	org = c;
	for( i = 0; i < 6; i++ )
	{
		vec3_t q0, q1;

		VectorMA( org, ring[i][0] * half, RI.vright, q0 );
		VectorMA( q0, ring[i][1] * half, RI.vup, q0 );
		VectorMA( org, ring[i + 1][0] * half, RI.vright, q1 );
		VectorMA( q1, ring[i + 1][1] * half, RI.vup, q1 );
		TriColor4f( r, g, b, a );
		TriTexCoord2f( 0.5f, 0.5f );
		TriVertex3f( org[0], org[1], org[2] );
		TriColor4f( r, g, b, 0.0f );
		TriTexCoord2f( 0.5f, 0.5f );
		TriVertex3f( q0[0], q0[1], q0[2] );
		TriTexCoord2f( 0.5f, 0.5f );
		TriVertex3f( q1[0], q1[1], q1[2] );
	}
}

/* The four side planes of the view (normals point inward), as the world
 * DL's chunk test builds them. */
static void LightsFrustum( vec3_t n[4] )
{
	vec3_t fwd, right, up;
	const float fx = ( RI.rvp.fov_x > 1.0f ? RI.rvp.fov_x : 90.0f ) * (float)M_PI_F / 360.0f;
	const float fy = ( RI.rvp.fov_y > 1.0f ? RI.rvp.fov_y : 90.0f ) * (float)M_PI_F / 360.0f;
	const float sx = sinf( fx ), cx = cosf( fx ), sy = sinf( fy ), cy = cosf( fy );
	int i;

	AngleVectors( RI.rvp.viewangles, fwd, right, up );
	for( i = 0; i < 3; i++ )
	{
		n[0][i] = fwd[i] * sx + right[i] * cx;
		n[1][i] = fwd[i] * sx - right[i] * cx;
		n[2][i] = fwd[i] * sy + up[i] * cy;
		n[3][i] = fwd[i] * sy - up[i] * cy;
	}
}

static qboolean LightsSphereVisible( vec3_t n[4], const vec3_t p, float r )
{
	vec3_t d;
	int i;

	VectorSubtract( p, RI.rvp.vieworigin, d );
	for( i = 0; i < 4; i++ )
		if( DotProduct( d, n[i] ) < -r )
			return false;
	return true;
}

void R_GXLightsDraw( void )
{
	const float glow = r_lights_glow.value > 1.0f ? r_lights_glow.value : 1.0f;
	const float halo = bound( 0.0f, r_lights_halo.value, 1.0f );
	const float tw = bound( 0.0f, r_lights_twinkle.value, 1.0f );
	const double t = gp_cl ? gp_cl->time : 0.0;
	int si, i, pass, drawn = 0;
	static qboolean logged;
	vec3_t fr[4];

	if( gc_lights_n <= 0 || r_lights.value <= 0.0f || !tr.whiteTexture )
		return;
	LightsFrustum( fr );
	GL_SetRenderMode( kRenderTransAdd );
	GL_Bind( XASH_TEXTURE0, tr.whiteTexture );
	TriBegin( TRI_TRIANGLES );
	/* Halos first, cores over them. */
	for( pass = 0; pass < 2; pass++ )
	{
		for( si = 0; si < gc_lights_n; si++ )
		{
			const gc_light_string_t *s = &gc_lights[si];
			vec3_t d, p, delta;
			float len;
			int n;

			VectorSubtract( s->b, s->a, d );
			len = VectorLength( d );
			n = (int)( len / s->spacing ) + 1;
			n = bound( 2, n, GC_LIGHTS_MAX_BULBS );
			{
				/* Whole strings off screen cost nothing: the round bulbs are
				 * 18 vertices each through the TriAPI, and drawing every
				 * string every frame took 5.5 ms on the Nuts setup. */
				vec3_t mid;

				VectorMA( s->a, 0.5f, d, mid );
				mid[2] -= s->sag * 0.5f;
				if( !LightsSphereVisible( fr, mid, 0.5f * len + s->sag + s->size * glow * 2.0f ))
					continue;
			}
			for( i = 0; i < n; i++ )
			{
				const float f = (float)i / (float)( n - 1 );
				float c[3], k = 1.0f;

				VectorMA( s->a, f, d, p );
				p[2] -= s->sag * 4.0f * f * ( 1.0f - f );	/* parabola through both ends */
				VectorSubtract( p, RI.rvp.vieworigin, delta );
				if( DotProduct( delta, RI.cull_vforward ) < 0.0f )
					continue;
				if( !LightsSphereVisible( fr, p, s->size * ( pass == 0 ? glow : 1.0f ) * 1.5f ))
					continue;
				R_GXLightsColor( s->palette, i + si * 7, c );
				if( tw > 0.0f )
				{
					/* Per bulb phase and rate from its index: smooth, repeatable. */
					const float ph = (float)(( i * 37 + si * 101 ) % 360 ) * ( M_PI_F / 180.0f );
					const float rate = 0.6f + 0.15f * (float)(( i * 13 + si * 5 ) % 7 );

					k = 1.0f - tw * 0.5f * ( 1.0f + sinf( (float)t * rate + ph ));
				}
				if( pass == 0 )
				{
					if( halo <= 0.0f )
						continue;
					R_GXLightsDot( p, s->size * glow, c[0], c[1], c[2], halo * k );
				}
				else
				{
					/* Core: the colour pushed toward white, as a lit bulb reads. */
					R_GXLightsDot( p, s->size, 0.5f + 0.5f * c[0], 0.5f + 0.5f * c[1], 0.5f + 0.5f * c[2], k );
					drawn++;
				}
			}
		}
	}
	TriEnd();
#if XASH_GAMECUBE
	R_GXEffectsTriEnd();
#endif
	GL_SetRenderMode( kRenderNormal );
	if( !logged && drawn > 0 )
	{
		logged = true;
		gEngfuncs.Con_Reportf( "Xash3D GameCube: lights drew %d bulbs in %d strings\n", drawn, gc_lights_n );
	}
}
