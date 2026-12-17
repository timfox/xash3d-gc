/*
sv_studio.c - server studio utilities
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

#include "common.h"
#if XASH_GAMECUBE
#include "gamecube/mem_gamecube.h"
qboolean GC_IsNewGameWorldReady( void );
qboolean Mod_GCIsStudioBssCache( const void *ptr );
qboolean Mod_GCIsWorldArraySpillCache( const void *ptr );
void *Mod_GCWorldArraySpillTryAlloc( size_t bytes, const char *what );
void *Mod_GCWorldArraySpillTryGrow( const void *ptr, size_t old_bytes, size_t new_bytes, const char *what );
void Mod_GCWorldArraySpillPinBase( const void *ptr, size_t bytes );
void Mod_GCWorldArraySpillRewind( const void *ptr, size_t bytes );
void Mod_GCStudioBssTrimLast( void *ptr, size_t kept );
byte *Mod_GCStudioBssGrowLast( void *ptr, size_t old_size, size_t new_size );
#endif
#include "server.h"
#include "studio.h"
#include "r_studioint.h"
#include "library.h"
#include "ref_common.h"
#include "swaplib.h"
#if XASH_GAMECUBE
static void Mod_GCFixStudioUvDomains( studiohdr_t *phdr );
static void Mod_GCForceVmChromakeyMasks( studiohdr_t *phdr );

/* Heap copies of mesh-only viewmodels keep this much room after the mesh
 * for the texture/skin headers their T.mdl merge appends later. */
byte *Mod_GCVMSlotGrow( void *buf, size_t new_size );
#define GC_VM_HEAP_SKIN_PAD ( 4 * 1024 )
#define GC_VM_HEAP_PADS 8

static struct
{
	const model_t *mod;
	const void    *buf;
	size_t        mesh;
	size_t        cap;
} gc_vm_heap_pad[GC_VM_HEAP_PADS];

/* Record (cap > 0) or forget (cap 0) the padded heap copy of mod. */
static void Mod_GCVMHeapPadNote( const model_t *mod, const void *buf, size_t mesh, size_t cap )
{
	int i, slot = -1;

	for( i = 0; i < GC_VM_HEAP_PADS; i++ )
	{
		if( gc_vm_heap_pad[i].mod == mod )
		{
			gc_vm_heap_pad[i].mod = NULL;
			gc_vm_heap_pad[i].buf = NULL;
			gc_vm_heap_pad[i].mesh = 0;
			gc_vm_heap_pad[i].cap = 0;
		}
		if( slot < 0 && !gc_vm_heap_pad[i].mod )
			slot = i;
	}
	if( !buf || !cap || slot < 0 )
		return;
	gc_vm_heap_pad[slot].mod = mod;
	gc_vm_heap_pad[slot].buf = buf;
	gc_vm_heap_pad[slot].mesh = mesh;
	gc_vm_heap_pad[slot].cap = cap;
}

/* True when mod's cache is still the padded block noted at load (same
 * address and mesh length, so a freed and reused address never matches)
 * and the merged mesh + headers fit in it. */
static qboolean Mod_GCVMHeapPadFits( const model_t *mod, size_t size )
{
	int i;

	for( i = 0; mod && i < GC_VM_HEAP_PADS; i++ )
	{
		if( gc_vm_heap_pad[i].mod == mod )
		{
			const studiohdr_t *hdr = (const studiohdr_t *)mod->cache.data;

			return hdr && gc_vm_heap_pad[i].buf == hdr
				&& (size_t)hdr->length == gc_vm_heap_pad[i].mesh
				&& size <= gc_vm_heap_pad[i].cap;
		}
	}
	return false;
}
#endif

typedef int (*STUDIOAPI)( int, sv_blending_interface_t**, server_studio_api_t*,  float (*transform)[3][4], float (*bones)[MAXSTUDIOBONES][3][4] );

typedef struct mstudiocache_s
{
	model_t *model;
	float   frame;
	int     sequence;
	vec3_t  angles;
	vec3_t  origin;
	vec3_t  size;
	byte    controller[4];
	byte    blending[2];
	uint    current_hull;
	uint    current_plane;
	uint    numhitboxes;
} mstudiocache_t;

#define STUDIO_CACHESIZE		16
#define STUDIO_CACHEMASK		(STUDIO_CACHESIZE - 1)

// trace global variables
static sv_blending_interface_t	*pBlendAPI = NULL;
static studiohdr_t			*mod_studiohdr;
static matrix3x4			studio_transform;
static hull_t			cache_hull[MAXSTUDIOBONES];
static hull_t			studio_hull[MAXSTUDIOBONES];
static matrix3x4			studio_bones[MAXSTUDIOBONES];
static uint			studio_hull_hitgroup[MAXSTUDIOBONES];
static uint			cache_hull_hitgroup[MAXSTUDIOBONES];
static mstudiocache_t		cache_studio[STUDIO_CACHESIZE];
static mplane_t			studio_planes[MAXSTUDIOBONES * 6];
static mplane_t			cache_planes[MAXSTUDIOBONES * 6];

// current cache state
static int			cache_current;
static int			cache_current_hull;
static int			cache_current_plane;

le_struct_begin( studiohdr_swap )
	le_struct_field( studiohdr_t, ident )
	le_struct_field( studiohdr_t, version )
	le_struct_field( studiohdr_t, length )
	le_struct_array( studiohdr_t, eyeposition, 3 )
	le_struct_array( studiohdr_t, min, 3 )
	le_struct_array( studiohdr_t, max, 3 )
	le_struct_array( studiohdr_t, bbmin, 3 )
	le_struct_array( studiohdr_t, bbmax, 3 )
	le_struct_field( studiohdr_t, flags )
	le_struct_field( studiohdr_t, numbones )
	le_struct_field( studiohdr_t, boneindex )
	le_struct_field( studiohdr_t, numbonecontrollers )
	le_struct_field( studiohdr_t, bonecontrollerindex )
	le_struct_field( studiohdr_t, numhitboxes )
	le_struct_field( studiohdr_t, hitboxindex )
	le_struct_field( studiohdr_t, numseq )
	le_struct_field( studiohdr_t, seqindex )
	le_struct_field( studiohdr_t, numseqgroups )
	le_struct_field( studiohdr_t, seqgroupindex )
	le_struct_field( studiohdr_t, numtextures )
	le_struct_field( studiohdr_t, textureindex )
	le_struct_field( studiohdr_t, texturedataindex )
	le_struct_field( studiohdr_t, numskinref )
	le_struct_field( studiohdr_t, numskinfamilies )
	le_struct_field( studiohdr_t, skinindex )
	le_struct_field( studiohdr_t, numbodyparts )
	le_struct_field( studiohdr_t, bodypartindex )
	le_struct_field( studiohdr_t, numattachments )
	le_struct_field( studiohdr_t, attachmentindex )
	le_struct_field( studiohdr_t, studiohdr2index )
	le_struct_field( studiohdr_t, numtransitions )
	le_struct_field( studiohdr_t, transitionindex )
le_struct_end();

le_struct_begin( mstudiobone_swap )
	le_struct_field( mstudiobone_t, parent )
	le_struct_field( mstudiobone_t, unused )
	le_struct_array( mstudiobone_t, bonecontroller, 6 )
	le_struct_array( mstudiobone_t, value, 6 )
	le_struct_array( mstudiobone_t, scale, 6 )
le_struct_end();

le_struct_begin( mstudiobonecontroller_swap )
	le_struct_field( mstudiobonecontroller_t, bone )
	le_struct_field( mstudiobonecontroller_t, type )
	le_struct_field( mstudiobonecontroller_t, start )
	le_struct_field( mstudiobonecontroller_t, end )
	le_struct_field( mstudiobonecontroller_t, unused )
	le_struct_field( mstudiobonecontroller_t, index )
le_struct_end();

le_struct_begin( mstudiobbox_swap )
	le_struct_field( mstudiobbox_t, bone )
	le_struct_field( mstudiobbox_t, group )
	le_struct_array( mstudiobbox_t, bbmin, 3 )
	le_struct_array( mstudiobbox_t, bbmax, 3 )
le_struct_end();

le_struct_begin( mstudioseqgroup_swap )
	// should we even swap seqgroup?
	le_struct_field( mstudioseqgroup_t, unused )
	le_struct_field( mstudioseqgroup_t, unused2 )
le_struct_end();

le_struct_begin( mstudioseqdesc_swap )
	le_struct_field( mstudioseqdesc_t, fps )
	le_struct_field( mstudioseqdesc_t, flags )
	le_struct_field( mstudioseqdesc_t, activity )
	le_struct_field( mstudioseqdesc_t, actweight )
	le_struct_field( mstudioseqdesc_t, numevents )
	le_struct_field( mstudioseqdesc_t, eventindex )
	le_struct_field( mstudioseqdesc_t, numframes )
	le_struct_field( mstudioseqdesc_t, weightlistindex )
	le_struct_field( mstudioseqdesc_t, iklockindex )
	le_struct_field( mstudioseqdesc_t, motiontype )
	le_struct_field( mstudioseqdesc_t, motionbone )
	le_struct_array( mstudioseqdesc_t, linearmovement, 3 )
	le_struct_field( mstudioseqdesc_t, autolayerindex )
	le_struct_field( mstudioseqdesc_t, keyvalueindex )
	le_struct_array( mstudioseqdesc_t, bbmin, 3 )
	le_struct_array( mstudioseqdesc_t, bbmax, 3 )
	le_struct_field( mstudioseqdesc_t, numblends )
	le_struct_field( mstudioseqdesc_t, animindex )
	le_struct_array( mstudioseqdesc_t, blendtype, 2 )
	le_struct_array( mstudioseqdesc_t, blendstart, 2 )
	le_struct_array( mstudioseqdesc_t, blendend, 2 )
	le_struct_field( mstudioseqdesc_t, seqgroup )
	le_struct_field( mstudioseqdesc_t, entrynode )
	le_struct_field( mstudioseqdesc_t, exitnode )
	le_struct_field( mstudioseqdesc_t, animdescindex )
le_struct_end();

le_struct_begin( mstudioevent_swap )
	le_struct_field( mstudioevent_t, frame )
	le_struct_field( mstudioevent_t, event )
	le_struct_field( mstudioevent_t, unused )
le_struct_end();

le_struct_begin( mstudioattachment_swap )
	le_struct_field( mstudioattachment_t, flags )
	le_struct_field( mstudioattachment_t, bone )
	le_struct_array( mstudioattachment_t, org, 3 )
le_struct_end();

le_struct_begin( mstudiobodyparts_swap )
	le_struct_field( mstudiobodyparts_t, nummodels )
	le_struct_field( mstudiobodyparts_t, base )
	le_struct_field( mstudiobodyparts_t, modelindex )
le_struct_end();

le_struct_begin( mstudiotexture_swap )
	le_struct_field( mstudiotexture_t, flags )
	le_struct_field( mstudiotexture_t, width )
	le_struct_field( mstudiotexture_t, height )
	le_struct_field( mstudiotexture_t, index )
le_struct_end();

le_struct_begin( mstudiomodel_swap )
	le_struct_field( mstudiomodel_t, unused )
	le_struct_field( mstudiomodel_t, unused2 )
	le_struct_field( mstudiomodel_t, nummesh )
	le_struct_field( mstudiomodel_t, meshindex )
	le_struct_field( mstudiomodel_t, numverts )
	le_struct_field( mstudiomodel_t, vertinfoindex )
	le_struct_field( mstudiomodel_t, vertindex )
	le_struct_field( mstudiomodel_t, numnorms )
	le_struct_field( mstudiomodel_t, norminfoindex )
	le_struct_field( mstudiomodel_t, normindex )
	le_struct_field( mstudiomodel_t, blendvertinfoindex )
	le_struct_field( mstudiomodel_t, blendnorminfoindex )
le_struct_end();

le_struct_begin( mstudiomesh_swap )
	le_struct_field( mstudiomesh_t, numtris )
	le_struct_field( mstudiomesh_t, triindex )
	le_struct_field( mstudiomesh_t, skinref )
	le_struct_field( mstudiomesh_t, numnorms )
	le_struct_field( mstudiomesh_t, unused )
le_struct_end();

le_struct_begin( mstudioanim_swap )
	le_struct_array( mstudioanim_t, offset, 6 )
le_struct_end();

/*
====================
Mod_InitStudioHull
====================
*/
void Mod_InitStudioHull( void )
{
	if( studio_hull[0].planes != NULL )
		return;	// already initailized

	for( int i = 0; i < MAXSTUDIOBONES; i++ )
	{
		studio_hull[i].clipnodes16 = (mclipnode16_t *)box_clipnodes16;
		studio_hull[i].planes = &studio_planes[i*6];
		studio_hull[i].firstclipnode = 0;
		studio_hull[i].lastclipnode = 5;
	}
}

/*
===============================================================================

	STUDIO MODELS CACHE

===============================================================================
*/
/*
===============
Mod_StudioExtradata

===============
*/
void *GAME_EXPORT Mod_StudioExtradata( model_t *mod )
{
	if( mod && mod->type == mod_studio )
		return mod->cache.data;
	return NULL;
}

/*
====================
ClearStudioCache
====================
*/
void Mod_ClearStudioCache( void )
{
	memset( cache_studio, 0, sizeof( cache_studio ));
	cache_current_hull = cache_current_plane = 0;

	cache_current = 0;
}

/*
====================
AddToStudioCache
====================
*/
static void Mod_AddToStudioCache( float frame, int sequence, vec3_t angles, vec3_t origin, vec3_t size, byte *pcontroller, byte *pblending, model_t *model, hull_t *hull, int numhitboxes )
{
	if( numhitboxes + cache_current_hull >= MAXSTUDIOBONES )
		Mod_ClearStudioCache();

	cache_current++;
	mstudiocache_t *pCache = &cache_studio[cache_current & STUDIO_CACHEMASK];

	pCache->frame = frame;
	pCache->sequence = sequence;
	VectorCopy( angles, pCache->angles );
	VectorCopy( origin, pCache->origin );
	VectorCopy( size, pCache->size );

	memcpy( pCache->controller, pcontroller, 4 );
	memcpy( pCache->blending, pblending, 2 );

	pCache->model = model;
	pCache->current_hull = cache_current_hull;
	pCache->current_plane = cache_current_plane;

	memcpy( &cache_hull[cache_current_hull], hull, numhitboxes * sizeof( hull_t ));
	memcpy( &cache_planes[cache_current_plane], studio_planes, numhitboxes * sizeof( mplane_t ) * 6 );
	memcpy( &cache_hull_hitgroup[cache_current_hull], studio_hull_hitgroup, numhitboxes * sizeof( uint ));

	cache_current_hull += numhitboxes;
	cache_current_plane += numhitboxes * 6;
	pCache->numhitboxes = numhitboxes;
}

/*
====================
CheckStudioCache
====================
*/
static mstudiocache_t *Mod_CheckStudioCache( model_t *model, float frame, int sequence, vec3_t angles, vec3_t origin, vec3_t size, byte *controller, byte *blending )
{
	for( int i = 0; i < STUDIO_CACHESIZE; i++ )
	{
		mstudiocache_t *pCached = &cache_studio[(cache_current - i) & STUDIO_CACHEMASK];

		if( pCached->model != model )
			continue;

		if( pCached->frame != frame )
			continue;

		if( pCached->sequence != sequence )
			continue;

		if( !VectorCompare( pCached->angles, angles ))
			continue;

		if( !VectorCompare( pCached->origin, origin ))
			continue;

		if( !VectorCompare( pCached->size, size ))
			continue;

		if( memcmp( pCached->controller, controller, 4 ) != 0 )
			continue;

		if( memcmp( pCached->blending, blending, 2 ) != 0 )
			continue;

		return pCached;
	}

	return NULL;
}

/*
===============================================================================

	STUDIO MODELS TRACING

===============================================================================
*/
/*
====================
SetStudioHullPlane
====================
*/
static void Mod_SetStudioHullPlane( int planenum, int bone, int axis, float offset, const vec3_t size )
{
	mplane_t	*pl = &studio_planes[planenum];

	pl->type = 5;

	pl->normal[0] = studio_bones[bone][0][axis];
	pl->normal[1] = studio_bones[bone][1][axis];
	pl->normal[2] = studio_bones[bone][2][axis];

	pl->dist = (pl->normal[0] * studio_bones[bone][0][3]) + (pl->normal[1] * studio_bones[bone][1][3]) + (pl->normal[2] * studio_bones[bone][2][3]) + offset;

	if( planenum & 1 ) pl->dist -= DotProductFabs( pl->normal, size );
	else pl->dist += DotProductFabs( pl->normal, size );

}

/*
====================
HullForStudio

NOTE: pEdict may be NULL
====================
*/
hull_t *Mod_HullForStudio( model_t *model, float frame, int sequence, vec3_t angles, vec3_t origin, vec3_t size, byte *pcontroller, byte *pblending, int *numhitboxes, edict_t *pEdict )
{
	qboolean	bSkipShield = false;

	*numhitboxes = 0; // assume error

	if( mod_studiocache.value )
	{
		mstudiocache_t *bonecache = Mod_CheckStudioCache( model, frame, sequence, angles, origin, size, pcontroller, pblending );

		if( bonecache != NULL )
		{
			memcpy( studio_planes, &cache_planes[bonecache->current_plane], bonecache->numhitboxes * sizeof( mplane_t ) * 6 );
			memcpy( studio_hull_hitgroup, &cache_hull_hitgroup[bonecache->current_hull], bonecache->numhitboxes * sizeof( uint ));
			memcpy( studio_hull, &cache_hull[bonecache->current_hull], bonecache->numhitboxes * sizeof( hull_t ));

			*numhitboxes = bonecache->numhitboxes;
			return studio_hull;
		}
	}

	mod_studiohdr = Mod_StudioExtradata( model );
	if( !mod_studiohdr ) return NULL; // probably not a studiomodel

	vec3_t angles2 = Vec3( angles );

	if( !FBitSet( host.features, ENGINE_COMPENSATE_QUAKE_BUG ))
		angles2[PITCH] = -angles2[PITCH]; // stupid quake bug

	pBlendAPI->SV_StudioSetupBones( model, frame, sequence, angles2, origin, pcontroller, pblending, -1, pEdict );
	mstudiobbox_t *phitbox = (mstudiobbox_t *)((byte *)mod_studiohdr + mod_studiohdr->hitboxindex);

	if( SV_IsValidEdict( pEdict ) && pEdict->v.gamestate == 1 )
		bSkipShield = 1;

	for( int i = 0, j = 0; i < mod_studiohdr->numhitboxes; i++, j += 6 )
	{
		if( world.version == QBSP2_VERSION )
			studio_hull[i].clipnodes32 = (mclipnode32_t *)box_clipnodes32;
		else
			studio_hull[i].clipnodes16 = (mclipnode16_t *)box_clipnodes16;

		if( bSkipShield && i == 21 )
			continue;	// CS stuff

		studio_hull_hitgroup[i] = phitbox[i].group;

		Mod_SetStudioHullPlane( j + 0, phitbox[i].bone, 0, phitbox[i].bbmax[0], size );
		Mod_SetStudioHullPlane( j + 1, phitbox[i].bone, 0, phitbox[i].bbmin[0], size );
		Mod_SetStudioHullPlane( j + 2, phitbox[i].bone, 1, phitbox[i].bbmax[1], size );
		Mod_SetStudioHullPlane( j + 3, phitbox[i].bone, 1, phitbox[i].bbmin[1], size );
		Mod_SetStudioHullPlane( j + 4, phitbox[i].bone, 2, phitbox[i].bbmax[2], size );
		Mod_SetStudioHullPlane( j + 5, phitbox[i].bone, 2, phitbox[i].bbmin[2], size );
	}

	// tell trace code about hitbox count
	*numhitboxes = (bSkipShield) ? (mod_studiohdr->numhitboxes - 1) : (mod_studiohdr->numhitboxes);

	if( mod_studiocache.value )
		Mod_AddToStudioCache( frame, sequence, angles, origin, size, pcontroller, pblending, model, studio_hull, *numhitboxes );

	return studio_hull;
}

/*
===============================================================================

	STUDIO MODELS SETUP BONES

===============================================================================
*/
/*
====================
StudioCalcBoneAdj

====================
*/
static void Mod_StudioCalcBoneAdj( float *adj, const byte *pcontroller )
{
	int			i, j;
	float			value;
	mstudiobonecontroller_t	*pbonecontroller;

	pbonecontroller = (mstudiobonecontroller_t *)((byte *)mod_studiohdr + mod_studiohdr->bonecontrollerindex);

	for( j = 0; j < mod_studiohdr->numbonecontrollers; j++ )
	{
		i = pbonecontroller[j].index;

		if( i == STUDIO_MOUTH )
			continue; // ignore mouth

		if( i >= MAXSTUDIOCONTROLLERS )
			continue;

		// check for 360% wrapping
		if( pbonecontroller[j].type & STUDIO_RLOOP )
		{
			value = pcontroller[i] * (360.0f / 256.0f) + pbonecontroller[j].start;
		}
		else
		{
			value = pcontroller[i] / 255.0f;
			value = bound( 0.0f, value, 1.0f );
			value = (1.0f - value) * pbonecontroller[j].start + value * pbonecontroller[j].end;
		}

		switch( pbonecontroller[j].type & STUDIO_TYPES )
		{
		case STUDIO_XR:
		case STUDIO_YR:
		case STUDIO_ZR:
			adj[j] = value * (M_PI_F / 180.0f);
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
static void Mod_StudioCalcRotations( int boneused[], int numbones, const byte *pcontroller, float pos[][3], vec4_t *q, mstudioseqdesc_t *pseqdesc, mstudioanim_t *panim, float f )
{
	int		i, j, frame;
	mstudiobone_t	*pbone;
	float		adj[MAXSTUDIOCONTROLLERS];
	float		s;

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
	s = (f - frame);

	// add in programtic controllers
	pbone = (mstudiobone_t *)((byte *)mod_studiohdr + mod_studiohdr->boneindex);

	memset( adj, 0, sizeof( adj ));
	Mod_StudioCalcBoneAdj( adj, pcontroller );

	for( j = numbones - 1; j >= 0; j-- )
	{
		i = boneused[j];
		R_StudioCalcBones( frame, s, &pbone[i], &panim[i], adj, pos[i], q[i] );
	}

	if( pseqdesc->motiontype & STUDIO_X ) pos[pseqdesc->motionbone][0] = 0.0f;
	if( pseqdesc->motiontype & STUDIO_Y ) pos[pseqdesc->motionbone][1] = 0.0f;
	if( pseqdesc->motiontype & STUDIO_Z ) pos[pseqdesc->motionbone][2] = 0.0f;
}


void Mod_SwapStudioSeqGroupAnims( studiohdr_t *phdr, mstudioseqdesc_t *pseq, byte *buf )
{
	mstudioanim_t *panim = (mstudioanim_t *)( buf + pseq->animindex );
	int numanims = pseq->numblends * phdr->numbones;

	for( int j = 0; j < numanims; j++, panim++ )
	{
		le_struct_swap( mstudioanim_swap, panim );

		for( int k = 0; k < 6; k++ )
		{
			if( panim->offset[k] == 0 )
				continue;

			mstudioanimvalue_t *panimvalue = (mstudioanimvalue_t *)((byte *)panim + panim->offset[k] );

			int frames = pseq->numframes;
			while( frames > 0 )
			{
				int valid = panimvalue->num.valid;
				int total = panimvalue->num.total;

				for( int l = 1; l <= valid; l++ )
					panimvalue[l].value = LittleShort( panimvalue[l].value );

				panimvalue += valid + 1;
				frames -= total;
			}
		}
	}
}

#if XASH_GAMECUBE
/*
==============================================================================

GameCube animation packs (.gca, written by dod-gc tools/split_studio_mdl.py)

A DoD player model is about 3.9 MB, of which 3.7 MB is animation. The split
model keeps bones, sequence descriptions and every mesh in a small core file
and names one pack in its sequence group table. A pack is big-endian with a
directory and one 32-byte aligned block per sequence, so a sequence is one
ARAM DMA with no byte swapping. The whole pack lives in ARAM when there is
room (models with identical animation share it by name), otherwise sequences
are read from disc. MEM1 only holds the sequences in use, in a ring that
recycles the oldest blocks and never a block handed out this frame.

==============================================================================
*/
#ifndef GC_ANIMPACK_POOL
#define GC_ANIMPACK_POOL ( 256u * 1024u )
#endif
#define GC_ANIMPACK_MAX     8   /* team animation, team meshes, viewmodel animation */
#define GC_ANIMPACK_ENTRIES 96
#define GC_ANIMPACK_MAGIC   0x47434150u /* "GCAP" */
#define GC_ANIMPACK_HDR     32u
#define GC_ANIMPACK_CHUNK   ( 32u * 1024u )

typedef struct
{
	char     name[64];
	unsigned aram;      /* 0: read from disc */
	unsigned size;
	unsigned numseq;
	unsigned used;
	file_t   *file;     /* disc mode only */
	qboolean bad;
	unsigned version;   /* 1: raw blocks, 2: blocks may be LZ4 (see Mod_GCAnimFetchLZ4) */
} gc_animpack_t;

typedef struct
{
	gc_animpack_t *pack;    /* NULL: free */
	int      seq;
	unsigned off, len;      /* in the pool, len rounded to 32 */
	unsigned frame;
	unsigned ret_len;       /* what Fetch reports for it (the raw block; len also covers an in-place decode margin) */
	unsigned owner;         /* the bone setup that fetched an animation block (Mod_GCAnimPackNewOwner) */
	qboolean mesh;          /* a body mesh blob: Flipper reads its display lists until the frame is drawn */
} gc_animent_t;

static gc_animpack_t gc_animpack[GC_ANIMPACK_MAX];
static gc_animent_t gc_animent[GC_ANIMPACK_ENTRIES];
static byte *gc_animpool;
static unsigned gc_animpool_size;
static unsigned gc_animpool_cursor, gc_animpack_clock;
static qboolean gc_animpool_failed, gc_animpool_in_spill;
static unsigned gc_animpack_fetch_len; /* bytes of the block the last Fetch returned */
static unsigned gc_animpack_owner = 1; /* the bone setup running now */

/* A new bone setup starts (r_studio.c R_StudioSetupBones). An animation block is
 * read by the CPU into bone matrices while its bone setup runs, and never after,
 * so once the next one starts its room can go to another block. A body mesh blob
 * stays pinned for the whole frame: Flipper reads its display lists when the
 * frame is drawn. Before this, animation blocks stayed pinned for the frame too,
 * and a crowd of film actors each playing its own moves filled the ring; body
 * meshes fetched after that drew nothing, leaving helmets and gear floating
 * (ceres ep02 part 1 v2, shot s123). */
void Mod_GCAnimPackNewOwner( void )
{
	if( ++gc_animpack_owner == 0 )
		gc_animpack_owner = 1;
}

/* An entry whose room cannot be handed to another block now. */
static qboolean Mod_GCAnimEntPinned( const gc_animent_t *e, unsigned frame )
{
	return e->pack && e->frame == frame && ( e->mesh || e->owner == gc_animpack_owner );
}

/* The mesh entry handed out last: its body part may not be queued for Flipper yet. */
static int gc_mesh_last = -1;

/* The ring is full of body meshes handed out this frame. Every one but the last has had its body part
 * queued (the renderer fetches a part, draws it, then fetches the next), so once Flipper has drawn what
 * is queued their room can go to the next part. Wait for that and release them: a frame that needs
 * more meshes than the ring holds (two teams of crowds, every body, head and gear variant: about
 * 390 KB against 256) costs a GPU wait instead of soldiers drawn without bodies (ceres ep02 s123,
 * about 9 dropped parts a frame with #478 alone). False when there is nothing to release. */
static qboolean Mod_GCAnimReleaseDrawn( unsigned frame )
{
	qboolean any = false;
	int i;

	for( i = 0; i < GC_ANIMPACK_ENTRIES; i++ )
		if( gc_animent[i].pack && gc_animent[i].mesh && gc_animent[i].frame == frame && i != gc_mesh_last )
			any = true;
	if( !any )
		return false;
	GC_GXFenceWait( GC_GXFenceNext( ));
	for( i = 0; i < GC_ANIMPACK_ENTRIES; i++ )
		if( gc_animent[i].pack && gc_animent[i].mesh && gc_animent[i].frame == frame && i != gc_mesh_last )
			gc_animent[i].frame = frame - 1; /* kept for a later hit, its room free */
	{
		static unsigned waits;

		if(( waits++ & 255 ) == 0 )
			Con_Reportf( "Xash3D GameCube: animpack ring full of body meshes, waited for the GPU (%u times)\n", waits );
	}
	return true;
}

/* The pool is in the studio arena: every arena reset drops it. */
void Mod_GCAnimPackReset( void )
{
	memset( gc_animent, 0, sizeof( gc_animent ));
	gc_mesh_last = -1;
	gc_animpool = NULL;
	gc_animpool_size = 0;
	gc_animpool_cursor = 0;
	gc_animpool_failed = false;
	gc_animpool_in_spill = false;
}

/* The world-array spill is rewound at every map load: drop a ring parked
 * there (an arena ring stays until the arena reset). */
void Mod_GCAnimPackSpillReset( void )
{
	if( gc_animpool_in_spill )
		Mod_GCAnimPackReset();
}

static void Mod_GCAnimPackDropEntries( const gc_animpack_t *pk )
{
	int i;

	for( i = 0; i < GC_ANIMPACK_ENTRIES; i++ )
	{
		if( gc_animent[i].pack == pk )
			gc_animent[i].pack = NULL;
	}
}

static void Mod_GCAnimPackClose( gc_animpack_t *pk )
{
	Mod_GCAnimPackDropEntries( pk );
	if( pk->aram )
		GC_AramFree( pk->aram );
	if( pk->file )
		FS_Close( pk->file );
	memset( pk, 0, sizeof( *pk ));
}

static qboolean Mod_GCAnimPoolReady( void )
{
	if( gc_animpool )
		return true;
	if( gc_animpool_failed )
		return false;
	/* The ring works at any size that holds the sequences drawn in one
	 * frame, so shrink it until it fits what the studio arena has left
	 * (ceres 1ff66ba: 256 KiB did not fit next to the viewmodels, and the
	 * team body fell back to its bind pose). */
	for( gc_animpool_size = GC_ANIMPACK_POOL; gc_animpool_size >= GC_ANIMPACK_CHUNK; gc_animpool_size >>= 1 )
	{
		gc_animpool = Mod_GCStudioBssAlloc( gc_animpool_size );
		if( gc_animpool )
			break;
	}
	/* Then the world-array spill, where r_gx_worlddl.c keeps room for the
	 * ring next to the DoD team cores (ceres PR 108: viewmodel skins had
	 * filled the arena and the bodies drew nothing). */
	/* Only when the arena gave nothing.  This loop used to reset the size
	 * to the full pool even after the arena had granted a smaller ring, so
	 * the ring then ran past its block: at the top of the arena that is
	 * past gc_studio_bss into mod_known[0], the world model (avalanche and
	 * caen died in the first seconds, in whatever read the world next). */
	if( !gc_animpool )
	{
		for( gc_animpool_size = GC_ANIMPACK_POOL; gc_animpool_size >= GC_ANIMPACK_CHUNK; gc_animpool_size >>= 1 )
		{
			gc_animpool = (byte *)Mod_GCWorldArraySpillTryAlloc( gc_animpool_size, "animpack ring" );
			if( gc_animpool )
			{
				Mod_GCWorldArraySpillPinBase( gc_animpool, gc_animpool_size );
				gc_animpool_in_spill = true;
				break;
			}
		}
	}
	if( !gc_animpool )
	{
		gc_animpool_size = 0;
		gc_animpool_failed = true;
		Con_Reportf( S_WARN "Xash3D GameCube: animpack pool (%s down to %s) fits neither the studio arena nor the spill\n",
			Q_memprint( GC_ANIMPACK_POOL ), Q_memprint( GC_ANIMPACK_CHUNK ));
		return false;
	}
	Con_Reportf( "Xash3D GameCube: animpack pool %s in the %s\n", Q_memprint( gc_animpool_size ),
		gc_animpool_in_spill ? "world-array spill" : "studio arena" );
	gc_animpool_cursor = 0;
	return true;
}

static gc_animpack_t *Mod_GCAnimPackOpen( const char *name )
{
	gc_animpack_t *pk = NULL;
	unsigned hdr[GC_ANIMPACK_HDR / 4];
	unsigned total, done;
	int i;

	for( i = 0; i < GC_ANIMPACK_MAX; i++ )
	{
		if( gc_animpack[i].name[0] && !Q_stricmp( gc_animpack[i].name, name ))
		{
			gc_animpack[i].used = ++gc_animpack_clock;
			return gc_animpack[i].bad ? NULL : &gc_animpack[i];
		}
	}
	if( !Mod_GCAnimPoolReady( ))
		return NULL;
	for( i = 0; i < GC_ANIMPACK_MAX; i++ )
	{
		if( !gc_animpack[i].name[0] )
		{
			pk = &gc_animpack[i];
			break;
		}
		if( !pk || gc_animpack[i].used < pk->used )
			pk = &gc_animpack[i];
	}
	if( pk->name[0] )
		Mod_GCAnimPackClose( pk );
	Q_strncpy( pk->name, name, sizeof( pk->name ));
	pk->used = ++gc_animpack_clock;
	pk->bad = true; /* until the header checks out */

	pk->file = FS_Open( name, "rb", false );
	if( !pk->file )
	{
		Con_Reportf( S_ERROR "Xash3D GameCube: animpack '%s' not found\n", name );
		return NULL;
	}
	if( FS_Read( pk->file, hdr, sizeof( hdr )) != (fs_offset_t)sizeof( hdr )
		|| hdr[0] != GC_ANIMPACK_MAGIC || ( hdr[1] != 1 && hdr[1] != 2 ))
	{
		Con_Reportf( S_ERROR "Xash3D GameCube: animpack '%s' has a bad header\n", name );
		FS_Close( pk->file );
		pk->file = NULL;
		return NULL;
	}
	pk->version = hdr[1];
	pk->numseq = hdr[2];
	pk->size = total = hdr[5];
	pk->bad = false;

	/* Whole pack to ARAM through the (still empty) pool as the bounce. */
	pk->aram = GC_AramAllocTagged(( total + 31u ) & ~31u, true, "animpack" );
	if( pk->aram )
	{
		/* The pool is the bounce buffer here, so every cached block goes. */
		memset( gc_animent, 0, sizeof( gc_animent ));
		gc_animpool_cursor = 0;
		FS_Seek( pk->file, 0, SEEK_SET );
		for( done = 0; done < total; )
		{
			unsigned want = Q_min( total - done, GC_ANIMPACK_CHUNK );
			fs_offset_t got = FS_Read( pk->file, gc_animpool, want );

			if( got <= 0 )
				break;
			if( got & 31 )
				memset( gc_animpool + got, 0, 32 - ( got & 31 ));
			GC_AramTransfer( pk->aram + done, gc_animpool, ((unsigned)got + 31u ) & ~31u, true );
			done += (unsigned)got;
		}
		if( done == total )
		{
			FS_Close( pk->file );
			pk->file = NULL;
		}
		else
		{
			GC_AramFree( pk->aram );
			pk->aram = 0;
		}
	}
	Con_Reportf( "Xash3D GameCube: animpack '%s' %s, %u sequences, %s\n", name,
		Q_memprint( total ), pk->numseq, pk->aram ? "in ARAM" : "streamed from disc" );
	return pk;
}

/* One 32-byte aligned span of the pack into an aligned MEM1 buffer. */
static qboolean Mod_GCAnimPackRead( gc_animpack_t *pk, unsigned off, byte *dst, unsigned len )
{
	if( pk->aram )
	{
		GC_AramTransfer( pk->aram + off, dst, len, false );
		return true;
	}
	{
		/* Disc-streamed sequences (a pack that did not fit ARAM): time every read and report the worst one per
		 * window of frames, so a crowd of bots on a disc-streamed team shows what it costs a frame. */
		static double worst_ms, total_ms;
		static unsigned reads, bytes, window_start;
		const double t0 = Sys_DoubleTime();
		qboolean ok;

		if( !pk->file || FS_Seek( pk->file, off, SEEK_SET ) != 0 )
			return false;
		ok = FS_Read( pk->file, dst, len ) > 0;
		{
			const double ms = ( Sys_DoubleTime() - t0 ) * 1000.0;

			reads++;
			bytes += len;
			total_ms += ms;
			if( ms > worst_ms )
				worst_ms = ms;
			if( window_start == 0 )
				window_start = host.framecount;
			if( host.framecount - window_start >= 300 )
			{
				Con_Reportf( "Xash3D GameCube: animpack disc reads over %u frames: %u reads, %s, worst %.2f ms, total %.1f ms\n",
					host.framecount - window_start, reads, Q_memprint( bytes ), worst_ms, total_ms );
				worst_ms = total_ms = 0.0;
				reads = bytes = 0;
				window_start = host.framecount;
			}
		}
		return ok;
	}
}

/* LZ4 block decoder. Written for an in-place decode (the compressed bytes sit at the end of the output buffer with
 * (compressed >> 8) + 32 bytes of margin, so the write pointer never passes the read pointer): literals are copied
 * forward a byte at a time, matches are copied forward (overlap is legal). Every length is checked. */
qboolean Mod_GCLZ4Decode( const byte *ip, const byte *iend, byte *op, byte *oend )
{
	const byte *obase = op;

	while( ip < iend )
	{
		unsigned token = *ip++, lit = token >> 4, ml, off, s;

		if( lit == 15 )
		{
			do
			{
				if( ip >= iend )
					return false;
				s = *ip++;
				lit += s;
			} while( s == 255 );
		}
		if( lit > (unsigned)( oend - op ) || lit > (unsigned)( iend - ip ))
			return false;
		while( lit-- )
			*op++ = *ip++;
		if( ip >= iend )
			break;
		if( iend - ip < 2 )
			return false;
		off = ip[0] | ( ip[1] << 8 );
		ip += 2;
		ml = token & 15;
		if( ml == 15 )
		{
			do
			{
				if( ip >= iend )
					return false;
				s = *ip++;
				ml += s;
			} while( s == 255 );
		}
		ml += 4;
		if( !off || off > (unsigned)( op - obase ) || ml > (unsigned)( oend - op ))
			return false;
		{
			const byte *m = op - off;

			while( ml-- )
				*op++ = *m++;
		}
	}
	return op == oend;
}

/* Undo the pack builder's prefilter in place (build-gamecube-disc.py animpack_prefilter): per 256 big-endian 16-bit
 * values the high bytes then the low bytes, and the values are running differences. One 512-byte stack segment at a time. */
static void Mod_GCAnimUnpack( byte *buf, unsigned len )
{
	const unsigned n = len >> 1;
	unsigned i, j, acc = 0;
	byte seg[512];

	for( i = 0; i < n; i += 256 )
	{
		const unsigned g = Q_min( 256u, n - i );
		byte *dst = buf + 2u * i;

		memcpy( seg, dst, 2u * g );
		for( j = 0; j < g; j++ )
		{
			acc = ( acc + ( ( (unsigned)seg[j] << 8 ) | seg[g + j] )) & 0xFFFFu;
			dst[2 * j] = (byte)( acc >> 8 );
			dst[2 * j + 1] = (byte)acc;
		}
	}
}

/* Where a sequence goes when the ring has no room left this frame (every
 * block in its way handed out this frame, or no free entry): a small block
 * decodes into one of two spares instead of the whole body playing its bind
 * pose. Two, because one model's bones take its sequence and its gait (or a
 * blend) at once. Any block that fits; bigger ones still miss. */
#define GC_ANIMPACK_SPARE ( 8u * 1024u )
static byte gc_animspare[2][GC_ANIMPACK_SPARE] __attribute__((aligned( 32 )));
static int gc_animspare_next;
/* And one for an aim grid (stand/crouch_rifle_aim, about 19 KiB): a film actor
 * plays one over a small gait sequence, so one big block at a time is enough. */
#define GC_ANIMPACK_SPARE_BIG ( 20u * 1024u )
static byte gc_animspare_big[GC_ANIMPACK_SPARE_BIG] __attribute__((aligned( 32 )));
static const char *gc_animpack_miss;   /* why the last fetch missed, for the bind pose warning */

static void *Mod_GCAnimPackFetch( gc_animpack_t *pk, int seq, qboolean mesh )
{
	byte dirbuf[64] __attribute__((aligned( 32 )));
	const unsigned frame = host.framecount;
	unsigned diroff, off, size, need, start, tries = 0, wraps = 0, raw_len = 0, comp_len = 0;
	qboolean lz4 = false, released = false;
	int i, slot = -1, oldest = -1;

	for( i = 0; i < GC_ANIMPACK_ENTRIES; i++ )
	{
		if( gc_animent[i].pack == pk && gc_animent[i].seq == seq )
		{
			gc_animent[i].frame = frame;
			gc_animent[i].owner = gc_animpack_owner;
			if( mesh )
				gc_mesh_last = i;
			gc_animpack_fetch_len = gc_animent[i].ret_len;
			return gc_animpool + gc_animent[i].off;
		}
	}
	gc_animpack_miss = "no such sequence or no pool";
	if( seq < 0 || (unsigned)seq >= pk->numseq || !Mod_GCAnimPoolReady( ))
		return NULL;

	/* Directory entry: 8 bytes at 32 + 8 * seq, never across a 32-byte block. */
	diroff = GC_ANIMPACK_HDR + 8u * (unsigned)seq;
	gc_animpack_miss = "directory unreadable";
	if( !Mod_GCAnimPackRead( pk, diroff & ~31u, dirbuf, 32 ))
		return NULL;
	gc_animpack_miss = "bad directory entry or too big for the pool";
	off = ((unsigned *)( dirbuf + ( diroff & 31u )))[0];
	size = ((unsigned *)( dirbuf + ( diroff & 31u )))[1];
	if( pk->version >= 2 && ( size & 0x80000000u ))
	{
		/* An LZ4 block: [u32 raw length][LZ4 data of the prefiltered block]. It is read to the END of its pool span
		 * (span = raw + margin) and decoded in place from there. */
		byte lenbuf[32] __attribute__((aligned( 32 )));

		comp_len = size & 0x7FFFFFFFu;
		if( !off || ( off & 31u ) || comp_len < 8 || off + comp_len > pk->size
			|| !Mod_GCAnimPackRead( pk, off, lenbuf, 32 ))
			return NULL;
		raw_len = *(unsigned *)lenbuf;
		if( !raw_len || raw_len > gc_animpool_size / 2u )
			return NULL;
		lz4 = true;
		size = raw_len + (( comp_len + 31u ) >> 8 ) + 64u + (( comp_len + 31u ) & ~31u ) - comp_len;
	}
	need = ( size + 31u ) & ~31u;
	if( !off || !size || ( off & 31u ) || off + ( lz4 ? comp_len : size ) > pk->size || need > gc_animpool_size )
		return NULL;

	/* Place it at the cursor, stepping over blocks handed out this frame. */
place:
	start = gc_animpool_cursor;
	tries = wraps = 0;
	slot = oldest = -1;
	for( ;; )
	{
		int pinned = -1;

		if( start + need > gc_animpool_size )
		{
			if( wraps++ )
			{
				gc_animpack_miss = "ring full this frame";
				goto full;
			}
			start = 0;
		}
		for( i = 0; i < GC_ANIMPACK_ENTRIES; i++ )
		{
			if( Mod_GCAnimEntPinned( &gc_animent[i], frame )
				&& gc_animent[i].off < start + need && gc_animent[i].off + gc_animent[i].len > start )
			{
				pinned = i;
				break;
			}
		}
		if( pinned < 0 )
			break;
		start = gc_animent[pinned].off + gc_animent[pinned].len;
		if( ++tries > GC_ANIMPACK_ENTRIES )
		{
			gc_animpack_miss = "ring fragmented this frame";
			goto full;
		}
	}
	for( i = 0; i < GC_ANIMPACK_ENTRIES; i++ )
	{
		if( gc_animent[i].pack && gc_animent[i].off < start + need
			&& gc_animent[i].off + gc_animent[i].len > start )
			gc_animent[i].pack = NULL;
		if( !gc_animent[i].pack )
		{
			if( slot < 0 )
				slot = i;
		}
		else if( !Mod_GCAnimEntPinned( &gc_animent[i], frame )
			&& ( oldest < 0 || gc_animent[i].frame < gc_animent[oldest].frame ))
			oldest = i;
	}
	if( slot < 0 )
		slot = oldest;
	if( slot < 0 )
	{
		gc_animpack_miss = "every ring entry handed out this frame";
		goto full;
	}
	if( lz4 )
	{
		const unsigned cn = ( comp_len + 31u ) & ~31u;
		byte *buf = gc_animpool + start, *cdst = buf + need - cn;

		if( cn > need || !Mod_GCAnimPackRead( pk, off, cdst, cn )
			|| !Mod_GCLZ4Decode( cdst + 4, cdst + comp_len, buf, buf + raw_len ))
		{
			static int lz4_fail_logs;

			if( lz4_fail_logs++ < 4 )
				Con_Reportf( S_ERROR "Xash3D GameCube: animpack LZ4 block of sequence %d failed (raw %u, packed %u)\n", seq, raw_len, comp_len );
			return NULL;
		}
		Mod_GCAnimUnpack( buf, raw_len );
		memset( buf + raw_len, 0, (( raw_len + 31u ) & ~31u ) - raw_len );
	}
	else if( !Mod_GCAnimPackRead( pk, off, gc_animpool + start, need ))
		return NULL;
	gc_animent[slot].pack = pk;
	gc_animent[slot].seq = seq;
	gc_animent[slot].off = start;
	gc_animent[slot].len = need;
	gc_animent[slot].frame = frame;
	gc_animent[slot].owner = gc_animpack_owner;
	gc_animent[slot].mesh = mesh;
	if( mesh )
		gc_mesh_last = slot;
	gc_animent[slot].ret_len = lz4 ? ( raw_len + 31u ) & ~31u : need;
	gc_animpool_cursor = start + need;
	gc_animpack_fetch_len = gc_animent[slot].ret_len;
	return gc_animpool + start;

full:
	if( !released && Mod_GCAnimReleaseDrawn( frame ))
	{
		released = true;
		goto place;
	}
spare:
	/* Not kept in the ring: fetched again next frame, when there may be room. A
	 * mesh blob never goes to a spare: the next fetch would overwrite it before
	 * Flipper reads its display lists. */
	if( mesh || need > GC_ANIMPACK_SPARE_BIG )
		return NULL;
	{
		byte *buf;

		if( need > GC_ANIMPACK_SPARE )
			buf = gc_animspare_big;
		else
		{
			buf = gc_animspare[gc_animspare_next];
			gc_animspare_next ^= 1;
		}
		if( lz4 )
		{
			const unsigned cn = ( comp_len + 31u ) & ~31u;
			byte *cdst = buf + need - cn;

			if( cn > need || !Mod_GCAnimPackRead( pk, off, cdst, cn )
				|| !Mod_GCLZ4Decode( cdst + 4, cdst + comp_len, buf, buf + raw_len ))
				return NULL;
			Mod_GCAnimUnpack( buf, raw_len );
			memset( buf + raw_len, 0, (( raw_len + 31u ) & ~31u ) - raw_len );
			gc_animpack_fetch_len = ( raw_len + 31u ) & ~31u;
		}
		else
		{
			if( !Mod_GCAnimPackRead( pk, off, buf, need ))
				return NULL;
			gc_animpack_fetch_len = need;
		}
		{
			static int spare_logs;

			if( spare_logs++ < 8 )
				Con_Reportf( "Xash3D GameCube: animpack '%s' sequence %d from a spare (%s, %u bytes)\n",
					pk->name, seq, gc_animpack_miss, need );
		}
		return buf;
	}
}

/* Animation for a sequence of a split model, or NULL when the model's group
 * table does not name a pack. A sequence that cannot be fetched plays as the
 * bind pose (an all-zero offset table) instead of ending the game. */
static void *Mod_GCAnimPackGet( studiohdr_t *phdr, mstudioseqdesc_t *pseqdesc )
{
	static const byte bindpose[4096] __attribute__((aligned( 4 ))) = { 0 };
	static int warned;
	const mstudioseqgroup_t *group;
	const char *ext;
	gc_animpack_t *pk;
	void *anim = NULL;

	if( pseqdesc->seqgroup <= 0 || pseqdesc->seqgroup >= phdr->numseqgroups )
		return NULL;
	group = (const mstudioseqgroup_t *)((byte *)phdr + phdr->seqgroupindex ) + pseqdesc->seqgroup;
	ext = COM_FileExtension( group->name );
	if( Q_stricmp( ext, "gca" ))
		return NULL;

	gc_animpack_miss = NULL;
	pk = Mod_GCAnimPackOpen( group->name );
	if( pk )
		anim = Mod_GCAnimPackFetch( pk, (int)( pseqdesc - (mstudioseqdesc_t *)((byte *)phdr + phdr->seqindex )), false );
	if( anim )
		return anim;
	if( warned++ < 8 )
		Con_Reportf( S_WARN "Xash3D GameCube: animpack '%s' sequence '%s' unavailable (%s), bind pose\n",
			group->name, pseqdesc->label, gc_animpack_miss ? gc_animpack_miss : "pack not open" );
	if( (size_t)pseqdesc->numblends * phdr->numbones * sizeof( mstudioanim_t ) > sizeof( bindpose ))
		Host_Error( "%s: no animation for %s\n", __func__, pseqdesc->label );
	return (void *)bindpose;
}

/*
 * Streamed body-group meshes (dod-gc split_studio_mdl.py --mesh-pack). A DoD
 * soldier core carries every outfit variant but draws one model per body
 * part, so the variants' meshes, triangle commands, vertices, normals and
 * bone bytes live in a big-endian pack (".gcm", same GCAP layout as the
 * animation packs) kept in ARAM. A streamed mstudiomodel_t keeps its counts,
 * has unused == GC_STUDIO_MESH_STREAMED, unused2 == its pack entry, and its
 * offsets are relative to that entry's blob. The drawn blobs share the
 * animation ring, pinned for the frame that fetched them.
 */
static int Mod_GCStudioMeshGroup( const studiohdr_t *phdr )
{
	const mstudioseqgroup_t *group;
	int i;

	if( phdr->numseqgroups <= 1 || phdr->seqgroupindex <= 0 )
		return 0;
	group = (const mstudioseqgroup_t *)((const byte *)phdr + phdr->seqgroupindex );
	for( i = phdr->numseqgroups - 1; i > 0; i-- )
	{
		if( !Q_stricmp( COM_FileExtension( group[i].name ), "gcm" ))
			return i;
	}
	return 0;
}

static qboolean Mod_GCStudioModelStreamed( const mstudiomodel_t *pmodel )
{
	return pmodel->unused == GC_STUDIO_MESH_STREAMED;
}

/* The pack entry is an integer stored in the float "unused2" (was
 * boundingradius). Read its bits: converting the float gave entry 0 for
 * every model (a denormal), and passing it to printf as %d shifted the
 * arguments (ceres PR 108: wrong blob per model, DSI in DrawPoints). */
#define GC_STUDIO_MESH_UV_DONE 0x40000000 /* in the entry bits: UV domain fixed */

static int Mod_GCStudioMeshEntry( const mstudiomodel_t *pmodel )
{
	int32_t entry;

	memcpy( &entry, &pmodel->unused2, sizeof( entry ));
	return entry & ~GC_STUDIO_MESH_UV_DONE;
}

/* The UV domain fix (G378) for one streamed model, from its blob: grow the
 * lean skin headers to the retail UV range its triangle commands use, once,
 * on the model's first fetch (with skins attached). */
static void Mod_GCStudioMeshUvFix( studiohdr_t *phdr, mstudiomodel_t *pmodel, const byte *base )
{
	mstudiotexture_t *ptexture;
	const short *pskinref;
	const mstudiomesh_t *pmesh;
	int32_t bits;
	int k;

	memcpy( &bits, &pmodel->unused2, sizeof( bits ));
	if( bits & GC_STUDIO_MESH_UV_DONE )
		return;
	if( phdr->numtextures <= 0 || phdr->textureindex <= 0 || phdr->numskinref <= 0 || phdr->skinindex <= 0 )
		return; /* skins not attached yet: try again on a later fetch */
	ptexture = (mstudiotexture_t *)((byte *)phdr + phdr->textureindex );
	pskinref = (const short *)((byte *)phdr + phdr->skinindex );
	pmesh = (const mstudiomesh_t *)( base + pmodel->meshindex );
	for( k = 0; k < pmodel->nummesh; k++, pmesh++ )
	{
		const short *cmd = (const short *)( base + pmesh->triindex );
		int tex, n, max_s = 0, max_t = 0;

		if( pmesh->skinref < 0 || pmesh->skinref >= phdr->numskinref )
			continue;
		tex = pskinref[pmesh->skinref];
		if( tex < 0 || tex >= phdr->numtextures )
			continue;
		while(( n = *cmd++ ))
		{
			for( n = n < 0 ? -n : n; n > 0; n--, cmd += 4 )
			{
				if( cmd[2] > max_s ) max_s = cmd[2];
				if( cmd[3] > max_t ) max_t = cmd[3];
			}
		}
		if( max_s >= ptexture[tex].width )
			ptexture[tex].width = max_s + 1;
		if( max_t >= ptexture[tex].height )
			ptexture[tex].height = max_t + 1;
	}
	bits |= GC_STUDIO_MESH_UV_DONE;
	memcpy( &pmodel->unused2, &bits, sizeof( bits ));
}

/* Open the mesh pack at load time, so its ARAM upload (which uses the ring
 * as the bounce buffer) never lands between a fetch and its draw. */
static void Mod_GCStudioMeshPackPreload( const studiohdr_t *phdr )
{
	const int g = Mod_GCStudioMeshGroup( phdr );

	if( g > 0 )
		Mod_GCAnimPackOpen( ((const mstudioseqgroup_t *)((const byte *)phdr + phdr->seqgroupindex ))[g].name );
}

/* Base for a body-group model's mesh offsets: the header itself, or the
 * model's blob fetched from the mesh pack. NULL when the blob cannot be had
 * this frame; the caller draws nothing for that body part. */
byte *Mod_GCStudioMeshBase( studiohdr_t *phdr, mstudiomodel_t *pmodel )
{
	static int warned;
	const mstudioseqgroup_t *group;
	gc_animpack_t *pk;
	void *blob = NULL;
	int g, entry;

	if( !Mod_GCStudioModelStreamed( pmodel ))
		return (byte *)phdr;
	entry = Mod_GCStudioMeshEntry( pmodel );
	g = Mod_GCStudioMeshGroup( phdr );
	if( g <= 0 )
		return NULL;
	group = (const mstudioseqgroup_t *)((byte *)phdr + phdr->seqgroupindex ) + g;
	gc_animpack_miss = NULL;
	pk = Mod_GCAnimPackOpen( group->name );
	if( pk )
		blob = Mod_GCAnimPackFetch( pk, entry, true );
	if( blob )
	{
		/* A blob starts with "GCMB" and every offset the model uses must
		 * land inside it; anything else draws nothing instead of reading
		 * wild memory (ceres PR 108: DSI at DAR 0xb30 in DrawPoints). */
		const unsigned len = gc_animpack_fetch_len;
		const unsigned vend = (unsigned)pmodel->vertindex + (unsigned)pmodel->numverts * 12u;
		const unsigned nend = (unsigned)pmodel->normindex + (unsigned)pmodel->numnorms * 12u;
		const unsigned iend = (unsigned)pmodel->vertinfoindex + (unsigned)pmodel->numverts;
		const unsigned jend = (unsigned)pmodel->norminfoindex + (unsigned)pmodel->numnorms;
		const unsigned mend = (unsigned)pmodel->meshindex + (unsigned)pmodel->nummesh * sizeof( mstudiomesh_t );
		static int logged;

		if( memcmp( blob, "GCMB", 4 ) || pmodel->numverts < 0 || pmodel->numnorms < 0 || pmodel->nummesh < 0
			|| vend > len || nend > len || iend > len || jend > len || mend > len )
		{
			if( warned++ < 8 )
				Con_Reportf( S_ERROR "Xash3D GameCube: mesh pack '%s' model '%s' entry %d bad blob (len %u magic %.4s v %d/%d n %d/%d m %d/%d)\n",
					group->name, pmodel->name, entry, len, (const char *)blob,
					pmodel->vertindex, pmodel->numverts, pmodel->normindex, pmodel->numnorms,
					pmodel->meshindex, pmodel->nummesh );
			return NULL;
		}
		Mod_GCStudioMeshUvFix( phdr, pmodel, (const byte *)blob );
		if( logged++ < 12 )
			Con_Reportf( "Xash3D GameCube: mesh pack '%s' model '%s' entry %d at %p len %u verts %d norms %d meshes %d\n",
				group->name, pmodel->name, entry, blob, len, pmodel->numverts, pmodel->numnorms, pmodel->nummesh );
	}
	if( !blob )
	{
		static unsigned drops;

		/* Every drop is a soldier missing his body in that frame: the first few, then every 64th, so a
		 * capture log shows a crowd that keeps losing bodies (film tools: capture log check). */
		drops++;
		if( warned++ < 8 || ( drops & 63 ) == 0 )
			Con_Reportf( S_WARN "Xash3D GameCube: mesh pack '%s' model '%s' unavailable this frame (%s; %u dropped so far)\n",
				group->name, pmodel->name, gc_animpack_miss ? gc_animpack_miss : "pack not open", drops );
	}
	return (byte *)blob;
}
#endif // XASH_GAMECUBE

/*
====================
StudioGetAnim

====================
*/
void *R_StudioGetAnim( studiohdr_t *m_pStudioHeader, model_t *m_pSubModel, mstudioseqdesc_t *pseqdesc )
{
	if( pseqdesc->seqgroup == 0 )
		return ((byte *)m_pStudioHeader + pseqdesc->animindex);

#if XASH_GAMECUBE
	{
		void *packed = Mod_GCAnimPackGet( m_pStudioHeader, pseqdesc );

		if( packed )
			return packed;
	}
#endif

	cache_user_t *paSequences = (cache_user_t *)m_pSubModel->submodels;
#if XASH_GAMECUBE
	/* Menu New Game: the group table and files live in the studio arena,
	 * next to the resident mesh (com_studiocache is emptied at play start). */
	const qboolean arena = GC_MenuRunsServer();

	if( paSequences == NULL && arena )
	{
		paSequences = (cache_user_t *)Mod_GCStudioBssAlloc( MAXSTUDIOGROUPS * sizeof( cache_user_t ));
		if( paSequences )
			memset( paSequences, 0, MAXSTUDIOGROUPS * sizeof( cache_user_t ));
		m_pSubModel->submodels = (void *)paSequences;
	}
#endif
	if( paSequences == NULL )
	{
		paSequences = (cache_user_t *)Mem_Calloc( com_studiocache, MAXSTUDIOGROUPS * sizeof( cache_user_t ));
		m_pSubModel->submodels = (void *)paSequences;
	}

	// check for already loaded
	if( !Mod_CacheCheck(( cache_user_t *)&( paSequences[pseqdesc->seqgroup] )))
	{
		string modelname;
		COM_FileBase( m_pSubModel->name, modelname, sizeof( modelname ));

		string modelpath;
		COM_ExtractFilePath( m_pSubModel->name, modelpath );

		// NOTE: here we build real sub-animation filename because stupid user may rename model without recompile
		string filepath;
		Q_snprintf( filepath, sizeof( filepath ), "%s/%s%i%i.mdl", modelpath, modelname, pseqdesc->seqgroup / 10, pseqdesc->seqgroup % 10 );

		fs_offset_t filesize;
		byte *buf;
#if XASH_GAMECUBE
		if( arena )
		{
			buf = Mod_GCSeqGroupLoad( filepath, &paSequences[pseqdesc->seqgroup], &filesize );
			if( buf && LittleLong( IDSEQGRPHEADER ) == *(uint *)buf )
			{
				Mod_SwapStudioSeqGroupAnims( m_pStudioHeader, pseqdesc, buf );
				return buf + pseqdesc->animindex;
			}
		}
#endif
		buf = FS_LoadFile( filepath, &filesize, false );
#if XASH_GAMECUBE
		if(( !buf || !filesize ) && arena )
		{
			/* Out of room: play sequence 0's animation rather than ending
			 * the game, when its blend layout covers this sequence. */
			mstudioseqdesc_t *seq0 = (mstudioseqdesc_t *)((byte *)m_pStudioHeader + m_pStudioHeader->seqindex);
			static int warned;

			if( seq0->seqgroup == 0 && pseqdesc->numblends <= seq0->numblends )
			{
				if( warned++ < 4 )
					Con_Reportf( S_WARN "Xash3D GameCube: no room for %s, using sequence 0\n", filepath );
				return (byte *)m_pStudioHeader + seq0->animindex;
			}
		}
#endif
		if( !buf || !filesize )
			Host_Error( "%s: can't load %s\n", __func__, filepath );
		if( LittleLong( IDSEQGRPHEADER ) != *(uint *)buf )
			Host_Error( "%s: %s is corrupted\n", __func__, filepath );

		Con_Printf( "loading: %s\n", filepath );

		paSequences[pseqdesc->seqgroup].data = Mem_Calloc( com_studiocache, filesize );
		memcpy( paSequences[pseqdesc->seqgroup].data, buf, filesize );
		Mem_Free( buf );

		Mod_SwapStudioSeqGroupAnims( m_pStudioHeader, pseqdesc,
			(byte *)paSequences[pseqdesc->seqgroup].data );
	}

	return ((byte *)paSequences[pseqdesc->seqgroup].data + pseqdesc->animindex);
}

/*
====================
StudioSetupBones

NOTE: pEdict is unused
====================
*/
static void SV_StudioSetupBones( model_t *pModel,	float frame, int sequence, const vec3_t angles, const vec3_t origin,
	const byte *pcontroller, const byte *pblending, int iBone, const edict_t *pEdict )
{
	int		i, j, numbones = 0;
	int		boneused[MAXSTUDIOBONES];
	float		f = 0.0;

	mstudiobone_t	*pbones;
	mstudioseqdesc_t	*pseqdesc;
	mstudioanim_t	*panim;

	static float	pos[MAXSTUDIOBONES][3];
	static vec4_t	q[MAXSTUDIOBONES];
	matrix3x4		bonematrix;

	static float	pos2[MAXSTUDIOBONES][3];
	static vec4_t	q2[MAXSTUDIOBONES];
	static float	pos3[MAXSTUDIOBONES][3];
	static vec4_t	q3[MAXSTUDIOBONES];
	static float	pos4[MAXSTUDIOBONES][3];
	static vec4_t	q4[MAXSTUDIOBONES];

	if( sequence < 0 || sequence >= mod_studiohdr->numseq )
	{
		// only show warn if sequence that out of range was specified intentionally
		if( sequence > mod_studiohdr->numseq )
			Con_Reportf( S_WARN "%s: sequence %i/%i out of range for model %s\n", __func__, sequence, mod_studiohdr->numseq, pModel->name );
		sequence = 0;
	}

	pseqdesc = (mstudioseqdesc_t *)((byte *)mod_studiohdr + mod_studiohdr->seqindex) + sequence;
	pbones = (mstudiobone_t *)((byte *)mod_studiohdr + mod_studiohdr->boneindex);
	panim = R_StudioGetAnim( mod_studiohdr, pModel, pseqdesc );

	if( iBone < -1 || iBone >= mod_studiohdr->numbones )
		iBone = 0;

	if( iBone == -1 )
	{
		numbones = mod_studiohdr->numbones;
		for( i = 0; i < mod_studiohdr->numbones; i++ )
			boneused[(numbones - i) - 1] = i;
	}
	else
	{
		// only the parent bones
		for( i = iBone; i != -1; i = pbones[i].parent )
			boneused[numbones++] = i;
	}

	if( pseqdesc->numframes > 1 )
		f = ( frame * ( pseqdesc->numframes - 1 )) / 256.0f;

	Mod_StudioCalcRotations( boneused, numbones, pcontroller, pos, q, pseqdesc, panim, f );

	if( pseqdesc->numblends > 1 )
	{
		float	s;

		panim += mod_studiohdr->numbones;
		Mod_StudioCalcRotations( boneused, numbones, pcontroller, pos2, q2, pseqdesc, panim, f );

		s = (float)pblending[0] / 255.0f;

		R_StudioSlerpBones( mod_studiohdr->numbones, q, pos, q2, pos2, s );

		if( pseqdesc->numblends == 4 )
		{
			panim += mod_studiohdr->numbones;
			Mod_StudioCalcRotations( boneused, numbones, pcontroller, pos3, q3, pseqdesc, panim, f );

			panim += mod_studiohdr->numbones;
			Mod_StudioCalcRotations( boneused, numbones, pcontroller, pos4, q4, pseqdesc, panim, f );

			s = (float)pblending[0] / 255.0f;
			R_StudioSlerpBones( mod_studiohdr->numbones, q3, pos3, q4, pos4, s );

			s = (float)pblending[1] / 255.0f;
			R_StudioSlerpBones( mod_studiohdr->numbones, q, pos, q3, pos3, s );
		}
	}

	Matrix3x4_CreateFromEntity( studio_transform, angles, origin, 1.0f );

	for( j = numbones - 1; j >= 0; j-- )
	{
		i = boneused[j];

		Matrix3x4_FromOriginQuat( bonematrix, q[i], pos[i] );
		if( pbones[i].parent == -1 )
			Matrix3x4_ConcatTransforms( studio_bones[i], studio_transform, bonematrix );
		else Matrix3x4_ConcatTransforms( studio_bones[i], studio_bones[pbones[i].parent], bonematrix );
	}
}

/*
====================
StudioGetAttachment
====================
*/
void Mod_StudioGetAttachment( const edict_t *e, int iAtt, float *origin, float *angles )
{
	mstudioattachment_t		*pAtt;
	matrix3x4			localPose;
	matrix3x4			worldPose;
	model_t			*mod;

	mod = SV_ModelHandle( e->v.modelindex );
	mod_studiohdr = (studiohdr_t *)Mod_StudioExtradata( mod );
	if( !mod_studiohdr ) return;

	if( mod_studiohdr->numattachments <= 0 )
	{
		if( origin ) VectorCopy( e->v.origin, origin );

		if( FBitSet( host.features, ENGINE_COMPUTE_STUDIO_LERP ) && angles )
			VectorCopy( e->v.angles, angles );
		return;
	}

	iAtt = bound( 0, iAtt, mod_studiohdr->numattachments - 1 );

	// calculate attachment origin and angles
	pAtt = (mstudioattachment_t *)((byte *)mod_studiohdr + mod_studiohdr->attachmentindex) + iAtt;

	vec3_t angles2 = Vec3( e->v.angles );

	if( !FBitSet( host.features, ENGINE_COMPENSATE_QUAKE_BUG ))
		angles2[PITCH] = -angles2[PITCH];

	pBlendAPI->SV_StudioSetupBones( mod, e->v.frame, e->v.sequence, angles2, e->v.origin, e->v.controller, e->v.blending, pAtt->bone, e );

	Matrix3x4_LoadIdentity( localPose );
	Matrix3x4_SetOrigin( localPose, pAtt->org[0], pAtt->org[1], pAtt->org[2] );
	Matrix3x4_ConcatTransforms( worldPose, studio_bones[pAtt->bone], localPose );

	if( origin != NULL ) // origin is used always
		Matrix3x4_OriginFromMatrix( worldPose, origin );

	if( FBitSet( host.features, ENGINE_COMPUTE_STUDIO_LERP ) && angles != NULL )
		Matrix3x4_AnglesFromMatrix( worldPose, angles );
}

/*
====================
GetBonePosition
====================
*/
void Mod_GetBonePosition( const edict_t *e, int iBone, float *origin, float *angles )
{
	model_t	*mod;

	mod = SV_ModelHandle( e->v.modelindex );
	mod_studiohdr = (studiohdr_t *)Mod_StudioExtradata( mod );
	if( !mod_studiohdr ) return;

	pBlendAPI->SV_StudioSetupBones( mod, e->v.frame, e->v.sequence, e->v.angles, e->v.origin, e->v.controller, e->v.blending, iBone, e );

	if( origin ) Matrix3x4_OriginFromMatrix( studio_bones[iBone], origin );
	if( angles ) Matrix3x4_AnglesFromMatrix( studio_bones[iBone], angles );
}

/*
====================
HitgroupForStudioHull
====================
*/
int Mod_HitgroupForStudioHull( int index )
{
	return studio_hull_hitgroup[index];
}

/*
====================
StudioBoundVertex
====================
*/
static void Mod_StudioBoundVertex( vec3_t mins, vec3_t maxs, int *numverts, const vec3_t vertex )
{
	if((*numverts) == 0 )
		ClearBounds( mins, maxs );

	AddPointToBounds( vertex, mins, maxs );
	(*numverts)++;
}

/*
====================
StudioAccumulateBoneVerts
====================
*/
static void Mod_StudioAccumulateBoneVerts( vec3_t mins, vec3_t maxs, int *numverts, vec3_t bone_mins, vec3_t bone_maxs, int *numbones )
{
	vec3_t	delta;
	vec3_t	point;

	if( *numbones <= 0 )
		return;

	// calculate the midpoint of the second vertex,
	VectorSubtract( bone_maxs, bone_mins, delta );

	VectorScale( delta, 0.5f, point );
	Mod_StudioBoundVertex( mins, maxs, numverts, point );

	VectorClear( bone_mins );
	VectorClear( bone_maxs );
	*numbones = 0;
}

/*
====================
StudioComputeBounds
====================
*/
static void Mod_StudioComputeBounds( void *buffer, vec3_t mins, vec3_t maxs, qboolean ignore_sequences )
{
	int		i, j, k, numseq;
	studiohdr_t	*pstudiohdr;
	mstudiobodyparts_t	*pbodypart;
	mstudiomodel_t	*m_pSubModel;
	mstudioseqdesc_t	*pseqdesc;
	mstudiobone_t	*pbones;
	mstudioanim_t	*panim;
	vec3_t		bone_mins, bone_maxs;
	vec3_t		vert_mins, vert_maxs;
	int		vert_count, bone_count;
	vec3_t		pos, *pverts;

	vert_count = bone_count = 0;
	VectorClear( bone_mins );
	VectorClear( bone_maxs );
	VectorClear( vert_mins );
	VectorClear( vert_maxs );

	// Get the body part portion of the model
	pstudiohdr = (studiohdr_t *)buffer;
	pbodypart = (mstudiobodyparts_t *)((byte *)pstudiohdr + pstudiohdr->bodypartindex);

	// each body part has nummodels variations so there are as many total variations as there
	// are in a matrix of each part by each other part
	for( i = 0; i < pstudiohdr->numbodyparts; i++ )
	{
		m_pSubModel = (mstudiomodel_t *)((byte *)pstudiohdr + pbodypart[i].modelindex);

		for( j = 0; j < pbodypart[i].nummodels; j++ )
		{
#if XASH_GAMECUBE
			if( Mod_GCStudioModelStreamed( &m_pSubModel[j] ))
				continue; /* vertices are in the ARAM mesh pack */
#endif
			pverts = (vec3_t *)((byte *)pstudiohdr + m_pSubModel[j].vertindex);

			for( k = 0; k < m_pSubModel[j].numverts; k++ )
				Mod_StudioBoundVertex( bone_mins, bone_maxs, &vert_count, pverts[k] );
		}
	}

	pbones = (mstudiobone_t *)((byte *)pstudiohdr + pstudiohdr->boneindex);
	numseq = (ignore_sequences) ? 1 : pstudiohdr->numseq;

	for( i = 0; i < numseq; i++ )
	{
		pseqdesc = (mstudioseqdesc_t *)((byte *)pstudiohdr + pstudiohdr->seqindex) + i;

		if( pseqdesc->seqgroup == 0 )
			panim = (mstudioanim_t *)((byte *)pstudiohdr + pseqdesc->animindex);
		else continue;

		for( j = 0; j < pstudiohdr->numbones; j++ )
		{
			for( k = 0; k < pseqdesc->numframes; k++ )
			{
				R_StudioCalcBones( k, 0, &pbones[j], panim, NULL, pos, NULL );
				Mod_StudioBoundVertex( vert_mins, vert_maxs, &bone_count, pos );
			}
		}

		Mod_StudioAccumulateBoneVerts( bone_mins, bone_maxs, &vert_count, vert_mins, vert_maxs, &bone_count );
	}

#if XASH_GAMECUBE
	if( !vert_count && pstudiohdr->numseq > 0 )
	{
		/* Every mesh streamed and no resident animation: sequence 0's box. */
		pseqdesc = (mstudioseqdesc_t *)((byte *)pstudiohdr + pstudiohdr->seqindex);
		Mod_StudioBoundVertex( bone_mins, bone_maxs, &vert_count, pseqdesc->bbmin );
		Mod_StudioBoundVertex( bone_mins, bone_maxs, &vert_count, pseqdesc->bbmax );
	}
#endif
	VectorCopy( bone_mins, mins );
	VectorCopy( bone_maxs, maxs );
}

/*
====================
Mod_GetStudioBounds
====================
*/
qboolean Mod_GetStudioBounds( const char *name, vec3_t mins, vec3_t maxs )
{
	int	result = false;
	byte	*f;

	if( !Q_strstr( name, "models" ) || !Q_strstr( name, ".mdl" ))
		return false;

	f = FS_LoadFile( name, NULL, false );
	if( !f ) return false;

	if( *(uint *)f == IDSTUDIOHEADER )
	{
		VectorClear( mins );
		VectorClear( maxs );
		Mod_StudioComputeBounds( f, mins, maxs, false );
		result = true;
	}
	Mem_Free( f );

	return result;
}

/*
===============
Mod_StudioTexName

extract texture filename from modelname
===============
*/
const char *Mod_StudioTexName( const char *modname )
{
	static char	texname[MAX_QPATH+1];

	Q_strncpy( texname, modname, sizeof( texname ));
	COM_StripExtension( texname );
	Q_strncat( texname, "T.mdl", sizeof( texname ));

	return texname;
}

#if XASH_GAMECUBE
/*
=============
Mod_GCLoadStudioTexFile

GoldSrc ships skins as models/foxt.mdl (lowercase t). Mod_StudioTexName uses
T.mdl — try both so lean mesh-only promote can upload Flipper skins (G376).

G381: tip CapFaces leaves heap unable to malloc ~127 KiB scientistt.mdl.
Fall back to a dedicated BSS scratch so Flipper skins still upload.
=============
*/
/* 96 KiB: DoD *t companions stay under ~64 KiB. Reclaim tip so FULL BSP can
 * malloc-rescue planes/verts out of the map arena for nodes+leafs. */
/* 96 KiB tip-safe floor. Garand/tommy/mp40 @128² fit (~88 KiB); 98k falls
 * back to 64² companion at pack time. 128 KiB scratch starved tip and
 * tip-crashed after VM attach on heavy clusters (ava-play99-48..51). */
/* Small *T.mdl companions only: larger ones stage in the shared studio
 * region (Mod_GCStudioArenaStage), which got the other 80 KiB. */
#define GC_STUDIO_TEX_SCRATCH_BYTES (16 * 1024)
static byte     gc_studio_tex_scratch[GC_STUDIO_TEX_SCRATCH_BYTES] __attribute__((aligned( 32 )));
static qboolean gc_studio_tex_scratch_busy;

/* A file too big for it (gmanT.mdl, 144 KiB) borrows the texture hot window. */
static void *gc_studio_tex_borrowed;
static byte *gc_studio_tex_staged;	/* *T.mdl staged in the studio region */
static size_t gc_studio_tex_staged_size, gc_studio_tex_staged_prev;

static qboolean Mod_GCIsStudioTexScratch( const void *ptr )
{
	return ptr == (void *)gc_studio_tex_scratch || ( ptr && ( ptr == gc_studio_tex_borrowed || ptr == gc_studio_tex_staged ));
}

byte *Mod_GCSoundScratch( fs_offset_t size )
{
	return !gc_studio_tex_scratch_busy && size <= (fs_offset_t)GC_STUDIO_TEX_SCRATCH_BYTES ? gc_studio_tex_scratch : NULL;
}

qboolean Mod_GCIsSoundScratch( const void *ptr )
{
	return ptr == (void *)gc_studio_tex_scratch;
}

/* A companion too big to stage whole (DoD view-model skins, 233-406 KB) is read through its header only; its
 * textures are streamed one at a time by Mod_GCStudioLoadTextures. */
static struct
{
	qboolean     active;
	const void   *hdr;
	char         path[MAX_QPATH];
	size_t       s0;      /* header + texture table + skin table, the file offset of the first pixels */
	size_t       fsize;   /* whole file on disc: the pixels Mod_StudioValidTextures checks are there, not in memory */
} gc_texstream;

static void Mod_GCReleaseStudioTexBuf( void *ptr )
{
	if( !ptr )
		return;
	if( Mod_GCIsStudioTexScratch( ptr ))
	{
		gc_texstream.active = false;
		if( ptr == gc_studio_tex_staged )
			Mod_GCStudioArenaUnstage( gc_studio_tex_staged, gc_studio_tex_staged_size, gc_studio_tex_staged_prev );
		gc_studio_tex_scratch_busy = false;
		gc_studio_tex_borrowed = NULL;
		gc_studio_tex_staged = NULL;
		return;
	}
	Mem_Free( ptr );
}

#define GC_STUDIO_TEX_STREAM_MIN ( 96 * 1024 )

/* A DoD match preloads every weapon's view model at map start (G156). Their 256 px skins are 100+ KB of CMPR each:
 * sixteen weapons cannot all be resident, and the loads that used to fail (whole-file FS alloc) were what kept the
 * list lazy. Defer the skins now on purpose: the equipped weapon gets them from the deferred attach
 * (Mod_GCAttachDeferredStudioSkins, 'deferred T.mdl skins'), which is the path v_garand always used. */
static qboolean Mod_GCDeferVmSkins( const model_t *mod )
{
#if XASH_DODGC_NETWORK
	/* Every DoD match, not only -gclistenserver: a match started from the menu has no such switch. */
	return Q_stristr( mod->name, "models/v_" ) != NULL;
#else
	return false;
#endif
}

/* Bytes of one texture's pixel data in a gc_studio companion: palette indices plus the 768 byte palette, or for a baked
 * CMPR skin (STUDIO_NF_GC_CMPR) the CMPR blocks, with the half-size low mip behind them for a streamed one. */
static size_t Mod_GCStudioTexDataBytes( const mstudiotexture_t *t )
{
	const size_t w = (size_t)t->width, h = (size_t)t->height;

	if( FBitSet( t->flags, STUDIO_NF_GC_CMPR ))
	{
		size_t bytes = (( w + 7u ) / 8u ) * (( h + 7u ) / 8u ) * 32u;

		if( FBitSet( t->flags, STUDIO_NF_GC_CMPR_STREAM ))
			bytes += (( ( w >> 1 ) + 7u ) / 8u ) * (( ( h >> 1 ) + 7u ) / 8u ) * 32u;
		return bytes;
	}
	return w * h + 768u;
}

/* Read just the header, texture table and skin table of a big gc_studio companion into the 16 KB scratch and
 * remember where the pixels are. The in-memory header length is made to match, so the callers' checks pass. */
static qboolean Mod_GCStudioTexStreamHeader( file_t *f, const char *path, fs_offset_t sz, fs_offset_t *size_out )
{
	byte *dst = gc_studio_tex_scratch;
	size_t first = (size_t)-1, s0;
	int i, n, tex_off, skin_off, nskin;

	if( !Q_stristr( path, "gc_studio/" ) || sz <= (fs_offset_t)GC_STUDIO_TEX_STREAM_MIN )
		return false;
	if( FS_Seek( f, 0, SEEK_SET ) != 0 || FS_Read( f, dst, 244 ) != 244 )
		return false;
	n = LittleLong( *(int *)( dst + 180 ));
	tex_off = LittleLong( *(int *)( dst + 184 ));
	nskin = LittleLong( *(int *)( dst + 192 )) * LittleLong( *(int *)( dst + 196 ));
	skin_off = LittleLong( *(int *)( dst + 200 ));
	if( n <= 0 || n > 64 || tex_off < 244 || nskin < 0 || skin_off < 0 )
		return false;
	s0 = (size_t)tex_off + (size_t)n * sizeof( mstudiotexture_t );
	if( nskin > 0 && (size_t)skin_off + (size_t)nskin * 2u > s0 )
		s0 = (size_t)skin_off + (size_t)nskin * 2u;
	if( s0 > GC_STUDIO_TEX_SCRATCH_BYTES || s0 + 768 > (size_t)sz )
		return false;
	if( FS_Seek( f, 0, SEEK_SET ) != 0 || FS_Read( f, dst, s0 ) != (fs_offset_t)s0 )
		return false;
	for( i = 0; i < n; i++ )
	{
		const byte *t = dst + tex_off + i * sizeof( mstudiotexture_t );
		size_t idx = (size_t)LittleLong( *(int *)( t + 76 ));

		if( idx < first )
			first = idx;
	}
	if( first < s0 )
		return false;
	*(int *)( dst + 72 ) = LittleLong( (int)s0 );	/* length: this is now a header-only file */
	gc_texstream.active = true;
	gc_texstream.hdr = dst;
	gc_texstream.s0 = s0;
	gc_texstream.fsize = (size_t)sz;
	Q_strncpy( gc_texstream.path, path, sizeof( gc_texstream.path ));
	gc_studio_tex_scratch_busy = true;
	if( size_out )
		*size_out = (fs_offset_t)s0;
	Con_Reportf( "Xash3D GameCube: G381 studio T.mdl streamed '%s' (%s file, %u textures, header %s)\n",
		path, Q_memprint( (size_t)sz ), (unsigned)n, Q_memprint( s0 ));
	return true;
}

static void *Mod_GCLoadFileToStudioTexScratch( const char *path, fs_offset_t *size_out )
{
	extern void *R_GCHotBorrow( unsigned bytes );
	file_t *f;
	fs_offset_t sz;
	byte *dst = gc_studio_tex_scratch;

	if( !path || !path[0] || gc_studio_tex_scratch_busy )
		return NULL;
	f = FS_Open( path, "rb", false );
	if( !f )
		return NULL;
	sz = FS_FileLength( f );
#if XASH_DODGC_NETWORK
	if( Mod_GCStudioTexStreamHeader( f, path, sz, size_out ))
	{
		FS_Close( f );
		return dst;
	}
#endif
	if( sz > (fs_offset_t)GC_STUDIO_TEX_SCRATCH_BYTES )
	{
		/* Larger companions (scientistT 173 KiB, barneyT) stage in the free
		 * middle of the shared studio region; skins land at its top. */
		dst = gc_studio_tex_staged = Mod_GCStudioArenaStage( (size_t)sz, &gc_studio_tex_staged_prev );
		gc_studio_tex_staged_size = (size_t)sz;
		if( !dst )
			dst = gc_studio_tex_borrowed = R_GCHotBorrow( (unsigned)sz );
	}
	if( sz < (fs_offset_t)sizeof( studiohdr_t ) || !dst )
	{
		FS_Close( f );
		return NULL;
	}
	if( FS_Read( f, dst, (size_t)sz ) != sz )
	{
		FS_Close( f );
		if( dst == gc_studio_tex_staged )
			Mod_GCStudioArenaUnstage( gc_studio_tex_staged, gc_studio_tex_staged_size, gc_studio_tex_staged_prev );
		gc_studio_tex_staged = NULL;
		gc_studio_tex_borrowed = NULL;
		return NULL;
	}
	FS_Close( f );
	gc_studio_tex_scratch_busy = true;
	if( size_out )
		*size_out = sz;
	Con_Reportf( "Xash3D GameCube: G381 studio T.mdl scratch '%s' (%s)\n",
		path, Q_memprint( (size_t)sz ));
	return dst;
}

static void *Mod_GCLoadStudioTexFile( const char *modname, fs_offset_t *size_out )
{
	void *buf;
	string	tex_upper;
	string	tex_lower;
	char bare[64];
	char mirror[MAX_QPATH];

	COM_FileBase( modname, bare, sizeof( bare ));
	/* Prefer bootstrap companion (full skins) before disc models/ — tip heap
	 * often cannot malloc 127 KiB, so the BSS scratch comes first. */
	Q_snprintf( mirror, sizeof( mirror ), "gc_studio/%st.mdl", bare );
	buf = Mod_GCLoadFileToStudioTexScratch( mirror, size_out );
	if( buf )
		return buf;
	buf = FS_LoadFile( mirror, size_out, false );
	if( buf )
		return buf;

	Q_strncpy( tex_upper, Mod_StudioTexName( modname ), sizeof( tex_upper ));
	buf = FS_LoadFile( tex_upper, size_out, false );
	if( buf )
		return buf;
	buf = Mod_GCLoadFileToStudioTexScratch( tex_upper, size_out );
	if( buf )
		return buf;

	Q_strncpy( tex_lower, modname, sizeof( tex_lower ));
	COM_StripExtension( tex_lower );
	Q_strncat( tex_lower, "t.mdl", sizeof( tex_lower ));
	buf = FS_LoadFile( tex_lower, size_out, false );
	if( buf )
		return buf;
	buf = Mod_GCLoadFileToStudioTexScratch( tex_lower, size_out );
	if( buf )
		return buf;

	if( size_out )
		*size_out = 0;
	return NULL;
}
#endif

#if XASH_GAMECUBE
/* A window set aside for streamed skins on a map whose arena is too tight to
 * stage one when a weapon is picked up (caen: the studio region's overflow
 * slices and the packet rings took it, and the rifle drew magenta). Claimed
 * by SV_GCSizePacketEntities from the map arena; gone with the arena. */
static byte *gc_skin_window;
static size_t gc_skin_window_size;

static void Mod_GCDropSkinWindow( void )
{
	gc_skin_window = NULL;
	gc_skin_window_size = 0;
}

void Mod_GCSetSkinWindow( byte *window, size_t size )
{
	gc_skin_window = window;
	gc_skin_window_size = window ? size : 0;
	if( window )
		GC_SetMapArenaResetHook( Mod_GCDropSkinWindow );
}

/* Upload the textures of a companion header. A streamed one (Mod_GCStudioTexStreamHeader) has no pixels in memory:
 * each texture's pixels are read from the file into one reusable window together with a copy of the header and table
 * (the loader finds the pixels at header + index), the loader is pointed at that single texture, and the resulting
 * texture handle goes back into the table, which is all the callers use afterwards. */
static void Mod_GCStudioLoadTextures( model_t *mod, studiohdr_t *hdr )
{
	extern void *R_GCHotBorrow( unsigned bytes );
	mstudiotexture_t *table, *wtex;
	size_t s0, maxpix = 0, win_size, prev = 0;
	byte *win;
	qboolean in_arena = true;
	studiohdr_t *whdr;
	file_t *f;
	int i, loaded = 0;

	if( !gc_texstream.active || (const void *)hdr != gc_texstream.hdr || hdr->numtextures <= 0 )
	{
		ref.dllFuncs.Mod_StudioLoadTextures( mod, hdr );
		return;
	}
	s0 = gc_texstream.s0;
	table = (mstudiotexture_t *)((byte *)hdr + hdr->textureindex );
	for( i = 0; i < hdr->numtextures; i++ )
	{
		const size_t pix = Mod_GCStudioTexDataBytes( &table[i] );

		if( table[i].width <= 0 || table[i].height <= 0 || pix > 1024u * 1024u )
			return;
		maxpix = Q_max( maxpix, pix );
	}
	win_size = ( s0 + maxpix + 31u ) & ~31u;
	f = FS_Open( gc_texstream.path, "rb", false );
	if( gc_skin_window && win_size <= gc_skin_window_size )
	{
		in_arena = false;
		win = gc_skin_window;
	}
	else
		win = Mod_GCStudioArenaStage( win_size, &prev );
	if( !win )
	{
		in_arena = false;
		win = (byte *)R_GCHotBorrow( (unsigned)win_size );
	}
	if( !f || !win )
	{
		Con_Reportf( S_WARN "Xash3D GameCube: streamed skins '%s' no window (%s)\n", gc_texstream.path, Q_memprint( win_size ));
		if( f )
			FS_Close( f );
		if( win && in_arena )
			Mod_GCStudioArenaUnstage( win, win_size, prev );
		return;
	}
	memcpy( win, hdr, s0 );
	whdr = (studiohdr_t *)win;
	wtex = (mstudiotexture_t *)( win + hdr->textureindex );
	for( i = 0; i < hdr->numtextures; i++ )
	{
		const size_t pix = Mod_GCStudioTexDataBytes( &table[i] );

		if( FS_Seek( f, table[i].index, SEEK_SET ) != 0 || FS_Read( f, win + s0, pix ) != (fs_offset_t)pix )
		{
			Con_Reportf( S_WARN "Xash3D GameCube: streamed skin %d of '%s' unreadable\n", i, gc_texstream.path );
			table[i].index = 0;
			continue;
		}
		wtex[i].index = (int)s0;
		whdr->numtextures = 1;
		whdr->textureindex = hdr->textureindex + i * (int)sizeof( mstudiotexture_t );
		ref.dllFuncs.Mod_StudioLoadTextures( mod, whdr );
		table[i].index = wtex[i].index;
		if( table[i].index )
			loaded++;
	}
	FS_Close( f );
	if( in_arena )
		Mod_GCStudioArenaUnstage( win, win_size, prev );
	{
		static int stream_logs;

		if( stream_logs++ < 12 )
			Con_Reportf( "Xash3D GameCube: streamed skins '%s' %d/%d, window %s\n", gc_texstream.path, loaded,
				hdr->numtextures, Q_memprint( win_size ));
	}
}
#define Mod_GCLoadTextures( mod, hdr ) Mod_GCStudioLoadTextures(( mod ), ( hdr ))
#else
#define Mod_GCLoadTextures( mod, hdr ) ref.dllFuncs.Mod_StudioLoadTextures(( mod ), ( hdr ))
#endif

/*
================
Mod_StudioBodyVariations

calc studio body variations
================
*/
static int Mod_StudioBodyVariations( model_t *mod )
{
	studiohdr_t	*pstudiohdr;
	mstudiobodyparts_t	*pbodypart;
	int		i, count = 1;

	pstudiohdr = (studiohdr_t *)Mod_StudioExtradata( mod );
	if( !pstudiohdr ) return 0;

	pbodypart = (mstudiobodyparts_t *)((byte *)pstudiohdr + pstudiohdr->bodypartindex);

	// each body part has nummodels variations so there are as many total variations as there
	// are in a matrix of each part by each other part
	for( i = 0; i < pstudiohdr->numbodyparts; i++ )
		count = count * pbodypart[i].nummodels;

	return count;
}

static qboolean Mod_SwapStudioModel( const char *name, void *buffer, size_t buffersize )
{
	studiohdr_t *phdr = buffer;

	if( buffersize < sizeof( studiohdr_t ))
		return false;

	le_struct_swap( studiohdr_swap, phdr );

	if( phdr->ident != IDSTUDIOHEADER || phdr->version != STUDIO_VERSION )
		return false;

#if XASH_BIG_ENDIAN
	byte *mod_base = buffer;

	if( phdr->studiohdr2index > 0 && phdr->studiohdr2index < phdr->length )
	{
		Con_Printf( S_ERROR "byteswapping extended studio model \"%s\" is unsupoprted\n", name );
		return false;
	}

	for( int i = 0; i < phdr->numbones; i++ )
		le_struct_swap( mstudiobone_swap, (mstudiobone_t *)( mod_base + phdr->boneindex ) + i );

	for( int i = 0; i < phdr->numbonecontrollers; i++ )
		le_struct_swap( mstudiobonecontroller_swap, (mstudiobonecontroller_t *)( mod_base + phdr->bonecontrollerindex ) + i );

	for( int i = 0; i < phdr->numhitboxes; i++ )
		le_struct_swap( mstudiobbox_swap, (mstudiobbox_t *)( mod_base + phdr->hitboxindex ) + i );

	for( int i = 0; i < phdr->numseqgroups; i++ )
		le_struct_swap( mstudioseqgroup_swap, (mstudioseqgroup_t *)( mod_base + phdr->seqgroupindex ) + i );

	for( int i = 0; i < phdr->numattachments; i++ )
	{
		mstudioattachment_t *pattach = (mstudioattachment_t *)( mod_base + phdr->attachmentindex ) + i;
		le_struct_swap( mstudioattachment_swap, pattach );
		le_array_swap((float *)pattach->vectors, 3 * 3 );
	}

	for( int i = 0; i < phdr->numtextures; i++ )
		le_struct_swap( mstudiotexture_swap, (mstudiotexture_t *)( mod_base + phdr->textureindex ) + i );

	for( int i = 0; i < phdr->numbodyparts; i++ )
		le_struct_swap( mstudiobodyparts_swap, (mstudiobodyparts_t *)( mod_base + phdr->bodypartindex ) + i );

	for( int i = 0; i < phdr->numseq; i++ )
	{
		mstudioseqdesc_t *pseq = (mstudioseqdesc_t *)( mod_base + phdr->seqindex ) + i;
		le_struct_swap( mstudioseqdesc_swap, pseq );

		for( int j = 0; j < pseq->numevents; j++ )
			le_struct_swap( mstudioevent_swap, (mstudioevent_t *)( mod_base + pseq->eventindex ) + j );

		if( pseq->seqgroup != 0 )
			continue;

		Mod_SwapStudioSeqGroupAnims( phdr, pseq, mod_base );
	}

	for( int i = 0; i < phdr->numbodyparts; i++ )
	{
		mstudiobodyparts_t *pbodypart = (mstudiobodyparts_t *)( mod_base + phdr->bodypartindex ) + i;

		for( int j = 0; j < pbodypart->nummodels; j++ )
		{
			mstudiomodel_t *pmodel = (mstudiomodel_t *)( mod_base + pbodypart->modelindex ) + j;
			le_struct_swap( mstudiomodel_swap, pmodel );
#if XASH_GAMECUBE
			if( Mod_GCStudioModelStreamed( pmodel ))
				continue; /* mesh data is in the big-endian ARAM pack */
#endif

			le_array_swap((float *)( mod_base + pmodel->vertindex ), pmodel->numverts * 3 );
			le_array_swap((float *)( mod_base + pmodel->normindex ), pmodel->numnorms * 3 );

			for( int k = 0; k < pmodel->nummesh; k++ )
			{
				mstudiomesh_t *pmesh = (mstudiomesh_t *)( mod_base + pmodel->meshindex ) + k;
				le_struct_swap( mstudiomesh_swap, pmesh );

				short *ptricmds = (short *)( mod_base + pmesh->triindex );
				short n;
				while(( n = LittleShort( *ptricmds )))
				{
					*ptricmds++ = n;
					int count = abs( n ) * 4;
					for( int l = 0; l < count; l++, ptricmds++ )
						*ptricmds = LittleShort( *ptricmds );
				}
				*ptricmds = 0;
			}
		}
	}

	short *pskinref = (short *)( mod_base + phdr->skinindex );
	for( int i = 0; i < phdr->numskinfamilies * phdr->numskinref; i++ )
		pskinref[i] = LittleShort( pskinref[i] );
#endif

	return true;
}

/*
=================
R_StudioLoadHeader
=================
*/
static studiohdr_t *R_StudioLoadHeader( model_t *mod, void *buffer, size_t buffersize )
{
	studiohdr_t *phdr;

	if( !buffer )
		return NULL;

	if( !Mod_SwapStudioModel( mod->name, buffer, buffersize ))
	{
		phdr = (studiohdr_t *)buffer;
		Con_Printf( S_ERROR "%s has wrong version number (%i should be %i)\n", mod->name, phdr->version, STUDIO_VERSION );
		return NULL;
	}

	return (studiohdr_t *)buffer;
}

static studiohdr_t *Mod_MaybeTruncateStudioTextureData( model_t *mod )
{
#if XASH_LOW_MEMORY
	studiohdr_t *phdr = (studiohdr_t *)mod->cache.data;

	if( !phdr )
		return NULL;

	/* Mesh-only New Game studios already truncated into a malloc block. */
	if( !mod->mempool )
		return phdr;

	if( phdr->texturedataindex <= sizeof( studiohdr_t ) || phdr->texturedataindex > phdr->length )
		return phdr;

	mod->cache.data = Mem_Realloc( mod->mempool, mod->cache.data, phdr->texturedataindex );
	phdr = (studiohdr_t *)mod->cache.data; // get the new pointer on studiohdr
	phdr->length = phdr->texturedataindex; // update model size

	return phdr;
#else
	// NOTE: some mods potentially might require full studio model data
	return (studiohdr_t *)mod->cache.data;
#endif
}

#if XASH_GAMECUBE
/*
 * G61: shared GameCube quality profile policy for engine-side systems.
 *
 * 0 = smoke: diagnostics, minimal HUD/model/texture work, fastest boot proof.
 * 1 = release: default real-hardware profile, conservative visuals/audio/HUD.
 * 2 = high: telemetry-only profile for experiments after memory/frame proof.
 */
int GC_GetVisualQuality( void )
{
	int quality = 1;

	if( Cvar_FindVar( "gc_quality" ))
		quality = Cvar_VariableInteger( "gc_quality" );

	quality = bound( 0, quality, 2 );
#if XASH_LOW_MEMORY
	if( quality > 1 )
		quality = 1;
#endif
	return quality;
}

const char *GC_GetQualityProfileName( void )
{
	switch( GC_GetVisualQuality() )
	{
	case 0: return "smoke";
	case 2: return "high";
	default: return "release";
	}
}

void GC_ReportQualityProfile( const char *stage )
{
	const int quality = GC_GetVisualQuality();
	const char *profile = GC_GetQualityProfileName();
	const char *hud = quality == 0 ? "stub" : "real";
	const char *audio = quality == 0 ? "minimal" : "asnd";
	const char *lightmaps = quality == 0 ? "reduced" : "enabled";
	const char *overlay = quality == 0 ? "essential" : "available";
	const char *purpose = quality == 0 ? "diagnostics" : ( quality == 2 ? "telemetry-only" : "real-hardware-default" );

	Con_Reportf( "Xash3D GameCube: quality profile stage=%s gc_quality=%d name=%s low_memory=%d hud=%s audio=%s lightmaps=%s overlay=%s purpose=%s\n",
		stage ? stage : "unknown", quality, profile, XASH_LOW_MEMORY ? 1 : 0,
		hud, audio, lightmaps, overlay, purpose );
}

#endif /* XASH_GAMECUBE */

/*
=================
Mod_StudioTexSizes

Texture and skinref block sizes of a companion T.mdl.
Returns false when the blocks do not fit into the file.
=================
*/
MAYBE_UNUSED static qboolean Mod_StudioTexSizes( studiohdr_t *thdr, size_t texsize, size_t *size1, size_t *size2 )
{
	if( thdr->numtextures < 0 || thdr->numskinfamilies < 0 || thdr->numskinref < 0 || thdr->textureindex < 0 )
		return false;

	// wider than size_t: the multiply wraps around on 32-bit
	const uint64_t texbytes = (uint64_t)thdr->numtextures * sizeof( mstudiotexture_t );
	const uint64_t skinbytes = (uint64_t)thdr->numskinfamilies * (uint64_t)thdr->numskinref * sizeof( short );

	// the copy in Mod_LoadStudioModel starts at textureindex and reads both blocks
	if((uint64_t)thdr->textureindex + texbytes + skinbytes > texsize )
		return false;

	*size1 = texbytes;
	*size2 = skinbytes;

	return true;
}

/*
=================
Mod_StudioValidTextures

=================
*/
MAYBE_UNUSED static qboolean Mod_StudioValidTextures( const studiohdr_t *phdr, size_t size )
{
	if( phdr->numtextures == 0 )
		return true;

	if( phdr->numtextures < 0 || phdr->textureindex < 0 )
		return false;

	if((uint64_t)phdr->textureindex + (uint64_t)phdr->numtextures * sizeof( mstudiotexture_t ) > size )
		return false;

	const mstudiotexture_t *ptexture = (const mstudiotexture_t *)((const byte *)phdr + phdr->textureindex );
#if XASH_GAMECUBE
	/* A streamed gc_studio companion is header-only in memory (its length is s0): its pixels stay in the file and
	 * are read one texture at a time, so check them against the file size. */
	const uint64_t pixel_limit = ( gc_texstream.active && (const void *)phdr == gc_texstream.hdr )
		? (uint64_t)gc_texstream.fsize : (uint64_t)size;
#else
	const uint64_t pixel_limit = size;
#endif

	for( int i = 0; i < phdr->numtextures; i++ )
	{
		if( ptexture[i].width < 0 || ptexture[i].height < 0 || ptexture[i].index < 0 )
			return false;

#if XASH_GAMECUBE
		/* Baked GX CMPR skins (STUDIO_NF_GC_CMPR) carry CMPR blocks, not palette indices plus a palette. */
		if((uint64_t)ptexture[i].index + (uint64_t)Mod_GCStudioTexDataBytes( &ptexture[i] ) > pixel_limit )
			return false;
#else
		if((uint64_t)ptexture[i].index + (uint64_t)ptexture[i].width * ptexture[i].height + 768 > pixel_limit )
			return false;
#endif
	}

	return true;
}

/*
=================
Mod_LoadStudioModel
=================
*/
void Mod_LoadStudioModel( model_t *mod, void *buffer, size_t buffersize, qboolean *loaded )
{
#if XASH_GAMECUBE
	extern int GC_GetVisualQuality( void );
#endif
	char poolname[MAX_VA_STRING];
	qboolean textures_loaded = false;
	qboolean skip_studio_textures = false;
	qboolean gc_real_studio = false;
	qboolean gc_mesh_only = false;

#if XASH_GAMECUBE
	skip_studio_textures = (GC_GetVisualQuality( ) == 0);
	/* Allowlisted MDLs: lean mesh (+ optional *t skins via G376) on the
	 * studio BSS path. Covers -gcmap smoke maps too — without this, c1a1f
	 * tried Mem_AllocPool studio loads under memopt and left null pstudiohdr. */
	if( buffer && buffersize > sizeof( studiohdr_t )
		&& ( Sys_CheckParm( "-gcnewgame" ) || Sys_CheckParm( "-gcmap" )
			|| GC_MapLoadMemoryOpt() || GC_IsNewGameWorldReady()
			|| GC_MenuRunsServer()))
	{
		/* Keep skins when quality > 0; never demote the session just to load.
		 * Pre-entity promote forces mesh-only so G376 uploads do not tip spawn.
		 * Boss / Xen leads keep Flipper skins even at gc_quality=0 — mesh-only
		 * Nihilanth is a fidelity compromise the full-campaign goal rejects. */
		{
			char bare[64];
			qboolean boss_skins = false;

			COM_FileBase( mod->name, bare, sizeof( bare ));
			/* Only the chapter boss during spawn — uploading controller/islave
			 * atlases mid-entity-lump hung c4a3 (probe 20261104-025929). */
			if( !Q_stricmp( bare, "nihilanth" ) || !Q_stricmp( bare, "big_mom" ))
				boss_skins = true;
			/* DoD team bodies are the players: a mesh-only body draws as a
			 * white silhouette (ceres acf6eef), so keep their baked skin
			 * (gc_studio/<team>t.mdl) at any quality. */
			/* Third-person weapons too: a bot's gun is part of the player. */
			if( Q_stristr( mod->name, "models/player/" ) || Q_stristr( mod->name, "models/p_" ))
			{
				char tex[MAX_QPATH];

				Q_snprintf( tex, sizeof( tex ), "gc_studio/%st.mdl", bare );
				if( FS_FileExists( tex, false ))
					boss_skins = true;
			}

#if defined( XASH_MOHAA_GAMECUBE ) && XASH_MOHAA_GAMECUBE
			/* MOHAA runs at gc_quality 0, which strips studio skins; its
			 * mission vehicles and cast (m1l1's trucks, the German private)
			 * drew as untextured grey without them. */
			if( Q_stristr( mod->name, "models/vehicles/" ) || Q_stristr( mod->name, "models/human/" )
				|| Q_stristr( mod->name, "models/statweapons/" )	/* the turrets' MG42 */
				|| Q_stristr( mod->name, "models/miscobj/" ))	/* the searchlights */
				boss_skins = true;
#endif
			skip_studio_textures = Mod_GCStudioPreEntityMeshOnly()
				|| (( GC_GetVisualQuality() == 0 ) && !boss_skins );
			if( boss_skins && Q_stristr( mod->name, "models/player/" ))
				Con_Reportf( "Xash3D GameCube: player body %s skins %s (quality %d, pre-entity %d)\n",
					mod->name, skip_studio_textures ? "skipped" : "kept",
					(int)GC_GetVisualQuality(), Mod_GCStudioPreEntityMeshOnly() ? 1 : 0 );
		}
		gc_real_studio = true;
		gc_mesh_only = true;
	}
#endif

	Q_snprintf( poolname, sizeof( poolname ), "^2%s^7", mod->name );

	if( loaded ) *loaded = false;
#if XASH_GAMECUBE
	if( gc_mesh_only )
		/* Lean New Game studios: keep cache on malloc, not MEM1 pools. */
		mod->mempool = 0;
	else
#endif
		mod->mempool = Mem_AllocPool( poolname );
	mod->type = mod_studio;

#if XASH_GAMECUBE
	if( skip_studio_textures )
	{
		/* Stub loading removed - real studio loading required */
	}
#endif

	studiohdr_t *phdr = R_StudioLoadHeader( mod, buffer, buffersize );
	if( !phdr || phdr->length < (int32_t)sizeof( studiohdr_t ) || (size_t)phdr->length > buffersize ) // garbage value in length
		return;	// bad model

#if !XASH_DEDICATED
	if( !gc_mesh_only && !skip_studio_textures && !Host_IsDedicated( ) && phdr->numtextures == 0 )
	{
		fs_offset_t size2_len;
		size_t size1 = 0, size2 = 0;

		void *buffer2;
#if XASH_GAMECUBE
		buffer2 = Mod_GCLoadStudioTexFile( mod->name, &size2_len );
#else
		buffer2 = FS_LoadFile( Mod_StudioTexName( mod->name ), &size2_len, false );
#endif
		studiohdr_t *thdr = R_StudioLoadHeader( mod, buffer2, size2_len );

		// NOTE: keep phdr->length + size1 + size2 from wrapping
		if( thdr != NULL && Mod_StudioTexSizes( thdr, size2_len, &size1, &size2 ) &&
			Mod_StudioValidTextures( thdr, size2_len ) &&
			size1 + size2 <= SIZE_MAX - (size_t)phdr->length )
		{
			// TODO: Mod_StudioLoadTextures will crash if passed a merged studio model!
			Mod_GCForceVmChromakeyMasks( thdr );
			Mod_GCLoadTextures( mod, thdr );
			textures_loaded = true;

			// give space for textures and skinrefs
			mod->cache.data = Mem_Calloc( mod->mempool, phdr->length + size1 + size2 );
			memcpy( mod->cache.data, buffer, phdr->length ); // copy main mdl buffer
			phdr = (studiohdr_t *)mod->cache.data; // get the new pointer on studiohdr
			phdr->numskinfamilies = thdr->numskinfamilies;
			phdr->numtextures = thdr->numtextures;
			phdr->numskinref = thdr->numskinref;
			phdr->textureindex = phdr->length;
			phdr->skinindex = phdr->textureindex + size1;

			byte *in = (byte *)thdr + thdr->textureindex;
			byte *out = (byte *)phdr + phdr->textureindex;
			memcpy( out, in, size1 + size2 );	// copy textures + skinrefs
			phdr->length += size1 + size2;
		}
		else if( !buffer2 )
			Con_Printf( S_WARN "%s: %s missing textures file\n", __func__, mod->name );
		else Con_Printf( S_ERROR "%s: %s has invalid textures, ignoring it\n", __func__, Mod_StudioTexName( mod->name ));

		if( buffer2 )
#if XASH_GAMECUBE
			Mod_GCReleaseStudioTexBuf( buffer2 ); // release T.mdl / scratch
#else
			Mem_Free( buffer2 ); // release T.mdl
#endif
	}
#endif

	if( !textures_loaded )
	{
#if !XASH_DEDICATED
		if( !Host_IsDedicated( ) && !Mod_StudioValidTextures( phdr, phdr->length ))
		{
			Con_Printf( S_ERROR "%s: %s has invalid textures\n", __func__, mod->name );
			return;
		}
#endif

		size_t cache_length = phdr->length;

		// NOTE: don't modify source buffer because it's used for CRC computing
#if XASH_GAMECUBE
		if( gc_mesh_only )
		{
			/* Upload soft skins from the file buffer first, then malloc only the
			 * mesh+texhdr slice — avoids file+full-cache peak (crowbar ~46KB
			 * failed calloc while the promote buffer was still live).
			 * G376: GoldSrc NPCs keep skins in *t.mdl (numtextures=0 on base).
			 * Merge tex headers + upload Flipper skins like the retail path. */
			size_t mesh = cache_length;
			studiohdr_t *src = (studiohdr_t *)buffer;
			void *tex_buf = NULL;
			fs_offset_t tex_len = 0;
			studiohdr_t *thdr = NULL;

			if( src->length > 0 && (size_t)src->length < mesh )
				mesh = (size_t)src->length;
			if( mesh > buffersize )
				mesh = buffersize;

#if !XASH_DEDICATED
			if( !skip_studio_textures && !Host_IsDedicated( )
				&& src->numtextures > 0 && src->textureindex > 0
				&& src->texturedataindex > (int)sizeof( studiohdr_t )
				&& (size_t)src->texturedataindex <= buffersize )
			{
				Mod_GCForceVmChromakeyMasks( src );
				Mod_GCLoadTextures( mod, src );
				mesh = (size_t)src->texturedataindex;
			}
			else if( !skip_studio_textures && !Host_IsDedicated( )
				&& src->numtextures == 0 && !Mod_GCDeferVmSkins( mod ))
			{
				tex_buf = Mod_GCLoadStudioTexFile( mod->name, &tex_len );
				thdr = R_StudioLoadHeader( mod, tex_buf, tex_len );
				if( thdr && thdr->numtextures > 0 && thdr->textureindex > 0 )
				{
					size_t size1 = thdr->numtextures * sizeof( mstudiotexture_t );
					size_t size2 = thdr->numskinfamilies * thdr->numskinref * sizeof( short );
					size_t merged = mesh + size1 + size2;

					/* Retail order: upload skins from T.mdl (pixel data live),
					 * then keep only mesh+texhdr in resident cache.
					 * G381: tip heap is empty — grow the BSS mesh slice in place
					 * when calloc(merged) fails (was mesh-only white NPC). */
					/* The source mesh is already in the static arena on the
					 * GameCube route.  Extend that slice before considering calloc:
					 * calling the fragmented runtime heap here was the post-present
					 * `_malloc_r` DSI path on scientist/Barney/headcrab promotion.
					 * Grow before uploading skins: on the menu route the skin
					 * pixels are bump-allocated from the same arena. */
					if( Mod_GCIsStudioBssCache( buffer ))
					{
						byte *slot = Mod_GCStudioBssGrowLast( buffer, mesh, merged );

						if( slot )
							mod->cache.data = slot;
					}
					/* Same for a mesh read into the world-array spill (the DoD
					 * team bodies, map props): grow it in place by the few KB
					 * of texture headers, before the skins can take the spill
					 * tip. The calloc below used to run first and put a second
					 * copy of the whole mesh on the heap while the spill copy
					 * stayed pinned: 80 and 88 KB of heap for axis-inf and
					 * brit-inf on dod_caen, with their spill reserve idle. */
					else if( Mod_GCIsWorldArraySpillCache( buffer ) && mesh <= buffersize )
					{
						byte *slot = (byte *)Mod_GCWorldArraySpillTryGrow(
							buffer, buffersize, merged, "mapmodel-tmerge" );

						if( slot )
						{
							Mod_GCWorldArraySpillPinBase( slot, merged );
							mod->cache.data = slot;
						}
					}
					Image_GCPurgeDecodeScratch();
					Mod_GCForceVmChromakeyMasks( thdr );
					Mod_GCLoadTextures( mod, thdr );
					textures_loaded = true;
					if( !mod->cache.data )
					{
						Image_GCPurgeDecodeScratch();
						mod->cache.data = calloc( 1, merged );
						if( !mod->cache.data )
						{
							Image_GCPurgeDecodeScratch();
							mod->cache.data = calloc( 1, merged );
						}
					}
					/* Spill-backed map props: tip calloc is dead — grow the
					 * mesh tip in place for *t headers. A second TryAlloc
					 * left the mesh non-tail so Rewind leaked ~mesh bytes
					 * per prop and starved WorldDL (ava-prop-6). */
					if( !mod->cache.data && Mod_GCIsWorldArraySpillCache( buffer )
						&& mesh <= buffersize )
					{
						byte *merged_slot = (byte *)Mod_GCWorldArraySpillTryGrow(
							buffer, buffersize, merged, "mapmodel-tmerge" );

						if( !merged_slot )
							merged_slot = (byte *)Mod_GCWorldArraySpillTryAlloc(
								merged, "mapmodel-tmerge" );

						if( merged_slot )
						{
							if( merged_slot != buffer )
							{
								memcpy( merged_slot, buffer, mesh );
								Mod_GCWorldArraySpillRewind( buffer, buffersize );
							}
							Mod_GCWorldArraySpillPinBase( merged_slot, merged );
							mod->cache.data = merged_slot;
						}
						else
						{
							mod->cache.data = buffer;
							Con_Reportf( "Xash3D GameCube: G376 spill mesh-only '%s' (%s)\n",
								mod->name, Q_memprint( mesh ));
							Mod_GCReleaseStudioTexBuf( tex_buf );
							tex_buf = NULL;
							thdr = NULL;
							goto gc_mesh_only_done;
						}
					}
					if( mod->cache.data )
					{
						byte *in, *out;
						mstudiotexture_t *dst_tex;
						int ti;

						if( mod->cache.data != buffer )
							memcpy( mod->cache.data, buffer, mesh );
						phdr = (studiohdr_t *)mod->cache.data;
						phdr->length = (int)mesh;
						phdr->numskinfamilies = thdr->numskinfamilies;
						phdr->numtextures = thdr->numtextures;
						phdr->numskinref = thdr->numskinref;
						phdr->textureindex = (int)mesh;
						phdr->skinindex = phdr->textureindex + (int)size1;
						in = (byte *)thdr + thdr->textureindex;
						out = (byte *)phdr + phdr->textureindex;
						/* in may be the staged *T.mdl right above the mesh */
						memmove( out, in, size1 + size2 );
						phdr->length = (int)merged;
						/* -gcmap CapFaces bake skips Mod_StudioLoadTextures —
						 * zero .index so deferred attach does not treat file
						 * offsets as live GX texnums. WorldDL listen already
						 * uploaded above — keep those texnums (ava-prop-4). */
						if( Sys_CheckParm( "-gcmap" ) && !Sys_CheckParm( "-gcnewgame" )
							&& !Sys_CheckParm( "-gcworldrender" ))
						{
							dst_tex = (mstudiotexture_t *)out;
							for( ti = 0; ti < phdr->numtextures; ti++ )
								dst_tex[ti].index = 0;
						}
						Con_Reportf( "Xash3D GameCube: G376 studio T.mdl skins '%s' n=%d kept=%s\n",
							mod->name, phdr->numtextures, Q_memprint( merged ));
						Mod_GCFixStudioUvDomains( phdr );
						Mod_GCForceVmChromakeyMasks( phdr );
						Mod_GCReleaseStudioTexBuf( tex_buf );
						tex_buf = NULL;
						thdr = NULL;
						goto gc_mesh_only_done;
					}
					Con_Reportf( S_WARN "Xash3D GameCube: G376 T.mdl merge malloc failed '%s' (%s)\n",
						mod->name, Q_memprint( merged ));
				}
				if( tex_buf )
				{
					Mod_GCReleaseStudioTexBuf( tex_buf );
					tex_buf = NULL;
				}
				thdr = NULL;
			}
#endif
			{
				/* Mesh-only viewmodels (gc_studio/v_amerk, v_grenade) get
				 * their skin headers merged after the map is up, when the
				 * heap is too full for a fresh copy: keep room for them
				 * after the mesh now (see Mod_GCVMHeapPadFits). */
				const size_t pad = Q_stristr( mod->name, "/v_" ) ? GC_VM_HEAP_SKIN_PAD : 0;
				extern qboolean Mod_GCIsWorldArraySpillCache( const void *ptr );

				/* A map prop read into the world-array spill stays there: the
				 * slice is pinned either way, so a heap copy only cost MEM1
				 * (charlie: the flags copy left too little heap for its skin
				 * merge; caen: the Enfield skins then ran out). Leaving it
				 * resident lets the skin merge grow it in the spill. */
				if(( Q_stristr( mod->name, "mapmodels/" ) || Q_stristr( mod->name, "models/film/" ))
					&& Mod_GCIsWorldArraySpillCache( buffer ) && mesh <= buffersize )
				{
					mod->cache.data = NULL; /* taken below, as spill-resident */
				}
#if XASH_DODGC_NETWORK
				/* A DoD view model read into its studio-region slice stays there. The heap copy below succeeded or
				 * failed with the heap's state at that moment (caen: v_stick's 57 KB copy fit by 1.3 KB, five such
				 * copies took 76 KB before the entities spawned, and the entity gate then skipped all 289 func_walls
				 * at 14 KB free). The slice is pinned either way, so the copy only cost MEM1.
				 * A match started from the menu (Create Game) has no -gclistenserver, and there every weapon the
				 * bots carried took the copy: caen with 12 bots lost 271 KB (v_crowbar, v_mp40, v_enfield) and
				 * ran at 91 KB free. The route does not matter, only where the file was read. */
				else if( Q_stristr( mod->name, "/v_" )
					&& Mod_GCIsStudioBssCache( buffer ) && mesh <= buffersize )
				{
					mod->cache.data = NULL; /* taken below, as BSS-resident (G289) */
				}
#endif
				else
				{
					mod->cache.data = calloc( 1, mesh + pad );
					if( !mod->cache.data && pad )
						mod->cache.data = calloc( 1, mesh );
					Mod_GCVMHeapPadNote( mod, mod->cache.data, mesh,
						mod->cache.data && pad ? mesh + pad : 0 );
				}
			}
			if( !mod->cache.data )
			{
				/* G287/G289: reuse tip-safe BSS bump slice as the resident cache.
				 * Map props also land in world-array spill (ava-prop-3). */
				extern qboolean Mod_GCIsStudioBssCache( const void *ptr );
				extern qboolean Mod_GCIsWorldArraySpillCache( const void *ptr );
				if(( Mod_GCIsStudioBssCache( buffer )
						|| Mod_GCIsWorldArraySpillCache( buffer ))
					&& mesh <= buffersize )
				{
					mod->cache.data = buffer;
					Con_Reportf( "Xash3D GameCube: G289 studio %s-resident '%s' (%s)\n",
						Mod_GCIsStudioBssCache( buffer ) ? "BSS" : "spill",
						mod->name, Q_memprint( mesh ));
				}
				else
				{
					Con_Reportf( S_ERROR "Xash3D GameCube: studio malloc failed '%s' (%s)\n",
						mod->name, Q_memprint( mesh ));
					return;
				}
			}
			else
				memcpy( mod->cache.data, buffer, mesh );
			phdr = (studiohdr_t *)mod->cache.data;
			phdr->length = (int)mesh;
			if( src->numtextures > 0 && !skip_studio_textures && !Host_IsDedicated() )
				Con_Reportf( "Xash3D GameCube: studio skins loaded '%s' n=%d kept=%s\n",
					mod->name, phdr->numtextures, Q_memprint( mesh ));
			else if( src->numtextures > 0 )
			{
				/* Clear file-offset indices so deferred upload does not treat
				 * unloaded embedded skins as already GX-bound. */
				if( phdr->textureindex > 0
					&& (size_t)phdr->textureindex
						+ (size_t)phdr->numtextures * sizeof( mstudiotexture_t )
						<= (size_t)phdr->length )
				{
					mstudiotexture_t *tex = (mstudiotexture_t *)((byte *)phdr
						+ phdr->textureindex );
					int ti;

					for( ti = 0; ti < phdr->numtextures; ti++ )
						tex[ti].index = 0;
				}
				Con_Reportf( "Xash3D GameCube: studio skin upload skipped '%s' n=%d kept=%s\n",
					mod->name, phdr->numtextures, Q_memprint( mesh ));
			}
			else
				Con_Reportf( "Xash3D GameCube: lean studio cache '%s' %s\n",
					mod->name, Q_memprint( mesh ));
gc_mesh_only_done: ;
			/* Release unused BSS tail after mesh truncate (embedded skin upload). */
			/* Not for a view model slot: it is a fixed 128 KiB block, and trimming the bump to its mesh would hand
			 * the rest of the slot (and every allocation after it) to the next model. */
			if( mod->cache.data && Mod_GCIsStudioBssCache( mod->cache.data ) && !Mod_GCVMSlotGrow( mod->cache.data, 0 ))
			{
				studiohdr_t *kept_hdr = (studiohdr_t *)mod->cache.data;
				if( kept_hdr->length > 0 && (size_t)kept_hdr->length < buffersize )
					Mod_GCStudioBssTrimLast( mod->cache.data, (size_t)kept_hdr->length );
				/* Mesh-only / quality-0: reserve header room for post-MAP_READY
				 * T.mdl merge so GrowLast still works after later BSS companions. */
				/* Mesh-only gc_studio viewmodels (v_amerk, v_grenade) need
				 * the same pad: they load with textures already split off,
				 * so skip_studio_textures is false, and without room here
				 * the merge fell back to a ~30 KiB calloc that failed: knife
				 * and grenade drew untextured (ceres au1: 66 merge OOMs). */
				if(( skip_studio_textures || Q_stristr( mod->name, "/v_" ))
					&& kept_hdr->length > 0 && kept_hdr->numtextures == 0 )
				{
					const size_t pad = 4 * 1024;
					const size_t kept = (size_t)kept_hdr->length;
					if( Mod_GCStudioBssGrowLast( mod->cache.data, kept, kept + pad ))
						Con_Reportf( "Xash3D GameCube: studio BSS skin-pad '%s' +%s\n",
							mod->name, Q_memprint( pad ));
				}
			}
		}
		else
#endif
		{
		mod->cache.data = Mem_Calloc( mod->mempool, cache_length );
		memcpy( mod->cache.data, buffer, cache_length );
		phdr = mod->cache.data;
#if XASH_GAMECUBE
		if( skip_studio_textures )
		{
			phdr->numtextures = 0;
			phdr->textureindex = 0;
			phdr->texturedataindex = 0;
		}
#endif
		}

#if !XASH_DEDICATED
		if( !gc_mesh_only && !skip_studio_textures && !Host_IsDedicated( ))
			Mod_GCLoadTextures( mod, phdr );
#endif
	}

	// NOTE: we may not want to keep raw textures in memory. just cutoff model pointer above texture base
	phdr = Mod_MaybeTruncateStudioTextureData( mod );

	// setup bounding box
	if( !VectorCompare( vec3_origin, phdr->bbmin ))
	{
		// clipping bounding box
		VectorCopy( phdr->bbmin, mod->mins );
		VectorCopy( phdr->bbmax, mod->maxs );
	}
	else if( !VectorCompare( vec3_origin, phdr->min ))
	{
		// movement bounding box
		VectorCopy( phdr->min, mod->mins );
		VectorCopy( phdr->max, mod->maxs );
	}
	else
	{
		// well compute bounds from vertices and round to nearest even values
		Mod_StudioComputeBounds( phdr, mod->mins, mod->maxs, true );
		RoundUpHullSize( mod->mins, mod->maxs );
	}

	mod->numframes = Mod_StudioBodyVariations( mod );
	mod->radius = RadiusFromBounds( mod->mins, mod->maxs );
	mod->flags = phdr->flags; // copy header flags
#if XASH_GAMECUBE
	Mod_GCStudioMeshPackPreload( phdr );
#endif

	if( loaded ) *loaded = true;
}

#if XASH_GAMECUBE
extern void Image_GCPurgeDecodeScratch( void );
extern void R_GXStudioInvalidateBindings( void );
qboolean Mod_GCPromoteStudioPath( const char *path );

static qboolean gc_force_studio_skins;

qboolean Mod_GCForceStudioSkinUploadActive( void )
{
	return gc_force_studio_skins;
}

/*
 * Lean *t companions often advertise 64/128 skins while the mesh UV cmds
 * still span the retail texel domain (0..255 / 0..511). Draw uses
 * u = cmd / ptexture.width — a shrunk header doubles UVs and CLAMP turns
 * the Garand into stretched prism skins (ava-play99-79). Grow width/height
 * to cover the mesh UV domain; GL residency stays at the decoded size.
 */
static void Mod_GCFixStudioUvDomains( studiohdr_t *phdr )
{
	mstudiotexture_t *ptexture;
	short *pskinref;
	mstudiobodyparts_t *pbodypart;
	int i, j, k, need_log = 0;

	if( !phdr || phdr->numtextures <= 0 || phdr->textureindex <= 0
		|| phdr->numskinref <= 0 || phdr->skinindex <= 0
		|| phdr->numbodyparts <= 0 || phdr->bodypartindex <= 0 )
		return;

	ptexture = (mstudiotexture_t *)((byte *)phdr + phdr->textureindex );
	pskinref = (short *)((byte *)phdr + phdr->skinindex );
	pbodypart = (mstudiobodyparts_t *)((byte *)phdr + phdr->bodypartindex );

	for( i = 0; i < phdr->numbodyparts; i++ )
	{
		mstudiomodel_t *pmodel = (mstudiomodel_t *)((byte *)phdr + pbodypart[i].modelindex );

		for( j = 0; j < pbodypart[i].nummodels; j++, pmodel++ )
		{
			mstudiomesh_t *pmesh;
			byte *base = (byte *)phdr;

			/* Streamed: done per model on its first fetch at draw time
			 * (Mod_GCStudioMeshUvFix). Fetching here, inside the load, put
			 * the ring next to the staged *T.mdl and the Axis body bound
			 * the wrong texels (ceres PR 108: rainbow skin). */
			if( Mod_GCStudioModelStreamed( pmodel ))
				continue;
			pmesh = (mstudiomesh_t *)( base + pmodel->meshindex );

			for( k = 0; k < pmodel->nummesh; k++, pmesh++ )
			{
				short *cmd = (short *)( base + pmesh->triindex );
				int tex, max_s = 0, max_t = 0;
				int n;

				if( pmesh->skinref < 0 || pmesh->skinref >= phdr->numskinref )
					continue;
				tex = pskinref[pmesh->skinref];
				if( tex < 0 || tex >= phdr->numtextures )
					continue;

				while(( n = *cmd++ ))
				{
					int absn = n < 0 ? -n : n;
					for( ; absn > 0; absn--, cmd += 4 )
					{
						if( cmd[2] > max_s ) max_s = cmd[2];
						if( cmd[3] > max_t ) max_t = cmd[3];
					}
				}

				if( max_s >= ptexture[tex].width )
				{
					need_log = 1;
					ptexture[tex].width = max_s + 1;
				}
				if( max_t >= ptexture[tex].height )
				{
					need_log = 1;
					ptexture[tex].height = max_t + 1;
				}
			}
		}
	}

	if( need_log )
	{
		static int uv_fix_logs;
		if( uv_fix_logs < 8 )
		{
			uv_fix_logs++;
			Con_Reportf( "Xash3D GameCube: G378 studio UV domain fix '%s' ntex=%d\n",
				phdr->name[0] ? phdr->name : "?", phdr->numtextures );
		}
	}
}

/* Lean T.mdl hands.bmp ships flags=0 (ava-play99-93/96) so chromakey stays
 * opaque RGB and ghosts the silhouette. Force MASKED on hand skins. */
static void Mod_GCForceVmChromakeyMasks( studiohdr_t *phdr )
{
	mstudiotexture_t *ptexture;
	int i, n = 0;

	if( !phdr || phdr->numtextures <= 0 || phdr->textureindex <= 0 )
		return;
	if( (size_t)phdr->textureindex
		+ (size_t)phdr->numtextures * sizeof( mstudiotexture_t )
		> (size_t)phdr->length )
		return;

	ptexture = (mstudiotexture_t *)((byte *)phdr + phdr->textureindex );
	for( i = 0; i < phdr->numtextures; i++ )
	{
		if( !Q_stristr( ptexture[i].name, "hands" ))
			continue;
		if( !FBitSet( ptexture[i].flags, STUDIO_NF_MASKED ))
		{
			SetBits( ptexture[i].flags, STUDIO_NF_MASKED );
			n++;
		}
	}
	if( n > 0 )
	{
		static int mask_logs;
		if( mask_logs < 8 )
		{
			mask_logs++;
			Con_Reportf( "Xash3D GameCube: G378 VM hands MASKED '%s' n=%d\n",
				phdr->name[0] ? phdr->name : "?", n );
		}
	}
}

static qboolean Mod_GCStudioSkinsBound( const studiohdr_t *phdr )
{
	const mstudiotexture_t *t;
	int i;

	if( !phdr || phdr->numtextures <= 0 || phdr->textureindex <= 0 )
		return false;
	if( (size_t)phdr->textureindex + sizeof( mstudiotexture_t ) > (size_t)phdr->length )
		return false;
	t = (const mstudiotexture_t *)((const byte *)phdr + phdr->textureindex );
	/* Embedded MDLs store file offsets in index until Mod_StudioLoadTextures
	 * replaces them with GL/GX texnums. Offsets for full DoD VMs are >>4K;
	 * live texnums stay in 1..4095. CapFaces *t companions are ~26 KiB so
	 * raw offsets can also land in 1..4095 — Mod_StudioLoadTextures must
	 * actually run (-gclistenserver) to replace them with real skins. */
	for( i = 0; i < phdr->numtextures; i++ )
	{
		const int idx = t[i].index;

		if( idx <= 0 || idx >= 4096 )
			return false;
	}
	return true;
}

/* Post-MAP_READY: upload skins skipped at gc_quality=0 during spawn. */
qboolean Mod_GCAttachStudioSkins( model_t *mod )
{
	studiohdr_t *phdr;
	void *buf = NULL;
	fs_offset_t buf_len = 0;
	studiohdr_t *src_hdr;
	int i;

	if( !mod || !mod->cache.data || Host_IsDedicated() )
		return false;
	phdr = (studiohdr_t *)mod->cache.data;
	if( Mod_GCStudioSkinsBound( phdr ))
		return true;

	Image_GCPurgeDecodeScratch();
	gc_force_studio_skins = true;

	/* Headers already merged (G376 spill *t) — only need live GX texnums.
	 * Do not require texturedataindex: lean+*t leaves pixels in the companion,
	 * and a stale tdi skipped this path → full remesh OOM (ava-prop-5). */
	if( phdr->numtextures > 0 && phdr->textureindex > 0
		&& (size_t)phdr->textureindex
			+ (size_t)phdr->numtextures * sizeof( mstudiotexture_t )
			<= (size_t)phdr->length )
	{
		mstudiotexture_t *src_tex, *dst_tex;
		qboolean have_pixels = phdr->texturedataindex > (int)sizeof( studiohdr_t )
			&& phdr->texturedataindex < phdr->length;

		/* Quality-0 spawn often keeps the full MDL resident but skips GX upload.
		 * Try in-place first only when pixel blobs still live in cache.
		 * CapFaces lean+*t merge leaves headers with index=0 and no pixels —
		 * in-place upload then samples garbage (ava-vm11 zebra gun). */
		if( have_pixels )
		{
			Image_GCPurgeDecodeScratch();
			Mod_GCForceVmChromakeyMasks( phdr );
			Mod_GCLoadTextures( mod, phdr );
			if( Mod_GCStudioSkinsBound( phdr ))
			{
				gc_force_studio_skins = false;
				Con_Reportf( "Xash3D GameCube: deferred resident skins '%s' n=%d\n",
					mod->name, phdr->numtextures );
				return true;
			}
		}
		/* CapFaces rifles / Avalanche props: headers in cache, pixels in *t. */
		buf = Mod_GCLoadStudioTexFile( mod->name, &buf_len );
		if( !buf )
			buf = Mod_GCLoadFileToStudioTexScratch( mod->name, &buf_len );
		if( !buf )
		{
			gc_force_studio_skins = false;
			Con_Reportf( S_WARN "Xash3D GameCube: deferred embedded skins miss '%s' n=%d len=%d tdi=%d\n",
				mod->name, phdr->numtextures, phdr->length, phdr->texturedataindex );
			return false;
		}
		src_hdr = R_StudioLoadHeader( mod, buf, (size_t)buf_len );
		if( !src_hdr || src_hdr->numtextures <= 0
			|| src_hdr->texturedataindex <= (int)sizeof( studiohdr_t ))
		{
			Mod_GCReleaseStudioTexBuf( buf );
			gc_force_studio_skins = false;
			return false;
		}
		Mod_GCForceVmChromakeyMasks( src_hdr );
		Mod_GCLoadTextures( mod, src_hdr );
		src_tex = (mstudiotexture_t *)((byte *)src_hdr + src_hdr->textureindex );
		dst_tex = (mstudiotexture_t *)((byte *)phdr + phdr->textureindex );
		for( i = 0; i < phdr->numtextures && i < src_hdr->numtextures; i++ )
			dst_tex[i].index = src_tex[i].index;
		Mod_GCReleaseStudioTexBuf( buf );
		gc_force_studio_skins = false;
		Con_Reportf( "Xash3D GameCube: deferred header skins '%s' n=%d\n",
			mod->name, phdr->numtextures );
		return Mod_GCStudioSkinsBound( phdr );
	}

	/* Separate *t.mdl atlas (controller, islave, …). CapFaces viewmodels
	 * often ship mesh-only under gc_studio/ with textures still in the full
	 * models/*.mdl on disc (no *T.mdl companion) — fall back to that. */
	buf = Mod_GCLoadStudioTexFile( mod->name, &buf_len );
	src_hdr = R_StudioLoadHeader( mod, buf, (size_t)buf_len );
	if( !src_hdr || src_hdr->numtextures <= 0 )
	{
		if( buf )
		{
			Mod_GCReleaseStudioTexBuf( buf );
			buf = NULL;
		}
		buf = Mod_GCLoadFileToStudioTexScratch( mod->name, &buf_len );
		src_hdr = R_StudioLoadHeader( mod, buf, (size_t)buf_len );
	}
	if( !src_hdr || src_hdr->numtextures <= 0 )
	{
		if( buf )
			Mod_GCReleaseStudioTexBuf( buf );
		Con_Reportf( S_WARN "Xash3D GameCube: deferred skins miss '%s' (no T.mdl / full MDL tex)\n",
			mod->name );
		return false;
	}
	{
		size_t mesh = phdr->length > 0 ? (size_t)phdr->length : 0;
		size_t size1 = src_hdr->numtextures * sizeof( mstudiotexture_t );
		size_t size2 = src_hdr->numskinfamilies * src_hdr->numskinref * sizeof( short );
		size_t merged = mesh + size1 + size2;
		byte *slot = NULL;
		mstudiotexture_t *src_tex, *dst_tex;

		{
			extern byte *Mod_GCVMSlotGrow( void *buf, size_t new_size );

			slot = Mod_GCVMSlotGrow( mod->cache.data, merged );
		}
		if( !slot && Mod_GCVMHeapPadFits( mod, merged ))
			slot = (byte *)mod->cache.data;
		if( !slot && Mod_GCIsStudioBssCache( mod->cache.data ))
			slot = Mod_GCStudioBssGrowLast( mod->cache.data, mesh, merged );
		Image_GCPurgeDecodeScratch();
		Mod_GCForceVmChromakeyMasks( src_hdr );
		Mod_GCLoadTextures( mod, src_hdr );
		if( !slot && Mod_GCIsWorldArraySpillCache( mod->cache.data ))
		{
			slot = (byte *)Mod_GCWorldArraySpillTryGrow(
				mod->cache.data, mesh, merged, "mapmodel-tmerge" );
			if( !slot )
			{
				slot = (byte *)Mod_GCWorldArraySpillTryAlloc( merged, "mapmodel-tmerge" );
				if( slot )
				{
					memcpy( slot, mod->cache.data, mesh );
					Mod_GCWorldArraySpillRewind( mod->cache.data, mesh );
				}
			}
			if( slot )
				Mod_GCWorldArraySpillPinBase( slot, merged );
		}
		if( !slot )
			slot = (byte *)calloc( 1, merged );
		if( !slot )
			Con_Reportf( S_WARN "Xash3D GameCube: deferred T.mdl merge OOM '%s' need=%s\n",
				mod->name, Q_memprint( merged ));
		if( slot )
		{
			byte *in, *out;

			if( slot != (byte *)mod->cache.data
				&& !Mod_GCIsWorldArraySpillCache( slot ))
				memcpy( slot, mod->cache.data, mesh );
			mod->cache.data = slot;
			phdr = (studiohdr_t *)slot;
			phdr->length = (int)merged;
			phdr->numskinfamilies = src_hdr->numskinfamilies;
			phdr->numtextures = src_hdr->numtextures;
			phdr->numskinref = src_hdr->numskinref;
			phdr->textureindex = (int)mesh;
			phdr->skinindex = phdr->textureindex + (int)size1;
			in = (byte *)src_hdr + src_hdr->textureindex;
			out = (byte *)phdr + phdr->textureindex;
			/* The staged *T.mdl can sit right after a mesh grown in place
			 * (Mod_GCStudioBssGrowLast), so source and destination may
			 * overlap: move, which copies each texture's GL index with it.
			 * Re-reading src_tex[i].index after an overlapping memcpy
			 * picked up other textures' bytes (ceres PR 108: the Axis body
			 * bound wrong textures, rainbow skin). */
			memmove( out, in, size1 + size2 );
			(void)src_tex;
			dst_tex = (mstudiotexture_t *)out;
			Con_Reportf( "Xash3D GameCube: deferred T.mdl skins '%s' n=%d kept=%s\n",
				mod->name, phdr->numtextures, Q_memprint( merged ));
			Mod_GCFixStudioUvDomains( phdr );
			Mod_GCForceVmChromakeyMasks( phdr );
		}
	}
	Mod_GCReleaseStudioTexBuf( buf );
	gc_force_studio_skins = false;
	if( mod->cache.data )
	{
		Mod_GCFixStudioUvDomains( (studiohdr_t *)mod->cache.data );
		Mod_GCForceVmChromakeyMasks( (studiohdr_t *)mod->cache.data );
	}
	return Mod_GCStudioSkinsBound( (studiohdr_t *)mod->cache.data );
}

#if !XASH_DODGC_NETWORK
/* True when the running map precached this model.  Uses the server's
 * precache list: a model skipped at spawn (deferred studio read=0) is still
 * precached and must be promoted here, while models the map never uses
 * must not be loaded at all. */
static qboolean Mod_GCMapPrecachedModel( const char *path )
{
	int i;

	if( !SV_Active( ))
		return true;
	for( i = 1; i < MAX_MODELS; i++ )
	{
		if( sv.model_precache[i][0] && !Q_stricmp( sv.model_precache[i], path ))
			return true;
	}
	return false;
}
#endif

void Mod_GCUploadDeferredStudioSkins( void )
{
#if XASH_DODGC_NETWORK
	/* CapFaces: skin only the landmark team rifle after claim. Early present≈24
	 * deferred used to also hit a precached mp40 and tip-OOM before Allies pick. */
	static const char *paths_storage[2];
	const char **paths;
	const char *landmark = Mod_GCLandmarkViewModelPath();

	if( !landmark || !landmark[0] )
		return;
	paths_storage[0] = landmark;
	paths_storage[1] = NULL;
	paths = paths_storage;
#else
	static const char *paths[] = {
		/* Hallway cast first (G381): scientistT+barneyT soft skins were the
		 * 22/31 defaultTexture case — attach after tip recovers so the 384 KiB
		 * overflow + adaptive 96→64 cap can hold both. Controller/islave next;
		 * viewmodels last (in-place full MDL, tightens MEM1). */
		"models/scientist.mdl",
		"models/barney.mdl",
		"models/controller.mdl",
		"models/islave.mdl",
		/* Lost Coast cast (studio v10 bakes; only where the map precaches). */
		"models/lc/fisherman.mdl",
		"models/lc/combine_soldier.mdl",
		"models/lc/combine_super_soldier.mdl",
		"models/lc/seagull.mdl",
		"models/v_crowbar.mdl",
		"models/v_9mmhandgun.mdl",
		"models/v_colt.mdl",
		"models/v_luger.mdl",
		"models/v_garand.mdl",
		"models/v_mp40.mdl",
		NULL
	};
#endif
	static char last_map[64];
	int i, ready = 0, attempted = 0;

	if( Host_IsDedicated() )
		return;
	/* Direct -gcnewgame and menu playstart both need post-tip soft skins;
	 * WorldReady alone can lag the first presents after changelevel.
	 * CapFaces listen (-gcworldrender+-gcplayerinput) needs the same for
	 * team viewmodels once Flipper is past present≈4. */
	if( !GC_IsNewGameWorldReady() && !Sys_CheckParm( "-gcnewgame" )
		&& !Sys_CheckParm( "-gcmenuplaystart" )
		&& !( Sys_CheckParm( "-gcworldrender" ) && Sys_CheckParm( "-gcplayerinput" )))
		return;
	if( sv.name[0] && Q_stricmp( last_map, sv.name ))
	{
		Q_strncpy( last_map, sv.name, sizeof( last_map ));
	}

	for( i = 0; paths[i]; i++ )
	{
		model_t *mod;
		qboolean ok;

#if !XASH_DODGC_NETWORK
		if( !Mod_GCMapPrecachedModel( paths[i] ))
		{
			Con_Reportf( "Xash3D GameCube: deferred skins skip '%s' (not precached here)\n",
				paths[i] );
			continue;
		}
#endif
		mod = Mod_FindName( paths[i], false );

#if XASH_DODGC_NETWORK
		/* CapFaces: never promote the other team's rifle just to skin it. */
		if( !mod || !mod->cache.data )
		{
			Con_Reportf( S_WARN "Xash3D GameCube: deferred skins skip '%s' (no cache)\n",
				paths[i] );
			continue;
		}
#else
		/* Only models this map registered (precached).  Promoting the whole
		 * list loaded controller/islave and the DoD viewmodels on c0a0 and
		 * spent MEM1 on 33 skins the map never draws (checked above).
		 * Viewmodels are skinned only once resident: world precache lists
		 * every weapon, and a weapon loads when the player holds it. */
		if(( !mod || !mod->cache.data ) && !Q_strnicmp( paths[i], "models/v_", 9 ))
		{
			Con_Reportf( "Xash3D GameCube: deferred skins skip '%s' (viewmodel not held)\n", paths[i] );
			continue;
		}
		if( !mod || !mod->cache.data )
			Mod_GCPromoteStudioPath( paths[i] );
		mod = Mod_FindName( paths[i], false );
		if( !mod || !mod->cache.data )
		{
			Con_Reportf( S_WARN "Xash3D GameCube: deferred skins skip '%s' (no cache)\n",
				paths[i] );
			continue;
		}
#endif
		attempted++;
		ok = Mod_GCAttachStudioSkins( mod );
		Con_Reportf( "Xash3D GameCube: deferred skins try '%s' ok=%d n=%d\n",
			paths[i], ok ? 1 : 0,
			mod->cache.data ? ((studiohdr_t *)mod->cache.data)->numtextures : -1 );
		if( ok )
			ready++;
	}
	Con_Reportf( "Xash3D GameCube: deferred studio skins ready=%d/%d map=%s\n",
		ready, attempted, sv.name[0] ? sv.name : "?" );
	if( ready > 0 )
		R_GXStudioInvalidateBindings();
}
#endif

static sv_blending_interface_t gBlendAPI =
{
	SV_BLENDING_INTERFACE_VERSION,
	SV_StudioSetupBones,
};

static server_studio_api_t gStudioAPI =
{
	Mod_Calloc,
	Mod_CacheCheck,
	Mod_LoadCacheFile,
	Mod_StudioExtradata,
};

/*
===============
Mod_InitStudioAPI

Initialize server studio (blending interface)
===============
*/
void Mod_InitStudioAPI( void )
{
	static STUDIOAPI	pBlendIface;

	pBlendAPI = &gBlendAPI;

	pBlendIface = (STUDIOAPI)COM_GetProcAddress( svgame.hInstance, "Server_GetBlendingInterface" );
	if( pBlendIface && pBlendIface( SV_BLENDING_INTERFACE_VERSION, &pBlendAPI, &gStudioAPI, &studio_transform, &studio_bones ))
	{
		Con_Reportf( "%s: ^2initailized Server Blending interface ^7ver. %i\n", __func__, SV_BLENDING_INTERFACE_VERSION );
		return;
	}

	// just restore pointer to builtin function
	pBlendAPI = &gBlendAPI;
}

/*
===============
Mod_ResetStudioAPI

Returns to default callbacks
===============
*/
void Mod_ResetStudioAPI( void )
{
	pBlendAPI = &gBlendAPI;
}
