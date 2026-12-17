/*
gl_studio.c - studio model renderer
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
#if XASH_GAMECUBE
qboolean Mod_GCAramLightmapActive( void );
qboolean Mod_GCLightPointsActive( const model_t *world );
extern int r_gc_light_path;
extern float r_gc_light_frac;
extern void GC_ProfMark( const char *name );
#define R_STUDIO_PROF( name ) GC_ProfMark( name )
#else
#define R_STUDIO_PROF( name )
#endif
#include "xash3d_mathlib.h"
#include "const.h"
#include "r_studioint.h"
#include "triangleapi.h"
#include "studio.h"
#include "pm_local.h"

#define EVENT_CLIENT    5000    // less than this value it's a server-side studio events
#define MAX_LOCALLIGHTS 4

typedef struct
{
	char    name[MAX_OSPATH];
	char    modelname[MAX_OSPATH];
	model_t *model;
} player_model_t;

CVAR_DEFINE_AUTO( r_shadows, "0", 0, "draw ugly shadows" );

typedef struct sortedmesh_s
{
	mstudiomesh_t *mesh;
	int           flags;                    // face flags
} sortedmesh_t;

#if XASH_LOW_MEMORY
	#undef MAXSTUDIOVERTS
	#define MAXSTUDIOVERTS 1024
#endif

typedef struct
{
	double         time;
	double         frametime;
	int            framecount;              // studio framecount
	qboolean       interpolate;
	int            rendermode;
	float          blend;                   // blend value

	// bones
	matrix3x4      rotationmatrix;
	matrix3x4      bonestransform[MAXSTUDIOBONES];
	matrix3x4      lighttransform[MAXSTUDIOBONES];

	// boneweighting stuff
	matrix3x4      worldtransform[MAXSTUDIOBONES];

	// cached bones
	matrix3x4      cached_bonestransform[MAXSTUDIOBONES];
	matrix3x4      cached_lighttransform[MAXSTUDIOBONES];
	char           cached_bonenames[MAXSTUDIOBONES][32];
	int            cached_numbones;                 // number of bones in cache

	sortedmesh_t   meshes[MAXSTUDIOMESHES];         // sorted meshes
	vec3_t         verts[MAXSTUDIOVERTS];
	vec3_t         norms[MAXSTUDIOVERTS];

	// lighting state
	float          ambientlight;
	float          shadelight;
	vec3_t         lightvec;                    // averaging light direction
	vec3_t         lightspot;                   // shadow spot
	vec3_t         lightcolor;                  // averaging lightcolor
	vec3_t         blightvec[MAXSTUDIOBONES];   // bone light vecs
	vec3_t         lightvalues[MAXSTUDIOVERTS]; // precomputed lightvalues per each shared vertex of submodel

	// chrome stuff
	vec3_t         chrome_origin;
	vec2_t         chrome[MAXSTUDIOVERTS];      // texture coords for surface normals
	vec3_t         chromeright[MAXSTUDIOBONES]; // chrome vector "right" in bone reference frames
	vec3_t         chromeup[MAXSTUDIOBONES];    // chrome vector "up" in bone reference frames
	int            chromeage[MAXSTUDIOBONES];   // last time chrome vectors were updated

	// glowshell stuff
	int            normaltable[MAXSTUDIOVERTS];     // glowshell uses this

	// elights cache
	int            numlocallights;
	int            lightage[MAXSTUDIOBONES];
	dlight_t       *locallight[MAX_LOCALLIGHTS];
	uint           locallightcolor[MAX_LOCALLIGHTS][3];
	vec4_t         lightpos[MAXSTUDIOVERTS][MAX_LOCALLIGHTS];
	vec3_t         lightbonepos[MAXSTUDIOBONES][MAX_LOCALLIGHTS];
	float          locallightR2[MAX_LOCALLIGHTS];

	// playermodels
	player_model_t player_models[MAX_CLIENTS];
} studio_draw_state_t;

// studio-related cvars
CVAR_DEFINE_AUTO( r_studio_sort_textures, "0", FCVAR_GLCONFIG, "change draw order for additive meshes" );
static cvar_t *cl_righthand = NULL;
static CVAR_DEFINE_AUTO( r_gc_aim_yaw_flip, "0", 0, "DoD aim grid: mirror the torso yaw row (test)" );
static CVAR_DEFINE_AUTO( r_looks, "1", 0, "film actors and grunts wear their own uniform shade (rendercolor / 128); 0 = all alike" );
static CVAR_DEFINE_AUTO( r_film_footslope, "1", 0, "film actors' feet stand on uneven ground (0 = one flat floor; -gcnofootslope also turns it off)" );

static r_studio_interface_t *pStudioDraw;
static studio_draw_state_t  g_studio;                   // global studio state

// global variables
static qboolean m_fDoRemap;
static mstudiomodel_t *m_pSubModel;
// mesh offsets are relative to this: the header, or (GameCube) the model's
// blob fetched from its ARAM mesh pack
static byte *m_pSubModelBase;
static mstudiobodyparts_t *m_pBodyPart;
static player_info_t *m_pPlayerInfo;
static studiohdr_t *m_pStudioHeader;
static float m_flGaitMovement;
static int g_nTopColor, g_nBottomColor;	// remap colors
static int g_nFaceFlags, g_nForceFaceFlags;

/*
====================
R_StudioInit

====================
*/
void R_StudioInit( void )
{
	Matrix3x4_LoadIdentity( g_studio.rotationmatrix );

	// g-cont. cvar disabled by Valve
//	gEngfuncs.Cvar_RegisterVariable( &r_shadows );

	gEngfuncs.Cvar_RegisterVariable( &r_gc_aim_yaw_flip );
	gEngfuncs.Cvar_RegisterVariable( &r_film_footslope );
	gEngfuncs.Cvar_RegisterVariable( &r_looks );
	g_studio.interpolate = true;
	g_studio.framecount = 0;
	m_fDoRemap = false;
}

/*
================
R_StudioSetupTimings

init current time for a given model
================
*/
static void R_StudioSetupTimings( void )
{
	if( FBitSet( RI.rvp.flags, RF_DRAW_WORLD ))
	{
		// synchronize with server time
		g_studio.time = gp_cl->time;
		g_studio.frametime = gp_cl->time - gp_cl->oldtime;
	}
	else
	{
		// menu stuff
		g_studio.time = gp_host->realtime;
		g_studio.frametime = gp_host->frametime;
	}
}

/*
================
R_AllowFlipViewModel

should a flip the viewmodel if cl_righthand is set to 1
================
*/
static qboolean R_AllowFlipViewModel( cl_entity_t *e )
{
	if( cl_righthand && cl_righthand->value > 0 )
	{
		if( e == tr.viewent )
			return true;
	}

	return false;
}

/*
================
R_StudioComputeBBox

Compute a full bounding box for current sequence
================
*/
static qboolean R_StudioComputeBBox( vec3_t bbox[8] )
{
	vec3_t      studio_mins, studio_maxs;
	vec3_t      mins, maxs, p1, p2;
	cl_entity_t *e = RI.currententity;

	if( !m_pStudioHeader )
		return false;

	// check if we have valid mins\maxs
	if( !VectorIsNull( RI.currentmodel->mins ) && !VectorIsNull( RI.currentmodel->maxs ))
	{
		// clipping bounding box
		VectorCopy( RI.currentmodel->mins, mins );
		VectorCopy( RI.currentmodel->maxs, maxs );
	}
	else
	{
		ClearBounds( mins, maxs );
	}

	// check sequence range
	if( e->curstate.sequence < 0 || e->curstate.sequence >= m_pStudioHeader->numseq )
		e->curstate.sequence = 0;

	mstudioseqdesc_t *pseqdesc = (mstudioseqdesc_t *)((byte *)m_pStudioHeader + m_pStudioHeader->seqindex ) + e->curstate.sequence;

	// add sequence box to the model box
	AddPointToBounds( pseqdesc->bbmin, mins, maxs );
	AddPointToBounds( pseqdesc->bbmax, mins, maxs );
	ClearBounds( studio_mins, studio_maxs );

	// compute a full bounding box
	for( int i = 0; i < 8; i++ )
	{
		p1[0] = ( i & 1 ) ? mins[0] : maxs[0];
		p1[1] = ( i & 2 ) ? mins[1] : maxs[1];
		p1[2] = ( i & 4 ) ? mins[2] : maxs[2];

		Matrix3x4_VectorTransform( g_studio.rotationmatrix, p1, p2 );
		AddPointToBounds( p2, studio_mins, studio_maxs );
		if( bbox )
			VectorCopy( p2, bbox[i] );
	}

#if XASH_GAMECUBE
	/* Frustum test as the stock renderers do it (R_CullModel is a stub here,
	 * so every model in the PVS was skinned and drawn, even behind the view).
	 * A sphere around the box, with a margin for animation past it. */
	if( !bbox && GC_UseGxWorldDraw( ))
	{
		const float tx = tanf( ( RI.rvp.fov_x > 1.0f ? RI.rvp.fov_x : 90.0f ) * (float)M_PI_F / 360.0f );
		const float ty = tanf( ( RI.rvp.fov_y > 1.0f ? RI.rvp.fov_y : 90.0f ) * (float)M_PI_F / 360.0f );
		vec3_t center, half, d;
		float radius, depth;

		VectorAverage( studio_mins, studio_maxs, center );
		VectorSubtract( studio_maxs, center, half );
		radius = VectorLength( half ) + 16.0f;
		VectorSubtract( center, RI.rvp.vieworigin, d );
		depth = DotProduct( d, RI.vforward );
		if( depth < -radius
			|| fabsf( DotProduct( d, RI.vright )) - depth * tx > radius * sqrtf( 1.0f + tx * tx )
			|| fabsf( DotProduct( d, RI.vup )) - depth * ty > radius * sqrtf( 1.0f + ty * ty ))
		{
			/* A film vehicle culled here: once a second, with what the test saw (ep02 s125). */
			if( e && e->curstate.iuser4 == 0x46494C4D && RI.currentmodel
				&& ( Q_stristr( RI.currentmodel->name, "models/film/" ) || Q_stristr( RI.currentmodel->name, "mapmodels/" )))
			{
				static double next_log;
				const double now = gEngfuncs.pfnTime ? gEngfuncs.pfnTime( ) : 0.0;

				if( now >= next_log || now + 2.0 < next_log )
				{
					next_log = now + 1.0;
					gEngfuncs.Con_Reportf( "Xash3D GameCube: film prop %d %s culled by the studio frustum: box (%.0f %.0f %.0f)-(%.0f %.0f %.0f) model (%.0f %.0f %.0f)-(%.0f %.0f %.0f) depth %.0f radius %.0f fov %.1f/%.1f eye (%.0f %.0f %.0f)\n",
						e->index, RI.currentmodel->name, studio_mins[0], studio_mins[1], studio_mins[2], studio_maxs[0],
						studio_maxs[1], studio_maxs[2], mins[0], mins[1], mins[2], maxs[0], maxs[1], maxs[2], depth, radius,
						RI.rvp.fov_x, RI.rvp.fov_y, RI.rvp.vieworigin[0], RI.rvp.vieworigin[1], RI.rvp.vieworigin[2] );
				}
			}
			return false;
		}
	}
#endif
	if( !bbox && R_CullModel( e, studio_mins, studio_maxs ))
		return false;  // model culled
	return true;           // visible
}

static void R_StudioComputeSkinMatrix( mstudioboneweight_t *boneweights, matrix3x4 result )
{
	float flWeight0, flWeight1, flWeight2, flWeight3;
	int   numbones = 0;
	float flTotal;

	for( int i = 0; i < MAXSTUDIOBONEWEIGHTS; i++ )
	{
		if( boneweights->bone[i] != -1 )
			numbones++;
	}

	if( numbones == 4 )
	{
		vec4_t *boneMat0 = (vec4_t *)g_studio.worldtransform[boneweights->bone[0]];
		vec4_t *boneMat1 = (vec4_t *)g_studio.worldtransform[boneweights->bone[1]];
		vec4_t *boneMat2 = (vec4_t *)g_studio.worldtransform[boneweights->bone[2]];
		vec4_t *boneMat3 = (vec4_t *)g_studio.worldtransform[boneweights->bone[3]];
		flWeight0 = boneweights->weight[0] / 255.0f;
		flWeight1 = boneweights->weight[1] / 255.0f;
		flWeight2 = boneweights->weight[2] / 255.0f;
		flWeight3 = boneweights->weight[3] / 255.0f;
		flTotal = flWeight0 + flWeight1 + flWeight2 + flWeight3;

		if( flTotal < 1.0f )
			flWeight0 += 1.0f - flTotal;                    // compensate rounding error

		result[0][0] = boneMat0[0][0] * flWeight0 + boneMat1[0][0] * flWeight1 + boneMat2[0][0] * flWeight2 + boneMat3[0][0] * flWeight3;
		result[0][1] = boneMat0[0][1] * flWeight0 + boneMat1[0][1] * flWeight1 + boneMat2[0][1] * flWeight2 + boneMat3[0][1] * flWeight3;
		result[0][2] = boneMat0[0][2] * flWeight0 + boneMat1[0][2] * flWeight1 + boneMat2[0][2] * flWeight2 + boneMat3[0][2] * flWeight3;
		result[0][3] = boneMat0[0][3] * flWeight0 + boneMat1[0][3] * flWeight1 + boneMat2[0][3] * flWeight2 + boneMat3[0][3] * flWeight3;
		result[1][0] = boneMat0[1][0] * flWeight0 + boneMat1[1][0] * flWeight1 + boneMat2[1][0] * flWeight2 + boneMat3[1][0] * flWeight3;
		result[1][1] = boneMat0[1][1] * flWeight0 + boneMat1[1][1] * flWeight1 + boneMat2[1][1] * flWeight2 + boneMat3[1][1] * flWeight3;
		result[1][2] = boneMat0[1][2] * flWeight0 + boneMat1[1][2] * flWeight1 + boneMat2[1][2] * flWeight2 + boneMat3[1][2] * flWeight3;
		result[1][3] = boneMat0[1][3] * flWeight0 + boneMat1[1][3] * flWeight1 + boneMat2[1][3] * flWeight2 + boneMat3[1][3] * flWeight3;
		result[2][0] = boneMat0[2][0] * flWeight0 + boneMat1[2][0] * flWeight1 + boneMat2[2][0] * flWeight2 + boneMat3[2][0] * flWeight3;
		result[2][1] = boneMat0[2][1] * flWeight0 + boneMat1[2][1] * flWeight1 + boneMat2[2][1] * flWeight2 + boneMat3[2][1] * flWeight3;
		result[2][2] = boneMat0[2][2] * flWeight0 + boneMat1[2][2] * flWeight1 + boneMat2[2][2] * flWeight2 + boneMat3[2][2] * flWeight3;
		result[2][3] = boneMat0[2][3] * flWeight0 + boneMat1[2][3] * flWeight1 + boneMat2[2][3] * flWeight2 + boneMat3[2][3] * flWeight3;
	}
	else if( numbones == 3 )
	{
		vec4_t *boneMat0 = (vec4_t *)g_studio.worldtransform[boneweights->bone[0]];
		vec4_t *boneMat1 = (vec4_t *)g_studio.worldtransform[boneweights->bone[1]];
		vec4_t *boneMat2 = (vec4_t *)g_studio.worldtransform[boneweights->bone[2]];
		flWeight0 = boneweights->weight[0] / 255.0f;
		flWeight1 = boneweights->weight[1] / 255.0f;
		flWeight2 = boneweights->weight[2] / 255.0f;
		flTotal = flWeight0 + flWeight1 + flWeight2;

		if( flTotal < 1.0f )
			flWeight0 += 1.0f - flTotal;                    // compensate rounding error

		result[0][0] = boneMat0[0][0] * flWeight0 + boneMat1[0][0] * flWeight1 + boneMat2[0][0] * flWeight2;
		result[0][1] = boneMat0[0][1] * flWeight0 + boneMat1[0][1] * flWeight1 + boneMat2[0][1] * flWeight2;
		result[0][2] = boneMat0[0][2] * flWeight0 + boneMat1[0][2] * flWeight1 + boneMat2[0][2] * flWeight2;
		result[0][3] = boneMat0[0][3] * flWeight0 + boneMat1[0][3] * flWeight1 + boneMat2[0][3] * flWeight2;
		result[1][0] = boneMat0[1][0] * flWeight0 + boneMat1[1][0] * flWeight1 + boneMat2[1][0] * flWeight2;
		result[1][1] = boneMat0[1][1] * flWeight0 + boneMat1[1][1] * flWeight1 + boneMat2[1][1] * flWeight2;
		result[1][2] = boneMat0[1][2] * flWeight0 + boneMat1[1][2] * flWeight1 + boneMat2[1][2] * flWeight2;
		result[1][3] = boneMat0[1][3] * flWeight0 + boneMat1[1][3] * flWeight1 + boneMat2[1][3] * flWeight2;
		result[2][0] = boneMat0[2][0] * flWeight0 + boneMat1[2][0] * flWeight1 + boneMat2[2][0] * flWeight2;
		result[2][1] = boneMat0[2][1] * flWeight0 + boneMat1[2][1] * flWeight1 + boneMat2[2][1] * flWeight2;
		result[2][2] = boneMat0[2][2] * flWeight0 + boneMat1[2][2] * flWeight1 + boneMat2[2][2] * flWeight2;
		result[2][3] = boneMat0[2][3] * flWeight0 + boneMat1[2][3] * flWeight1 + boneMat2[2][3] * flWeight2;
	}
	else if( numbones == 2 )
	{
		vec4_t *boneMat0 = (vec4_t *)g_studio.worldtransform[boneweights->bone[0]];
		vec4_t *boneMat1 = (vec4_t *)g_studio.worldtransform[boneweights->bone[1]];
		flWeight0 = boneweights->weight[0] / 255.0f;
		flWeight1 = boneweights->weight[1] / 255.0f;
		flTotal = flWeight0 + flWeight1;

		if( flTotal < 1.0f )
			flWeight0 += 1.0f - flTotal;                    // compensate rounding error

		result[0][0] = boneMat0[0][0] * flWeight0 + boneMat1[0][0] * flWeight1;
		result[0][1] = boneMat0[0][1] * flWeight0 + boneMat1[0][1] * flWeight1;
		result[0][2] = boneMat0[0][2] * flWeight0 + boneMat1[0][2] * flWeight1;
		result[0][3] = boneMat0[0][3] * flWeight0 + boneMat1[0][3] * flWeight1;
		result[1][0] = boneMat0[1][0] * flWeight0 + boneMat1[1][0] * flWeight1;
		result[1][1] = boneMat0[1][1] * flWeight0 + boneMat1[1][1] * flWeight1;
		result[1][2] = boneMat0[1][2] * flWeight0 + boneMat1[1][2] * flWeight1;
		result[1][3] = boneMat0[1][3] * flWeight0 + boneMat1[1][3] * flWeight1;
		result[2][0] = boneMat0[2][0] * flWeight0 + boneMat1[2][0] * flWeight1;
		result[2][1] = boneMat0[2][1] * flWeight0 + boneMat1[2][1] * flWeight1;
		result[2][2] = boneMat0[2][2] * flWeight0 + boneMat1[2][2] * flWeight1;
		result[2][3] = boneMat0[2][3] * flWeight0 + boneMat1[2][3] * flWeight1;
	}
	else
	{
		Matrix3x4_Copy( result, g_studio.worldtransform[boneweights->bone[0]] );
	}
}

/*
===============
pfnGetCurrentEntity

===============
*/
static cl_entity_t *pfnGetCurrentEntity( void )
{
	return RI.currententity;
}

/*
===============
pfnPlayerInfo

===============
*/
player_info_t *pfnPlayerInfo( int index )
{
	if( !FBitSet( RI.rvp.flags, RF_DRAW_WORLD ))
		index = -1;

	return gEngfuncs.pfnPlayerInfo( index );
}

/*
===============
pfnGetPlayerState

===============
*/
static entity_state_t *R_StudioGetPlayerState( int index )
{
	if( !FBitSet( RI.rvp.flags, RF_DRAW_WORLD ))
		return &RI.currententity->curstate;

	return gEngfuncs.pfnGetPlayerState( index );
}

/*
===============
pfnGetEngineTimes

===============
*/
static void pfnGetEngineTimes( int *framecount, double *current, double *old )
{
	if( framecount )
		*framecount = tr.realframecount;
	if( current )
		*current = gp_cl->time;
	if( old )
		*old = gp_cl->oldtime;
}

/*
===============
pfnGetViewInfo

===============
*/
static void pfnGetViewInfo( float *origin, float *upv, float *rightv, float *forwardv )
{
	if( origin )
		VectorCopy( RI.rvp.vieworigin, origin );
	if( forwardv )
		VectorCopy( RI.vforward, forwardv );
	if( rightv )
		VectorCopy( RI.vright, rightv );
	if( upv )
		VectorCopy( RI.vup, upv );
}

/*
===============
pfnGetModelCounters

===============
*/
static void pfnGetModelCounters( int **s, int **a )
{
	*s = &g_studio.framecount;
	*a = &r_stats.c_studio_models_drawn;
}

/*
===============
pfnStudioGetBoneTransform

===============
*/
static float ****pfnStudioGetBoneTransform( void )
{
	return (float ****)g_studio.bonestransform;
}

/*
===============
pfnStudioGetLightTransform

===============
*/
static float ****pfnStudioGetLightTransform( void )
{
	return (float ****)g_studio.lighttransform;
}

/*
===============
pfnStudioGetRotationMatrix

===============
*/
static float ***pfnStudioGetRotationMatrix( void )
{
	return (float ***)g_studio.rotationmatrix;
}

/*
====================
StudioPlayerBlend

====================
*/
static void R_StudioPlayerBlend( mstudioseqdesc_t *pseqdesc, int *pBlend, float *pPitch )
{
	// calc up/down pointing
	*pBlend = ( *pPitch * 3.0f );

#if XASH_GAMECUBE
	// DoD player models author the aim range high to low (blend XR 45 -45).
	// The stock bounds test assumes start < end, so every pitch fell into
	// the first or second branch and the aim was 0 or 255, never between.
	// Walk the range in whichever direction the model gives it.
	if( pseqdesc->blendstart[0] > pseqdesc->blendend[0] )
	{
		float b = *pPitch * 3.0f;
		float lo = pseqdesc->blendend[0], hi = pseqdesc->blendstart[0];

		if( b > hi )
		{
			*pPitch -= hi / 3.0f;
			*pBlend = 0;
		}
		else if( b < lo )
		{
			*pPitch -= lo / 3.0f;
			*pBlend = 255;
		}
		else
		{
			*pBlend = (int)( 255.0f * ( hi - b ) / ( hi - lo ));
			*pPitch = 0.0f;
		}
		return;
	}
#endif

	if( *pBlend < pseqdesc->blendstart[0] )
	{
		*pPitch -= pseqdesc->blendstart[0] / 3.0f;
		*pBlend = 0;
	}
	else if( *pBlend > pseqdesc->blendend[0] )
	{
		*pPitch -= pseqdesc->blendend[0] / 3.0f;
		*pBlend = 255;
	}
	else
	{
		if( pseqdesc->blendend[0] - pseqdesc->blendstart[0] < 0.1f ) // catch qc error
			*pBlend = 127;
		else
			*pBlend = 255 * ( *pBlend - pseqdesc->blendstart[0] ) / ( pseqdesc->blendend[0] - pseqdesc->blendstart[0] );
		*pPitch = 0.0f;
	}
}

/*
====================
R_StudioLerpMovement

====================
*/
void GAME_EXPORT R_StudioLerpMovement( cl_entity_t *e, double time, vec3_t origin, vec3_t angles )
{
	float f = 1.0f;

	// don't do it if the goalstarttime hasn't updated in a while.
	// NOTE: Because we need to interpolate multiplayer characters, the interpolation time limit
	// was increased to 1.0 s., which is 2x the max lag we are accounting for.
	if( g_studio.interpolate && ( time < e->curstate.animtime + 1.0f ) && ( e->curstate.animtime != e->latched.prevanimtime ))
		f = ( time - e->curstate.animtime ) / ( e->curstate.animtime - e->latched.prevanimtime );

	// Con_Printf( "%4.2f %.2f %.2f\n", f, e->curstate.animtime, g_studio.time );
	VectorLerp( e->latched.prevorigin, f, e->curstate.origin, origin );

	if( !VectorCompareEpsilon( e->curstate.angles, e->latched.prevangles, ON_EPSILON ))
	{
		vec4_t q, q1, q2;

		AngleQuaternion( e->curstate.angles, q1, false );
		AngleQuaternion( e->latched.prevangles, q2, false );
		QuaternionSlerp( q2, q1, f, q );
		QuaternionAngle( q, angles );
	}
	else
		VectorCopy( e->curstate.angles, angles );
}

#if XASH_GAMECUBE
/*
====================
R_GXViewModelPinned

G157 pins the gun to the eye on routes with no V_CalcRefdef: HL New Game's
bounded view and the Lost Coast CapFaces still. Everywhere else the client
(or cl_view.c, when the client leaves it) poses it the retail GoldSrc way.
====================
*/
static qboolean R_GXViewModelPinned( void )
{
	return gEngfuncs.Sys_CheckParm( "-gcnewgame" ) || gEngfuncs.Sys_CheckParm( "-gccapfacessmoke" );
}
#endif

/*
====================
StudioSetUpTransform

====================
*/
static void R_StudioSetUpTransform( cl_entity_t *e )
{
	vec3_t origin = Vec3( e->origin );
	vec3_t angles = Vec3( e->angles );

	// interpolate monsters position (moved into UpdateEntityFields by user request)
	if( e->curstate.movetype == MOVETYPE_STEP && !FBitSet( gp_host->features, ENGINE_COMPUTE_STUDIO_LERP ))
	{
		R_StudioLerpMovement( e, g_studio.time, origin, angles );
	}

	if( !FBitSet( gp_host->features, ENGINE_COMPENSATE_QUAKE_BUG ))
	{
#if XASH_GAMECUBE
		/* G157: pinned viewmodels use engine viewangles as-is (no client
		 * CalcRefdef). A retail pose carries the client's negated pitch. */
		if( e != tr.viewent || !R_GXViewModelPinned( ))
#endif
			angles[PITCH] = -angles[PITCH]; // stupid quake bug
	}

	// don't rotate clients, only aim
	if( e->player )
		angles[PITCH] = 0.0f;

	Matrix3x4_CreateFromEntity( g_studio.rotationmatrix, angles, origin, 1.0f );

	if( tr.fFlipViewModel )
	{
		g_studio.rotationmatrix[0][1] = -g_studio.rotationmatrix[0][1];
		g_studio.rotationmatrix[1][1] = -g_studio.rotationmatrix[1][1];
		g_studio.rotationmatrix[2][1] = -g_studio.rotationmatrix[2][1];
	}
}

/*
====================
StudioEstimateFrame

====================
*/
float GAME_EXPORT R_StudioEstimateFrame( cl_entity_t *e, mstudioseqdesc_t *pseqdesc, double time )
{
	double dfdt, f;

	if( g_studio.interpolate )
	{
		if( time < e->curstate.animtime )
			dfdt = 0.0;
		else
			dfdt = ( time - e->curstate.animtime ) * e->curstate.framerate * pseqdesc->fps;
	}
	else
		dfdt = 0;

	if( pseqdesc->numframes <= 1 )
		f = 0.0;
	else
		f = ( e->curstate.frame * ( pseqdesc->numframes - 1 )) / 256.0;

	f += dfdt;

	if( pseqdesc->flags & STUDIO_LOOPING )
	{
		if( pseqdesc->numframes > 1 )
			f -= (int)( f / ( pseqdesc->numframes - 1 )) * ( pseqdesc->numframes - 1 );
		if( f < 0 )
			f += ( pseqdesc->numframes - 1 );
	}
	else
	{
		if( f >= pseqdesc->numframes - 1.001 )
			f = pseqdesc->numframes - 1.001;
		if( f < 0.0 )
			f = 0.0;
	}
	return f;
}

/*
====================
StudioEstimateInterpolant

====================
*/
static float R_StudioEstimateInterpolant( cl_entity_t *e )
{
	float dadt = 1.0f;

	if( g_studio.interpolate && ( e->curstate.animtime >= e->latched.prevanimtime + 0.01f ))
	{
		dadt = ( g_studio.time - e->curstate.animtime ) / 0.1f;
		if( dadt > 2.0f )
			dadt = 2.0f;
	}

	return dadt;
}

/*
====================
StudioFxTransform

====================
*/
static void R_StudioFxTransform( cl_entity_t *ent, matrix3x4 transform )
{
	switch( ent->curstate.renderfx )
	{
	case kRenderFxDistort:
	case kRenderFxHologram:
		if( !gEngfuncs.COM_RandomLong( 0, 49 ))
		{
			int axis = gEngfuncs.COM_RandomLong( 0, 1 );

			if( axis == 1 )
				axis = 2;         // choose between x & z
			VectorScale( transform[axis], gEngfuncs.COM_RandomFloat( 1.0f, 1.484f ), transform[axis] );
		}
		else if( !gEngfuncs.COM_RandomLong( 0, 49 ))
		{
			float offset;
			int   axis = gEngfuncs.COM_RandomLong( 0, 1 );

			if( axis == 1 )
				axis = 2;         // choose between x & z
			offset = gEngfuncs.COM_RandomFloat( -10.0f, 10.0f );
			transform[gEngfuncs.COM_RandomLong( 0, 2 )][3] += offset;
		}
		break;
	case kRenderFxExplode:
	{
		float scale;

		scale = 1.0f + ( g_studio.time - ent->curstate.animtime ) * 10.0f;
		if( scale > 2.0f )
			scale = 2.0f;                    // don't blow up more than 200%

		transform[0][1] *= scale;
		transform[1][1] *= scale;
		transform[2][1] *= scale;
	}
	break;
	}
}

/*
====================
StudioCalcBoneAdj

====================
*/
static void R_StudioCalcBoneAdj( float dadt, float *adj, const byte *pcontroller1, const byte *pcontroller2, byte mouthopen )
{
	mstudiobonecontroller_t *pbonecontroller;
	float value = 0.0f;
	int   i, j;

	pbonecontroller = (mstudiobonecontroller_t *)((byte *)m_pStudioHeader + m_pStudioHeader->bonecontrollerindex );

	for( j = 0; j < m_pStudioHeader->numbonecontrollers; j++ )
	{
		i = pbonecontroller[j].index;

		if( i == STUDIO_MOUTH )
		{
			// mouth hardcoded at controller 4
			value = (float)mouthopen / 64.0f;
			value = bound( 0.0f, value, 1.0f );
			value = ( 1.0f - value ) * pbonecontroller[j].start + value * pbonecontroller[j].end;
		}
		else if( i < 4 )
		{
			// check for 360% wrapping
			if( FBitSet( pbonecontroller[j].type, STUDIO_RLOOP ))
			{
				if( abs( pcontroller1[i] - pcontroller2[i] ) > 128 )
				{
					int a = ( pcontroller1[i] + 128 ) % 256;
					int b = ( pcontroller2[i] + 128 ) % 256;
					value = (( a * dadt ) + ( b * ( 1.0f - dadt )) - 128 ) * ( 360.0f / 256.0f ) + pbonecontroller[j].start;
				}
				else
				{
					value = (( pcontroller1[i] * dadt + ( pcontroller2[i] ) * ( 1.0f - dadt ))) * ( 360.0f / 256.0f ) + pbonecontroller[j].start;
				}
			}
			else
			{
				value = ( pcontroller1[i] * dadt + pcontroller2[i] * ( 1.0f - dadt )) / 255.0f;
				value = bound( 0.0f, value, 1.0f );
				value = ( 1.0f - value ) * pbonecontroller[j].start + value * pbonecontroller[j].end;
			}
		}

		switch( pbonecontroller[j].type & STUDIO_TYPES )
		{
		case STUDIO_XR:
		case STUDIO_YR:
		case STUDIO_ZR:
			adj[j] = DEG2RAD( value );
			break;
		case STUDIO_X:
		case STUDIO_Y:
		case STUDIO_Z:
			adj[j] = value;
			break;
		}
	}
}

/*
====================
StudioCalcRotations

====================
*/
static void R_StudioCalcRotations( cl_entity_t *e, float pos[][3], vec4_t *q, mstudioseqdesc_t *pseqdesc, mstudioanim_t *panim, float f )
{
	int           i, frame;
	float         adj[MAXSTUDIOCONTROLLERS];
	float         s, dadt;
	mstudiobone_t *pbone;

	// bah, fix this bug with changing sequences too fast
	if( f > pseqdesc->numframes - 1 )
	{
		f = 0.0f;
	}
	else if( f < -0.01f )
	{
		// BUG ( somewhere else ) but this code should validate this data.
		// This could cause a crash if the frame # is negative, so we'll go ahead
		// and clamp it here
		f = -0.01f;
	}

	frame = (int)f;

	dadt = R_StudioEstimateInterpolant( e );
	s = ( f - frame );

	// add in programtic controllers
	pbone = (mstudiobone_t *)((byte *)m_pStudioHeader + m_pStudioHeader->boneindex );

	R_StudioCalcBoneAdj( dadt, adj, e->curstate.controller, e->latched.prevcontroller, e->mouth.mouthopen );

	for( i = 0; i < m_pStudioHeader->numbones; i++, pbone++, panim++ )
		R_StudioCalcBones( frame, s, pbone, panim, adj, pos[i], q[i] );

	if( pseqdesc->motiontype & STUDIO_X )
		pos[pseqdesc->motionbone][0] = 0.0f;
	if( pseqdesc->motiontype & STUDIO_Y )
		pos[pseqdesc->motionbone][1] = 0.0f;
	if( pseqdesc->motiontype & STUDIO_Z )
		pos[pseqdesc->motionbone][2] = 0.0f;
}

/*
====================
StudioCalcGridBlend

Day of Defeat (and Counter-Strike) player sequences carry 9 animations: a
3 x 3 grid, torso yaw along the row (blending[0]) and aim pitch down the
column (blending[1]); 0-127 runs from the first cell to the middle one,
128-255 from the middle to the last. The player models have no bone
controllers, so this grid is the only torso twist they have. Sequences
with 3 animations (sandbag, bipod) are one row of it. The stock code
blended animation 0 with animation 1 whatever the count: a body turned
hard to one side, looking up.
====================
*/
// blend scratch, shared by StudioSetupBones and the grid blend
static vec3_t pos2[MAXSTUDIOBONES], pos3[MAXSTUDIOBONES], pos4[MAXSTUDIOBONES];
static vec4_t q2[MAXSTUDIOBONES], q3[MAXSTUDIOBONES], q4[MAXSTUDIOBONES];

#define GC_GRID_SNAP_LO 0.01f
#define GC_GRID_SNAP_HI 0.99f

static void R_StudioCalcGridBlend( cl_entity_t *e, float pos[][3], vec4_t *q, mstudioseqdesc_t *pseqdesc,
	mstudioanim_t *panim, float f, float s, float t )
{
	const int nb = m_pStudioHeader->numbones;
	int col = 0, row = 0;

	if( s > 127.0f )
	{
		s = 2.0f * ( s - 127.0f );
		col = 1;
	}
	else s = 2.0f * s;
	s = bound( 0.0f, s / 255.0f, 1.0f );

	/* A weight within 1% of a cell is that cell: a man aiming level and straight ahead (blending 127, 127, the
	 * usual case) then decodes one animation, not four, and one aiming up or down decodes two. Twelve bodies in
	 * view spent 5 ms a frame here. The error is under 1% of the angle between two cells. */
	if( s >= GC_GRID_SNAP_HI )
	{
		col++;
		s = 0.0f;
	}
	else if( s <= GC_GRID_SNAP_LO )
		s = 0.0f;

	if( pseqdesc->numblends == 3 )
	{
		R_StudioCalcRotations( e, pos, q, pseqdesc, panim + col * nb, f );
		if( s == 0.0f )
			return;
		R_StudioCalcRotations( e, pos2, q2, pseqdesc, panim + ( col + 1 ) * nb, f );
		R_StudioSlerpBones( nb, q, pos, q2, pos2, s );
		return;
	}

	if( t > 127.0f )
	{
		t = 2.0f * ( t - 127.0f );
		row = 1;
	}
	else t = 2.0f * t;
	t = bound( 0.0f, t / 255.0f, 1.0f );
	if( t >= GC_GRID_SNAP_HI )
	{
		row++;
		t = 0.0f;
	}
	else if( t <= GC_GRID_SNAP_LO )
		t = 0.0f;

	R_StudioCalcRotations( e, pos, q, pseqdesc, panim + ( row * 3 + col ) * nb, f );
	if( s != 0.0f )
	{
		R_StudioCalcRotations( e, pos2, q2, pseqdesc, panim + ( row * 3 + col + 1 ) * nb, f );
		R_StudioSlerpBones( nb, q, pos, q2, pos2, s );
	}
	if( t == 0.0f )
		return;
	R_StudioCalcRotations( e, pos3, q3, pseqdesc, panim + (( row + 1 ) * 3 + col ) * nb, f );
	if( s != 0.0f )
	{
		R_StudioCalcRotations( e, pos4, q4, pseqdesc, panim + (( row + 1 ) * 3 + col + 1 ) * nb, f );
		R_StudioSlerpBones( nb, q3, pos3, q4, pos4, s );
	}
	R_StudioSlerpBones( nb, q, pos, q3, pos3, t );
}

/*
====================
StudioMergeBones

====================
*/
static void R_StudioMergeBones( cl_entity_t *e, model_t *m_pSubModel )
{
	int i, j;
	mstudiobone_t    *pbones;
	mstudioseqdesc_t *pseqdesc;
	mstudioanim_t    *panim;
	matrix3x4        bonematrix;
	static vec4_t    q[MAXSTUDIOBONES];
	static float     pos[MAXSTUDIOBONES][3];
	float f;

	if( e->curstate.sequence < 0 || e->curstate.sequence >= m_pStudioHeader->numseq )
		e->curstate.sequence = 0;

	pseqdesc = (mstudioseqdesc_t *)((byte *)m_pStudioHeader + m_pStudioHeader->seqindex ) + e->curstate.sequence;

	f = R_StudioEstimateFrame( e, pseqdesc, g_studio.time );

	panim = gEngfuncs.R_StudioGetAnim( m_pStudioHeader, m_pSubModel, pseqdesc );
	R_StudioCalcRotations( e, pos, q, pseqdesc, panim, f );
	pbones = (mstudiobone_t *)((byte *)m_pStudioHeader + m_pStudioHeader->boneindex );

#if XASH_GAMECUBE
	/* Once per weapon model: how much of its skeleton found the player's. */
	{
		static char logged[24][24];
		int li, matched = 0, k;

		for( li = 0; li < 24 && logged[li][0] && Q_strcmp( logged[li], m_pSubModel->name + 7 ); li++ );
		if( li < 24 && !logged[li][0] )
		{
			char miss[160];

			Q_strncpy( logged[li], m_pSubModel->name + 7, sizeof( logged[li] ));
			miss[0] = 0;
			for( i = 0; i < m_pStudioHeader->numbones; i++ )
			{
				for( k = 0; k < g_studio.cached_numbones; k++ )
					if( !Q_stricmp( pbones[i].name, g_studio.cached_bonenames[k] ))
						break;
				if( k < g_studio.cached_numbones )
					matched++;
				else if( Q_strlen( miss ) + Q_strlen( pbones[i].name ) + 2 < sizeof( miss ))
				{
					Q_strncat( miss, pbones[i].name, sizeof( miss ));
					Q_strncat( miss, ",", sizeof( miss ));
				}
			}
			gEngfuncs.Con_Reportf( "Xash3D GameCube: merge %s bones=%d matched=%d player_bones=%d seq=%d/%d unmatched=[%s] player0=%s\n",
				m_pSubModel->name, m_pStudioHeader->numbones, matched, g_studio.cached_numbones,
				e->curstate.sequence, m_pStudioHeader->numseq, miss,
				g_studio.cached_numbones ? g_studio.cached_bonenames[0] : "-" );
		}
	}
#endif
	for( i = 0; i < m_pStudioHeader->numbones; i++ )
	{
		for( j = 0; j < g_studio.cached_numbones; j++ )
		{
			if( !Q_stricmp( pbones[i].name, g_studio.cached_bonenames[j] ))
			{
				Matrix3x4_Copy( g_studio.bonestransform[i], g_studio.cached_bonestransform[j] );
				Matrix3x4_Copy( g_studio.lighttransform[i], g_studio.cached_lighttransform[j] );
				break;
			}
		}

		if( j >= g_studio.cached_numbones )
		{
			Matrix3x4_FromOriginQuat( bonematrix, q[i], pos[i] );
			if( pbones[i].parent == -1 )
			{
				Matrix3x4_ConcatTransforms( g_studio.bonestransform[i], g_studio.rotationmatrix, bonematrix );
				Matrix3x4_Copy( g_studio.lighttransform[i], g_studio.bonestransform[i] );

				// apply client-side effects to the transformation matrix
				R_StudioFxTransform( e, g_studio.bonestransform[i] );
			}
			else
			{
				Matrix3x4_ConcatTransforms( g_studio.bonestransform[i], g_studio.bonestransform[pbones[i].parent], bonematrix );
				Matrix3x4_ConcatTransforms( g_studio.lighttransform[i], g_studio.lighttransform[pbones[i].parent], bonematrix );
			}
		}
	}
}

#if XASH_GAMECUBE
static qboolean R_GXIsLeanNpcModel( const char *name )
{
	if( !name || !name[0] )
		return false;
	return Q_stristr( name, "scientist" ) || Q_stristr( name, "barney" )
		|| Q_stristr( name, "headcrab" ) || Q_stristr( name, "zombie" );
}

static qboolean R_GXLeanNpcAnimActive( const cl_entity_t *e )
{
	return gEngfuncs.Sys_CheckParm( "-gcnewgame" )
		&& !gEngfuncs.Sys_CheckParm( "-gcfullphysics" )
		&& e && e->model && R_GXIsLeanNpcModel( e->model->name );
}

static mstudioseqdesc_t *R_GXLeanGroup0Seq( int requested )
{
	mstudioseqdesc_t *seqs;
	int i, idle, any0;

	seqs = (mstudioseqdesc_t *)((byte *)m_pStudioHeader + m_pStudioHeader->seqindex );
	if( requested >= 0 && requested < m_pStudioHeader->numseq && seqs[requested].seqgroup == 0 )
		return &seqs[requested];

	idle = -1;
	any0 = -1;
	for( i = 0; i < m_pStudioHeader->numseq; i++ )
	{
		if( seqs[i].seqgroup != 0 )
			continue;
		if( any0 < 0 )
			any0 = i;
		if( idle < 0 && Q_stristr( seqs[i].label, "idle" ))
			idle = i;
	}
	i = idle >= 0 ? idle : ( any0 >= 0 ? any0 : 0 );
	if( i < 0 || i >= m_pStudioHeader->numseq )
		i = 0;
	/* Keep the network/entity sequence untouched. The group-0 pose is only a
	 * renderer fallback; mutating curstate here made the fallback persist into
	 * gameplay and prevented later retail sequence changes from taking effect. */
	return &seqs[i];
}

static mstudioseqdesc_t *R_GXLeanClampGroup0Seq( cl_entity_t *e )
{
	return R_GXLeanGroup0Seq( e ? e->curstate.sequence : -1 );
}

static qboolean R_GXStudioBonePoseExploded( void )
{
	int i;
	float rmin[3], rmax[3];

	if( m_pStudioHeader->numbones <= 0 )
		return false;
	rmin[0] = rmin[1] = rmin[2] = 1e9f;
	rmax[0] = rmax[1] = rmax[2] = -1e9f;
	for( i = 0; i < m_pStudioHeader->numbones; i++ )
	{
		const float x = g_studio.bonestransform[i][0][3];
		const float y = g_studio.bonestransform[i][1][3];
		const float z = g_studio.bonestransform[i][2][3];

		if( x < rmin[0] ) rmin[0] = x;
		if( y < rmin[1] ) rmin[1] = y;
		if( z < rmin[2] ) rmin[2] = z;
		if( x > rmax[0] ) rmax[0] = x;
		if( y > rmax[1] ) rmax[1] = y;
		if( z > rmax[2] ) rmax[2] = z;
	}
	return ( rmax[0] - rmin[0] > 220.0f )
		|| ( rmax[1] - rmin[1] > 220.0f )
		|| ( rmax[2] - rmin[2] > 220.0f );
}

static void R_GXStudioRestPoseFallback( mstudiobone_t *pbones )
{
	int i;
	vec3_t rest_pos;
	vec4_t rest_q;
	matrix3x4 bonematrix;

	for( i = 0; i < m_pStudioHeader->numbones; i++ )
	{
		AngleQuaternion( &pbones[i].value[3], rest_q, true );
		rest_pos[0] = pbones[i].value[0];
		rest_pos[1] = pbones[i].value[1];
		rest_pos[2] = pbones[i].value[2];
		Matrix3x4_FromOriginQuat( bonematrix, rest_q, rest_pos );
		if( pbones[i].parent == -1 )
		{
			Matrix3x4_ConcatTransforms( g_studio.bonestransform[i], g_studio.rotationmatrix, bonematrix );
			Matrix3x4_Copy( g_studio.lighttransform[i], g_studio.bonestransform[i] );
		}
		else
		{
			Matrix3x4_ConcatTransforms( g_studio.bonestransform[i],
				g_studio.bonestransform[pbones[i].parent], bonematrix );
			Matrix3x4_Copy( g_studio.lighttransform[i], g_studio.bonestransform[i] );
		}
	}
}
#endif

#if XASH_GAMECUBE
/* Scripted film actors (dod-gc) cross-fade every change of what they play: a new
 * sequence, the legs starting or stopping a gait under the rifle's aim, a death
 * after a run. GoldSrc's own 0.2 s crossfade (below) only knows the whole-body
 * sequence, so a man stopping a walk had his legs jump from the gait's stride to
 * the standing aim's, and a man whose latch was lost in a crowd snapped outright.
 * Each actor keeps here what it played on its last drawn frame (sequence, frame,
 * aim blend, gait and gait frame); on a change the old pose, frozen where it was,
 * eases into the new one over FILM_BLEND_TIME. The actor is tagged by the lean
 * emitter (curstate.iuser4, cl_frame.c). */
#define GC_FILM_ACTOR_TAG	0x46494C4D	/* 'FILM', dod-gc's DODGC_FILM_ACTOR_TAG */
#define FILM_BLEND_TIME		0.3f
#define FILM_LATCH_MAX		96

typedef struct
{
	int	index;			/* entity index, 0 free */
	int	drawn;			/* tr.realframecount of the last update */
	int	seq, gait;		/* last drawn: sequence, gait (0 none) */
	float	frame, gaitframe;	/* in frames */
	byte	blend[2];
	int	prevseq, prevgait;	/* before the change */
	float	prevframe, prevgaitframe;
	byte	prevblend[2];
	float	changetime;		/* 0: nothing to fade */
	float	drop;			/* hips lowered onto falling ground (R_GXFilmGround), eased */
	float	groundtime;		/* g_studio.time of that, 0 none yet */
} film_latch_t;

static film_latch_t film_latch[FILM_LATCH_MAX];
static film_latch_t *g_film_latch;	/* the film actor being drawn, else NULL */
static player_info_t *g_film_gait;	/* its gait record (R_StudioDrawModel), else NULL */

static film_latch_t *R_GXFilmLatch( int index )
{
	film_latch_t *oldest = &film_latch[0];
	int i;

	for( i = 0; i < FILM_LATCH_MAX; i++ )
	{
		if( film_latch[i].index == index )
			return &film_latch[i];
		if( !film_latch[i].index || ( oldest->index && film_latch[i].drawn < oldest->drawn ))
			oldest = &film_latch[i];
	}
	memset( oldest, 0, sizeof( *oldest ));
	oldest->index = index;
	oldest->drawn = -1;		/* new: the first update takes the pose as it is */
	return oldest;
}

/* The legs (Bip01, the pelvis and everything under it but the spine) from a gait
 * sequence, as the player gait copy below does. */
static void R_GXFilmLegs( cl_entity_t *e, float pos[][3], vec4_t *q, int gait, float gaitframe )
{
	const mstudiobone_t *pbones = (mstudiobone_t *)((byte *)m_pStudioHeader + m_pStudioHeader->boneindex );
	mstudioseqdesc_t *gd;
	mstudioanim_t *panim;
	qboolean copy_bones = true;
	int i;

	if( gait <= 0 || gait >= m_pStudioHeader->numseq )
		return;
	gd = (mstudioseqdesc_t *)((byte *)m_pStudioHeader + m_pStudioHeader->seqindex ) + gait;
	panim = gEngfuncs.R_StudioGetAnim( m_pStudioHeader, RI.currentmodel, gd );
	R_StudioCalcRotations( e, pos2, q2, gd, panim, gaitframe );
	for( i = 0; i < m_pStudioHeader->numbones; i++ )
	{
		if( !Q_strcmp( pbones[i].name, "Bip01 Spine" ))
			copy_bones = false;
		else if( pbones[i].parent >= 0 && !Q_strcmp( pbones[pbones[i].parent].name, "Bip01 Pelvis" ))
			copy_bones = true;
		if( !copy_bones )
			continue;
		VectorCopy( pos2[i], pos[i] );
		Vector4Copy( q2[i], q[i] );
	}
}

/* How high a film actor's origin stands over his soles in a sequence: the lowest
 * point of the sequence's box, the height dod-gc puts the origin at over the floor
 * (dod_film_actor.cpp DodFilm_FootHeight, the same 4..48 range). 0: not known (the
 * game kept its pose's own height). */
static float R_GXFilmFootHeight( int seq )
{
	const mstudioseqdesc_t *sd;
	float h;

	if( seq < 0 || seq >= m_pStudioHeader->numseq )
		return 0.0f;
	sd = (mstudioseqdesc_t *)((byte *)m_pStudioHeader + m_pStudioHeader->seqindex ) + seq;
	h = -sd->bbmin[2];
	return ( h >= 4.0f && h <= 48.0f ) ? h : 0.0f;
}

/* The film actor's pose so far (pos, q: its sequence at frame f) gets its gait's
 * legs now, and the fade from what it played before. */
static void R_GXFilmBlend( cl_entity_t *e, float pos[][3], vec4_t *q, float f )
{
	static vec3_t pos1b[MAXSTUDIOBONES];
	static vec4_t q1b[MAXSTUDIOBONES];
	film_latch_t *l = g_film_latch;
	int gait = 0;
	float gaitframe = 0.0f, dt;

	if( g_film_gait && m_pPlayerInfo == g_film_gait && m_pPlayerInfo->gaitsequence > 0 )
	{
		/* m_pPlayerInfo is the actor's own gait record (R_StudioDrawModel):
		 * the legs go on here, ahead of the fade, not after it */
		gait = m_pPlayerInfo->gaitsequence;
		gaitframe = m_pPlayerInfo->gaitframe;
		R_GXFilmLegs( e, pos, q, gait, gaitframe );
		m_pPlayerInfo->gaitsequence = 0;
	}

	if( l->drawn != tr.realframecount )
	{
		if( l->drawn != -1 && ( l->seq != e->curstate.sequence || l->gait != gait ))
		{
			l->prevseq = l->seq;
			l->prevgait = l->gait;
			l->prevframe = l->frame;
			l->prevgaitframe = l->gaitframe;
			l->prevblend[0] = l->blend[0];
			l->prevblend[1] = l->blend[1];
			l->changetime = (float)g_studio.time;
		}
		l->seq = e->curstate.sequence;
		l->gait = gait;
		l->frame = f;
		l->gaitframe = gaitframe;
		l->blend[0] = e->curstate.blending[0];
		l->blend[1] = e->curstate.blending[1];
		l->drawn = tr.realframecount;
	}

	dt = (float)g_studio.time - l->changetime;
	if( l->changetime > 0.0f && dt >= 0.0f && dt < FILM_BLEND_TIME
		&& l->prevseq >= 0 && l->prevseq < m_pStudioHeader->numseq )
	{
		mstudioseqdesc_t *pd = (mstudioseqdesc_t *)((byte *)m_pStudioHeader + m_pStudioHeader->seqindex ) + l->prevseq;
		mstudioanim_t *panim = gEngfuncs.R_StudioGetAnim( m_pStudioHeader, RI.currentmodel, pd );
		float s = dt / FILM_BLEND_TIME;

		if( pd->numblends == 9 || pd->numblends == 3 )
			R_StudioCalcGridBlend( e, pos1b, q1b, pd, panim, l->prevframe, l->prevblend[0], l->prevblend[1] );
		else
			R_StudioCalcRotations( e, pos1b, q1b, pd, panim, l->prevframe );
		if( l->prevgait )
			R_GXFilmLegs( e, pos1b, q1b, l->prevgait, l->prevgaitframe );
		/* The game moves the origin to the new sequence's height over the floor the
		 * moment it changes (a man lying down: 36 units to 21), but the old pose fades
		 * out over FILM_BLEND_TIME: drawn round the new origin, a standing man's boots
		 * went 15 units into the ground for the first frames of every lie-down, kneel or
		 * death, and floated over it on the way back up. The old pose keeps its own
		 * height while it fades, so the soles stay where they were. */
		{
			const float hn = R_GXFilmFootHeight( gait > 0 ? gait : e->curstate.sequence );
			const float ho = R_GXFilmFootHeight( l->prevgait > 0 ? l->prevgait : l->prevseq );
			const mstudiobone_t *pb = (mstudiobone_t *)((byte *)m_pStudioHeader + m_pStudioHeader->boneindex );
			int i;

			if( hn > 0.0f && ho > 0.0f && ho != hn )
				for( i = 0; i < m_pStudioHeader->numbones; i++ )
					if( pb[i].parent == -1 )
						pos1b[i][2] += ho - hn;
		}
		s = s * s * ( 3.0f - 2.0f * s );	/* ease in and out */
		R_StudioSlerpBones( m_pStudioHeader->numbones, q, pos, q1b, pos1b, 1.0f - s );
	}
}

/* Feet on the floor, after the bones are set up (world space). The game stands a film
 * actor's origin at his legs' sequence height over the floor, so the floor is that far
 * under the origin. A fade between two poses, a donor clip retargeted onto DoD's longer
 * legs, or an old transfer can still put an ankle or toe under it for a few frames:
 * a leg whose foot is under is bent at the knee until the foot is back on the floor
 * (two-bone IK: the knee folds in its own plane, the hip turns the leg onto the point),
 * and only when the leg cannot fold that far (a knee or a hand down on the ground, a
 * leg already folded flat) is the whole man lifted. Film actors only; -gcnofootik
 * turns it off. */
#define FILM_FOOT_CLEAR	0.5f	/* a foot or toe bone's least height over the floor (dod-gc's corpses: 0.4-0.7) */
#define FILM_FOOT_MAX	24.0f	/* a correction past this is a wrong height, not a sunk foot: left alone */

typedef struct
{
	const studiohdr_t *hdr;
	int thigh[2], calf[2], foot[2], toe[2];
	byte under[2][MAXSTUDIOBONES / 8];	/* bones below each thigh */
} film_legs_t;

static film_legs_t film_legs;

#define FILM_BIT( v, b )	( (v)[(b) >> 3] & ( 1 << ( (b) & 7 )))
#define FILM_SETBIT( v, b )	( (v)[(b) >> 3] |= ( 1 << ( (b) & 7 )))

static int R_GXFilmBone( const mstudiobone_t *pb, int n, const char *name )
{
	int i;

	for( i = 0; i < n; i++ )
		if( !Q_stricmp( pb[i].name, name ))
			return i;
	return -1;
}

static void R_GXFilmLegsIndex( void )
{
	const mstudiobone_t *pb = (mstudiobone_t *)((byte *)m_pStudioHeader + m_pStudioHeader->boneindex );
	const int n = m_pStudioHeader->numbones;
	static const char *side[2] = { "L", "R" };
	char name[32];
	int k, i;

	if( film_legs.hdr == m_pStudioHeader )
		return;
	memset( &film_legs, 0, sizeof( film_legs ));
	film_legs.hdr = m_pStudioHeader;
	for( k = 0; k < 2; k++ )
	{
		Q_snprintf( name, sizeof( name ), "Bip01 %s Thigh", side[k] );
		film_legs.thigh[k] = R_GXFilmBone( pb, n, name );
		Q_snprintf( name, sizeof( name ), "Bip01 %s Calf", side[k] );
		film_legs.calf[k] = R_GXFilmBone( pb, n, name );
		Q_snprintf( name, sizeof( name ), "Bip01 %s Foot", side[k] );
		film_legs.foot[k] = R_GXFilmBone( pb, n, name );
		Q_snprintf( name, sizeof( name ), "Bip01 %s Toe0", side[k] );
		film_legs.toe[k] = R_GXFilmBone( pb, n, name );
		if( film_legs.thigh[k] < 0 )
			continue;
		/* parents come before their children in a studio model */
		for( i = 0; i < n; i++ )
			if( i == film_legs.thigh[k] || ( pb[i].parent >= 0 && FILM_BIT( film_legs.under[k], pb[i].parent )))
				FILM_SETBIT( film_legs.under[k], i );
	}
}

/* Turn every bone of one leg (from bone first down) by rotation r about point p. */
static void R_GXFilmTurnLeg( const byte *under, int first, const float r[3][3], const vec3_t p )
{
	int i, a, b;

	for( i = first; i < m_pStudioHeader->numbones; i++ )
	{
		matrix3x4 *ms[2] = { &g_studio.bonestransform[i], &g_studio.lighttransform[i] };
		int m;

		if( !FILM_BIT( under, i ))
			continue;
		for( m = 0; m < 2; m++ )
		{
			float (*x)[4] = *ms[m];
			float o[3][4];

			for( a = 0; a < 3; a++ )
				for( b = 0; b < 4; b++ )
					o[a][b] = r[a][0] * x[0][b] + r[a][1] * x[1][b] + r[a][2] * x[2][b];
			for( a = 0; a < 3; a++ )
			{
				/* the origin column turns about p, not about the world's origin */
				o[a][3] = p[a] + r[a][0] * ( x[0][3] - p[0] ) + r[a][1] * ( x[1][3] - p[1] ) + r[a][2] * ( x[2][3] - p[2] );
				for( b = 0; b < 4; b++ )
					x[a][b] = o[a][b];
			}
		}
	}
}

/* The rotation taking unit direction u onto unit direction v (Rodrigues). */
static void R_GXFilmRotBetween( const vec3_t u, const vec3_t v, float r[3][3] )
{
	vec3_t ax;
	float c = DotProduct( u, v ), s;
	int a, b;

	CrossProduct( u, v, ax );
	s = VectorLength( ax );
	for( a = 0; a < 3; a++ )
		for( b = 0; b < 3; b++ )
			r[a][b] = a == b ? 1.0f : 0.0f;
	if( s < 1e-6f )
		return;
	VectorScale( ax, 1.0f / s, ax );
	{
		const float C = 1.0f - c, x = ax[0], y = ax[1], z = ax[2];

		r[0][0] = c + x * x * C;     r[0][1] = x * y * C - z * s; r[0][2] = x * z * C + y * s;
		r[1][0] = y * x * C + z * s; r[1][1] = c + y * y * C;     r[1][2] = y * z * C - x * s;
		r[2][0] = z * x * C - y * s; r[2][1] = z * y * C + x * s; r[2][2] = c + z * z * C;
	}
}

/* Raise leg k's foot by d with the knee: false when the leg cannot fold that far. */
static qboolean R_GXFilmFootIK( int k, float d )
{
	const int th = film_legs.thigh[k], ca = film_legs.calf[k], fo = film_legs.foot[k];
	vec3_t H, K, A, T, u, v, n, A2;
	float a, b, c, c0, want, have, r[3][3];
	int step;

	if( th < 0 || ca < 0 || fo < 0 )
		return false;
	Matrix3x4_OriginFromMatrix( g_studio.bonestransform[th], H );
	Matrix3x4_OriginFromMatrix( g_studio.bonestransform[ca], K );
	Matrix3x4_OriginFromMatrix( g_studio.bonestransform[fo], A );
	VectorCopy( A, T );
	T[2] += d;
	a = VectorDistance( H, K );
	b = VectorDistance( K, A );
	c0 = VectorDistance( H, A );
	c = VectorDistance( H, T );
	if( a < 1.0f || b < 1.0f || c <= fabsf( a - b ) + 0.5f || c >= a + b - 0.05f )
		return false;
	/* the knee folds about the leg's own plane, to the hip-foot length the point needs */
	VectorSubtract( K, H, u );
	VectorSubtract( A, H, v );
	CrossProduct( u, v, n );
	if( VectorLength( n ) < 1e-3f )
		return false;	/* a dead straight leg has no plane to fold in */
	VectorNormalize( n );
	want = acosf( bound( -1.0f, ( a * a + b * b - c * c ) / ( 2.0f * a * b ), 1.0f ));
	have = acosf( bound( -1.0f, ( a * a + b * b - c0 * c0 ) / ( 2.0f * a * b ), 1.0f ));
	{
		/* fold by have - want about n at the knee (the sign that shortens the leg) */
		const float ang = have - want;

		for( step = 0; step < 2; step++ )
		{
			const float t = step ? -ang : ang, cs = cosf( t ), sn = sinf( t ), C = 1.0f - cs;
			const float x = n[0], y = n[1], z = n[2];
			const float rr[3][3] = {
				{ cs + x * x * C, x * y * C - z * sn, x * z * C + y * sn },
				{ y * x * C + z * sn, cs + y * y * C, y * z * C - x * sn },
				{ z * x * C - y * sn, z * y * C + x * sn, cs + z * z * C } };
			vec3_t ka;

			VectorSubtract( A, K, ka );
			A2[0] = K[0] + rr[0][0] * ka[0] + rr[0][1] * ka[1] + rr[0][2] * ka[2];
			A2[1] = K[1] + rr[1][0] * ka[0] + rr[1][1] * ka[1] + rr[1][2] * ka[2];
			A2[2] = K[2] + rr[2][0] * ka[0] + rr[2][1] * ka[1] + rr[2][2] * ka[2];
			if( fabsf( VectorDistance( H, A2 ) - c ) < 0.25f || step )
			{
				byte calf_under[MAXSTUDIOBONES / 8];
				int i;

				memset( calf_under, 0, sizeof( calf_under ));
				for( i = 0; i < m_pStudioHeader->numbones; i++ )
				{
					const mstudiobone_t *pb = (mstudiobone_t *)((byte *)m_pStudioHeader + m_pStudioHeader->boneindex );

					if( i == ca || ( pb[i].parent >= 0 && FILM_BIT( calf_under, pb[i].parent )))
						FILM_SETBIT( calf_under, i );
				}
				R_GXFilmTurnLeg( calf_under, ca, rr, K );
				break;
			}
		}
	}
	/* then the hip turns the folded leg onto the point */
	Matrix3x4_OriginFromMatrix( g_studio.bonestransform[fo], A2 );
	VectorSubtract( A2, H, u );
	VectorSubtract( T, H, v );
	VectorNormalize( u );
	VectorNormalize( v );
	R_GXFilmRotBetween( u, v, r );
	R_GXFilmTurnLeg( film_legs.under[k], th, r, H );
	return true;
}

/* The ground under one foot: a short trace down from above the flat floor (the
 * floor the game stood the origin on, under the man's middle). Hull 0 holds the
 * map's own slopes, banks, stairs and rubble; PM_WORLD_MESH adds a converted MOHAA
 * map's LOD terrain (.mcol). false: no ground within reach, the
 * start was in a wall, or what it hit is a wall face rather than ground. */
#define FILM_SLOPE_UP		18.0f	/* probe start over the flat floor: a step a boot can stand on */
#define FILM_SLOPE_DOWN		30.0f	/* probe end under it */
#define FILM_SLOPE_DROP_MAX	14.0f	/* the most the hips go down for falling ground */
#define FILM_SLOPE_PLANTED	4.0f	/* a foot this close to the flat floor carries weight */
#define FILM_SLOPE_RATE		48.0f	/* units a second the hips settle (no bob as the feet trade) */

static qboolean R_GXFilmGroundUnder( const vec3_t at, float flat, float *ground )
{
	vec3_t start, end;
	pmtrace_t tr;

	start[0] = end[0] = at[0];
	start[1] = end[1] = at[1];
	start[2] = flat + FILM_SLOPE_UP;
	end[2] = flat - FILM_SLOPE_DOWN;
	tr = gEngfuncs.CL_TraceLine( start, end, PM_STUDIO_IGNORE | PM_WORLD_MESH );
	if( tr.allsolid || tr.startsolid || tr.fraction >= 1.0f || tr.plane.normal[2] < 0.5f )
		return false;
	*ground = tr.endpos[2];
	return true;
}

/* Feet on uneven ground (a hill, a bank, a step, rubble), after the flat-floor
 * fix above: each foot finds its own ground. A planted foot over falling ground
 * takes the hips down to it (eased, at most FILM_SLOPE_DROP_MAX and under half the
 * leg height), then each leg whose foot is under its own ground folds at the knee
 * to stand on it. r_film_footslope 0 (a session cfg can set it) or -gcnofootslope
 * keeps the flat floor (the old behaviour). */
static void R_GXFilmGround( cl_entity_t *e )
{
	static int noik = -1, noslope = -1;
	film_latch_t *l = g_film_latch;
	float h, flat, lift = 0.0f, want = 0.0f, dt;
	float low[2], ground[2] = { 0.0f, 0.0f };
	qboolean has[2] = { false, false };
	int k, i;

	if( noik < 0 )
	{
		noik = gEngfuncs.Sys_CheckParm( "-gcnofootik" ) ? 1 : 0;
		noslope = gEngfuncs.Sys_CheckParm( "-gcnofootslope" ) ? 1 : 0;
	}
	if( noik || !l )
		return;
	h = R_GXFilmFootHeight( l->gait > 0 ? l->gait : e->curstate.sequence );
	if( h <= 0.0f )
		return;
	R_GXFilmLegsIndex( );
	flat = g_studio.rotationmatrix[2][3] - h;
	for( k = 0; k < 2; k++ )
	{
		vec3_t at;

		low[k] = 1e9f;
		if( film_legs.foot[k] >= 0 )
			low[k] = Q_min( low[k], g_studio.bonestransform[film_legs.foot[k]][2][3] );
		if( film_legs.toe[k] >= 0 )
			low[k] = Q_min( low[k], g_studio.bonestransform[film_legs.toe[k]][2][3] );
		if( noslope || r_film_footslope.value == 0.0f || low[k] > 1e8f || film_legs.foot[k] < 0 )
			continue;
		Matrix3x4_OriginFromMatrix( g_studio.bonestransform[film_legs.foot[k]], at );
		has[k] = R_GXFilmGroundUnder( at, flat, &ground[k] );
		if( has[k] && low[k] - flat < FILM_SLOPE_PLANTED && ground[k] < flat )
			want = Q_max( want, flat - ground[k] );
	}
	want = Q_min( want, Q_min( FILM_SLOPE_DROP_MAX, h * 0.45f ));

	/* ease the hips: a stride trades the planted foot every half second */
	dt = (float)g_studio.time - l->groundtime;
	if( l->groundtime <= 0.0f || dt < 0.0f || dt > 0.5f )
		l->drop = want;
	else if( l->drop < want )
		l->drop = Q_min( want, l->drop + FILM_SLOPE_RATE * dt );
	else
		l->drop = Q_max( want, l->drop - FILM_SLOPE_RATE * dt );
	l->groundtime = (float)g_studio.time;

	if( l->drop > 0.0f )
	{
		for( i = 0; i < m_pStudioHeader->numbones; i++ )
		{
			g_studio.bonestransform[i][2][3] -= l->drop;
			g_studio.lighttransform[i][2][3] -= l->drop;
		}
		low[0] -= l->drop;
		low[1] -= l->drop;
	}

	for( k = 0; k < 2; k++ )
	{
		const float floor = ( has[k] ? ground[k] : flat ) + FILM_FOOT_CLEAR;
		const float d = floor - low[k];

		if( low[k] > 1e8f || d <= 0.05f || d > FILM_FOOT_MAX )
			continue;
		if( !R_GXFilmFootIK( k, d ))
			lift = Q_max( lift, d );
	}
	if( lift <= 0.0f )
		return;
	for( i = 0; i < m_pStudioHeader->numbones; i++ )
	{
		g_studio.bonestransform[i][2][3] += lift;
		g_studio.lighttransform[i][2][3] += lift;
	}
}
#endif

/*
====================
StudioSetupBones

====================
*/
static void R_StudioSetupBones( cl_entity_t *e )
{
	float            f;
	mstudiobone_t    *pbones;
	mstudioseqdesc_t *pseqdesc;
	mstudioanim_t    *panim;
	matrix3x4        bonematrix;
	static vec3_t    pos[MAXSTUDIOBONES];
	static vec4_t    q[MAXSTUDIOBONES];
	int i;
#if XASH_GAMECUBE
	{
		extern void Mod_GCAnimPackNewOwner( void );

		Mod_GCAnimPackNewOwner( ); /* the animation blocks of earlier bone setups have been read */
	}
	{
		static int setup_logs;
		if( setup_logs < 4 && e && e == tr.viewent && e->model && e->model->name[0] )
		{
			setup_logs++;
			gEngfuncs.Con_Reportf(
				"Xash3D GameCube: G162 SetupBones %s viewent=1 seq=%d\n",
				e->model->name, e->curstate.sequence );
		}
	}
#endif

	if( e->curstate.sequence < 0 || e->curstate.sequence >= m_pStudioHeader->numseq )
		e->curstate.sequence = 0;

	pseqdesc = (mstudioseqdesc_t *)((byte *)m_pStudioHeader + m_pStudioHeader->seqindex ) + e->curstate.sequence;

	f = R_StudioEstimateFrame( e, pseqdesc, g_studio.time );

#if XASH_GAMECUBE
	/* Player bodies: sample the frame clock now and then, to tell a still
	 * idle from a frozen clock (ceres ae635f9: byte-identical shots). */
	if( e->player )
	{
		static int player_frame_calls, player_frame_logs;

		if( player_frame_logs < 8 && ( player_frame_calls++ % 120 ) == 0 )
		{
			player_frame_logs++;
			gEngfuncs.Con_Reportf( "Xash3D GameCube: player bones %s seq=%d '%s' f=%.2f/%d time=%.2f animtime=%.2f framerate=%.2f frame=%.0f interp=%d\n",
				e->model ? e->model->name : "?", e->curstate.sequence, pseqdesc->label, f, pseqdesc->numframes,
				g_studio.time, e->curstate.animtime, e->curstate.framerate, e->curstate.frame,
				g_studio.interpolate ? 1 : 0 );
		}
	}
#endif

#if XASH_GAMECUBE
	/* G377: play group-0 sequences (idle/walk in-base). Seqgroup 1+ still
	 * Host_Error on missing scientist0N.mdl — clamp those to a group-0 idle.
	 * Do not force frame 0; EstimateFrame drives the pose. */
	if( R_GXLeanNpcAnimActive( e ))
	{
		pseqdesc = R_GXLeanClampGroup0Seq( e );
		f = R_StudioEstimateFrame( e, pseqdesc, g_studio.time );
		e->latched.sequencetime = 0.0f;
		{
			static int anim_logs;

			if( anim_logs < 16 )
			{
				anim_logs++;
				gEngfuncs.Con_Reportf(
					"Xash3D GameCube: G377 lean studio anim %s seq=%d '%s' f=%.2f/%d fps=%.1f loop=%d org=(%.0f,%.0f,%.0f)\n",
					e->model->name, e->curstate.sequence, pseqdesc->label,
					f, pseqdesc->numframes, pseqdesc->fps,
					( pseqdesc->flags & STUDIO_LOOPING ) ? 1 : 0,
					e->origin[0], e->origin[1], e->origin[2] );
			}
		}
	}
	else if( e->latched.prevsequence >= 0
		&& e->latched.prevsequence < m_pStudioHeader->numseq )
	{
		mstudioseqdesc_t *pprev = (mstudioseqdesc_t *)((byte *)m_pStudioHeader + m_pStudioHeader->seqindex )
			+ e->latched.prevsequence;

		if( pprev->seqgroup != 0 )
			e->latched.sequencetime = 0.0f;
	}
#endif

	panim = gEngfuncs.R_StudioGetAnim( m_pStudioHeader, RI.currentmodel, pseqdesc );
	if( pseqdesc->numblends == 9 || pseqdesc->numblends == 3 )
	{
		const float dadt = R_StudioEstimateInterpolant( e );

		R_StudioCalcGridBlend( e, pos, q, pseqdesc, panim, f,
			e->curstate.blending[0] * dadt + e->latched.prevblending[0] * ( 1.0f - dadt ),
			e->curstate.blending[1] * dadt + e->latched.prevblending[1] * ( 1.0f - dadt ));
	}
	else
	R_StudioCalcRotations( e, pos, q, pseqdesc, panim, f );

	if( pseqdesc->numblends > 1 && pseqdesc->numblends <= 16
		&& pseqdesc->numblends != 9 && pseqdesc->numblends != 3 )
	{
		float s;
		float dadt;

		panim += m_pStudioHeader->numbones;
		R_StudioCalcRotations( e, pos2, q2, pseqdesc, panim, f );

		dadt = R_StudioEstimateInterpolant( e );
		s = ( e->curstate.blending[0] * dadt + e->latched.prevblending[0] * ( 1.0f - dadt )) / 255.0f;

		R_StudioSlerpBones( m_pStudioHeader->numbones, q, pos, q2, pos2, s );

		if( pseqdesc->numblends == 4 )
		{
			panim += m_pStudioHeader->numbones;
			R_StudioCalcRotations( e, pos3, q3, pseqdesc, panim, f );

			panim += m_pStudioHeader->numbones;
			R_StudioCalcRotations( e, pos4, q4, pseqdesc, panim, f );

			s = ( e->curstate.blending[0] * dadt + e->latched.prevblending[0] * ( 1.0f - dadt )) / 255.0f;
			R_StudioSlerpBones( m_pStudioHeader->numbones, q3, pos3, q4, pos4, s );

			s = ( e->curstate.blending[1] * dadt + e->latched.prevblending[1] * ( 1.0f - dadt )) / 255.0f;
			R_StudioSlerpBones( m_pStudioHeader->numbones, q, pos, q3, pos3, s );
		}
	}

#if XASH_GAMECUBE
	if( g_film_latch )
		R_GXFilmBlend( e, pos, q, f );
	else
#endif
	if( g_studio.interpolate && e->latched.sequencetime && ( e->latched.sequencetime + 0.2f > g_studio.time ) && ( e->latched.prevsequence < m_pStudioHeader->numseq ))
	{
		// blend from last sequence
		static vec3_t pos1b[MAXSTUDIOBONES];
		static vec4_t q1b[MAXSTUDIOBONES];
		float         s;

		pseqdesc = (mstudioseqdesc_t *)((byte *)m_pStudioHeader + m_pStudioHeader->seqindex ) + e->latched.prevsequence;
		if( R_GXLeanNpcAnimActive( e ) && pseqdesc->seqgroup != 0 )
			pseqdesc = R_GXLeanGroup0Seq( e->latched.prevsequence );
		panim = gEngfuncs.R_StudioGetAnim( m_pStudioHeader, RI.currentmodel, pseqdesc );

		// clip prevframe
		if( pseqdesc->numblends == 9 || pseqdesc->numblends == 3 )
			R_StudioCalcGridBlend( e, pos1b, q1b, pseqdesc, panim, e->latched.prevframe,
				e->latched.prevseqblending[0], e->latched.prevseqblending[1] );
		else
		R_StudioCalcRotations( e, pos1b, q1b, pseqdesc, panim, e->latched.prevframe );

		if( pseqdesc->numblends > 1 && pseqdesc->numblends != 9 && pseqdesc->numblends != 3 )
		{
			panim += m_pStudioHeader->numbones;
			R_StudioCalcRotations( e, pos2, q2, pseqdesc, panim, e->latched.prevframe );

			s = ( e->latched.prevseqblending[0] ) / 255.0f;
			R_StudioSlerpBones( m_pStudioHeader->numbones, q1b, pos1b, q2, pos2, s );

			if( pseqdesc->numblends == 4 )
			{
				panim += m_pStudioHeader->numbones;
				R_StudioCalcRotations( e, pos3, q3, pseqdesc, panim, e->latched.prevframe );

				panim += m_pStudioHeader->numbones;
				R_StudioCalcRotations( e, pos4, q4, pseqdesc, panim, e->latched.prevframe );

				s = ( e->latched.prevseqblending[0] ) / 255.0f;
				R_StudioSlerpBones( m_pStudioHeader->numbones, q3, pos3, q4, pos4, s );

				s = ( e->latched.prevseqblending[1] ) / 255.0f;
				R_StudioSlerpBones( m_pStudioHeader->numbones, q1b, pos1b, q3, pos3, s );
			}
		}

		s = 1.0f - ( g_studio.time - e->latched.sequencetime ) / 0.2f;
		R_StudioSlerpBones( m_pStudioHeader->numbones, q, pos, q1b, pos1b, s );
	}
	else
	{
		// store prevframe otherwise
		e->latched.prevframe = f;
	}

#if XASH_GAMECUBE
	{
		/* scene gestures (hat adjust, shrug, head tilts) over the base pose */
		extern void R_GXGestureApply( const cl_entity_t *e, const studiohdr_t *hdr, vec4_t *q, vec3_t *pos, float time );

		R_GXGestureApply( e, m_pStudioHeader, q, pos, (float)g_studio.time );
	}
#endif

	pbones = (mstudiobone_t *)((byte *)m_pStudioHeader + m_pStudioHeader->boneindex );

	// calc gait animation
	if( m_pPlayerInfo && m_pPlayerInfo->gaitsequence != 0 )
	{
		qboolean copy_bones = true;

		if( m_pPlayerInfo->gaitsequence < 0 || m_pPlayerInfo->gaitsequence >= m_pStudioHeader->numseq )
			m_pPlayerInfo->gaitsequence = 0;

		pseqdesc = (mstudioseqdesc_t *)((byte *)m_pStudioHeader + m_pStudioHeader->seqindex ) + m_pPlayerInfo->gaitsequence;

		panim = gEngfuncs.R_StudioGetAnim( m_pStudioHeader, RI.currentmodel, pseqdesc );
		R_StudioCalcRotations( e, pos2, q2, pseqdesc, panim, m_pPlayerInfo->gaitframe );

		for( i = 0; i < m_pStudioHeader->numbones; i++ )
		{
			if( !Q_strcmp( pbones[i].name, "Bip01 Spine" ))
				copy_bones = false;
			else if( !Q_strcmp( pbones[pbones[i].parent].name, "Bip01 Pelvis" ))
				copy_bones = true;

			if( !copy_bones )
				continue;

			VectorCopy( pos2[i], pos[i] );
			Vector4Copy( q2[i], q[i] );
		}
	}

	for( i = 0; i < m_pStudioHeader->numbones; i++ )
	{
		Matrix3x4_FromOriginQuat( bonematrix, q[i], pos[i] );

		if( pbones[i].parent == -1 )
		{
			Matrix3x4_ConcatTransforms( g_studio.bonestransform[i], g_studio.rotationmatrix, bonematrix );
			Matrix3x4_Copy( g_studio.lighttransform[i], g_studio.bonestransform[i] );

			// apply client-side effects to the transformation matrix
			R_StudioFxTransform( e, g_studio.bonestransform[i] );
		}
		else
		{
			Matrix3x4_ConcatTransforms( g_studio.bonestransform[i], g_studio.bonestransform[pbones[i].parent], bonematrix );
			Matrix3x4_ConcatTransforms( g_studio.lighttransform[i], g_studio.lighttransform[pbones[i].parent], bonematrix );
		}
	}
#if XASH_GAMECUBE
	if( g_film_latch )
		R_GXFilmGround( e );
	/* G377: rest-pose fallback when lean anim is empty/exploded.
	 * Listen WorldDL uses -gclistenserver (not -gcnewgame), and lean
	 * v_garand idle has numframes=0 — CalcRotations then smears the arms
	 * into screen-filling wings (ava-play99-65). */
	{
		const qboolean is_view =
			( e == tr.viewent )
			|| ( e && e->model && e->model->name[0]
				&& ( Q_stristr( e->model->name, "/v_" )
					|| Q_stristr( e->model->name, "v_garand" )
					|| Q_stristr( e->model->name, "v_mp40" )));
		const qboolean empty_seq = ( pseqdesc->numframes <= 0 );
		const qboolean exploded = R_GXStudioBonePoseExploded();
		if(( R_GXLeanNpcAnimActive( e ) && exploded )
			|| ( is_view && ( empty_seq || exploded )))
		{
			static qboolean explode_logged;

			R_GXStudioRestPoseFallback( pbones );
			if( !explode_logged )
			{
				explode_logged = true;
				gEngfuncs.Con_Reportf(
					"Xash3D GameCube: G377 lean studio anim explode fallback %s seq=%d f=%.2f frames=%d org=(%.0f,%.0f,%.0f)\n",
					e->model && e->model->name[0] ? e->model->name : "?",
					e->curstate.sequence, f, pseqdesc->numframes,
					e->origin[0], e->origin[1], e->origin[2] );
			}
		}
		if( is_view && m_pStudioHeader && m_pStudioHeader->numbones > 0 )
		{
			static qboolean vm_bone_logged;
			float rmin[3], rmax[3];
			int bi;

			if( !vm_bone_logged )
			{
				vm_bone_logged = true;
				rmin[0] = rmin[1] = rmin[2] = 1e9f;
				rmax[0] = rmax[1] = rmax[2] = -1e9f;
				for( bi = 0; bi < m_pStudioHeader->numbones; bi++ )
				{
					const float x = g_studio.bonestransform[bi][0][3];
					const float y = g_studio.bonestransform[bi][1][3];
					const float z = g_studio.bonestransform[bi][2][3];

					if( x < rmin[0] ) rmin[0] = x;
					if( y < rmin[1] ) rmin[1] = y;
					if( z < rmin[2] ) rmin[2] = z;
					if( x > rmax[0] ) rmax[0] = x;
					if( y > rmax[1] ) rmax[1] = y;
					if( z > rmax[2] ) rmax[2] = z;
				}
				gEngfuncs.Con_Reportf(
					"Xash3D GameCube: G162 viewmodel bones seq=%d f=%.2f span=(%.1f,%.1f,%.1f) frames=%d animtime=%.2f pitch=%.1f\n",
					e->curstate.sequence, f,
					rmax[0] - rmin[0], rmax[1] - rmin[1], rmax[2] - rmin[2],
					pseqdesc->numframes,
					e->curstate.animtime, e->angles[PITCH] );
				/* Clip (54/55) should sit on gun bone 49 — log if detached. */
				if( m_pStudioHeader->numbones > 55 )
				{
					const float gx = g_studio.bonestransform[49][0][3];
					const float gy = g_studio.bonestransform[49][1][3];
					const float gz = g_studio.bonestransform[49][2][3];
					const float cx = g_studio.bonestransform[54][0][3];
					const float cy = g_studio.bonestransform[54][1][3];
					const float cz = g_studio.bonestransform[54][2][3];
					const float dx = cx - gx, dy = cy - gy, dz = cz - gz;

					gEngfuncs.Con_Reportf(
						"Xash3D GameCube: G379 VM gun bone49=(%.1f,%.1f,%.1f) clip54=(%.1f,%.1f,%.1f) d=%.1f\n",
						gx, gy, gz, cx, cy, cz,
						sqrtf( dx * dx + dy * dy + dz * dz ));
				}
			}
		}
	}
#endif
}

/*
====================
StudioSaveBones

====================
*/
static unsigned r_gc_bones_serial = 1; /* one per bone setup: keys r_gx_actor.c's view x bone cache */

static void R_StudioSaveBones( void )
{
	mstudiobone_t *pbones = (mstudiobone_t *)((byte *)m_pStudioHeader + m_pStudioHeader->boneindex );

	if( ++r_gc_bones_serial == 0 )
		r_gc_bones_serial = 1;

	g_studio.cached_numbones = m_pStudioHeader->numbones;

	for( int i = 0; i < m_pStudioHeader->numbones; i++ )
	{
		Matrix3x4_Copy( g_studio.cached_bonestransform[i], g_studio.bonestransform[i] );
		Matrix3x4_Copy( g_studio.cached_lighttransform[i], g_studio.lighttransform[i] );
		Q_strncpy( g_studio.cached_bonenames[i], pbones[i].name, 32 );
	}
}

/*
====================
StudioBuildNormalTable

NOTE: m_pSubModel must be set
====================
*/
static void R_StudioBuildNormalTable( void )
{
	cl_entity_t   *e = RI.currententity;
	mstudiomesh_t *pmesh;
	int           i, j;

	Assert( m_pSubModel != NULL );

	// reset chrome cache
	for( i = 0; i < m_pStudioHeader->numbones; i++ )
		g_studio.chromeage[i] = 0;

	for( i = 0; i < m_pSubModel->numverts; i++ )
		g_studio.normaltable[i] = -1;

	for( j = 0; j < m_pSubModel->nummesh; j++ )
	{
		short *ptricmds;

		pmesh = (mstudiomesh_t *)(m_pSubModelBase + m_pSubModel->meshindex ) + j;
		ptricmds = (short *)(m_pSubModelBase + pmesh->triindex );

		while(( i = *( ptricmds++ )))
		{
			if( i < 0 )
				i = -i;

			for( ; i > 0; i--, ptricmds += 4 )
			{
				if( g_studio.normaltable[ptricmds[0]] < 0 )
					g_studio.normaltable[ptricmds[0]] = ptricmds[1];
			}
		}
	}

	g_studio.chrome_origin[0] = cos( r_glowshellfreq->value * g_studio.time ) * 4000.0f;
	g_studio.chrome_origin[1] = sin( r_glowshellfreq->value * g_studio.time ) * 4000.0f;
	g_studio.chrome_origin[2] = cos( r_glowshellfreq->value * g_studio.time * 0.33f ) * 4000.0f;

	if( e->curstate.rendercolor.r || e->curstate.rendercolor.g || e->curstate.rendercolor.b )
		TriColor4ub( e->curstate.rendercolor.r, e->curstate.rendercolor.g, e->curstate.rendercolor.b, 255 );
	else
		TriColor4ub( 255, 255, 255, 255 );
}

/*
====================
StudioGenerateNormals

NOTE: m_pSubModel must be set
g_studio.verts must be computed
====================
*/
static void R_StudioGenerateNormals( void )
{
	int           v0, v1, v2;
	vec3_t        e0, e1, norm;
	mstudiomesh_t *pmesh;
	int           i, j;

	Assert( m_pSubModel != NULL );

	for( i = 0; i < m_pSubModel->numverts; i++ )
		VectorClear( g_studio.norms[i] );

	for( j = 0; j < m_pSubModel->nummesh; j++ )
	{
		short *ptricmds;

		pmesh = (mstudiomesh_t *)(m_pSubModelBase + m_pSubModel->meshindex ) + j;
		ptricmds = (short *)(m_pSubModelBase + pmesh->triindex );

		while(( i = *( ptricmds++ )))
		{
			if( i < 0 )
			{
				i = -i;

				if( i > 2 )
				{
					v0 = ptricmds[0]; ptricmds += 4;
					v1 = ptricmds[0]; ptricmds += 4;

					for( i -= 2; i > 0; i--, ptricmds += 4 )
					{
						v2 = ptricmds[0];

						VectorSubtract( g_studio.verts[v1], g_studio.verts[v0], e0 );
						VectorSubtract( g_studio.verts[v2], g_studio.verts[v0], e1 );
						CrossProduct( e1, e0, norm );

						VectorAdd( g_studio.norms[v0], norm, g_studio.norms[v0] );
						VectorAdd( g_studio.norms[v1], norm, g_studio.norms[v1] );
						VectorAdd( g_studio.norms[v2], norm, g_studio.norms[v2] );

						v1 = v2;
					}
				}
				else
				{
					ptricmds += i;
				}
			}
			else
			{
				if( i > 2 )
				{
					qboolean odd = false;

					v0 = ptricmds[0]; ptricmds += 4;
					v1 = ptricmds[0]; ptricmds += 4;

					for( i -= 2; i > 0; i--, ptricmds += 4 )
					{
						v2 = ptricmds[0];

						VectorSubtract( g_studio.verts[v1], g_studio.verts[v0], e0 );
						VectorSubtract( g_studio.verts[v2], g_studio.verts[v0], e1 );
						CrossProduct( e1, e0, norm );

						VectorAdd( g_studio.norms[v0], norm, g_studio.norms[v0] );
						VectorAdd( g_studio.norms[v1], norm, g_studio.norms[v1] );
						VectorAdd( g_studio.norms[v2], norm, g_studio.norms[v2] );

						if( odd )
							v1 = v2;
						else
							v0 = v2;

						odd = !odd;
					}
				}
				else
				{
					ptricmds += i;
				}
			}
		}
	}

	for( i = 0; i < m_pSubModel->numverts; i++ )
		VectorNormalize( g_studio.norms[i] );
}

/*
====================
StudioSetupChrome

====================
*/
static void R_StudioSetupChrome( float *pchrome, int bone, vec3_t normal )
{
	float n;

	if( g_studio.chromeage[bone] != g_studio.framecount )
	{
		// calculate vectors from the viewer to the bone. This roughly adjusts for position
		vec3_t chromeupvec;    // g_studio.chrome t vector in world reference frame
		vec3_t chromerightvec; // g_studio.chrome s vector in world reference frame
		vec3_t tmp;            // vector pointing at bone in world reference frame

		VectorNegate( g_studio.chrome_origin, tmp );
		tmp[0] += g_studio.lighttransform[bone][0][3];
		tmp[1] += g_studio.lighttransform[bone][1][3];
		tmp[2] += g_studio.lighttransform[bone][2][3];

		VectorNormalize( tmp );
		CrossProduct( tmp, RI.vright, chromeupvec );
		VectorNormalize( chromeupvec );
		CrossProduct( chromeupvec, tmp, chromerightvec );
		VectorNormalize( chromerightvec );

		Matrix3x4_VectorIRotate( g_studio.lighttransform[bone], chromeupvec, g_studio.chromeup[bone] );
		Matrix3x4_VectorIRotate( g_studio.lighttransform[bone], chromerightvec, g_studio.chromeright[bone] );

		g_studio.chromeage[bone] = g_studio.framecount;
	}

	// calc s coord
	n = DotProduct( normal, g_studio.chromeright[bone] );
	pchrome[0] = ( n + 1.0f ) * 32.0f;

	// calc t coord
	n = DotProduct( normal, g_studio.chromeup[bone] );
	pchrome[1] = ( n + 1.0f ) * 32.0f;
}

/*
====================
StudioCalcAttachments

====================
*/
static void R_StudioCalcAttachments( void )
{
	vec3_t forward, bonepos;
	vec3_t localOrg, localAng;

	// calculate attachment points
	mstudioattachment_t *pAtt = (mstudioattachment_t *)((byte *)m_pStudioHeader + m_pStudioHeader->attachmentindex );

	for( int i = 0; i < Q_min( MAXSTUDIOATTACHMENTS, m_pStudioHeader->numattachments ); i++ )
	{
		Matrix3x4_VectorTransform( g_studio.lighttransform[pAtt[i].bone], pAtt[i].org, RI.currententity->attachment[i] );
		VectorSubtract( RI.currententity->attachment[i], RI.currententity->origin, localOrg );
		Matrix3x4_OriginFromMatrix( g_studio.lighttransform[pAtt[i].bone], bonepos );
		VectorSubtract( localOrg, bonepos, forward ); // make forward
		VectorNormalizeFast( forward );
		VectorAngles( forward, localAng );
	}
}

/*
===============
pfnStudioSetupModel

===============
*/
static void R_StudioSetupModel( int bodypart, void **ppbodypart, void **ppsubmodel )
{
	if( bodypart > m_pStudioHeader->numbodyparts )
		bodypart = 0;

	m_pBodyPart = (mstudiobodyparts_t *)((byte *)m_pStudioHeader + m_pStudioHeader->bodypartindex ) + bodypart;

	int index = RI.currententity->curstate.body / m_pBodyPart->base;
	index = index % m_pBodyPart->nummodels;

	m_pSubModel = (mstudiomodel_t *)((byte *)m_pStudioHeader + m_pBodyPart->modelindex ) + index;
	m_pSubModelBase = (byte *)m_pStudioHeader;
#if XASH_GAMECUBE
	if( m_pSubModel->unused == GC_STUDIO_MESH_STREAMED )
	{
		extern byte *Mod_GCStudioMeshBase( studiohdr_t *phdr, mstudiomodel_t *pmodel );
		static mstudiomodel_t empty; /* not available this frame: draw nothing */

		m_pSubModelBase = Mod_GCStudioMeshBase( m_pStudioHeader, m_pSubModel );
		if( (uintptr_t)m_pSubModelBase < 0x80000000u )
		{
			memcpy( empty.name, m_pSubModel->name, sizeof( empty.name ));
			m_pSubModel = &empty;
			m_pSubModelBase = (byte *)m_pStudioHeader;
		}
	}
#endif

	if( ppbodypart )
		*ppbodypart = m_pBodyPart;
	if( ppsubmodel )
		*ppsubmodel = m_pSubModel;
}

/*
===============
R_StudioCheckBBox

===============
*/
static int R_StudioCheckBBox( void )
{
	if( !RI.currententity || !RI.currentmodel )
		return false;

	return R_StudioComputeBBox( NULL );
}

/*
===============
pfnStudioEntityLight

===============
*/
static void R_StudioEntityLight( alight_t *lightinfo )
{
	int         lnum, i, j, k;
	float       minstrength, dist2, f, r2;
	float       lstrength[MAX_LOCALLIGHTS];
	cl_entity_t *ent = RI.currententity;
	vec3_t      mid, origin;
	dlight_t    *el;

	g_studio.numlocallights = 0;

	if( !ent || !r_dynamic->value )
		return;

	for( i = 0; i < MAX_LOCALLIGHTS; i++ )
		lstrength[i] = 0;

	Matrix3x4_OriginFromMatrix( g_studio.rotationmatrix, origin );
	dist2 = 1000000.0f;
	k = 0;

	for( lnum = 0; lnum < MAX_ELIGHTS; lnum++ )
	{
		el = &tr.elights[lnum];

		if( el->die < g_studio.time || el->radius <= 0.0f )
			continue;

		if(( el->key & 0xFFF ) == ent->index )
		{
			int att = ( el->key >> 12 ) & 0xF;

			if( att )
				VectorCopy( ent->attachment[att], el->origin );
			else
				VectorCopy( ent->origin, el->origin );
		}

		VectorSubtract( origin, el->origin, mid );

		f = DotProduct( mid, mid );
		r2 = el->radius * el->radius;

		if( f > r2 )
			minstrength = r2 / f;
		else
			minstrength = 1.0f;

		if( minstrength > 0.05f )
		{
			if( g_studio.numlocallights >= MAX_LOCALLIGHTS )
			{
				for( j = 0, k = -1; j < g_studio.numlocallights; j++ )
				{
					if( lstrength[j] < dist2 && lstrength[j] < minstrength )
					{
						dist2 = lstrength[j];
						k = j;
					}
				}
			}
			else
				k = g_studio.numlocallights;

			if( k != -1 )
			{
				g_studio.locallightcolor[k][0] = LinearGammaTable( el->color.r << 2 );
				g_studio.locallightcolor[k][1] = LinearGammaTable( el->color.g << 2 );
				g_studio.locallightcolor[k][2] = LinearGammaTable( el->color.b << 2 );
				g_studio.locallightR2[k] = r2;
				g_studio.locallight[k] = el;
				lstrength[k] = minstrength;

				if( k >= g_studio.numlocallights )
					g_studio.numlocallights = k + 1;
			}
		}
	}
}

/*
===============
R_StudioSetupLighting

===============
*/
/* A film actor's or grunt's own shade (dod-gc dod_film.h DodFilm_ActorLook): rendercolor on an entity tagged
 * GC_FILM_ACTOR_TAG with a normal rendermode multiplies his light colour by rendercolor / 128, so 128 128 128 is
 * unchanged. Two men in the same uniform then read as sun-faded, dirty or new issue at no texture cost. Any other
 * entity, and an actor whose rendercolor is 0 0 0, keeps the GoldSrc rule (rendercolor ignored in kRenderNormal).
 * r_looks 0 turns it off. */
static void R_StudioApplyLookTint( const cl_entity_t *e )
{
#if XASH_GAMECUBE
	const color24 *c;

	if( !e || e->curstate.iuser4 != GC_FILM_ACTOR_TAG || e->curstate.rendermode != kRenderNormal )
		return;
	c = &e->curstate.rendercolor;
	if( !c->r && !c->g && !c->b )
		return;
	if( !r_looks.value )
		return;
	g_studio.lightcolor[0] *= c->r * ( 1.0f / 128.0f );
	g_studio.lightcolor[1] *= c->g * ( 1.0f / 128.0f );
	g_studio.lightcolor[2] *= c->b * ( 1.0f / 128.0f );
#else
	(void)e;
#endif
}

static void R_StudioSetupLighting( alight_t *plight )
{
	float scale = 1.0f;

	if( !m_pStudioHeader || !plight )
		return;

	if( RI.currententity != NULL )
		scale = RI.currententity->curstate.scale;

	g_studio.ambientlight = plight->ambientlight;
	g_studio.shadelight = plight->shadelight;
	VectorCopy( plight->plightvec, g_studio.lightvec );

	for( int i = 0; i < m_pStudioHeader->numbones; i++ )
	{
		Matrix3x4_VectorIRotate( g_studio.lighttransform[i], plight->plightvec, g_studio.blightvec[i] );
		if( scale > 1.0f )
			VectorNormalize( g_studio.blightvec[i] );            // in case model may be scaled
	}

	VectorCopy( plight->color, g_studio.lightcolor );
#if XASH_GAMECUBE
	/* Bisect switch: white light colour, keep the light level. */
	if( gEngfuncs.Sys_CheckParm( "-gcstudiowhite" ))
		VectorSet( g_studio.lightcolor, 1.0f, 1.0f, 1.0f );
#endif
	R_StudioApplyLookTint( RI.currententity );
}

/*
===============
R_StudioLighting

===============
*/
static void R_StudioLighting( float *lv, int bone, int flags, vec3_t normal )
{
	float illum;

	if( FBitSet( flags, STUDIO_NF_FULLBRIGHT ))
	{
		*lv = 1.0f;
		return;
	}

	illum = g_studio.ambientlight;

	if( FBitSet( flags, STUDIO_NF_FLATSHADE ))
	{
		illum += g_studio.shadelight * 0.8f;
	}
	else
	{
		float r, lightcos;

		if( bone != -1 )
			lightcos = DotProduct( normal, g_studio.blightvec[bone] );
		else
			lightcos = DotProduct( normal, g_studio.lightvec ); // -1 colinear, 1 opposite
		if( lightcos > 1.0f )
			lightcos = 1.0f;

		illum += g_studio.shadelight;

		r = SHADE_LAMBERT;

		// do modified hemispherical lighting
		if( r <= 1.0f )
		{
			r += 1.0f;
			lightcos = (( r - 1.0f ) - lightcos ) / r;
			if( lightcos > 0.0f )
				illum += g_studio.shadelight * lightcos;
		}
		else
		{
			lightcos = ( lightcos + ( r - 1.0f )) / r;
			if( lightcos > 0.0f )
				illum -= g_studio.shadelight * lightcos;
		}

		illum = Q_max( illum, 0.0f );
	}

	illum = Q_min( illum, 255.0f );

	*lv = LightToTexGamma( illum * 4 ) / 1023.0f;
}

/*
====================
R_LightLambert

====================
*/
static void R_LightLambert( vec4_t light[MAX_LOCALLIGHTS], const vec3_t normal, const vec3_t color, byte *out )
{
	if( !g_studio.numlocallights )
	{
		VectorScale( color, 255.0f, out );
		return;
	}

	vec3_t finalLight = { 0, 0, 0 };

	for( int i = 0; i < g_studio.numlocallights; i++ )
	{
		float r;

		r = DotProduct( normal, light[i] );
		if( likely( !tr.fFlipViewModel ))
			r = -r;

		if( r > 0.0f )
		{
			vec3_t localLight;
			float  temp;

			if( light[i][3] == 0.0f )
			{
				float r2 = DotProduct( light[i], light[i] );

				if( r2 > 0.0f )
					light[i][3] = g_studio.locallightR2[i] / ( r2 * sqrt( r2 ));
				else
					light[i][3] = 0.0001f;
			}

			temp = r * light[i][3];

			VectorAddScalar( g_studio.locallightcolor[i], temp, localLight );
			VectorAdd( finalLight, localLight, finalLight );
		}
	}

	if( !VectorIsNull( finalLight ))
	{
		for( int i = 0; i < 3; i++ )
		{
			float c = finalLight[i] + LinearGammaTable( color[i] * 1023.0f );

			if( c > 1023.0f )
				out[i] = 255;
			else
				out[i] = ScreenGammaTable( c ) >> 2;
		}
	}
	else
	{
		VectorScale( color, 255.0f, out );
	}
}

static void R_StudioSetColorBegin( short *ptricmds, vec3_t *pstudionorms )
{
	float  *lv = (float *)g_studio.lightvalues[ptricmds[1]];
	rgba_t color;

	color[3] = tr.blend * 255;

	R_LightLambert( g_studio.lightpos[ptricmds[0]], pstudionorms[ptricmds[1]], lv, color );
	TriColor4ub( color[0], color[1], color[2], color[3] );
}


/*
====================
R_LightStrength

====================
*/
static void R_LightStrength( int bone, vec3_t localpos, vec4_t light[MAX_LOCALLIGHTS] )
{
	int i;

	if( g_studio.lightage[bone] != g_studio.framecount )
	{
		for( i = 0; i < g_studio.numlocallights; i++ )
		{
			dlight_t *el = g_studio.locallight[i];
			Matrix3x4_VectorITransform( g_studio.lighttransform[bone], el->origin, g_studio.lightbonepos[bone][i] );
		}

		g_studio.lightage[bone] = g_studio.framecount;
	}

	for( i = 0; i < g_studio.numlocallights; i++ )
	{
		VectorSubtract( localpos, g_studio.lightbonepos[bone][i], light[i] );
		light[i][3] = 0.0f;
	}
}

/*
===============
R_StudioSetupSkin

===============
*/
static void R_StudioSetupSkin( studiohdr_t *ptexturehdr, int index )
{
	mstudiotexture_t *ptexture = NULL;

	if( FBitSet( g_nForceFaceFlags, STUDIO_NF_CHROME ))
	{
		GL_Bind( XASH_TEXTURE0, tr.whiteTexture );
#if XASH_GAMECUBE
		R_GXStudioBindTexnum( (unsigned)tr.whiteTexture );
#endif
		return;
	}

	if( ptexturehdr == NULL )
		return;

#if XASH_GAMECUBE
	/* The r_snow 2 snowpack: its skin never reaches the GPU in a capture
	 * (14 KiB of heap there; it drew black with rainbow edges, dod_kalt v14),
	 * and it is snow-white fullbright anyway. */
	if( RI.currentmodel && Q_stristr( RI.currentmodel->name, "_snow.mdl" ))
	{
		GL_Bind( XASH_TEXTURE0, tr.whiteTexture );
		R_GXStudioBindTexnum( (unsigned)tr.whiteTexture );
		return;
	}
	/* Lean w_crowbar stub: numtextures=0 / skinindex=0 — never index hdr. */
	if( ptexturehdr->numtextures <= 0 || ptexturehdr->textureindex <= 0
		|| index < 0 || index >= ptexturehdr->numtextures )
	{
		GL_Bind( XASH_TEXTURE0, tr.whiteTexture );
		R_GXStudioBindTexnum( (unsigned)tr.whiteTexture );
		return;
	}
#endif

	// NOTE: user may ignore to call StudioRemapColors and remap_info will be unavailable
	if( m_fDoRemap )
		ptexture = gEngfuncs.CL_GetRemapInfoForEntity( RI.currententity )->ptexture;
	if( !ptexture )
		ptexture = (mstudiotexture_t *)((byte *)ptexturehdr + ptexturehdr->textureindex );        // fallback
#if XASH_GAMECUBE
	{
		/* One line per carried gun (p_*): which texture its skin binds. */
		static char gun_seen[8][24];
		int g;

		for( g = 0; Q_stristr( ptexturehdr->name, "p_" ) && g < 8; g++ )
		{
			const char *base = ptexturehdr->name, *c;

			for( c = ptexturehdr->name; *c; c++ )   /* MDL names carry the modeller's path, \\ or / */
				if( *c == '\\' || *c == '/' )
					base = c + 1;
			if( Q_strnicmp( base, "p_", 2 ))
				break;
			if( !Q_strncmp( gun_seen[g], base, sizeof( gun_seen[g] ) - 1 ))
				break;
			if( !gun_seen[g][0] )
			{
				const int ti = ptexture[index].index;
				image_t *img = ( ti > 0 && (unsigned)ti < (unsigned)MAX_TEXTURES ) ? R_GetTexture( (unsigned)ti ) : NULL;

				Q_strncpy( gun_seen[g], base, sizeof( gun_seen[g] ));
				gEngfuncs.Con_Reportf( "Xash3D GameCube: gun skin %s skin[%d] %s %dx%d flags=%x remap=%d -> tex=%d img=%s %dx%d\n",
					base, index, ptexture[index].name, ptexture[index].width, ptexture[index].height,
					ptexture[index].flags, (int)m_fDoRemap, ti,
					( img && img->name[0] ) ? img->name : "?", img ? img->width : 0, img ? img->height : 0 );
				break;
			}
		}
	}
#endif

	if( r_lightmap->value && !r_fullbright->value )
	{
		GL_Bind( XASH_TEXTURE0, tr.whiteTexture );
#if XASH_GAMECUBE
		R_GXStudioBindTexnum( (unsigned)tr.whiteTexture );
#endif
	}
#if XASH_GAMECUBE
	else if( !ptexture[index].index
		|| (unsigned)ptexture[index].index >= (unsigned)MAX_TEXTURES )
	{
		/* Mesh-only / tip-skipped skins leave raw MDL offsets in .index. */
		GL_Bind( XASH_TEXTURE0, tr.whiteTexture );
		R_GXStudioBindTexnum( (unsigned)tr.whiteTexture );
	}
#endif
	else
	{
		GL_Bind( XASH_TEXTURE0, ptexture[index].index );
#if XASH_GAMECUBE
		{
			/* One line per model that reaches the screen with a real skin. */
			static char seen[16][32];
			int i;

			for( i = 0; RI.currentmodel && i < 16; i++ )
			{
				if( !Q_strcmp( seen[i], RI.currentmodel->name + 7 ))
					break;
				if( !seen[i][0] )
				{
					Q_strncpy( seen[i], RI.currentmodel->name + 7, sizeof( seen[i] ));
					gEngfuncs.Con_Reportf( "Xash3D GameCube: studio skinned %s tex=%d %s\n",
						RI.currentmodel->name, ptexture[index].index, ptexture[index].name );
					break;
				}
			}
		}
		R_GXStudioBindTexnum( (unsigned)ptexture[index].index );
#endif
	}
}

/*
===============
R_StudioGetTexture

Doesn't changes studio global state at all
===============
*/
mstudiotexture_t * GAME_EXPORT R_StudioGetTexture( cl_entity_t *e )
{
	mstudiotexture_t *ptexture;
	studiohdr_t      *phdr, *thdr;

	if(( phdr = gEngfuncs.Mod_Extradata( mod_studio, e->model )) == NULL )
		return NULL;

	thdr = m_pStudioHeader;
	if( !thdr )
		return NULL;

	if( m_fDoRemap )
		ptexture = gEngfuncs.CL_GetRemapInfoForEntity( e )->ptexture;
	else
		ptexture = (mstudiotexture_t *)((byte *)thdr + thdr->textureindex );

	return ptexture;
}

static void R_StudioSetRenderamt( int iRenderamt )
{
	if( !RI.currententity )
		return;

	RI.currententity->curstate.renderamt = iRenderamt;
	tr.blend = CL_FxBlend( RI.currententity ) / 255.0f;
}

/*
===============
R_StudioSetCullState

sets true for enable backculling (for left-hand viewmodel)
===============
*/
static void R_StudioSetCullState( int iCull )
{
	// This function intentionally does nothing
}

/*
===============
R_StudioRenderShadow

just a prefab for render shadow
===============
*/
static void R_StudioRenderShadow( int iSprite, float *p1, float *p2, float *p3, float *p4 )
{
	if( !p1 || !p2 || !p3 || !p4 )
		return;

	if( TriSpriteTexture( CL_ModelHandle( iSprite ), 0 ))
	{
		TriRenderMode( kRenderTransAlpha );
		_TriColor4f( 0.0f, 0.0f, 0.0f, 1.0f );

		TriBegin( TRI_QUADS );
		TriTexCoord2f( 0.0f, 0.0f );
		TriVertex3fv( p1 );
		TriTexCoord2f( 0.0f, 1.0f );
		TriVertex3fv( p2 );
		TriTexCoord2f( 1.0f, 1.0f );
		TriVertex3fv( p3 );
		TriTexCoord2f( 1.0f, 0.0f );
		TriVertex3fv( p4 );
		TriEnd();

		TriRenderMode( kRenderNormal );
	}
}

/*
===============
R_StudioMeshCompare

Sorting opaque entities by model type
===============
*/
static int R_StudioMeshCompare( const sortedmesh_t *a, const sortedmesh_t *b )
{
	if( FBitSet( a->flags, STUDIO_NF_ADDITIVE ))
		return 1;

	if( FBitSet( a->flags, STUDIO_NF_MASKED ))
		return -1;

	return 0;
}

/*
===============
R_StudioDrawNormalMesh

generic path
===============
*/
#if XASH_GAMECUBE
#define R_GX_STUDIO_COLOR_CACHE 2048
static unsigned r_gx_studio_colors[R_GX_STUDIO_COLOR_CACHE]; /* packed RGBA per normal, 0 = not yet */
static qboolean r_gc_studio_emit_logged; /* G376 one-time emit log done */
static qboolean r_gx_studio_colors_ready; /* every normal of this submodel packed */
static int r_gc_points_serial;	/* one per R_StudioDrawPoints */
#endif

static void R_StudioDrawNormalMesh( short *ptricmds, vec3_t *pstudionorms, float s, float t )
{
	int   i;
#if XASH_GAMECUBE
	/* Direct Flipper emit — TriAPI GX gate dropped all lean world-studio
	 * verts (probe 20260807-173754: hdr resident, gx_tris=0). */
	if( GC_UseGxWorldDraw() )
	{
		static qboolean lean_mesh_gx_logged;
		int cmds = 0;

		if( !R_GXStudioIsActive() )
			R_GXStudioForceBegin( false );
		/* G376: ForceBegin cleared bound_tex — rebind SetupSkin's texture. */
		R_STUDIO_PROF( "studio: mesh setup (begin)" );
		R_GXStudioRebindPending();
		R_STUDIO_PROF( "studio: skin bind" );

		/* World studios without dynamic lights: pack each normal's colour
		 * once, then emit the tricmds straight into the FIFO. */
		if( r_gc_studio_emit_logged && !g_studio.numlocallights && m_pSubModel
			&& m_pSubModel->numnorms <= R_GX_STUDIO_COLOR_CACHE
			&& ( RI.currententity != tr.viewent || R_GXStudioVmDirectReady() ))
		{
			const short *pc = ptricmds;
			int n;

			/* The viewmodel's behind-near verts go onto the near plane once
			 * per submodel (the strip path did it per strip). */
			if( RI.currententity == tr.viewent )
			{
				static int vm_pushed_serial = -1;

				if( vm_pushed_serial != r_gc_points_serial )
				{
					vm_pushed_serial = r_gc_points_serial;
					R_GXStudioVmPushVerts( g_studio.verts, m_pSubModel->numverts );
				}
			}
			while( !r_gx_studio_colors_ready && ( n = *( pc++ )))
			{
				if( n < 0 )
					n = -n;
				for( ; n > 0; n--, pc += 4 )
				{
					if( !r_gx_studio_colors[pc[1]] )
					{
						R_StudioSetColorBegin( (short *)pc, pstudionorms );
						r_gx_studio_colors[pc[1]] = R_GXGetTriColorRGBA();
					}
				}
			}
			R_STUDIO_PROF( "studio: color prepass" );
			if( R_GXStudioEmitTricmds( ptricmds, (const float (*)[3])g_studio.verts,
				m_pSubModel->numverts, r_gx_studio_colors, s, t ))
			{
				R_STUDIO_PROF( "studio: fifo emit" );
				return;
			}
		}

		{
			static qboolean emit_bbox_logged;
			float emn[3], emx[3];
			int emit_n = 0, oob = 0, max_idx = -1, nverts_lim;
			int first_idx = -1;

			emn[0] = emn[1] = emn[2] = 1e9f;
			emx[0] = emx[1] = emx[2] = -1e9f;
			nverts_lim = m_pSubModel ? m_pSubModel->numverts : 0;

		while(( i = *( ptricmds++ )))
		{
			qboolean fan = false;
			gx_tri_vertex_t vx[64];
			int      nverts = 0;

			if( i < 0 )
			{
				fan = true;
				i = -i;
			}
			cmds++;
			for( ; i > 0 && nverts < 64; i--, ptricmds += 4 )
			{
				int idx = ptricmds[0];
				float *pos;

				if( idx > max_idx )
					max_idx = idx;
				if( first_idx < 0 )
					first_idx = idx;
				if( idx < 0 || idx >= nverts_lim )
				{
					oob++;
					continue;
				}
				pos = g_studio.verts[idx];

				/* Without dynamic lights the colour only depends on the
				 * normal: pack it once per normal, not per mesh vertex. */
				if( g_studio.numlocallights || ptricmds[1] >= R_GX_STUDIO_COLOR_CACHE
					|| !r_gx_studio_colors[ptricmds[1]] )
				{
					R_StudioSetColorBegin( ptricmds, pstudionorms );
					vx[nverts].c = R_GXGetTriColorRGBA();
					if( !g_studio.numlocallights && ptricmds[1] < R_GX_STUDIO_COLOR_CACHE )
						r_gx_studio_colors[ptricmds[1]] = vx[nverts].c;
				}
				else
					vx[nverts].c = r_gx_studio_colors[ptricmds[1]];
				vx[nverts].x = pos[0];
				vx[nverts].y = pos[1];
				vx[nverts].z = pos[2];
				vx[nverts].u = ptricmds[2] * s;
				vx[nverts].v = ptricmds[3] * t;
				if( !emit_bbox_logged )
				{
					if( pos[0] < emn[0] ) emn[0] = pos[0];
					if( pos[1] < emn[1] ) emn[1] = pos[1];
					if( pos[2] < emn[2] ) emn[2] = pos[2];
					if( pos[0] > emx[0] ) emx[0] = pos[0];
					if( pos[1] > emx[1] ) emx[1] = pos[1];
					if( pos[2] > emx[2] ) emx[2] = pos[2];
				}
				emit_n++;
				nverts++;
			}
			/* Drain any leftover verts if command was truncated by cap. */
			for( ; i > 0; i--, ptricmds += 4 )
				;

			if( nverts < 3 )
				continue;

			/* One strip or fan per command, not a GX_Begin per triangle
			 * resending all three vertices. */
			R_GXStudioEmitFanC( vx, nverts, !fan );
		}

		if( !emit_bbox_logged && emit_n > 0 )
		{
			emit_bbox_logged = true;
			r_gc_studio_emit_logged = true;
			gEngfuncs.Con_Reportf(
				"Xash3D GameCube: G376 studio emit %s n=%d oob=%d maxidx=%d first=%d bbox=(%.0f,%.0f,%.0f)-(%.0f,%.0f,%.0f)\n",
				( RI.currentmodel && RI.currentmodel->name[0] ) ? RI.currentmodel->name : "?",
				emit_n, oob, max_idx, first_idx,
				emn[0], emn[1], emn[2], emx[0], emx[1], emx[2] );
		}
		}

		if( !lean_mesh_gx_logged )
		{
			lean_mesh_gx_logged = true;
			gEngfuncs.Con_Reportf(
				"Xash3D GameCube: lean studio mesh GX cmds=%d tris=%d active=%d\n",
				cmds, R_GXStudioLastTriCount(), R_GXStudioIsActive() ? 1 : 0 );
		}
		return;
	}
#endif

	while(( i = *( ptricmds++ )))
	{
		if( i < 0 )
		{
			TriBegin( TRI_TRIANGLE_FAN );
			i = -i;
		}
		else
			TriBegin( TRI_TRIANGLE_STRIP );

		for( ; i > 0; i--, ptricmds += 4 )
		{
			R_StudioSetColorBegin( ptricmds, pstudionorms );

			TriTexCoord2f( ptricmds[2] * s, ptricmds[3] * t );
			TriVertex3fv( g_studio.verts[ptricmds[0]] );
		}

		TriEnd();
	}
}

/*
===============
R_StudioDrawNormalMesh

generic path
===============
*/
static void R_StudioDrawFloatMesh( short *ptricmds, vec3_t *pstudionorms )
{
	int   i;

	while(( i = *( ptricmds++ )))
	{
		if( i < 0 )
		{
			TriBegin( TRI_TRIANGLE_FAN );
			i = -i;
		}
		else
			TriBegin( TRI_TRIANGLE_STRIP );

		for( ; i > 0; i--, ptricmds += 4 )
		{
			R_StudioSetColorBegin( ptricmds, pstudionorms );
			TriTexCoord2f( HalfToFloat( ptricmds[2] ), HalfToFloat( ptricmds[3] ));
			TriVertex3fv( g_studio.verts[ptricmds[0]] );
		}

		TriEnd();
	}
}

/*
===============
R_StudioDrawNormalMesh

generic path
===============
*/
static void R_StudioDrawChromeMesh( short *ptricmds, vec3_t *pstudionorms, float s, float t, float scale )
{
	float    *lv, *av;
	int      i, idx;
	qboolean glowShell = ( scale > 0.0f ) ? true : false;
	vec3_t   vert;
#if XASH_GAMECUBE
	/* G168: prove chrome sphere UVs reach Flipper with real variation. */
	static qboolean g168_logged;
	int             chrome_samples = 0;
	float           chrome_umin = 1e9f, chrome_umax = -1e9f;
	float           chrome_vmin = 1e9f, chrome_vmax = -1e9f;
#endif

	while(( i = *( ptricmds++ )))
	{
		if( i < 0 )
		{
			TriBegin( TRI_TRIANGLE_FAN );
			i = -i;
		}
		else
			TriBegin( TRI_TRIANGLE_STRIP );

		for( ; i > 0; i--, ptricmds += 4 )
		{
			if( glowShell )
			{
				color24 *clr = &RI.currententity->curstate.rendercolor;
				float   cu, cv;

				idx = g_studio.normaltable[ptricmds[0]];
				av = g_studio.verts[ptricmds[0]];
				lv = g_studio.norms[ptricmds[0]];
				VectorMA( av, scale, lv, vert );
				TriColor4ub( clr->r, clr->g, clr->b, 255 );
				cu = g_studio.chrome[idx][0] * s;
				cv = g_studio.chrome[idx][1] * t;
				TriTexCoord2f( cu, cv );
#if XASH_GAMECUBE
				if( R_GXStudioIsActive() )
				{
					if( cu < chrome_umin )
						chrome_umin = cu;
					if( cu > chrome_umax )
						chrome_umax = cu;
					if( cv < chrome_vmin )
						chrome_vmin = cv;
					if( cv > chrome_vmax )
						chrome_vmax = cv;
					chrome_samples++;
				}
#endif
				TriVertex3fv( vert );
			}
			else
			{
				float cu, cv;

				idx = ptricmds[1];
				lv = (float *)g_studio.lightvalues[ptricmds[1]];
				R_StudioSetColorBegin( ptricmds, pstudionorms );
				cu = g_studio.chrome[idx][0] * s;
				cv = g_studio.chrome[idx][1] * t;
				TriTexCoord2f( cu, cv );
#if XASH_GAMECUBE
				if( R_GXStudioIsActive() )
				{
					if( cu < chrome_umin )
						chrome_umin = cu;
					if( cu > chrome_umax )
						chrome_umax = cu;
					if( cv < chrome_vmin )
						chrome_vmin = cv;
					if( cv > chrome_vmax )
						chrome_vmax = cv;
					chrome_samples++;
				}
#endif
				TriVertex3fv( g_studio.verts[ptricmds[0]] );
			}
		}

		TriEnd();
	}
#if XASH_GAMECUBE
	if( R_GXStudioIsActive() && !g168_logged && chrome_samples >= 16 )
	{
		float uspan = chrome_umax - chrome_umin;
		float vspan = chrome_vmax - chrome_vmin;
		float span = uspan > vspan ? uspan : vspan;

		g168_logged = true;
		gEngfuncs.Con_Reportf(
			"Xash3D GameCube: G168 studio chrome uv samples=%d u=[%.3f,%.3f] v=[%.3f,%.3f] span=%.3f\n",
			chrome_samples, chrome_umin, chrome_umax, chrome_vmin, chrome_vmax, span );
	}
#endif
}


/*
===============
R_StudioDrawPoints

===============
*/
#if XASH_GAMECUBE
/* R_StudioSetupSkin for r_gx_actor.c's list draw: binds mesh skin, as the CPU path does before each mesh. */
static void R_StudioGXBodySkin( int texture )
{
	R_StudioSetupSkin( m_pStudioHeader, texture );
	R_GXStudioRebindPending();
}

/* One body part from its display lists. False (nothing drawn) when this part or this frame needs the CPU path:
 * no lists in the blob, a material the lists cannot express, dynamic lights, a render effect. */
static qboolean R_StudioDrawPointsGX( const mstudiomesh_t *pmesh, const mstudiotexture_t *ptexture, const short *pskinref )
{
	static int disabled = -1;
	const cl_entity_t *e = RI.currententity;
	float lo, hi, amb[3], shade[3];
	int k;

	if( disabled < 0 )
		disabled = gEngfuncs.Sys_CheckParm( "-gcbodycpu" ) ? 1 : 0;
	/* A vehicle or prop under snow (two-bone tanks came this way bare, Tim on dod_kalt):
	 * the CPU path carries the snow stages. */
	if( R_GXStudioSnowOn())
		return false;
	if( disabled || !GC_UseGxWorldDraw() || e == tr.viewent || g_studio.numlocallights
		|| e->curstate.rendermode != kRenderNormal || e->curstate.renderfx == kRenderFxGlowShell
		|| g_nForceFaceFlags || FBitSet( m_pStudioHeader->flags, STUDIO_HAS_BONEWEIGHTS ))
		return false;
	for( k = 0; k < m_pSubModel->nummesh; k++ )
	{
		const int ref = pmesh[k].skinref;
		int tex;

		if( ref < 0 || ref >= m_pStudioHeader->numskinref )
			return false;
		tex = pskinref[ref];
		if( tex < 0 || tex >= m_pStudioHeader->numtextures || ptexture[tex].width <= 0 || ptexture[tex].height <= 0
			|| FBitSet( ptexture[tex].flags, STUDIO_NF_CHROME | STUDIO_NF_ADDITIVE | STUDIO_NF_FULLBRIGHT
				| STUDIO_NF_FLATSHADE | STUDIO_NF_UV_COORDS ))
			return false;
	}
	/* R_StudioLighting: ambient + shade x w, w = clamp(( 1 - cos ) / 1.5, 0, 1 ), then the gamma table. Flipper
	 * computes w per vertex; the table is applied at both ends here and the ramp between them is linear. */
	lo = (float)LightToTexGamma( (uint)( Q_min( g_studio.ambientlight, 255.0f ) * 4.0f )) / 1023.0f;
	hi = (float)LightToTexGamma( (uint)( Q_min( g_studio.ambientlight + g_studio.shadelight, 255.0f ) * 4.0f )) / 1023.0f;
	for( k = 0; k < 3; k++ )
	{
		amb[k] = g_studio.lightcolor[k] * lo;
		shade[k] = g_studio.lightcolor[k] * ( hi - lo );
	}
	return R_GXActorDrawBodyLists( m_pSubModelBase, m_pSubModel, m_pStudioHeader, g_studio.bonestransform,
		pmesh, ptexture, pskinref, g_studio.lightvec, amb, shade, R_StudioGXBodySkin, r_gc_bones_serial );
}

static qboolean r_gc_vm_bbox_logged;
#endif
static void R_StudioDrawPoints( void )
{
	int              i, j, k, m_skinnum;
	float            shellscale = 0.0f;
	qboolean         need_sort = false;
	qboolean         mesh_only = false;
	byte             *pvertbone;
	byte             *pnormbone;
	vec3_t           *pstudioverts;
	vec3_t           *pstudionorms;
	mstudiotexture_t *ptexture;
	mstudiomesh_t    *pmesh;
	short            *pskinref;
	float            lv_tmp;

	if( !m_pStudioHeader )
		return;

#if XASH_GAMECUBE
	/* Lost Coast characters: Flipper skins, lights and draws them from
	 * prebuilt display lists (gc_studio/<name>.gca, r_gx_actor.c). */
	if( GC_UseGxWorldDraw() && R_GXActorDraw( RI.currententity, RI.currentmodel,
		m_pStudioHeader, g_studio.bonestransform ))
		return;
#endif

	m_skinnum = RI.currententity->curstate.skin;
	pvertbone = (m_pSubModelBase + m_pSubModel->vertinfoindex );
	pnormbone = (m_pSubModelBase + m_pSubModel->norminfoindex );

	pmesh = (mstudiomesh_t *)(m_pSubModelBase + m_pSubModel->meshindex );
	pstudioverts = (vec3_t *)(m_pSubModelBase + m_pSubModel->vertindex );
	pstudionorms = (vec3_t *)(m_pSubModelBase + m_pSubModel->normindex );

#if XASH_GAMECUBE
	/* Mesh-only lean stubs (w_crowbar): textureindex/skinindex are 0. Treating
	 * the studiohdr as mstudiotexture_t* OOB-reads and hung Flipper
	 * (probe 20260807-171424). */
	mesh_only = ( m_pStudioHeader->numtextures <= 0
		|| m_pStudioHeader->numskinref <= 0
		|| m_pStudioHeader->textureindex <= 0
		|| m_pStudioHeader->skinindex <= 0 );
#endif
	ptexture = mesh_only ? NULL
		: (mstudiotexture_t *)((byte *)m_pStudioHeader + m_pStudioHeader->textureindex );
	pskinref = mesh_only ? NULL
		: (short *)((byte *)m_pStudioHeader + m_pStudioHeader->skinindex );
	if( !mesh_only && m_skinnum > 0 && m_skinnum < m_pStudioHeader->numskinfamilies )
		pskinref += ( m_skinnum * m_pStudioHeader->numskinref );

#if XASH_GAMECUBE
	/* A streamed body part whose blob carries display lists (dod-gc split_studio_mdl.py gx_section): Flipper
	 * skins and lights it. The CPU path below cost about 1 ms a body in transform, lighting and FIFO writes,
	 * 12 ms with a full server in view. */
	if( !mesh_only && m_pSubModel->unused == GC_STUDIO_MESH_STREAMED && m_pSubModelBase != (byte *)m_pStudioHeader
		&& R_StudioDrawPointsGX( pmesh, ptexture, pskinref ))
	{
		R_STUDIO_PROF( "studio: gx body" );
		return;
	}
#endif

	if( FBitSet( m_pStudioHeader->flags, STUDIO_HAS_BONEWEIGHTS ) && m_pSubModel->blendvertinfoindex != 0 && m_pSubModel->blendnorminfoindex != 0 )
	{
		mstudioboneweight_t *pvertweight = (mstudioboneweight_t *)((byte *)m_pStudioHeader + m_pSubModel->blendvertinfoindex );
		mstudioboneweight_t *pnormweight = (mstudioboneweight_t *)((byte *)m_pStudioHeader + m_pSubModel->blendnorminfoindex );
		matrix3x4           skinMat;

		for( i = 0; i < m_pSubModel->numverts; i++ )
		{
			R_StudioComputeSkinMatrix( &pvertweight[i], skinMat );
			Matrix3x4_VectorTransform( skinMat, pstudioverts[i], g_studio.verts[i] );
			R_LightStrength( pvertbone[i], pstudioverts[i], g_studio.lightpos[i] );
		}

		for( i = 0; i < m_pSubModel->numnorms; i++ )
		{
			R_StudioComputeSkinMatrix( &pnormweight[i], skinMat );
			Matrix3x4_VectorRotate( skinMat, pstudionorms[i], g_studio.norms[i] );
		}
	}
	else
	{
		for( i = 0; i < m_pSubModel->numverts; i++ )
		{
			Matrix3x4_VectorTransform( g_studio.bonestransform[pvertbone[i]], pstudioverts[i], g_studio.verts[i] );
			if( g_studio.numlocallights )
				R_LightStrength( pvertbone[i], pstudioverts[i], g_studio.lightpos[i] );
		}
#if XASH_GAMECUBE
		if(( gEngfuncs.Sys_CheckParm( "-gcnewgame" ) || GC_UseGxWorldDraw())
			&& m_pSubModel->numverts > 0
			&& RI.currententity == tr.viewent
			&& !r_gc_vm_bbox_logged ) /* one-time log: no per-frame vertex scan */
		{
			qboolean bbox_logged = false;
			float mn[3], mx[3];
			int b0 = pvertbone[0];

			VectorCopy( g_studio.verts[0], mn );
			VectorCopy( g_studio.verts[0], mx );
			for( i = 1; i < m_pSubModel->numverts; i++ )
			{
				int a;
				for( a = 0; a < 3; a++ )
				{
					if( g_studio.verts[i][a] < mn[a] ) mn[a] = g_studio.verts[i][a];
					if( g_studio.verts[i][a] > mx[a] ) mx[a] = g_studio.verts[i][a];
				}
			}
			if( !bbox_logged )
			{
				vec3_t eye_fwd, delta;
				float dmin = 1e9f, dmax = -1e9f;

				bbox_logged = true;
				r_gc_vm_bbox_logged = true;
				AngleVectors( RI.rvp.viewangles, eye_fwd, NULL, NULL );
				for( i = 0; i < m_pSubModel->numverts; i++ )
				{
					float d;

					VectorSubtract( g_studio.verts[i], RI.rvp.vieworigin, delta );
					d = DotProduct( eye_fwd, delta );
					if( d < dmin ) dmin = d;
					if( d > dmax ) dmax = d;
				}
				gEngfuncs.Con_Reportf(
					"Xash3D GameCube: G376 VM verts %s n=%d bone0=%d bbox=(%.0f,%.0f,%.0f)-(%.0f,%.0f,%.0f) depth=[%.1f,%.1f] ent=(%.0f,%.0f,%.0f)\n",
					( RI.currentmodel && RI.currentmodel->name[0] ) ? RI.currentmodel->name : "?",
					m_pSubModel->numverts, b0,
					mn[0], mn[1], mn[2], mx[0], mx[1], mx[2],
					dmin, dmax,
					RI.currententity->origin[0], RI.currententity->origin[1], RI.currententity->origin[2] );
			}
		}
#endif
	}

	R_STUDIO_PROF( "studio: vertex transform" );

	// generate shared normals for properly scaling glowing shell
	if( RI.currententity->curstate.renderfx == kRenderFxGlowShell )
	{
		float factor = ( 1.0f / 128.0f );
		shellscale = Q_max( factor, RI.currententity->curstate.renderamt * factor );
		R_StudioBuildNormalTable();
		R_StudioGenerateNormals();
	}

	for( j = k = 0; j < m_pSubModel->nummesh; j++ )
	{
		if( mesh_only )
			g_nFaceFlags = g_nForceFaceFlags;
		else
			g_nFaceFlags = ptexture[pskinref[pmesh[j].skinref]].flags | g_nForceFaceFlags;

		// fill in sortedmesh info
		g_studio.meshes[j].flags = g_nFaceFlags;
		g_studio.meshes[j].mesh = &pmesh[j];

		if( FBitSet( g_nFaceFlags, STUDIO_NF_MASKED | STUDIO_NF_ADDITIVE ))
			need_sort = true;

		if( RI.currententity->curstate.rendermode == kRenderTransAdd )
		{
			for( i = 0; i < pmesh[j].numnorms; i++, k++, pstudionorms++, pnormbone++ )
			{
				if( FBitSet( g_nFaceFlags, STUDIO_NF_CHROME ))
					R_StudioSetupChrome( g_studio.chrome[k], *pnormbone, (float *)pstudionorms );
				VectorSet( g_studio.lightvalues[k], tr.blend, tr.blend, tr.blend );
			}
		}
		else
		{
			for( i = 0; i < pmesh[j].numnorms; i++, k++, pstudionorms++, pnormbone++ )
			{
				if( FBitSet( m_pStudioHeader->flags, STUDIO_HAS_BONEWEIGHTS ))
					R_StudioLighting( &lv_tmp, -1, g_nFaceFlags, g_studio.norms[k] );
				else
					R_StudioLighting( &lv_tmp, *pnormbone, g_nFaceFlags, (float *)pstudionorms );

				if( FBitSet( g_nFaceFlags, STUDIO_NF_CHROME ))
					R_StudioSetupChrome( g_studio.chrome[k], *pnormbone, (float *)pstudionorms );
				VectorScale( g_studio.lightcolor, lv_tmp, g_studio.lightvalues[k] );
			}
		}
	}
#if XASH_GAMECUBE
	/* The r_snow 2 snowpack: one normal per vertex (normal i = vertex i), lit
	 * vertex by vertex from the map's light grid, so it keeps the street's
	 * shade (one light at its origin drew it flat, and fullbright painted
	 * the shade over white, dod_kalt v15). */
	if( RI.currentmodel && Q_stristr( RI.currentmodel->name, "_snow.mdl" )
		&& m_pSubModel->numnorms == m_pSubModel->numverts && m_pSubModel->numverts <= MAXSTUDIOVERTS )
	{
		extern qboolean R_GXLightGridSample( const float *org, byte *rgb );
		const vec3_t *pv = (const vec3_t *)((const byte *)m_pStudioHeader + m_pSubModel->vertindex );
		float sc[3] = { 232.0f, 238.0f, 248.0f };
		const char *col = gEngfuncs.pfnGetCvarString ? gEngfuncs.pfnGetCvarString( "r_snow_color" ) : NULL;
		int v;

		if( col && col[0] )
			sscanf( col, "%f %f %f", &sc[0], &sc[1], &sc[2] );
		for( v = 0; v < m_pSubModel->numverts; v++ )
		{
			vec3_t at;
			byte rgb[3];
			int c;

			VectorSet( at, pv[v][0], pv[v][1], pv[v][2] + 8.0f );
			if( !R_GXLightGridSample( at, rgb ))
				rgb[0] = rgb[1] = rgb[2] = 128;
			// the world's snow cover is r_snow_color times the lightmap at 2x
			// overbright (shaded street 231,233,200 on dod_kalt); the snowpack
			// lit by the bare grid sample came out darker and cooler beside it,
			// a lavender strip at the wall feet (v17d 186,190,189).
			for( c = 0; c < 3; c++ )
			{
				float l = Q_max( rgb[c], 60 ) * 2.0f / 255.0f;

				g_studio.lightvalues[v][c] = Q_min( l, 1.0f ) * ( sc[c] / 255.0f );
			}
		}
		{
			static int snow_lv_logs;

			if( snow_lv_logs < 4 && m_pSubModel->numverts > 2 )
			{
				const float *a = g_studio.lightvalues[0], *b = g_studio.lightvalues[m_pSubModel->numverts / 2];

				snow_lv_logs++;
				gEngfuncs.Con_Reportf( "Xash3D GameCube: snowpack light %d verts lv0=(%.2f,%.2f,%.2f) lvm=(%.2f,%.2f,%.2f)\n",
					m_pSubModel->numverts, a[0], a[1], a[2], b[0], b[1], b[2] );
			}
		}
	}
#endif

	R_STUDIO_PROF( "studio: normal lighting" );

	if( r_studio_sort_textures.value && need_sort )
	{
		// resort opaque and translucent meshes draw order
		qsort( g_studio.meshes, m_pSubModel->nummesh, sizeof( sortedmesh_t ), (void *)R_StudioMeshCompare );
	}

	// NOTE: rewind normals at start
	pstudionorms = (vec3_t *)(m_pSubModelBase + m_pSubModel->normindex );

#if XASH_GAMECUBE
	/* Without dynamic lights a vertex colour is its normal's light value
	 * (R_LightLambert scales it by 255): pack every normal's once here
	 * instead of walking each mesh's tricmds for it. */
	r_gx_studio_colors_ready = false;
	if( !g_studio.numlocallights && m_pSubModel->numnorms <= R_GX_STUDIO_COLOR_CACHE
		&& !gEngfuncs.Sys_CheckParm( "-gcnocolorpack" ))
	{
		for( i = 0; i < m_pSubModel->numnorms; i++ )
		{
			const float *lv = g_studio.lightvalues[i];
			const unsigned cr = (byte)( lv[0] * 255.0f ), cg = (byte)( lv[1] * 255.0f ), cb = (byte)( lv[2] * 255.0f );

			r_gx_studio_colors[i] = ( cr << 24 ) | ( cg << 16 ) | ( cb << 8 ) | 0xFFu;
		}
		{
			/* What the packed light looks like (Tim: bodies dark / tinted). */
			static double next_pack_log;
			static int pack_logs;

			if( pack_logs < 16 && g_studio.time >= next_pack_log && m_pSubModel->numnorms > 2 )
			{
				const float *a = g_studio.lightvalues[0], *b = g_studio.lightvalues[m_pSubModel->numnorms / 2];

				next_pack_log = g_studio.time + 2.0;
				pack_logs++;
				gEngfuncs.Con_Reportf( "Xash3D GameCube: studio pack %s vm=%d lc=(%.2f,%.2f,%.2f) amb=%.0f shade=%.0f lv0=(%.3f,%.3f,%.3f)=%08x lvm=(%.3f,%.3f,%.3f)=%08x\n",
					m_pSubModel->name, RI.currententity == tr.viewent ? 1 : 0,
					g_studio.lightcolor[0], g_studio.lightcolor[1], g_studio.lightcolor[2],
					g_studio.ambientlight, g_studio.shadelight,
					a[0], a[1], a[2], r_gx_studio_colors[0], b[0], b[1], b[2],
					r_gx_studio_colors[m_pSubModel->numnorms / 2] );
			}
		}
		r_gx_studio_colors_ready = true;
	}
	else
		memset( r_gx_studio_colors, 0, sizeof( r_gx_studio_colors[0] )
			* Q_min( m_pSubModel->numnorms, R_GX_STUDIO_COLOR_CACHE ));
	r_gc_points_serial++;
	R_STUDIO_PROF( "studio: sort+color clear" );
#endif
	for( j = 0; j < m_pSubModel->nummesh; j++ )
	{
		float oldblend = tr.blend;
		short *ptricmds;
		float s, t;

		pmesh = g_studio.meshes[j].mesh;
		ptricmds = (short *)(m_pSubModelBase + pmesh->triindex );

		if( mesh_only )
		{
			g_nFaceFlags = g_nForceFaceFlags;
			s = t = 1.0f / 64.0f;
		}
		else
		{
			g_nFaceFlags = ptexture[pskinref[pmesh->skinref]].flags | g_nForceFaceFlags;
			s = 1.0f / (float)ptexture[pskinref[pmesh->skinref]].width;
			t = 1.0f / (float)ptexture[pskinref[pmesh->skinref]].height;
		}

		if( FBitSet( g_nFaceFlags, STUDIO_NF_MASKED ))
		{
			// pglEnable( GL_ALPHA_TEST );
			// pglAlphaFunc( GL_GREATER, 0.5f );
			// pglDepthMask( GL_TRUE );
			if( R_ModelOpaque( RI.currententity->curstate.rendermode ))
				tr.blend = 1.0f;
		}
		else if( FBitSet( g_nFaceFlags, STUDIO_NF_ADDITIVE ))
		{
			if( R_ModelOpaque( RI.currententity->curstate.rendermode ))
			{
				// pglBlendFunc( GL_ONE, GL_ONE );
				// pglDepthMask( GL_FALSE );
				// pglEnable( GL_BLEND );
				R_AllowFog( false );
			}
			// else pglBlendFunc( GL_SRC_ALPHA, GL_ONE );
		}

		R_STUDIO_PROF( "studio: mesh flags" );
		R_StudioSetupSkin( m_pStudioHeader, mesh_only ? 0 : pskinref[pmesh->skinref] );
		R_STUDIO_PROF( "studio: setup skin" );

		{
			if( FBitSet( g_nFaceFlags, STUDIO_NF_CHROME ))
				R_StudioDrawChromeMesh( ptricmds, pstudionorms, s, t, shellscale );
			else if( FBitSet( g_nFaceFlags, STUDIO_NF_UV_COORDS ))
				R_StudioDrawFloatMesh( ptricmds, pstudionorms );
			else
				R_StudioDrawNormalMesh( ptricmds, pstudionorms, s, t );
		}

		if( FBitSet( g_nFaceFlags, STUDIO_NF_MASKED ))
		{
			// pglAlphaFunc( GL_GREATER, DEFAULT_ALPHATEST );
			// pglDisable( GL_ALPHA_TEST );
		}
		else if( FBitSet( g_nFaceFlags, STUDIO_NF_ADDITIVE ) && R_ModelOpaque( RI.currententity->curstate.rendermode ))
		{
			// pglDepthMask( GL_TRUE );
			// pglDisable( GL_BLEND );
			R_AllowFog( true );
		}

		r_stats.c_studio_polys += pmesh->numtris;
		tr.blend = oldblend;
	}
	R_STUDIO_PROF( "studio: mesh emit" );
}

/*
===============
R_StudioDrawHulls

===============
*/
static void R_StudioDrawHulls( void )
{
}

/*
===============
R_StudioDrawAbsBBox

===============
*/
static void R_StudioDrawAbsBBox( void )
{
	vec3_t p[8], tmp;
	float  lv;
	int    i;

	// looks ugly, skip
	if( RI.currententity == tr.viewent )
		return;

	if( !R_StudioComputeBBox( p ))
		return;

	GL_Bind( XASH_TEXTURE0, tr.whiteTexture );
	_TriColor4f( 0.5f, 0.5f, 1.0f, 0.5f );
	TriRenderMode( kRenderTransAdd );

	TriBegin( TRI_QUADS );
	for( i = 0; i < 6; i++ )
	{
		VectorClear( tmp );
		tmp[i % 3] = ( i < 3 ) ? 1.0f : -1.0f;
		R_StudioLighting( &lv, -1, 0, tmp );

		TriBrightness( lv );
		TriVertex3fv( p[boxpnt[i][0]] );
		TriVertex3fv( p[boxpnt[i][1]] );
		TriVertex3fv( p[boxpnt[i][2]] );
		TriVertex3fv( p[boxpnt[i][3]] );
	}
	TriEnd();
	TriRenderMode( kRenderNormal );
}

/*
===============
R_StudioDrawBones

===============
*/
static void R_StudioDrawBones( void )
{
}

static void R_StudioDrawAttachments( void )
{
}

/*
===============
R_StudioSetRemapColors

===============
*/
static void R_StudioSetRemapColors( int newTop, int newBottom )
{
	if( gEngfuncs.CL_EntitySetRemapColors( RI.currententity, RI.currentmodel, newTop, newBottom ))
		m_fDoRemap = true;
}

void R_StudioResetPlayerModels( void )
{
	memset( g_studio.player_models, 0, sizeof( g_studio.player_models ));
}

/*
===============
R_StudioSetupPlayerModel

===============
*/
static model_t *R_StudioSetupPlayerModel( int index )
{
	player_info_t  *info = gEngfuncs.pfnPlayerInfo( index );
	player_model_t *state;
#if XASH_GAMECUBE
	char mirror[MAX_QPATH];
#endif

	if( index < 0 || index >= gp_cl->maxclients )
		return NULL;

	state = &g_studio.player_models[index];

	// g-cont: force for "dev-mode", non-local games and menu preview
	if(( gpGlobals->developer || !ENGINE_GET_PARM( PARM_SINGLEPLAYER_GAME ) || !FBitSet( RI.rvp.flags, RF_DRAW_WORLD )) && info->model[0] )
	{
		if( Q_strcmp( state->name, info->model ))
		{
			Q_strncpy( state->name, info->model, sizeof( state->name ));
			state->name[sizeof( state->name ) - 1] = 0;

			Q_snprintf( state->modelname, sizeof( state->modelname ), "models/player/%s/%s.mdl", info->model, info->model );

			if( gEngfuncs.fsapi->FileExists( state->modelname, false ))
				state->model = gEngfuncs.Mod_ForName( state->modelname, false, true );
#if XASH_GAMECUBE
			/* The lean disc carries team bodies only as split gc_studio/<name>.mdl
			 * cores (the studio loader reads that mirror for the retail path). */
			else if( Q_snprintf( mirror, sizeof( mirror ), "gc_studio/%s.mdl", info->model ) > 0
				&& gEngfuncs.fsapi->FileExists( mirror, false ))
			{
				state->model = gEngfuncs.Mod_ForName( state->modelname, false, true );
				gEngfuncs.Con_Reportf( "Xash3D GameCube: player %d body %s %s\n", index,
					state->modelname, state->model ? "loaded" : "load failed" );
			}
#endif
			else
				state->model = NULL;

			if( !state->model )
				state->model = RI.currententity->model;
		}
	}
	else
	{
		if( state->model != RI.currententity->model )
			state->model = RI.currententity->model;
		state->name[0] = 0;
	}

	return state->model;
}

/*
================
R_GetEntityRenderMode

check for texture flags
================
*/
int R_GetEntityRenderMode( cl_entity_t *ent )
{
	int              i, opaque, trans;
	mstudiotexture_t *ptexture;
	cl_entity_t      *oldent;
	model_t          *model = NULL;
	studiohdr_t      *phdr;

	oldent = RI.currententity;
	RI.currententity = ent;

	if( ent->player ) // check it for real playermodel
		model = R_StudioSetupPlayerModel( ent->curstate.number - 1 );

	if( !model )
		model = ent->model;

	RI.currententity = oldent;

	if(( phdr = gEngfuncs.Mod_Extradata( mod_studio, model )) == NULL )
	{
		if( R_ModelOpaque( ent->curstate.rendermode ))
		{
			// forcing to choose right sorting type
			if(( model && model->type == mod_brush ) && FBitSet( model->flags, MODEL_TRANSPARENT ))
				return kRenderTransAlpha;
		}
		return ent->curstate.rendermode;
	}
	ptexture = (mstudiotexture_t *)((byte *)phdr + phdr->textureindex );

	for( opaque = trans = i = 0; i < phdr->numtextures; i++, ptexture++ )
	{
		// ignore chrome & additive it's just a specular-like effect
		if( FBitSet( ptexture->flags, STUDIO_NF_ADDITIVE ) && !FBitSet( ptexture->flags, STUDIO_NF_CHROME ))
			trans++;
		else
			opaque++;
	}

	// if model is more additive than opaque
	if( trans > opaque )
		return kRenderTransAdd;
	return ent->curstate.rendermode;
}

/*
===============
R_StudioClientEvents

===============
*/
static void R_StudioClientEvents( void )
{
	mstudioseqdesc_t *pseqdesc;
	mstudioevent_t   *pevent;
	cl_entity_t      *e = RI.currententity;
	int   i, sequence;
	float end, start;

	if( g_studio.frametime == 0.0 )
		return; // gamepaused

	// fill attachments with interpolated origin
	if( m_pStudioHeader->numattachments <= 0 )
	{
		Matrix3x4_OriginFromMatrix( g_studio.rotationmatrix, e->attachment[0] );
		Matrix3x4_OriginFromMatrix( g_studio.rotationmatrix, e->attachment[1] );
		Matrix3x4_OriginFromMatrix( g_studio.rotationmatrix, e->attachment[2] );
		Matrix3x4_OriginFromMatrix( g_studio.rotationmatrix, e->attachment[3] );
	}

	if( FBitSet( e->curstate.effects, EF_MUZZLEFLASH ))
	{
		dlight_t *el = gEngfuncs.CL_AllocElight( 0 );

		ClearBits( e->curstate.effects, EF_MUZZLEFLASH );
		VectorCopy( e->attachment[0], el->origin );
		el->die = gp_cl->time + 0.05f;
		el->color.r = 255;
		el->color.g = 192;
		el->color.b = 64;
		el->decay = 320;
		el->radius = 24;
	}

	sequence = bound( 0, e->curstate.sequence, m_pStudioHeader->numseq - 1 );
	pseqdesc = (mstudioseqdesc_t *)((byte *)m_pStudioHeader + m_pStudioHeader->seqindex ) + sequence;

	// no events for this animation
	if( pseqdesc->numevents == 0 )
		return;

	end = R_StudioEstimateFrame( e, pseqdesc, g_studio.time );
	start = end - e->curstate.framerate * gp_host->frametime * pseqdesc->fps;
	pevent = (mstudioevent_t *)((byte *)m_pStudioHeader + pseqdesc->eventindex );

	if( e->latched.sequencetime == e->curstate.animtime )
	{
		if( !FBitSet( pseqdesc->flags, STUDIO_LOOPING ))
			start = -0.01f;
	}

	for( i = 0; i < pseqdesc->numevents; i++ )
	{
		// ignore all non-client-side events
		if( pevent[i].event < EVENT_CLIENT )
			continue;

		if((float)pevent[i].frame > start && pevent[i].frame <= end )
			gEngfuncs.pfnStudioEvent( &pevent[i], e );
	}
}

/*
===============
R_StudioGetForceFaceFlags

===============
*/
static int R_StudioGetForceFaceFlags( void )
{
	return g_nForceFaceFlags;
}

/*
===============
R_StudioSetForceFaceFlags

===============
*/
static void R_StudioSetForceFaceFlags( int flags )
{
	g_nForceFaceFlags = flags;
}

/*
===============
pfnStudioSetHeader

===============
*/
static void R_StudioSetHeader( studiohdr_t *pheader )
{
	m_pStudioHeader = pheader;
	m_fDoRemap = false;
}

studiohdr_t *R_StudioGetHeader( void )
{
	return m_pStudioHeader;
}

/*
===============
R_StudioSetRenderModel

===============
*/
static void R_StudioSetRenderModel( model_t *model )
{
	RI.currentmodel = model;
}

/*
===============
R_StudioSetupRenderer

===============
*/
static void R_StudioSetupRenderer( int rendermode )
{
	studiohdr_t *phdr = m_pStudioHeader;
	int         i;

	if( rendermode > kRenderTransAdd )
		rendermode = 0;
	g_studio.rendermode = bound( 0, rendermode, kRenderTransAdd );

	// a point to setup local to world transform for boneweighted models
	if( phdr && FBitSet( phdr->flags, STUDIO_HAS_BONEINFO ))
	{
		// NOTE: extended boneinfo goes immediately after bones
		mstudioboneinfo_t *boneinfo = (mstudioboneinfo_t *)((byte *)phdr + phdr->boneindex + phdr->numbones * sizeof( mstudiobone_t ));

		for( i = 0; i < phdr->numbones; i++ )
			Matrix3x4_ConcatTransforms( g_studio.worldtransform[i], g_studio.bonestransform[i], boneinfo[i].poseToBone );
	}
}

/*
===============
R_StudioRestoreRenderer

===============
*/
static void R_StudioRestoreRenderer( void )
{
	m_fDoRemap = false;
}

/*
===============
R_StudioSetChromeOrigin

===============
*/
static void R_StudioSetChromeOrigin( void )
{
	VectorCopy( RI.rvp.vieworigin, g_studio.chrome_origin );
}

/*
===============
GL_StudioSetRenderMode

set rendermode for studiomodel
===============
*/
static void GL_StudioSetRenderMode( int rendermode )
{
	GL_SetRenderMode( rendermode );
}

/*
===============
GL_StudioDrawShadow

g-cont: don't modify this code it's 100% matched with
original GoldSrc code and used in some mods to enable
studio shadows with some asm tricks
===============
*/
static void GL_StudioDrawShadow( void )
{
}

/*
====================
StudioRenderFinal

====================
*/
static void R_StudioRenderFinal( void )
{
	int i, rendermode;

	rendermode = R_StudioGetForceFaceFlags() ? kRenderTransAdd : RI.currententity->curstate.rendermode;
	R_StudioSetupRenderer( rendermode );

	if( r_drawentities->value == 2 )
	{
		R_StudioDrawBones();
	}
	else if( r_drawentities->value == 3 )
	{
		R_StudioDrawHulls();
	}
	else
	{
		for( i = 0; i < m_pStudioHeader->numbodyparts; i++ )
		{
			R_StudioSetupModel( i, (void **)&m_pBodyPart, (void **)&m_pSubModel );

			GL_StudioSetRenderMode( rendermode );
			R_StudioDrawPoints();
			GL_StudioDrawShadow();
		}
	}

	if( r_drawentities->value == 4 )
	{
		TriRenderMode( kRenderTransAdd );
		R_StudioDrawHulls( );
		TriRenderMode( kRenderNormal );
	}

	if( r_drawentities->value == 5 )
	{
		R_StudioDrawAbsBBox( );
	}

	if( r_drawentities->value == 6 )
	{
		R_StudioDrawAttachments();
	}

	R_StudioRestoreRenderer();
}

/*
====================
StudioRenderModel

====================
*/
static void R_StudioRenderModel( void )
{
	R_StudioSetChromeOrigin();
	R_StudioSetForceFaceFlags( 0 );

	if( RI.currententity->curstate.renderfx == kRenderFxGlowShell )
	{
		RI.currententity->curstate.renderfx = kRenderFxNone;

		R_StudioRenderFinal( );

		R_StudioSetForceFaceFlags( STUDIO_NF_CHROME );
		TriSpriteTexture( gEngfuncs.GetDefaultSprite( REF_CHROME_SPRITE ), 0 );
		RI.currententity->curstate.renderfx = kRenderFxGlowShell;

		R_StudioRenderFinal( );
	}
	else
	{
		R_StudioRenderFinal( );
	}
}

/*
====================
StudioEstimateGait

====================
*/
static void R_StudioEstimateGait( entity_state_t *pplayer )
{
	vec3_t est_velocity;
	float  dt;

	dt = bound( 0.0f, g_studio.frametime, 1.0f );

	if( dt == 0.0f || m_pPlayerInfo->renderframe == tr.realframecount )
	{
		m_flGaitMovement = 0;
		return;
	}

	VectorSubtract( RI.currententity->origin, m_pPlayerInfo->prevgaitorigin, est_velocity );
	VectorCopy( RI.currententity->origin, m_pPlayerInfo->prevgaitorigin );
	m_flGaitMovement = VectorLength( est_velocity );

	if( dt <= 0.0f || m_flGaitMovement / dt < 5.0f )
	{
		m_flGaitMovement = 0.0f;
		est_velocity[0] = 0.0f;
		est_velocity[1] = 0.0f;
	}

	if( est_velocity[1] == 0.0f && est_velocity[0] == 0.0f )
	{
		float flYawDiff = RI.currententity->angles[YAW] - m_pPlayerInfo->gaityaw;

		flYawDiff = flYawDiff - (int)( flYawDiff / 360 ) * 360;
		if( flYawDiff > 180.0f )
			flYawDiff -= 360.0f;
		if( flYawDiff < -180.0f )
			flYawDiff += 360.0f;

		if( dt < 0.25f )
			flYawDiff *= dt * 4.0f;
		else
			flYawDiff *= dt;

		m_pPlayerInfo->gaityaw += flYawDiff;
		m_pPlayerInfo->gaityaw = m_pPlayerInfo->gaityaw - (int)( m_pPlayerInfo->gaityaw / 360 ) * 360;

		m_flGaitMovement = 0.0f;
	}
	else
	{
		m_pPlayerInfo->gaityaw = ( atan2( est_velocity[1], est_velocity[0] ) * 180 / M_PI_F );
		if( m_pPlayerInfo->gaityaw > 180.0f )
			m_pPlayerInfo->gaityaw = 180.0f;
		if( m_pPlayerInfo->gaityaw < -180.0f )
			m_pPlayerInfo->gaityaw = -180.0f;
	}

}

/*
====================
StudioProcessGait

====================
*/
static void R_StudioProcessGait( entity_state_t *pplayer )
{
	mstudioseqdesc_t *pseqdesc;
	int   iBlend;
	qboolean grid;
	float dt, flYaw; // view direction relative to movement

	if( RI.currententity->curstate.sequence < 0 || RI.currententity->curstate.sequence >= m_pStudioHeader->numseq )
		RI.currententity->curstate.sequence = 0;

	dt = bound( 0.0f, g_studio.frametime, 1.0f );

	pseqdesc = (mstudioseqdesc_t *)((byte *)m_pStudioHeader + m_pStudioHeader->seqindex ) + RI.currententity->curstate.sequence;

	grid = pseqdesc->numblends == 9 || pseqdesc->numblends == 3;
	if( pseqdesc->numblends == 9 )
	{
		// 3 x 3 aim grid: the pitch goes down the column (blending[1]),
		// first row up (+45), last row down (-45)
		const float b = RI.currententity->angles[PITCH] * 3.0f;

		iBlend = b <= -45.0f ? 255 : b >= 45.0f ? 0 : (int)(( 45.0f - b ) / 90.0f * 255.0f );
		RI.currententity->angles[PITCH] = 0.0f;
		RI.currententity->latched.prevangles[PITCH] = 0.0f;
		RI.currententity->curstate.blending[1] = iBlend;
		RI.currententity->latched.prevblending[1] = iBlend;
		RI.currententity->latched.prevseqblending[1] = iBlend;
	}
	else
	{
	R_StudioPlayerBlend( pseqdesc, &iBlend, &RI.currententity->angles[PITCH] );

	RI.currententity->latched.prevangles[PITCH] = RI.currententity->angles[PITCH];
	RI.currententity->curstate.blending[0] = iBlend;
	RI.currententity->latched.prevblending[0] = RI.currententity->curstate.blending[0];
	RI.currententity->latched.prevseqblending[0] = RI.currententity->curstate.blending[0];
	}
	R_StudioEstimateGait( pplayer );

	// calc side to side turning
	flYaw = RI.currententity->angles[YAW] - m_pPlayerInfo->gaityaw;
	flYaw = flYaw - (int)( flYaw / 360 ) * 360;
	if( flYaw < -180.0f )
		flYaw = flYaw + 360.0f;
	if( flYaw > 180.0f )
		flYaw = flYaw - 360.0f;

	if( flYaw > 120.0f )
	{
		m_pPlayerInfo->gaityaw = m_pPlayerInfo->gaityaw - 180.0f;
		m_flGaitMovement = -m_flGaitMovement;
		flYaw = flYaw - 180.0f;
	}
	else if( flYaw < -120.0f )
	{
		m_pPlayerInfo->gaityaw = m_pPlayerInfo->gaityaw + 180.0f;
		m_flGaitMovement = -m_flGaitMovement;
		flYaw = flYaw + 180.0f;
	}

	if( grid )
	{
		// the row of the grid turns the torso from the legs to the aim:
		// 90 degrees either way, the middle cell straight ahead
		float by = ( flYaw / 90.0f ) * 128.0f + 127.0f;
		int   iy;

		by = bound( 0.0f, by, 255.0f );
		iy = r_gc_aim_yaw_flip.value ? (int)by : (int)( 255.0f - by );
		if( pseqdesc->numblends == 3 )
		{
			// one row: sandbag and bipod aim, pitch only
			iy = RI.currententity->curstate.blending[0];
		}
		RI.currententity->curstate.blending[0] = iy;
		RI.currententity->latched.prevblending[0] = iy;
		RI.currententity->latched.prevseqblending[0] = iy;
	}

	// adjust torso
	RI.currententity->curstate.controller[0] = (( flYaw / 4.0f ) + 30.0f ) / ( 60.0f / 255.0f );
	RI.currententity->curstate.controller[1] = (( flYaw / 4.0f ) + 30.0f ) / ( 60.0f / 255.0f );
	RI.currententity->curstate.controller[2] = (( flYaw / 4.0f ) + 30.0f ) / ( 60.0f / 255.0f );
	RI.currententity->curstate.controller[3] = (( flYaw / 4.0f ) + 30.0f ) / ( 60.0f / 255.0f );
	RI.currententity->latched.prevcontroller[0] = RI.currententity->curstate.controller[0];
	RI.currententity->latched.prevcontroller[1] = RI.currententity->curstate.controller[1];
	RI.currententity->latched.prevcontroller[2] = RI.currententity->curstate.controller[2];
	RI.currententity->latched.prevcontroller[3] = RI.currententity->curstate.controller[3];

	RI.currententity->angles[YAW] = m_pPlayerInfo->gaityaw;
	if( RI.currententity->angles[YAW] < -0 )
		RI.currententity->angles[YAW] += 360.0f;
	RI.currententity->latched.prevangles[YAW] = RI.currententity->angles[YAW];

	if( pplayer->gaitsequence < 0 || pplayer->gaitsequence >= m_pStudioHeader->numseq )
		pplayer->gaitsequence = 0;

	pseqdesc = (mstudioseqdesc_t *)((byte *)m_pStudioHeader + m_pStudioHeader->seqindex ) + pplayer->gaitsequence;

	// calc gait frame
	if( pseqdesc->linearmovement[0] > 0 )
		m_pPlayerInfo->gaitframe += ( m_flGaitMovement / pseqdesc->linearmovement[0] ) * pseqdesc->numframes;
	else
		m_pPlayerInfo->gaitframe += pseqdesc->fps * dt;

	// do modulo
	m_pPlayerInfo->gaitframe = m_pPlayerInfo->gaitframe - (int)( m_pPlayerInfo->gaitframe / pseqdesc->numframes ) * pseqdesc->numframes;
	if( m_pPlayerInfo->gaitframe < 0 )
		m_pPlayerInfo->gaitframe += pseqdesc->numframes;
}

/*
===============
R_StudioDrawWeaponModel

The third-person weapon (p_*.mdl) on the current entity's saved bones: a player's,
or (GameCube) a scripted film actor's, which carries one the same way.
===============
*/
static void R_StudioDrawWeaponModel( int number, int weaponmodel, alight_t *lighting )
{
	cl_entity_t saveent = *RI.currententity;
	model_t     *pweaponmodel = CL_ModelHandle( weaponmodel );

	m_pStudioHeader = pweaponmodel ? (studiohdr_t *)gEngfuncs.Mod_Extradata( mod_studio, pweaponmodel ) : NULL;
#if XASH_GAMECUBE
	{
		static int weapon_logs;

		if( weapon_logs < 4 )
		{
			weapon_logs++;
			gEngfuncs.Con_Reportf( "Xash3D GameCube: player %d weaponmodel %d = %s header=%s carrier remap=%d\n",
				number, weaponmodel, pweaponmodel ? pweaponmodel->name : "(null)",
				m_pStudioHeader ? "yes" : "no", (int)m_fDoRemap );
		}
	}
	/* The lean precache can stand a resident w_crowbar in for a
	 * p_*.mdl that is not loaded; merged onto player bones it lay
	 * as a white crowbar at the bot's feet (ceres fmg). Attach
	 * only real third-person weapon models. */
	/* Bisect switch for the third-person weapon draw. */
	if( m_pStudioHeader && gEngfuncs.Sys_CheckParm( "-gcnopweapondraw" ))
		m_pStudioHeader = NULL;
	/* A runtime-loaded p_ whose cache was reused would hand MergeBones
	 * a garbage header (a wild seqdesc in EstimateFrame). */
	if( m_pStudioHeader && ( m_pStudioHeader->ident != IDSTUDIOHEADER
		|| m_pStudioHeader->numseq <= 0 || m_pStudioHeader->numbones <= 0
		|| m_pStudioHeader->numbones > MAXSTUDIOBONES ))
	{
		static int bad_logs;

		if( bad_logs++ < 4 )
			gEngfuncs.Con_Reportf( S_WARN "Xash3D GameCube: player weapon %s header is not a studio header (ident %08x); not drawn\n",
				pweaponmodel->name, (unsigned)m_pStudioHeader->ident );
		m_pStudioHeader = NULL;
	}
	if( m_pStudioHeader && !Q_stristr( pweaponmodel->name, "/p_" ))
	{
		static int stand_in_logs;

		if( stand_in_logs < 4 )
		{
			stand_in_logs++;
			gEngfuncs.Con_Reportf( "Xash3D GameCube: player weapon %d is %s, not a p_ model; not attached\n",
				weaponmodel, pweaponmodel->name );
		}
		m_pStudioHeader = NULL;
	}
#endif

	/* The third-person p_*.mdl may not be resident on GameCube (the
	 * studio budget defers it); a NULL header crashed MergeBones
	 * (ceres 1ff66ba, DAR 0xA4 = studiohdr numseq). Skip the gun. */
	if( m_pStudioHeader )
	{
		/* The gun has its own skins. The carrier's colour remap (left on
		 * by R_StudioSetRemapColors for a player model with remappable
		 * skins) would index the carrier's remapped texture table with
		 * the gun's skin refs: the gun drawn in the uniform's textures. */
		const qboolean remap = m_fDoRemap;

		m_fDoRemap = false;
		R_StudioMergeBones( RI.currententity, pweaponmodel );
		R_StudioSetupLighting( lighting );
		R_StudioRenderModel( );
		R_StudioCalcAttachments( );
		m_fDoRemap = remap;
	}

	*RI.currententity = saveent;
}

/*
===============
R_StudioDrawPlayer

===============
*/
#if XASH_GAMECUBE
/*
 * Studio header of the current model, or NULL when its mesh is not resident
 * (viewmodel meshes are evicted/refused under MEM1 pressure). Callers draw
 * nothing for a NULL header instead of dereferencing it. -gcvmmiss forces the
 * miss for every viewmodel (models/v_*) to exercise that path.
 */
static studiohdr_t *R_GCStudioHeader( void )
{
	static int force_miss = -1;
	studiohdr_t *hdr;

	if( force_miss < 0 )
		force_miss = gEngfuncs.Sys_CheckParm( "-gcvmmiss" ) ? 1 : 0;
	if( force_miss && RI.currentmodel && Q_stristr( RI.currentmodel->name, "models/v_" ))
		hdr = NULL;
	else
		hdr = (studiohdr_t *)gEngfuncs.Mod_Extradata( mod_studio, RI.currentmodel );
	if( !hdr )
	{
		static int miss_logged;

		if( miss_logged < 4 )
		{
			miss_logged++;
			gEngfuncs.Con_Reportf( "Xash3D GameCube: studio draw skipped, no resident mesh for '%s'\n",
				RI.currentmodel && RI.currentmodel->name[0] ? RI.currentmodel->name : "?" );
		}
	}
	return hdr;
}
#endif

static int R_StudioDrawPlayer( int flags, entity_state_t *pplayer )
{
	int      m_nPlayerIndex;
	alight_t lighting;
	vec3_t   dir;

	m_nPlayerIndex = pplayer->number - 1;

	if( m_nPlayerIndex < 0 || m_nPlayerIndex >= gp_cl->maxclients )
		return 0;

	RI.currentmodel = R_StudioSetupPlayerModel( m_nPlayerIndex );
	if( RI.currentmodel == NULL )
		return 0;

#if XASH_GAMECUBE
	R_StudioSetHeader( R_GCStudioHeader( ));
	if( !m_pStudioHeader )
		return 0;
#else
	R_StudioSetHeader((studiohdr_t *)gEngfuncs.Mod_Extradata( mod_studio, RI.currentmodel ));
#endif

	if( pplayer->gaitsequence )
	{
		m_pPlayerInfo = pfnPlayerInfo( m_nPlayerIndex );
		vec3_t orig_angles = Vec3( RI.currententity->angles );

		R_StudioProcessGait( pplayer );
#if XASH_GAMECUBE
		{
			/* Aim check: the blend the pitch became (127 = level). */
			static double next_blend_log[MAX_CLIENTS + 1];
			const int pi = m_nPlayerIndex + 1;

			if( pi > 0 && pi <= MAX_CLIENTS && gp_host->realtime >= next_blend_log[pi] )
			{
				next_blend_log[pi] = gp_host->realtime + 2.0;
				const mstudioseqdesc_t *sd = (const mstudioseqdesc_t *)((const byte *)m_pStudioHeader + m_pStudioHeader->seqindex ) + RI.currententity->curstate.sequence;

				gEngfuncs.Con_Reportf( "Xash3D GameCube: studio aim player %d pitch in %.1f blend %d seq %d '%s' (blend type %d %.1f..%.1f, %d blends) gait %d\n",
					pi, orig_angles[PITCH], RI.currententity->curstate.blending[0],
					RI.currententity->curstate.sequence, sd->label, sd->blendtype[0],
					sd->blendstart[0], sd->blendend[0], sd->numblends, pplayer->gaitsequence );
				/* Yaw check: aim yaw, legs yaw, torso controller (127 = no
				 * twist), and once per body which bone controllers exist. */
				gEngfuncs.Con_Reportf( "Xash3D GameCube: studio yaw player %d aim %.1f legs %.1f twist ctl %d %d %d %d gaitmove %.1f\n",
					pi, orig_angles[YAW], m_pPlayerInfo ? m_pPlayerInfo->gaityaw : -999.0f,
					RI.currententity->curstate.controller[0], RI.currententity->curstate.controller[1],
					RI.currententity->curstate.controller[2], RI.currententity->curstate.controller[3],
					m_flGaitMovement );
				{
					static const studiohdr_t *ctl_logged[8];
					int k, seen = 0;

					for( k = 0; k < 8; k++ )
						if( ctl_logged[k] == m_pStudioHeader )
							seen = 1;
					if( !seen )
					{
						const mstudiobonecontroller_t *bc = (const mstudiobonecontroller_t *)((const byte *)m_pStudioHeader + m_pStudioHeader->bonecontrollerindex );
						const mstudiobone_t *bones = (const mstudiobone_t *)((const byte *)m_pStudioHeader + m_pStudioHeader->boneindex );

						for( k = 0; k < 8 && ctl_logged[k]; k++ );
						if( k < 8 )
							ctl_logged[k] = m_pStudioHeader;
						gEngfuncs.Con_Reportf( "Xash3D GameCube: body %s has %d bone controllers\n",
							m_pStudioHeader->name, m_pStudioHeader->numbonecontrollers );
						for( k = 0; k < m_pStudioHeader->numbonecontrollers && k < 8; k++ )
							gEngfuncs.Con_Reportf( "Xash3D GameCube:   controller %d index %d bone %s type 0x%x range %.0f..%.0f\n",
								k, bc[k].index, ( bc[k].bone >= 0 && bc[k].bone < m_pStudioHeader->numbones ) ? bones[bc[k].bone].name : "?",
								bc[k].type, bc[k].start, bc[k].end );
					}
				}
			}
		}
#endif

		m_pPlayerInfo->gaitsequence = pplayer->gaitsequence;
		m_pPlayerInfo = NULL;

		R_StudioSetUpTransform( RI.currententity );
		VectorCopy( orig_angles, RI.currententity->angles );
	}
	else
	{
		RI.currententity->curstate.controller[0] = 127;
		RI.currententity->curstate.controller[1] = 127;
		RI.currententity->curstate.controller[2] = 127;
		RI.currententity->curstate.controller[3] = 127;
		RI.currententity->latched.prevcontroller[0] = RI.currententity->curstate.controller[0];
		RI.currententity->latched.prevcontroller[1] = RI.currententity->curstate.controller[1];
		RI.currententity->latched.prevcontroller[2] = RI.currententity->curstate.controller[2];
		RI.currententity->latched.prevcontroller[3] = RI.currententity->curstate.controller[3];

		m_pPlayerInfo = pfnPlayerInfo( m_nPlayerIndex );
		m_pPlayerInfo->gaitsequence = 0;

		R_StudioSetUpTransform( RI.currententity );
	}

	if( flags & STUDIO_RENDER )
	{
		// see if the bounding box lets us trivially reject, also sets
		if( !R_StudioCheckBBox( ))
			return 0;

		r_stats.c_studio_models_drawn++;
		g_studio.framecount++; // render data cache cookie

		if( m_pStudioHeader->numbodyparts == 0 )
			return 1;
	}

	m_pPlayerInfo = pfnPlayerInfo( m_nPlayerIndex );
	R_StudioSetupBones( RI.currententity );
	R_StudioSaveBones( );
	R_STUDIO_PROF( "studio: bones" );

	m_pPlayerInfo->renderframe = tr.realframecount;
	m_pPlayerInfo = NULL;

	if( flags & STUDIO_EVENTS )
	{
		R_StudioCalcAttachments( );
		R_StudioClientEvents( );

		// copy attachments into global entity array
		if( RI.currententity->index > 0 )
		{
			cl_entity_t *ent = CL_GetEntityByIndex( RI.currententity->index );
			/* Lean EmitBrush uses server edict indices; gcmap bootstrap
			 * maxEntities=2 → GetEntityByIndex NULL → memcpy DAR=0x620
			 * (attachment ofs) drawing nihilanth (20261105-082924). */
			if( ent )
				memcpy( ent->attachment, RI.currententity->attachment, sizeof( vec3_t ) * 4 );
		}
	}

	if( flags & STUDIO_RENDER )
	{
		// change body if it's a menu entity
		if( cl_himodels->value && ( RI.currentmodel != RI.currententity->model || !FBitSet( RI.rvp.flags, RF_DRAW_WORLD )))
		{
			// show highest resolution multiplayer model
			RI.currententity->curstate.body = 255;
		}

		if( !( !gpGlobals->developer && gp_cl->maxclients == 1 ) && ( RI.currentmodel == RI.currententity->model )
#if XASH_GAMECUBE
			/* DoD player bodies are class body x helmet x head x gear; body 1
			 * is another class's uniform (a blank one on brit-inf), not a
			 * helmet. The game picks it. */
			&& !( RI.currentmodel && ( Q_stristr( RI.currentmodel->name, "-inf/" ) || Q_stristr( RI.currentmodel->name, "-para/" )))
#endif
			)
			RI.currententity->curstate.body = 1; // force helmet

		lighting.plightvec = dir;
		R_EntityDynamicLight( RI.currententity, &lighting, FBitSet( RI.rvp.flags, RF_DRAW_WORLD ), g_studio.time, g_studio.lightspot, g_studio.lightvec );

		R_StudioEntityLight( &lighting );
#if XASH_GAMECUBE
		/* Bisect switch: light the bodies from the opposite side. */
		if( gEngfuncs.Sys_CheckParm( "-gclightflip" ))
			VectorNegate( lighting.plightvec, lighting.plightvec );
#endif

		// model and frame independant
		R_StudioSetupLighting( &lighting );
#if XASH_GAMECUBE
		/* Every ~4 s: what lights a player body (Tim: bots lit from below). */
		{
			static double next_log;
			static int light_logs;

			if( light_logs < 12 && g_studio.time >= next_log )
			{
				const movevars_t *mv = gp_movevars;

				next_log = g_studio.time + 4.0;
				light_logs++;
				gEngfuncs.Con_Reportf( "Xash3D GameCube: player light ent=%d org=(%.0f,%.0f,%.0f) amb=%d shade=%d vec=(%.2f,%.2f,%.2f) color=(%.2f,%.2f,%.2f) floor=(%d,%d,%d) skyvec=(%.2f,%.2f,%.2f) skycolor=(%.0f,%.0f,%.0f) bone0vec=(%.2f,%.2f,%.2f) aramlm=%d lp=%d skytrace=%d frac=%.3f\n",
					RI.currententity->index, RI.currententity->origin[0], RI.currententity->origin[1], RI.currententity->origin[2],
					lighting.ambientlight, lighting.shadelight,
					lighting.plightvec[0], lighting.plightvec[1], lighting.plightvec[2],
					lighting.color[0], lighting.color[1], lighting.color[2],
					RI.currententity->cvFloorColor.r, RI.currententity->cvFloorColor.g, RI.currententity->cvFloorColor.b,
					mv ? mv->skyvec[0] : 0.0f, mv ? mv->skyvec[1] : 0.0f, mv ? mv->skyvec[2] : 0.0f,
					mv ? mv->skycolor[0] : 0.0f, mv ? mv->skycolor[1] : 0.0f, mv ? mv->skycolor[2] : 0.0f,
					g_studio.blightvec[0][0], g_studio.blightvec[0][1], g_studio.blightvec[0][2],
					Mod_GCAramLightmapActive() ? 1 : 0, Mod_GCLightPointsActive( gp_cl->models[1] ) ? 1 : 0,
					r_gc_light_path, r_gc_light_frac );
			}
		}
#endif

		m_pPlayerInfo = pfnPlayerInfo( m_nPlayerIndex );

		// get remap colors
		g_nTopColor = m_pPlayerInfo->topcolor;
		g_nBottomColor = m_pPlayerInfo->bottomcolor;

		if( g_nTopColor < 0 )
			g_nTopColor = 0;
		if( g_nTopColor > 360 )
			g_nTopColor = 360;
		if( g_nBottomColor < 0 )
			g_nBottomColor = 0;
		if( g_nBottomColor > 360 )
			g_nBottomColor = 360;

		R_StudioSetRemapColors( g_nTopColor, g_nBottomColor );
		R_STUDIO_PROF( "studio: events+light setup" );

		R_StudioRenderModel( );
		m_pPlayerInfo = NULL;

		if( pplayer->weaponmodel )
			R_StudioDrawWeaponModel( pplayer->number, pplayer->weaponmodel, &lighting );
	}

	return 1;
}

/*
===============
R_StudioDrawModel

===============
*/
static int R_StudioDrawModel( int flags )
{
	alight_t lighting;
	vec3_t   dir;

	if( RI.currententity->curstate.renderfx == kRenderFxDeadPlayer )
	{
		entity_state_t deadplayer;
		int result;

		if( RI.currententity->curstate.renderamt <= 0
		    || RI.currententity->curstate.renderamt > gp_cl->maxclients )
			return 0;

		// get copy of player
		const entity_state_t *dead_src = R_StudioGetPlayerState( RI.currententity->curstate.renderamt - 1 );

		if( !dead_src )
			return 0;	/* a corpse of a slot this client has no state for */
		deadplayer = *dead_src;

		// clear weapon, movement state
		deadplayer.number = RI.currententity->curstate.renderamt;
		deadplayer.weaponmodel = 0;
		deadplayer.gaitsequence = 0;

		deadplayer.movetype = MOVETYPE_NONE;
		VectorCopy( RI.currententity->curstate.angles, deadplayer.angles );
		VectorCopy( RI.currententity->curstate.origin, deadplayer.origin );

		g_studio.interpolate = false;
		result = R_StudioDrawPlayer( flags, &deadplayer ); // draw as though it were a player
		g_studio.interpolate = true;

		return result;
	}

#if XASH_GAMECUBE
	R_StudioSetHeader( R_GCStudioHeader( ));
	if( !m_pStudioHeader )
		return 0;
#else
	R_StudioSetHeader((studiohdr_t *)gEngfuncs.Mod_Extradata( mod_studio, RI.currentmodel ));
#endif

	R_StudioSetUpTransform( RI.currententity );

	if( flags & STUDIO_RENDER )
	{
		// see if the bounding box lets us trivially reject, also sets
		if( !R_StudioCheckBBox( ))
		{
#if XASH_GAMECUBE
			/* Lean mesh-only hdr bb is often 0,0,0 — seq box can still cull
			 * the synthetic EmitBrush crowbar. Keep drawing. */
			if( !( gEngfuncs.Sys_CheckParm( "-gcnewgame" )
				&& !gEngfuncs.Sys_CheckParm( "-gcfullphysics" )
				&& m_pStudioHeader
				&& m_pStudioHeader->numtextures <= 0 ))
#endif
			return 0;
		}

#if XASH_GAMECUBE
		/* Rest-pose map props: ARAM-resident GX display lists (media/sd_*.gsd).
		 * Same tris/skins as CPU path — skips bone skin + FIFO rebuild. */
		if( GC_UseGxWorldDraw()
			&& R_GXStudioDLTryDraw( RI.currententity, RI.currentmodel ))
			return 1;
#endif

		r_stats.c_studio_models_drawn++;
		g_studio.framecount++; // render data cache cookie

		if( !m_pStudioHeader || m_pStudioHeader->numbodyparts == 0 )
			return 1;
	}

#if XASH_GAMECUBE
	/* A scripted film actor (dod-gc) is not a player, but plays like one: its legs
	 * walk a gait sequence under the weapon's upper-body aim sequence. The gait
	 * comes in controller[2] and the low bits of controller[3], flagged by bit 7 of
	 * controller[3] (DoD player models have no bone controllers), and walks at the
	 * entity's own frame. */
	player_info_t *film_saved_pi = m_pPlayerInfo;
	static player_info_t film_gait;

	g_film_latch = RI.currententity->curstate.iuser4 == GC_FILM_ACTOR_TAG && RI.currententity->index > 0
		? R_GXFilmLatch( RI.currententity->index ) : NULL;

	/* The film actor sets its frame and blend every server frame with no
	 * interpolation to do: the blend lerp's stale latched half (0, the grid's
	 * top row) had every man looking up whatever the server sent. */
	if( RI.currententity->curstate.weaponmodel && ( RI.currententity->curstate.controller[3] & 0x80 ))
	{
		RI.currententity->latched.prevblending[0] = RI.currententity->curstate.blending[0];
		RI.currententity->latched.prevblending[1] = RI.currententity->curstate.blending[1];
	}

	if( RI.currententity->curstate.weaponmodel && ( RI.currententity->curstate.controller[3] & 0x80 )
		&& m_pStudioHeader && m_pStudioHeader->numbonecontrollers == 0 )
	{
		const int gs = RI.currententity->curstate.controller[2]
			| (( RI.currententity->curstate.controller[3] & 0x7f ) << 8 );

		if( gs > 0 && gs < m_pStudioHeader->numseq )
		{
			const mstudioseqdesc_t *gd = (mstudioseqdesc_t *)((byte *)m_pStudioHeader + m_pStudioHeader->seqindex ) + gs;

			memset( &film_gait, 0, sizeof( film_gait ));
			film_gait.gaitsequence = gs;
			film_gait.gaitframe = RI.currententity->curstate.frame * ( gd->numframes > 1 ? gd->numframes - 1 : 0 ) / 256.0f;
			m_pPlayerInfo = &film_gait;
			g_film_gait = &film_gait;
		}
	}
#endif
	if( RI.currententity->curstate.movetype == MOVETYPE_FOLLOW )
		R_StudioMergeBones( RI.currententity, RI.currentmodel );
	else
		R_StudioSetupBones( RI.currententity );
#if XASH_GAMECUBE
	m_pPlayerInfo = film_saved_pi;
	g_film_latch = NULL;
	g_film_gait = NULL;
#endif

	R_StudioSaveBones();
	R_STUDIO_PROF( "studio: bones" );

	if( flags & STUDIO_EVENTS )
	{
		R_StudioCalcAttachments( );
		R_StudioClientEvents( );

		// copy attachments into global entity array
		if( RI.currententity->index > 0 )
		{
			cl_entity_t *ent = CL_GetEntityByIndex( RI.currententity->index );
			/* See R_StudioDrawPlayer: lean/bootstrap indices can be NULL. */
			if( ent )
				memcpy( ent->attachment, RI.currententity->attachment, sizeof( vec3_t ) * 4 );
		}
	}

	if( flags & STUDIO_RENDER )
	{
		lighting.plightvec = dir;
		R_EntityDynamicLight( RI.currententity, &lighting, FBitSet( RI.rvp.flags, RF_DRAW_WORLD ), g_studio.time, g_studio.lightspot, g_studio.lightvec );

		R_StudioEntityLight( &lighting );

		// model and frame independant
		R_StudioSetupLighting( &lighting );

		// get remap colors
		g_nTopColor = RI.currententity->curstate.colormap & 0xFF;
		g_nBottomColor = ( RI.currententity->curstate.colormap & 0xFF00 ) >> 8;

		R_StudioSetRemapColors( g_nTopColor, g_nBottomColor );
		R_STUDIO_PROF( "studio: events+light setup" );

		R_StudioRenderModel();
#if XASH_GAMECUBE
		/* Only the lean emitter sets weaponmodel on a non-player: scripted film actors. */
		if( RI.currententity->curstate.weaponmodel )
			R_StudioDrawWeaponModel( RI.currententity->index, RI.currententity->curstate.weaponmodel, &lighting );
#endif
	}

	return 1;
}

/*
=================
R_StudioDrawModelInternal
=================
*/
static void R_StudioDrawModelInternal( cl_entity_t *e, int flags )
{
#if XASH_GAMECUBE
	/* A MOHAA far plane: past it the fog is solid, and retail draws no
	 * character there either. Bones, skinning and lighting are the biggest
	 * part of a forest frame (12-15 ms for about twenty soldiers). */
	if( e && e != tr.viewent && FBitSet( RI.rvp.flags, RF_DRAW_WORLD ))
	{
		extern float R_GXMapFarplane( void );
		const float fp = R_GXMapFarplane();

		if( fp > 0.0f )
		{
			vec3_t d;
			const float reach = fp + 96.0f;	/* a body's half height and some */

			VectorSubtract( e->origin, RI.rvp.vieworigin, d );
			if( DotProduct( d, d ) > reach * reach )
				return;
		}
	}
	/* Lean New Game: client StudioDrawModel + STUDIO_EVENTS hung Flipper on
	 * the first world studio (probes 171034/171424). Engine path, render-only.
	 * Listen WorldDL (-gclistenserver / GC_UseGxWorldDraw) must use the same
	 * path — client StudioDrawModel skipped R_StudioSetupBones and left the
	 * CapFaces Garand as screen wings (ava-play99-65..68). */
	/* A film-tagged entity (film actor, dod-gc grunt) always takes this engine path: the client DLL's studio renderer, which
	 * -gcfullphysics otherwise selects, drew none of them (the game logic those need runs only with -gcfullphysics). */
	if(( gEngfuncs.Sys_CheckParm( "-gcnewgame" ) || GC_UseGxWorldDraw())
		&& ( !gEngfuncs.Sys_CheckParm( "-gcfullphysics" ) || ( e && e->curstate.iuser4 == GC_FILM_ACTOR_TAG )))
	{
#if XASH_DODGC_NETWORK
		/* DoD: the view model keeps its studio events, which is where retail
		 * takes the muzzle flash (5001) and the shell casings (6001/6002). */
		flags &= STUDIO_RENDER | ( e == tr.viewent ? STUDIO_EVENTS : 0 );
#else
		flags &= STUDIO_RENDER;
#endif
		if( !flags || !e )
			return;
		if( e->player )
			R_StudioDrawPlayer( flags, &e->curstate );
		else
			R_StudioDrawModel( flags );
		return;
	}
#endif
	if( !FBitSet( RI.rvp.flags, RF_DRAW_WORLD ))
	{
		if( e->player )
			R_StudioDrawPlayer( flags, &e->curstate );
		else
			R_StudioDrawModel( flags );
	}
	else
	{
		// select the properly method
		/* A player-flagged entity past the client slots (scripted actors, ceres caen 12 bots: DAR 0x4 in the
		 * client's StudioDrawPlayer at pplayer->number) has no player state: draw it as a model instead. */
		entity_state_t *pstate = e->player ? R_StudioGetPlayerState( e->index - 1 ) : NULL;

		if( pstate )
			pStudioDraw->StudioDrawPlayer( flags, pstate );
		else
			pStudioDraw->StudioDrawModel( flags );
	}
}

static cl_entity_t *R_FindParentEntity( cl_entity_t *e, cl_entity_t **entities, uint num_entities )
{
	uint i;

	for( i = 0; i < num_entities; i++ )
	{
		if( entities[i]->index == e->curstate.aiment )
			return entities[i];
	}

	return NULL;
}

/*
=================
R_DrawStudioModel
=================
*/
#if XASH_GAMECUBE
/* Per-entity studio draw counts for the client's NPC status dump. */
static unsigned short r_gc_studio_draws[1024];

unsigned R_GCStudioDrawCount( int index )
{
	return ( index >= 0 && index < 1024 ) ? r_gc_studio_draws[index] : 0;
}
#endif

void R_DrawStudioModel( cl_entity_t *e )
{
#if XASH_GAMECUBE
	qboolean gx_studio = false;

	if( e && e->index >= 0 && e->index < 1024 )
		r_gc_studio_draws[e->index]++;
	qboolean lean = gEngfuncs.Sys_CheckParm( "-gcnewgame" )
		&& !gEngfuncs.Sys_CheckParm( "-gcfullphysics" );

	if( e && GC_UseGxWorldDraw() )
	{
		/* ForceBegin: plain Begin could no-op if the world-live gate flaps. */
		R_GXStudioForceBegin( false );
		gx_studio = true;
	}
#endif
	R_StudioSetupTimings();

	if( e && e->curstate.iuser4 == GC_FILM_ACTOR_TAG )
	{
		static int entry_n;

		if(( entry_n++ % 100 ) == 0 )
			gEngfuncs.Con_Reportf( "Xash3D GameCube: film-tag draw entry %d: ent %d origin %.0f %.0f %.0f seq %d model %s player %d movetype %d\n", entry_n,
				e->index, e->origin[0], e->origin[1], e->origin[2], e->curstate.sequence, e->model ? e->model->name : "none", e->player, e->curstate.movetype );
	}

	if( e->player )
	{
		R_StudioDrawModelInternal( e, STUDIO_RENDER | STUDIO_EVENTS );
	}
	else if( e->curstate.movetype == MOVETYPE_FOLLOW )
	{
		cl_entity_t *parent = CL_GetEntityByIndex( e->curstate.aiment );

		if( !parent || !parent->model || parent->model->type != mod_studio )
		{
#if XASH_GAMECUBE
			if( gx_studio )
				R_GXStudioEnd();
#endif
			return;
		}

		parent = R_FindParentEntity( e, tr.draw_list->solid_entities, tr.draw_list->num_solid_entities );

		if( !parent )
			parent = R_FindParentEntity( e, tr.draw_list->trans_entities, tr.draw_list->num_trans_entities );

		if( parent )
		{
			RI.currententity = parent;
			R_StudioDrawModelInternal( RI.currententity, 0 );
			VectorCopy( RI.currententity->curstate.origin, e->curstate.origin );
			VectorCopy( RI.currententity->origin, e->origin );
			RI.currententity = e;

			R_StudioDrawModelInternal( e, STUDIO_RENDER | STUDIO_EVENTS );
		}
	}
	else
	{
		R_StudioDrawModelInternal( e, STUDIO_RENDER | STUDIO_EVENTS );
	}
#if XASH_GAMECUBE
	if( gx_studio )
	{
		if( lean && e )
		{
			static qboolean lean_studio_draw_logged;
			int tris = R_GXStudioLastTriCount();

			if( !lean_studio_draw_logged )
			{
				lean_studio_draw_logged = true;
				gEngfuncs.Con_Reportf(
					"Xash3D GameCube: lean studio Flipper draw %s gx_tris=%d hdr=%p\n",
					( e->model && e->model->name[0] ) ? e->model->name : "?",
					tris,
					e->model ? e->model->cache.data : NULL );
			}
		}
		R_GXStudioEnd();
	}
	(void)lean;
#endif
}


/*
=================
R_RunViewmodelEvents
=================
*/
void R_RunViewmodelEvents( void )
{
	int    i;

#if !XASH_DODGC_NETWORK
	/* The DoD route leaves r_drawviewmodel at 0 and draws the gun through
	 * the lean view model path; its events must still run. */
	if( r_drawviewmodel->value == 0 )
		return;
#endif

	if( ENGINE_GET_PARM( PARM_THIRDPERSON ))
		return;

	// ignore in thirdperson, camera view or client is died
	if( ENGINE_GET_PARM( PARM_LOCAL_HEALTH ) <= 0 || !CL_IsViewEntityLocalPlayer())
		return;

	RI.currententity = tr.viewent;

	if( !RI.currententity->model || RI.currententity->model->type != mod_studio )
		return;

	R_StudioSetupTimings();

	vec3_t simorg = Vec3( gp_cl->simorg );
	for( i = 0; i < 4; i++ )
		VectorCopy( simorg, RI.currententity->attachment[i] );
	RI.currentmodel = RI.currententity->model;

	R_StudioDrawModelInternal( RI.currententity, STUDIO_EVENTS );
}

/*
=================
R_DrawViewModel
=================
*/
void R_DrawViewModel( void )
{
	cl_entity_t *view = tr.viewent;
#if XASH_GAMECUBE
	qboolean gx_studio = false;
	extern qboolean GC_CapFacesWantViewmodel( void );
	const qboolean lean_vm = (( gEngfuncs.Sys_CheckParm( "-gcnewgame" )
			|| GC_CapFacesWantViewmodel()
			|| ( view && view->curstate.modelindex > 0 ))
		&& !gEngfuncs.Sys_CheckParm( "-gcfullphysics" )
		&& view && view->model && view->model->type == mod_studio
		&& view->model->cache.data
		&& ( GC_UseLowResWorldProbe() || GC_UseGxWorldDraw() ));
#endif

#if XASH_GAMECUBE
	/* The video stress test flythrough has no weapon in hand. Its skin is
	 * also not resident on this route, so it drew as a white hook. */
	if( gEngfuncs.Sys_CheckParm( "-gcvst" ))
		return;
	/* A cinematic camera owns the view (cine_play) and cine_viewmodel is 0.
	 * Checked before lean_vm below, which draws a held weapon whatever
	 * r_drawviewmodel says, so the gun showed in every film shot. */
	{
		extern qboolean CL_CineHideViewModel( void );

		if( CL_CineHideViewModel( ))
			return;
	}
#endif

	R_GatherPlayerLight( view );

#if XASH_GAMECUBE
	/* CapFaces listen (-gcworldrender): tip-skipped v_colt skins REPLACE as
	 * solid white and, with broken NDC (ndc_y≈[-295,148]), paint a giant
	 * screen-space silhouette (~28k pure255) over CapFaces on caen/flash.
	 * Skip until team pick arms a resident DoD VM (garand/mp40). */
	if( gEngfuncs.Sys_CheckParm( "-gcworldrender" )
		&& !gEngfuncs.Sys_CheckParm( "-gcfullphysics" ))
	{
		extern qboolean GC_CapFacesWantViewmodel( void );
		static qboolean cap_vm_skip_logged;
		static qboolean cap_vm_allow_logged;

		/* The server handing us a held weapon (bound by the lean emitter
		 * with its model index) is as good as a menu team pick: bot
		 * matches and auto-joins never set the CapFaces pick latches. */
		const qboolean held = view && view->model && view->curstate.modelindex > 0
			&& view->model->type == mod_studio && view->model->cache.data;

		if( !GC_CapFacesWantViewmodel() && !held )
		{
			if( !cap_vm_skip_logged )
			{
				cap_vm_skip_logged = true;
				gEngfuncs.Con_Reportf(
					"Xash3D GameCube: CapFaces listen skip viewmodel (white-skin overlay)\n" );
			}
			return;
		}
		if( !cap_vm_allow_logged )
		{
			cap_vm_allow_logged = true;
			gEngfuncs.Con_Reportf(
				"Xash3D GameCube: CapFaces listen draw viewmodel after team pick\n" );
		}
	}
	/* Lean Flipper often leaves r_drawviewmodel at 0 (V_RenderView pump
	 * skips the force-on). Landmark mesh is enough to arm the gun pass.
	 * G376: DumpFrames explicitly forces the cvar off so NPC rest-pose
	 * isn't buried under a close-up white v_9mmhandgun / v_crowbar. */
	{
		extern int R_GXEfbDumpHoldLeft( void );

		if( r_drawviewmodel->value == 0
			&& ( R_GXEfbDumpHoldLeft() > 0 || R_GXDumpSkipViewmodelActive()))
		{
			static qboolean dump_vm_skip_logged;

			if( !dump_vm_skip_logged )
			{
				dump_vm_skip_logged = true;
				gEngfuncs.Con_Reportf(
					"Xash3D GameCube: G377 skip viewmodel during DumpFrames\n" );
			}
			return;
		}
	}
	if( r_drawviewmodel->value == 0 && !lean_vm )
		return;
#else
	if( r_drawviewmodel->value == 0 )
		return;
#endif

	if( ENGINE_GET_PARM( PARM_THIRDPERSON ))
		return;

	// ignore in thirdperson, camera view or client is died
#if XASH_GAMECUBE
	/* G149: New Game landmark Deploy presents before UpdateClientData has
	 * health/viewentity; still draw when the viewmodel mesh is bound.
	 * Lean Flipper (GX world) uses the same landmark bind path. */
	if( !lean_vm )
#endif
	if( ENGINE_GET_PARM( PARM_LOCAL_HEALTH ) <= 0 || !CL_IsViewEntityLocalPlayer())
		return;

	tr.blend = CL_FxBlend( view ) / 255.0f;
	if( !R_ModelOpaque( view->curstate.rendermode ) && tr.blend <= 0.0f )
		return; // invisible ?

	RI.currententity = view;

	if( !RI.currententity->model )
		return;
#if XASH_GAMECUBE
	/* Mesh not resident (refused/evicted viewmodel): nothing to draw. */
	if( RI.currententity->model->type == mod_studio && !RI.currententity->model->cache.data )
		return;
#endif

#if XASH_GAMECUBE
capfaces_vm_pose:
	/* G157: no client CalcRefdef — pin gun to the current eye every draw.
	 * G162: HL viewmesh extends below the frustum at raw eye pose
	 * (ndc mid≈-2); nudge forward+up so a useful band sits in the lower third. */
	if( !R_GXViewModelPinned( ) && GC_UseGxWorldDraw( ))
	{
		/* Retail: V_CalcRefdef's eye + bob + tilt, -1 z, no frame offset.
		 * cl_view.c fills it in the same way when the client skips it. */
		static qboolean retail_pose_logged;

		VectorCopy( view->origin, view->curstate.origin );
		VectorCopy( view->angles, view->curstate.angles );
		if( view->curstate.animtime <= 0.0f )
		{
			view->curstate.animtime = (float)gp_cl->time;
			view->curstate.framerate = 1.0f;
		}
		if( !retail_pose_logged )
		{
			vec3_t delta;

			retail_pose_logged = true;
			VectorSubtract( view->origin, RI.rvp.vieworigin, delta );
			gEngfuncs.Con_Reportf(
				"Xash3D GameCube: viewmodel retail pose %s offset fwd=%.1f right=%.1f up=%.1f seq=%d\n",
				view->model && view->model->name[0] ? view->model->name : "?",
				DotProduct( delta, RI.vforward ), DotProduct( delta, RI.vright ),
				DotProduct( delta, RI.vup ), view->curstate.sequence );
		}
	}
	else if( gEngfuncs.Sys_CheckParm( "-gcnewgame" ) || GC_UseGxWorldDraw()
		|| gEngfuncs.Sys_CheckParm( "-gccapfacessmoke" ))
	{
		vec3_t delta;
		static qboolean g157_pose_logged;
		static qboolean g162_offset_logged;

		VectorCopy( RI.rvp.vieworigin, view->origin );
		VectorCopy( RI.rvp.viewangles, view->angles );
		if( RI.vforward[0] != 0.0f || RI.vforward[1] != 0.0f || RI.vforward[2] != 0.0f )
		{
			VectorMA( view->origin, 22.0f, RI.vforward, view->origin );
			if( !g162_offset_logged )
			{
				g162_offset_logged = true;
				gEngfuncs.Con_Reportf(
					"Xash3D GameCube: G162 viewmodel frame offset forward=22 up=+0\n" );
			}
		}
		VectorCopy( view->origin, view->curstate.origin );
		VectorCopy( view->angles, view->curstate.angles );
		view->curstate.sequence = 0;
		view->curstate.framerate = 1.0f;
		/* Hold idle at frame 0 — EstimateFrame uses (time-animtime)*fps. */
		view->curstate.animtime = (float)gp_cl->time;
		VectorSubtract( view->origin, RI.rvp.vieworigin, delta );
		if( !g157_pose_logged )
		{
			g157_pose_logged = true;
			gEngfuncs.Con_Reportf(
				"Xash3D GameCube: G157 viewmodel pose origin=(%.0f,%.0f,%.0f) angles=(%.0f,%.0f,%.0f) dist=%.2f\n",
				view->origin[0], view->origin[1], view->origin[2],
				view->angles[0], view->angles[1], view->angles[2],
				VectorLength( delta ));
		}
	}
#endif

	// adjust the depth range to prevent view model from poking into walls
	// pglDepthRange( gldepthmin, gldepthmin + 0.3f * ( gldepthmax - gldepthmin ));
	s_ziscale = (float)0x8000 * (float)0x10000 * 3.0f;
	RI.currentmodel = RI.currententity->model;

	// backface culling for left-handed weapons
	if( R_AllowFlipViewModel( RI.currententity ))
	{
		tr.fFlipViewModel = true;
		// pglFrontFace( GL_CW );
	}

#if XASH_GAMECUBE
	/* G155: Flipper viewmodel into EFB when GX world live is armed.
	 * Lean uses ForceBegin — plain Begin flapped off after world studio End. */
	if( GC_UseGxWorldDraw() && RI.currententity->model->type == mod_studio )
	{
		if( lean_vm )
			R_GXStudioForceBegin( true );
		else
			R_GXStudioBegin( true );
		gx_studio = true;
	}
#endif

	switch( RI.currententity->model->type )
	{
	case mod_alias:
		//	R_DrawAliasModel( RI.currententity );
		break;
	case mod_studio:
		R_StudioSetupTimings();
		R_StudioDrawModelInternal( RI.currententity, STUDIO_RENDER );
		break;
	}

#if XASH_GAMECUBE
	if( gx_studio )
	{
		int vm_tris = R_GXStudioLastTriCount();

		R_GXStudioEnd();
		if( vm_tris <= 0 )
		{
			static qboolean g156_vm_empty_logged;
			if( !g156_vm_empty_logged )
			{
				g156_vm_empty_logged = true;
				gEngfuncs.Con_Reportf(
					"Xash3D GameCube: G156 GX viewmodel emitted 0 tris (%s)\n",
					RI.currententity->model->name[0]
						? RI.currententity->model->name : "?" );
			}
		}
	}
#endif

	// restore depth range
	// pglDepthRange( gldepthmin, gldepthmax );
	s_ziscale = (float)0x8000 * (float)0x10000;

	// backface culling for left-handed weapons
	if( R_AllowFlipViewModel( RI.currententity ))
	{
		tr.fFlipViewModel = false;
		// pglFrontFace( GL_CCW );
	}
}

#if XASH_GAMECUBE
/* GxBake skin pack for the model being loaded (gc_studio/<model>.gsk), open
 * across one Mod_StudioLoadTextures call. Only the header and entry table
 * are read up front; each skin's texels go from the file straight into the
 * studio skin window (R_GCBakedGskSkin). gc_gsk_entry wants the whole file
 * in memory, so the table entries are read here with the same layout
 * (GxBake docs/packing.md: 16-byte header, 36-byte entries). */
#define R_GX_GSK_HEADER	16
#define R_GX_GSK_ENTRY	36	/* GxBake squeeze.GCSK_ENTRY: 28 bytes + 8 zero */
#define R_GX_GSK_MAX	32	/* HL1 models use fewer; a bigger pack falls back */
static struct
{
	file_t   *f;
	int      count;
	fs_offset_t filesize;
	byte     tbl[R_GX_GSK_HEADER + R_GX_GSK_ENTRY * R_GX_GSK_MAX];
} r_gx_gsk;

static uint32_t R_GXGskRd32( const byte *p ) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static uint16_t R_GXGskRd16( const byte *p ) { return (uint16_t)(( p[0] << 8 ) | p[1] ); }

static void R_GXGskClose( void )
{
	if( r_gx_gsk.f )
		gEngfuncs.fsapi->Close( r_gx_gsk.f );
	r_gx_gsk.f = NULL;
	r_gx_gsk.count = 0;
}

static void R_GXGskOpen( const model_t *mod )
{
	char base[64], path[96];
	size_t table;
	int count;

	R_GXGskClose();
	if( gEngfuncs.Sys_CheckParm( "-gcnogsk" ))
		return;
	COM_FileBase( mod->name, base, sizeof( base ));
	Q_snprintf( path, sizeof( path ), "gc_studio/%s.gsk", base );
	if( !gEngfuncs.fsapi->FileExists( path, false ))
		return;
	if(( r_gx_gsk.f = gEngfuncs.fsapi->Open( path, "rb", false )) == NULL )
		return;
	r_gx_gsk.filesize = gEngfuncs.fsapi->FileLength( r_gx_gsk.f );
	if( gEngfuncs.fsapi->Read( r_gx_gsk.f, r_gx_gsk.tbl, R_GX_GSK_HEADER ) != R_GX_GSK_HEADER
		|| ( count = gc_gsk_parse( r_gx_gsk.tbl, R_GX_GSK_HEADER + R_GX_GSK_ENTRY * R_GX_GSK_MAX )) < 0
		|| count > R_GX_GSK_MAX )
	{
		gEngfuncs.Con_Reportf( S_WARN "Xash3D GameCube: %s is not a usable skin pack\n", path );
		R_GXGskClose();
		return;
	}
	table = (size_t)count * R_GX_GSK_ENTRY;
	if( (fs_offset_t)( R_GX_GSK_HEADER + table ) > r_gx_gsk.filesize
		|| gEngfuncs.fsapi->Read( r_gx_gsk.f, r_gx_gsk.tbl + R_GX_GSK_HEADER, table ) != (fs_offset_t)table )
	{
		gEngfuncs.Con_Reportf( S_WARN "Xash3D GameCube: %s short table\n", path );
		R_GXGskClose();
		return;
	}
	r_gx_gsk.count = count;
	gEngfuncs.Con_Reportf( "Xash3D GameCube: skin pack %s, %d skins\n", path, count );
}

/* The pack's entry for skin `skin`, with its file offsets. */
static qboolean R_GXGskFind( int skin, gc_gsk_entry_t *e, unsigned *texel_off, unsigned *tlut_off )
{
	int i;

	for( i = 0; r_gx_gsk.f && i < r_gx_gsk.count; i++ )
	{
		const byte *p = r_gx_gsk.tbl + R_GX_GSK_HEADER + i * R_GX_GSK_ENTRY;
		uint32_t to, tb, lo, lb;

		if( R_GXGskRd16( p ) != skin )
			continue;
		to = R_GXGskRd32( p + 12 ); tb = R_GXGskRd32( p + 16 );
		lo = R_GXGskRd32( p + 20 ); lb = R_GXGskRd32( p + 24 );
		if( !tb || (fs_offset_t)to + tb > r_gx_gsk.filesize
			|| ( lb && (fs_offset_t)lo + lb > r_gx_gsk.filesize ))
		{
			static int gsk_range_logs;

			if( gsk_range_logs++ < 4 )
				gEngfuncs.Con_Reportf( S_WARN "Xash3D GameCube: gsk skin %d out of range (tex %u+%u tlut %u+%u file %u)\n",
					skin, to, tb, lo, lb, (unsigned)r_gx_gsk.filesize );
			return false;
		}
		memset( e, 0, sizeof( *e ));
		e->skin = (uint16_t)skin;
		e->fmt = p[2];
		e->tlut_fmt = p[3];
		e->width = R_GXGskRd16( p + 4 );
		e->height = R_GXGskRd16( p + 6 );
		e->tlut_entries = R_GXGskRd16( p + 8 );
		e->flags = R_GXGskRd16( p + 10 );
		e->texel_bytes = tb;
		e->tlut_bytes = lb;
		*texel_off = to;
		*tlut_off = lo;
		return true;
	}
	return false;
}
#endif

/*
====================
R_StudioLoadTexture

load model texture with unique name
====================
*/
static void R_StudioLoadTexture( model_t *mod, studiohdr_t *phdr, mstudiotexture_t *ptexture )
{
	size_t    size;
	int       flags = 0;
	char      texname[128], name[128], mdlname[128];
	texture_t *tx = NULL;
#if XASH_GAMECUBE
	const byte *gc_skin_src = NULL;
#endif

#if XASH_GAMECUBE
	/* Baked by the disc build: GX CMPR texels, used as they are. */
	if( FBitSet( ptexture->flags, STUDIO_NF_GC_CMPR ))
	{
		Q_strncpy( mdlname, mod->name, sizeof( mdlname ));
		COM_FileBase( ptexture->name, name, sizeof( name ));
		COM_StripExtension( mdlname );
		Q_snprintf( texname, sizeof( texname ), "#%s/%s.mdl", mdlname, name );
		if( FBitSet( ptexture->flags, STUDIO_NF_GC_CMPR_STREAM ))
		{
			/* width x height CMPR texels, then a half-size low mip: the low mip is the resident skin (same cost as a
			 * 128 px skin), the full texels go to the ARAM skin stream where a window pool exists. */
			const byte *full = (const byte *)phdr + ptexture->index;
			const int lw = ptexture->width >> 1, lh = ptexture->height >> 1;
			const qboolean masked = FBitSet( ptexture->flags, STUDIO_NF_MASKED ) ? true : false;

			ptexture->index = R_GCBakedCmprSkin( texname, full + R_GXCmprBytes( ptexture->width, ptexture->height ),
				lw, lh, masked );
			if( ptexture->index )
				R_GXSkinAttachCmpr( R_GetTexture( (unsigned)ptexture->index ), full, ptexture->width, ptexture->height, masked );
			ClearBits( ptexture->flags, STUDIO_NF_GC_CMPR|STUDIO_NF_GC_CMPR_STREAM );
			if( !ptexture->index )
				ptexture->index = tr.defaultTexture;
			return;
		}
		ptexture->index = R_GCBakedCmprSkin( texname, (const byte *)phdr + ptexture->index,
			ptexture->width, ptexture->height, FBitSet( ptexture->flags, STUDIO_NF_MASKED ));
		ClearBits( ptexture->flags, STUDIO_NF_GC_CMPR );	/* index is a texture number from here on */
		if( !ptexture->index )
			ptexture->index = tr.defaultTexture;
		return;
	}

	/* GxBake skin pack: GX texels (CI8/CI4 + TLUT, CMPR, ...) for this skin.
	 * Remap (DM_Base / remap*) skins keep the 8-bit path, which they need for
	 * the colour ranges; so does any skin the pack has no room or entry for. */
	if( r_gx_gsk.f && Q_strnicmp( ptexture->name, "DM_Base", 7 ) && Q_strnicmp( ptexture->name, "remap", 5 ))
	{
		const mstudiotexture_t *first = (const mstudiotexture_t *)((const byte *)phdr + phdr->textureindex );
		gc_gsk_entry_t e;
		unsigned texel_off, tlut_off;
		int num;

		if( R_GXGskFind( (int)( ptexture - first ), &e, &texel_off, &tlut_off ))
		{
			Q_strncpy( mdlname, mod->name, sizeof( mdlname ));
			COM_FileBase( ptexture->name, name, sizeof( name ));
			COM_StripExtension( mdlname );
			Q_snprintf( texname, sizeof( texname ), "#%s/%s.mdl", mdlname, name );
			num = R_GCBakedGskSkin( texname, r_gx_gsk.f, &e, texel_off, tlut_off,
				FBitSet( ptexture->flags, STUDIO_NF_MASKED ));
			if( num )
			{
				ptexture->index = num;
				return;
			}
			{
				static int gsk_reject_logs;

				if( gsk_reject_logs++ < 8 )
					gEngfuncs.Con_Reportf( "Xash3D GameCube: gsk skin %s refused fmt=%d %dx%d tex=%u tlut=%d/%u, 8-bit path\n",
						texname, e.fmt, e.width, e.height, e.texel_bytes, e.tlut_entries, e.tlut_bytes );
			}
		}
		else
		{
			static int gsk_miss_logs;

			if( gsk_miss_logs++ < 4 )
				gEngfuncs.Con_Reportf( "Xash3D GameCube: gsk pack has no skin %d for %s\n",
					(int)( ptexture - first ), ptexture->name );
		}
	}
#endif

	if( ptexture->flags & STUDIO_NF_NORMALMAP )
		flags |= ( TF_NORMALMAP );

	// store some textures for remapping
	if( !Q_strnicmp( ptexture->name, "DM_Base", 7 ) || !Q_strnicmp( ptexture->name, "remap", 5 ))
	{
		int  i, size;
		char val[6];
		byte *pixels;

		i = mod->numtextures;
		mod->textures = (texture_t **)Mem_Realloc( mod->mempool, mod->textures, ( i + 1 ) * sizeof( texture_t * ));
		size = ptexture->width * ptexture->height + 768;
		tx = Mem_Calloc( mod->mempool, sizeof( *tx ) + size );
		mod->textures[i] = tx;

		// store ranges into anim_min, anim_max etc
		if( !Q_strnicmp( ptexture->name, "DM_Base", 7 ))
		{
			Q_strncpy( tx->name, "DM_Base", sizeof( tx->name ));
			tx->anim_min = PLATE_HUE_START; // topcolor start
			tx->anim_max = PLATE_HUE_END;   // topcolor end
			// bottomcolor start always equal is (topcolor end + 1)
			tx->anim_total = SUIT_HUE_END; // bottomcolor end
		}
		else
		{
			Q_strncpy( tx->name, "DM_User", sizeof( tx->name )); // custom remapped
			Q_strncpy( val, ptexture->name + 7, 4 );
			tx->anim_min = bound( 0, Q_atoi( val ), 255 ); // topcolor start
			Q_strncpy( val, ptexture->name + 11, 4 );
			tx->anim_max = bound( 0, Q_atoi( val ), 255 ); // topcolor end
			// bottomcolor start always equal is (topcolor end + 1)
			Q_strncpy( val, ptexture->name + 15, 4 );
			tx->anim_total = bound( 0, Q_atoi( val ), 255 ); // bottomcolor end
		}

		tx->width = ptexture->width;
		tx->height = ptexture->height;

		// the pixels immediately follow the structures
		pixels = (byte *)phdr + ptexture->index;
		memcpy( tx + 1, pixels, size );

		ptexture->flags |= STUDIO_NF_COLORMAP; // yes, this is colormap image
		flags |= TF_FORCE_COLOR;

		mod->numtextures++; // done
	}

	Q_strncpy( mdlname, mod->name, sizeof( mdlname ));
	COM_FileBase( ptexture->name, name, sizeof( name ));
	COM_StripExtension( mdlname );

	if( FBitSet( ptexture->flags, STUDIO_NF_NOMIPS ))
		SetBits( flags, TF_NOMIPMAP );
#if XASH_GAMECUBE
	/* Tip-safe: mip chain allocs are what push scientist skins to defaultTexture. */
	SetBits( flags, TF_NOMIPMAP );
#endif

	// NOTE: replace index with pointer to start of imagebuffer, ImageLib expected it
	// ptexture->index = (int)((byte *)phdr) + ptexture->index;
	gEngfuncs.Image_SetMDLPointer((byte *)phdr + ptexture->index );
#if XASH_GAMECUBE
	gc_skin_src = (const byte *)phdr + ptexture->index;
#endif
	size = sizeof( mstudiotexture_t ) + ptexture->width * ptexture->height + 768;

	if( FBitSet( gp_host->features, ENGINE_LOAD_DELUXEDATA ) && FBitSet( ptexture->flags, STUDIO_NF_MASKED ))
		flags |= TF_KEEP_SOURCE; // Paranoia2 texture alpha-tracing

	// build the texname
	Q_snprintf( texname, sizeof( texname ), "#%s/%s.mdl", mdlname, name );
#if XASH_GAMECUBE
	{
		extern qboolean r_gc_studio_skins_in_arena;

		/* The direct new-game route has the same fixed studio lifetime as the
		 * menu server route.  Keep its decoded base planes beside the compact
		 * MDLs instead of competing with the client heap during map load. */
		/* Viewmodel skins must live in the persistent overflow BSS — temppool
		 * reclaim left hands.mdl soft pixels as 0x0000 and the Garand latticed
		 * (ava-play99-28). WorldDL listen is not -gcnewgame, so pin v_* always. */
		/* A carried gun's (p_*) skin: what it is made from, and whether the
		 * name was already a texture (GL_LoadTexture then keeps the old one). */
		if( Q_stristr( mdlname, "models/p_" ))
		{
			static int gun_tex_logs;

			if( gun_tex_logs++ < 8 )
			{
				const byte *px = (const byte *)phdr + ptexture->index;
				/* The header size can be the UV domain (255x256), not the baked 64x64: read the palette
				 * after the pixels only when that stays inside a 64x64 skin, else show zeros. */
				static const byte nopal[768];
				const byte *pal = ptexture->width * ptexture->height <= 64 * 64
					? px + ptexture->width * ptexture->height : nopal;

				gEngfuncs.Con_Reportf( "Xash3D GameCube: gun skin load %s %dx%d src+%d existed=%d "
					"px=%02x%02x%02x%02x%02x%02x%02x%02x pal0=%02x%02x%02x pal1=%02x%02x%02x pal255=%02x%02x%02x\n",
					texname, ptexture->width, ptexture->height, ptexture->index, GL_FindTexture( texname ),
					px[0], px[1], px[2], px[3], px[4], px[5], px[6], px[7],
					pal[0], pal[1], pal[2], pal[3], pal[4], pal[5], pal[765], pal[766], pal[767] );
			}
		}
		r_gc_studio_skins_in_arena = GC_MenuRunsServer()
			|| gEngfuncs.Sys_CheckParm( "-gcnewgame" )
			|| gEngfuncs.Sys_CheckParm( "-gcworldrender" )
			|| ( Q_stristr( mdlname, "v_" ) != NULL );
		ptexture->index = GL_LoadTexture( texname, (byte *)ptexture, size, flags );
		r_gc_studio_skins_in_arena = false;
		/* Viewmodel skins larger than the 128x128 decode: keep the source
		 * resolution in ARAM and stream it in (r_gx_skins.c). */
		if( ptexture->index && gc_skin_src && mdlname[0] == 'm'
			&& Q_stristr( mdlname, "models/v_" ) != NULL )
			R_GXSkinAttachVM( (unsigned)ptexture->index, gc_skin_src, ptexture->width,
				ptexture->height, FBitSet( ptexture->flags, STUDIO_NF_MASKED ));
	}
#else
	ptexture->index = GL_LoadTexture( texname, (byte *)ptexture, size, flags );
#endif

	if( !ptexture->index )
	{
		ptexture->index = tr.defaultTexture;
	}
	else if( tx )
	{
		// duplicate texnum for easy acess
		tx->gl_texturenum = ptexture->index;
	}
}

/*
=================
Mod_StudioLoadTextures
=================
*/
void GAME_EXPORT Mod_StudioLoadTextures( model_t *mod, void *data )
{
	studiohdr_t *phdr = (studiohdr_t *)data;

#if XASH_GAMECUBE
	/* Bounded low-memory mode: skip studio texture loading under -gcmap to preserve
	 * MEM1 headroom for BSP parse peak / CapFaces bake (ava-vm8 early upload
	 * → bake tex=0 grey world). Deferred attach sets gc_force_studio_skins. */
	{
		extern qboolean Mod_GCForceStudioSkinUploadActive( void );

		/* A listen server (the DoD play route) loads its team bodies after the map: they would draw white if their
		 * skins were skipped like the CapFaces bake's. */
		if( gEngfuncs.Sys_CheckParm( "-gcmap" )
			&& !gEngfuncs.Sys_CheckParm( "-gcnewgame" )
			&& !gEngfuncs.Sys_CheckParm( "-gclistenserver" )
			&& !Mod_GCForceStudioSkinUploadActive())
			return;
	}
#endif

	if( !phdr )
		return;

	mstudiotexture_t *ptexture = (mstudiotexture_t *)(((byte *)phdr ) + phdr->textureindex );
	if( phdr->textureindex > 0 && phdr->numtextures > 0 )
	{
		int loaded = 0;
#if XASH_GAMECUBE
		int fallback = 0;
		extern void Image_GCPurgeDecodeScratch( void );
#endif

#if XASH_GAMECUBE
		R_GXGskOpen( mod );
#endif
		for( int i = 0; i < phdr->numtextures; i++ )
		{
#if XASH_GAMECUBE
			/* Tip CapFaces leaves decode scratch fragmented — purge per skin
			 * or scientist uploads collapse to defaultTexture (magenta). */
			Image_GCPurgeDecodeScratch();
#endif
			R_StudioLoadTexture( mod, phdr, &ptexture[i] );
#if XASH_GAMECUBE
			if( ptexture[i].index && ptexture[i].index != tr.defaultTexture )
			{
				loaded++;
				if( gEngfuncs.Sys_CheckParm( "-gcnewgame" ) && i < 4 )
				{
					image_t *img = R_GetTexture( (unsigned)ptexture[i].index );

					gEngfuncs.Con_Reportf(
						"Xash3D GameCube: studio soft skin '%s'[%d] -> tex=%d img=%s px=%p %dx%d\n",
						mod->name, i, ptexture[i].index,
						( img && img->name[0] ) ? img->name : "?",
						img ? (void *)img->pixels[0] : NULL,
						img ? img->width : 0, img ? img->height : 0 );
				}
			}
			else if( ptexture[i].index == tr.defaultTexture )
				fallback++;
#else
			if( ptexture[i].index )
				loaded++;
#endif
		}
#if XASH_GAMECUBE
		/* A character body whose skins did not all load draws white: say so, whatever the route. */
		if( Q_stristr( mod->name, "models/player/" ))
		{
			extern size_t R_GCStudioSkinOverflowUsed( void );
			extern size_t R_GCStudioSkinOverflowCapacity( void );

			gEngfuncs.Con_Reportf( "%sXash3D GameCube: player skins '%s' %d/%d fallback=%d overflow=%u/%u\n",
				( loaded < phdr->numtextures ) ? S_WARN : "", mod->name, loaded, phdr->numtextures, fallback,
				(uint)R_GCStudioSkinOverflowUsed(), (uint)R_GCStudioSkinOverflowCapacity());
		}
		R_GXGskClose();
		if( gEngfuncs.Sys_CheckParm( "-gcnewgame" ))
		{
			extern size_t R_GCStudioSkinOverflowUsed( void );
			extern size_t R_GCStudioSkinOverflowCapacity( void );

			gEngfuncs.Con_Reportf(
				"Xash3D GameCube: studio soft skins '%s' %d/%d fallback=%d overflow=%u/%u\n",
				mod->name, loaded, phdr->numtextures, fallback,
				(uint)R_GCStudioSkinOverflowUsed(),
				(uint)R_GCStudioSkinOverflowCapacity() );
		}
#endif
	}
}

/*
=================
Mod_StudioUnloadTextures
=================
*/
void Mod_StudioUnloadTextures( void *data )
{
	studiohdr_t *phdr = (studiohdr_t *)data;
	int i, ntex;
	size_t off;

	if( !phdr )
		return;

	/* Mid-tram changelevel can see a BSS studio whose texture table was
	 * already stomped; unbounded numtextures hung FreeModel on
	 * v_9mmhandgun (probe 20261105-051300). */
	ntex = phdr->numtextures;
	off = (size_t)phdr->textureindex;
	if( ntex <= 0 || ntex > 512 || off < sizeof( studiohdr_t ))
		return;

	mstudiotexture_t *ptexture = (mstudiotexture_t *)(((byte *)phdr ) + off );

	for( i = 0; i < ntex; i++ )
	{
		if( ptexture[i].index == tr.defaultTexture )
			continue;
		if( ptexture[i].index <= 0 )
			continue;
		GL_FreeTexture( ptexture[i].index );
	}
}

static void pfnStudioDynamicLight( cl_entity_t *ent, alight_t *plight )
{
	R_EntityDynamicLight( ent, plight, FBitSet( RI.rvp.flags, RF_DRAW_WORLD ), g_studio.time, g_studio.lightspot, g_studio.lightvec );
}

qboolean R_StudioFillAPI( engine_studio_api_t *api, r_studio_interface_t *pDefaultDraw )
{
	cl_righthand = gEngfuncs.pfnGetCvarPointer( "cl_righthand" );

	api->GetCurrentEntity        = pfnGetCurrentEntity;
	api->PlayerInfo              = pfnPlayerInfo;
	api->GetPlayerState          = R_StudioGetPlayerState;
	api->GetTimes                = pfnGetEngineTimes;
	api->GetViewInfo             = pfnGetViewInfo;
	api->GetModelCounters        = pfnGetModelCounters;
	api->StudioGetBoneTransform  = pfnStudioGetBoneTransform;
	api->StudioGetLightTransform = pfnStudioGetLightTransform;
	api->StudioGetRotationMatrix = pfnStudioGetRotationMatrix;
	api->StudioSetupModel        = R_StudioSetupModel;
	api->StudioCheckBBox         = R_StudioCheckBBox;
	api->StudioDynamicLight      = pfnStudioDynamicLight;
	api->StudioEntityLight       = R_StudioEntityLight;
	api->StudioSetupLighting     = R_StudioSetupLighting;
	api->StudioDrawPoints        = R_StudioDrawPoints;
	api->StudioDrawHulls         = R_StudioDrawHulls;
	api->StudioDrawAbsBBox       = R_StudioDrawAbsBBox;
	api->StudioDrawBones         = R_StudioDrawBones;
	api->StudioSetupSkin         = (void *)R_StudioSetupSkin;
	api->StudioSetRemapColors    = R_StudioSetRemapColors;
	api->SetupPlayerModel        = R_StudioSetupPlayerModel;
	api->StudioClientEvents      = R_StudioClientEvents;
	api->GetForceFaceFlags       = R_StudioGetForceFaceFlags;
	api->SetForceFaceFlags       = R_StudioSetForceFaceFlags;
	api->StudioSetHeader         = (void *)R_StudioSetHeader;
	api->SetRenderModel          = R_StudioSetRenderModel;
	api->SetupRenderer           = R_StudioSetupRenderer;
	api->RestoreRenderer         = R_StudioRestoreRenderer;
	api->SetChromeOrigin         = R_StudioSetChromeOrigin;
	api->GL_StudioDrawShadow     = GL_StudioDrawShadow;
	api->GL_SetRenderMode        = GL_StudioSetRenderMode;
	api->StudioSetRenderamt      = R_StudioSetRenderamt;
	api->StudioSetCullState      = R_StudioSetCullState;
	api->StudioRenderShadow      = R_StudioRenderShadow;

	pDefaultDraw->version         = STUDIO_INTERFACE_VERSION;
	pDefaultDraw->StudioDrawModel  = R_StudioDrawModel;
	pDefaultDraw->StudioDrawPlayer = R_StudioDrawPlayer;

	return true;
}

void R_StudioSetDrawInterface( r_studio_interface_t *pDraw )
{
	pStudioDraw = pDraw;
}
