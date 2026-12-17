/*
cl_part.c - particles and tracers
Copyright (C) 2010 Uncle Mike

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.
*/

#include "r_local.h"
#include "r_efx.h"
#include "event_flags.h"
#include "entity_types.h"
#include "triangleapi.h"
#include "pm_local.h"
#include "studio.h"

#if XASH_GAMECUBE
qboolean R_GXCaptureMode( void );
/* -gccapture: no tracer is drawn nearer the lens than this (units along the view). */
#define GC_TRACER_NEAR 96.0f
/* -gccapture: a tracer is at most this wide per unit of depth at its near end (about
 * six pixels across a 640-wide frame), so a round fired past the lens stays a streak. */
#define GC_TRACER_WIDTH_PER_DEPTH 0.012f
#endif

/* A cycle guard for the particle and tracer lists, not a budget: past it the list is cut, and every
 * particle after the cut is lost to the pool for good (it is on neither the active nor the free list).
 * It was 256, the full DoD pool, so a -gccapture pool of 512 (cl_efx.c GC_PARTICLES_CAPTURE) dropped
 * whatever was past the 256th live particle each busy frame and shrank back to 256 within seconds. */
#define GC_PART_LIST_GUARD 8192

/* -gccapture: particles nearer the lens than this are not drawn, and fade in over the next
 * GC_PART_NEAR_FADE units (see CL_DrawParticles). */
#define GC_PART_NEAR_CULL 32.0f
#define GC_PART_NEAR_FADE 32.0f

#if XASH_GAMECUBE
/* Bounded per-particle trace for the first live EFX passes. */
static int gc_part_trace = 48;
#endif

static float   gTracerSize[11] = { 1.5f, 0.5f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f };
static color24 gTracerColors[] =
{
	{ 255, 255, 255 }, // White
	{ 255, 0, 0 },     // Red
	{ 0, 255, 0 },     // Green
	{ 0, 0, 255 },     // Blue
	{ 0, 0, 0 },       // Tracer default, filled in from cvars, etc.
	{ 255, 167, 17 },  // Yellow-orange sparks
	{ 255, 130, 90 },  // Yellowish streaks (garg)
	{ 55, 60, 144 },   // Blue egon streak
	{ 255, 130, 90 },  // More Yellowish streaks (garg)
	{ 255, 140, 90 },  // More Yellowish streaks (garg)
	{ 200, 130, 90 },  // More red streaks (garg)
	{ 255, 120, 70 },  // Darker red streaks (garg)
};

/* Fire and glow particles (explosion and fire ramps, blobs, flickers): drawn added, the rest blended. */
static int R_GCParticleGlows( const particle_t *p )
{
	switch( p->type )
	{
	case pt_fire:
	case pt_explode:
	case pt_explode2:
	case pt_blob:
	case pt_blob2:
		return 1;
	default:
		return 0;
	}
}

/*
================
CL_DrawParticles

update particle color, position, free expired and draw it
================
*/
void GAME_EXPORT CL_DrawParticles( double frametime, particle_t *cl_active_particles, float partsize )
{
	vec3_t right, up;

	if( !cl_active_particles )
		return; // nothing to draw?

	/* Two passes. Pass 0 blends (GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA), as GoldSrc and the GL renderer
	 * draw particles: added, the HL palette's dark blood reds (70-79) and the grey and brown of dust and
	 * debris lit the frame by a few levels at most, so a death's spray barely read against sand or a lit
	 * wall. Pass 1 adds the fire and glow types (R_GCParticleGlows): an explosion's ramps end in near-black
	 * browns, which blended sat on a burst as opaque dark squares (particles A/B on dod_avalanche,
	 * 2026-12-15); added they fade into the fire. Pass 1 also moves every particle, once. */
	GL_Bind( XASH_TEXTURE0, tr.particleTexture );
	// pglTexEnvf( GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE );
	// pglDepthMask( GL_FALSE );

	int vis = GC_GetVisualQuality();
	float capture_scale = 1.0f;
	float near_fade = 1.0f;
#if XASH_GAMECUBE
	/* -gccapture: full size and brightness, and half again as big, like the tracers (CL_DrawTracers): the
	 * capture frame is downscaled after, and at the low-memory 75% a blood or dirt dot was under a pixel. */
	if( R_GXCaptureMode( ))
	{
		vis = 2;
		capture_scale = 1.5f;
	}
#endif
	// Stable low-memory visual modes (G24c):
	// Quality 0 (low-memory/smoke): 50% size, 50% brightness
	// Quality 1 (medium):           75% size, full brightness
	// Quality 2 (high):             100% size, full brightness
	// All particles are drawn but scaled down to avoid visual popping.
	for( int pass = 0; pass < 2; pass++ )
	{
		int guard = 0;

	GL_SetRenderMode( pass ? kRenderTransAdd : kRenderTransTexture );
	/* One GX/TriAPI primitive for the entire particle pass. Opening a quad
	 * primitive per particle needlessly flushes state/FIFO work and made
	 * particle-heavy effects disproportionately expensive on Flipper. */
	/* GX's TriAPI represents quads as a single triangle fan.  That is fine
	 * for one quad, but not for a whole particle list: subsequent particles
	 * would be connected to the first vertex.  Emit a triangle list on GX so
	 * every billboard remains independent while still sharing one primitive
	 * and one GX state setup. */
#if XASH_GAMECUBE
	TriBegin( TRI_TRIANGLES );
#else
	TriBegin( TRI_QUADS );
#endif
	for( particle_t *p = cl_active_particles; p; p = p->next )
	{
		if( ++guard > GC_PART_LIST_GUARD )
		{
			gEngfuncs.Con_Reportf( S_WARN "Xash3D GameCube: CL_DrawParticles cycle broken n=%d\n",
				guard );
			p->next = NULL;
			break;
		}
		if( R_GCParticleGlows( p ) == pass && (( p->type != pt_blob ) || ( p->unused == 255 )))
		{
			float size = partsize; // get initial size of particle

			// scale up to keep particles from disappearing
			size += ( p->org[0] - RI.rvp.vieworigin[0] ) * RI.cull_vforward[0];
			size += ( p->org[1] - RI.rvp.vieworigin[1] ) * RI.cull_vforward[1];
			size += ( p->org[2] - RI.rvp.vieworigin[2] ) * RI.cull_vforward[2];

#if XASH_GAMECUBE
			/* A dot inches from the lens filled a quarter of the frame: dirt and debris
			 * from a soldier's own shots flew past the camera as flat near-black squares
			 * for a frame or two (dod_kalt soldier shot, 9-12 a take once particles drew
			 * blended, #553). In capture, no particle nearer than GC_PART_NEAR_CULL, and
			 * a fade-in over the next GC_PART_NEAR_FADE; elsewhere only the near plane. */
			near_fade = 1.0f;
			if( size < ( capture_scale > 1.0f ? GC_PART_NEAR_CULL : 4.0f ))
				goto gc_part_think;	/* not drawn, still moved */
			if( capture_scale > 1.0f && size < GC_PART_NEAR_CULL + GC_PART_NEAR_FADE )
				near_fade = ( size - GC_PART_NEAR_CULL ) / GC_PART_NEAR_FADE;
#endif
			if( size < 20.0f )
				size = partsize;
			else
				size = partsize + size * 0.002f;

			// Quality-aware particle size: reduce size in low-memory mode instead of skipping
			if( vis == 0 )
				size *= 0.5f;
			else if( vis == 1 )
				size *= 0.75f;
			size *= capture_scale;

			// scale the axes by radius
			VectorScale( RI.cull_vright, size, right );
			VectorScale( RI.cull_vup, size, up );

			p->color = bound( 0, p->color, 255 );
			color24 color = tr.palette[p->color];

			int alpha = 255 * ( p->die - gp_cl->time ) * 16.0f;
			if( alpha > 255 || p->type == pt_static )
				alpha = 255;
#if XASH_GAMECUBE
			alpha = (int)( alpha * near_fade );
#endif

			// Quality-aware particle brightness: reduce brightness in low-memory mode
			float brightness = 1.0f;
			if( vis == 0 )
				brightness = 0.5f;

			// TriColor4ub( LightToTexGamma( color.r ),
			//	LightToTexGamma( color.g ),
			//		LightToTexGamma( color.b ), alpha );
			// TriBrightness( alpha / 255.0f );
			_TriColor4f( brightness * color.r / 255.0f, brightness * color.g / 255.0f, brightness * color.b / 255.0f, alpha / 255.0f );

#if XASH_GAMECUBE
			GC_WatchdogMark( "particle quad" );
			if( gc_part_trace > 0 )
			{
				gc_part_trace--;
				gEngfuncs.Con_Reportf( "Xash3D GameCube: EFX particle quad p=%p type=%d color=%d org=(%.0f,%.0f,%.0f)\n",
					(void *)p, p->type, p->color, p->org[0], p->org[1], p->org[2] );
			}
#endif
			TriTexCoord2f( 0.0f, 1.0f );
			TriVertex3f( p->org[0] - right[0] + up[0], p->org[1] - right[1] + up[1], p->org[2] - right[2] + up[2] );
			TriTexCoord2f( 0.0f, 0.0f );
			TriVertex3f( p->org[0] + right[0] + up[0], p->org[1] + right[1] + up[1], p->org[2] + right[2] + up[2] );
			TriTexCoord2f( 1.0f, 0.0f );
			TriVertex3f( p->org[0] + right[0] - up[0], p->org[1] + right[1] - up[1], p->org[2] + right[2] - up[2] );
			TriTexCoord2f( 1.0f, 1.0f );
			TriVertex3f( p->org[0] - right[0] - up[0], p->org[1] - right[1] - up[1], p->org[2] - right[2] - up[2] );
#if XASH_GAMECUBE
			/* Complete the second triangle of the quad. */
			TriTexCoord2f( 0.0f, 1.0f );
			TriVertex3f( p->org[0] - right[0] + up[0], p->org[1] - right[1] + up[1], p->org[2] - right[2] + up[2] );
			TriTexCoord2f( 1.0f, 0.0f );
			TriVertex3f( p->org[0] + right[0] - up[0], p->org[1] + right[1] - up[1], p->org[2] + right[2] - up[2] );
#endif
			r_stats.c_particle_count++;
		}

#if XASH_GAMECUBE
gc_part_think:
		GC_WatchdogMark( "particle think" );
		if( gc_part_trace > 0 )
		{
			gc_part_trace--;
			gEngfuncs.Con_Reportf( "Xash3D GameCube: EFX particle think p=%p type=%d next=%p\n",
				(void *)p, p->type, (void *)p->next );
		}
#endif
		if( pass == 1 )
			gEngfuncs.CL_ThinkParticle( frametime, p );
	}
	TriEnd();
#if XASH_GAMECUBE
	/* Latch Flipper EFX tris so G291 logs / blit path sees particle emit. */
	R_GXEffectsTriEnd();
#endif
	}
	// pglDepthMask( GL_TRUE );
}

/*
================
CL_CullTracer

check tracer bbox
================
*/
static qboolean CL_CullTracer( particle_t *p, const vec3_t start, const vec3_t end )
{
	// culling is undone in ref_soft
	return false;
}

/*
================
CL_DrawTracers

update tracer color, position, free expired and draw it
================
*/
void GAME_EXPORT CL_DrawTracers( double frametime, particle_t *cl_active_tracers )
{
	vec3_t screenLast, screen;
	vec3_t start, end, delta;

	// update tracer color if this is changed
	/* GameCube: also on the first call. The cvars can arrive without FCVAR_CHANGED, which left the default tracer
	 * colour {0,0,0}: every TE_TRACER drew as a black streak (the dark quads in the Pearl Harbor raid). */
	static qboolean tracer_colors_set;
	if( !tracer_colors_set || FBitSet( tracerred->flags | tracergreen->flags | tracerblue->flags | traceralpha->flags, FCVAR_CHANGED ))
	{
		tracer_colors_set = true;
		color24 *customColors = &gTracerColors[4];
		customColors->r = (byte)( tracerred->value * traceralpha->value * 255 );
		customColors->g = (byte)( tracergreen->value * traceralpha->value * 255 );
		customColors->b = (byte)( tracerblue->value * traceralpha->value * 255 );
		ClearBits( tracerred->flags, FCVAR_CHANGED );
		ClearBits( tracergreen->flags, FCVAR_CHANGED );
		ClearBits( tracerblue->flags, FCVAR_CHANGED );
		ClearBits( traceralpha->flags, FCVAR_CHANGED );
	}

	if( !cl_active_tracers )
		return; // nothing to draw?

	GL_SetRenderMode( kRenderTransAdd );

	if( !TriSpriteTexture( gEngfuncs.GetDefaultSprite( REF_DOT_SPRITE ), 0 ))
	{
#if XASH_GAMECUBE
		/* The lean discs carry no sprites/dot.spr, so every tracer was dropped here. The particle texture is the
		 * same round dot the particles already draw with on Flipper. */
		if( tr.particleTexture )
			GL_Bind( XASH_TEXTURE0, tr.particleTexture );
		else
#endif
		{
#if XASH_GAMECUBE
		static qboolean dot_logged;

		if( !dot_logged )
		{
			dot_logged = true;
			gEngfuncs.Con_Reportf( "Xash3D GameCube: EFX tracers skipped, dot sprite unavailable\n" );
		}
#endif
		return;
		}
	}

	// pglEnable( GL_BLEND );
	// pglBlendFunc( GL_SRC_ALPHA, GL_ONE );
	// pglDisable( GL_ALPHA_TEST );
	// pglDepthMask( GL_FALSE );

	int vis = GC_GetVisualQuality();
#if XASH_GAMECUBE
	/* -gccapture: a tracer must read in the film. The low-memory halving of
	 * width and brightness left beach rounds under a pixel wide and dim, and a
	 * capture frame is downscaled after, so draw them half again as wide. */
	const qboolean capture = R_GXCaptureMode();
	if( capture )
		vis = 2;
#endif

	float gravity = frametime * gp_movevars->gravity;
	float scale = 1.0 - ( frametime * 0.9 );
	if( scale < 0.0f )
		scale = 0.0f;

	{
		int guard = 0;
#if XASH_GAMECUBE
		/* All tracers use the same dot texture and blend state.  Keep one GX
		 * triangle-list submission open for the pass, while retaining each
		 * tracer's independent color and geometry. */
		TriBegin( TRI_TRIANGLES );
#endif

	for( particle_t *p = cl_active_tracers; p; p = p->next )
	{
		float atten = ( p->die - gp_cl->time );
		if( ++guard > GC_PART_LIST_GUARD )
		{
			gEngfuncs.Con_Reportf( S_WARN "Xash3D GameCube: CL_DrawTracers cycle broken n=%d\n",
				guard );
			p->next = NULL;
			break;
		}
		if( atten > 0.1f )
			atten = 0.1f;
#if XASH_GAMECUBE
		if( gc_part_trace > 0 )
		{
			gc_part_trace--;
			gEngfuncs.Con_Reportf( "Xash3D GameCube: EFX tracer p=%p type=%d color=%d next=%p\n",
				(void *)p, p->type, p->color, (void *)p->next );
		}
#endif

		VectorScale( p->vel, ( p->ramp * atten ), delta );
		VectorAdd( p->org, delta, end );
		VectorCopy( p->org, start );

#if XASH_GAMECUBE
		/* -gccapture: a round that passes by the lens is drawn at its world width, so a
		 * tracer starting beside the camera filled a beach shot's top with an orange wedge.
		 * Clip the segment to start at least GC_TRACER_NEAR in front of the eye. */
		float near_depth = 0.0f;
		if( capture )
		{
			const float ds = DotProduct( start, RI.vforward ) - DotProduct( RI.rvp.vieworigin, RI.vforward );
			const float de = DotProduct( end, RI.vforward ) - DotProduct( RI.rvp.vieworigin, RI.vforward );

			near_depth = Q_max( GC_TRACER_NEAR, Q_min( ds, de ));

			if( ds < GC_TRACER_NEAR && de < GC_TRACER_NEAR )
				continue;
			if( ds < GC_TRACER_NEAR )
				VectorLerp( start, ( GC_TRACER_NEAR - ds ) / ( de - ds ), end, start );
			else if( de < GC_TRACER_NEAR )
				VectorLerp( end, ( GC_TRACER_NEAR - de ) / ( ds - de ), start, end );
		}
#endif
		if( !CL_CullTracer( p, start, end ))
		{
			vec3_t verts[4], tmp2;
			vec3_t tmp, normal;
			short  alpha = p->unused;

			// Transform point into screen space
			TriWorldToScreen( start, screen );
			TriWorldToScreen( end, screenLast );

			// build world-space normal to screen-space direction vector
			VectorSubtract( screen, screenLast, tmp );

			// we don't need Z, we're in screen space
			tmp[2] = 0;
			VectorNormalize( tmp );

			// Stable low-memory visual modes (G24c):
			// Quality 0 (low-memory/smoke): 50% size
			// Quality 1 (medium):           75% size
			// Quality 2 (high):             100% size
			float tracer_size = ( p->type >= 0 && p->type < (int)ARRAYSIZE( gTracerSize ))
				? gTracerSize[p->type] : 1.0f;
			if( vis == 0 )
				tracer_size *= 0.5f;
			else if( vis == 1 )
				tracer_size *= 0.75f;
#if XASH_GAMECUBE
			if( capture )
			{
				tracer_size *= 1.5f;
				/* Every s66 round crosses the camera plane between the two lines: one
				 * passing 20-100 units off the lens drew as an orange cone over the frame. */
				tracer_size = Q_min( tracer_size, GC_TRACER_WIDTH_PER_DEPTH * near_depth );
			}
#endif

#if XASH_GAMECUBE
			/* Flipper: the width axis comes from world space, across the streak and the line of sight. The
			 * screen-space build above needs the soft renderer's world-to-screen matrix, which the GX path never
			 * fills, so every tracer came out zero wide and nothing drew. At 320x240 a one-unit streak is also
			 * under a pixel past a hundred units: keep it about a pixel and a half wide (2 * d / 240 per pixel). */
			{
				vec3_t rel;
				float depth;

				VectorSubtract( start, RI.cullorigin, rel );
				depth = DotProduct( rel, RI.cull_vforward );
				if( depth * 0.0125f > tracer_size )
					tracer_size = depth * 0.0125f;
				CrossProduct( delta, rel, normal );
				if( VectorNormalizeLength( normal ) == 0.0f )
					VectorCopy( RI.cull_vup, normal );
				VectorScale( normal, tracer_size, normal );
				(void)tmp2;
			}
#else
			// build point along noraml line (normal is -y, x)
			VectorScale( RI.cull_vup, tmp[0] * tracer_size, normal );
			VectorScale( RI.cull_vright, -tmp[1] * tracer_size, tmp2 );
			VectorSubtract( normal, tmp2, normal );
#endif

			// compute four vertexes
			VectorSubtract( start, normal, verts[0] );
			VectorAdd( start, normal, verts[1] );
#if XASH_GAMECUBE
			/* The far corners from the (possibly clipped) end, not start + delta: with
			 * delta the near-lens clip moved only the start and the quad still ran past the lens. */
			{
				vec3_t seg;

				VectorSubtract( end, start, seg );
				VectorAdd( verts[0], seg, verts[2] );
				VectorAdd( verts[1], seg, verts[3] );
			}
#else
			VectorAdd( verts[0], delta, verts[2] );
			VectorAdd( verts[1], delta, verts[3] );
#endif

			if( p->color < 0 || p->color >= sizeof( gTracerColors ) / sizeof( gTracerColors[0] ))
			{
				p->color = TRACER_COLORINDEX_DEFAULT;
			}

			color24 color = gTracerColors[p->color];
			// Quality-aware tracer brightness: reduce in low-memory mode
			float tracer_brightness = 1.0f;
			if( vis == 0 )
				tracer_brightness = 0.5f;
			// TriColor4ub( color.r, color.g, color.b, p->packedColor );
			{
				float scale = tracer_brightness * ( alpha / 255.0f ) * ( 1.0f / 255.0f );
				_TriColor4f( scale * color.r, scale * color.g, scale * color.b, 1.0f );
			}


#if !XASH_GAMECUBE
			TriBegin( TRI_QUADS );
#endif
			TriTexCoord2f( 0.0f, 0.8f );
			TriVertex3fv( verts[2] );
			TriTexCoord2f( 1.0f, 0.8f );
			TriVertex3fv( verts[3] );
			TriTexCoord2f( 1.0f, 0.0f );
			TriVertex3fv( verts[1] );
#if XASH_GAMECUBE
			TriTexCoord2f( 0.0f, 0.8f );
			TriVertex3fv( verts[2] );
			TriTexCoord2f( 1.0f, 0.0f );
			TriVertex3fv( verts[1] );
#endif
			TriTexCoord2f( 0.0f, 0.0f );
			TriVertex3fv( verts[0] );
#if !XASH_GAMECUBE
			TriEnd();
#endif
		}

		// evaluate position
		VectorMA( p->org, frametime, p->vel, p->org );

		if( p->type == pt_grav )
		{
			p->vel[0] *= scale;
			p->vel[1] *= scale;
			p->vel[2] -= gravity;

			p->unused = 255 * ( p->die - gp_cl->time ) * 2;
			if( p->unused > 255 )
				p->unused = 255;
			if( p->unused < 0 )
				p->unused = 0;
		}
		else if( p->type == pt_slowgrav )
		{
			p->vel[2] = gravity * 0.05;
		}
	}
	#if XASH_GAMECUBE
		TriEnd();
		/* close the effects pipe as the particle pass does, so the next draw gets its own state */
		R_GXEffectsTriEnd();
	#endif
	}

	// pglDepthMask( GL_TRUE );
}

/*
===============
CL_DrawParticlesExternal

allow to draw effects from custom renderer
===============
*/
void GAME_EXPORT CL_DrawParticlesExternal( const ref_viewpass_t *rvp, qboolean trans_pass, float frametime )
{
	ref_instance_t oldRI = RI;

	R_SetupRefParams( rvp );
	R_SetupFrustum();

	// setup PVS for frame
	memcpy( RI.visbytes, tr.visbytes, gpGlobals->visbytes );
	tr.frametime = frametime;

	gEngfuncs.CL_DrawEFX( frametime, trans_pass );

	// restore internal state
	RI = oldRI;
}
