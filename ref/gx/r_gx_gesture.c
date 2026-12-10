/*
r_gx_gesture.c - choreography gestures over a studio actor's pose (GCGS)
Copyright (C) 2026 xash3d-gc contributors

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.
*/

/*
A Source gesture is a stack of animation layers. lostcoast-gc
tools/bake_lostcoast_gestures.py runs that stack on the host and keeps, per
bone, the local rotation it adds over the actor's talking pose, at 10 Hz:
scripts/lc/<model>.gst. The file lives in ARAM; only the two frames either
side of each playing gesture are held in MEM1. Copying the whole file on
the first pose held the shoreline on that picture, so it moves 32 KB a
picture and the pose presents between the slices.

  0   "GCGS", u16 version (2), u16 ngest
  8   u16 nbones, u16 0, u32 names_ofs, u32 dir_ofs
  names: nbones x char[32]
  dir:   ngest x 48: char name[28], u16 nframes, u8 nrot, u8 npos,
         f32 seconds, u32 bones_ofs, u32 frames_ofs, u32 0
  bones: nrot x u8, then npos x u8 (indices into names)
  frames: nframes x ( nrot x 3 x s16 (quat x, y, z * 32767, w >= 0),
          npos x 3 x s16 (translation * 256, in the parent's space) )
*/

#include "r_local.h"

#if XASH_GAMECUBE
#include <gccore.h>
#include <ogc/lwp_watchdog.h>
#include <string.h>
#include "../../engine/platform/gamecube/mem_gamecube.h"

extern int GC_ActorGesturesAt( int ent, float time, const char **names, float *cycles, float *weights, int max );

#define GST_MAX		32	/* gestures, look poses and whole-body sequences in a file */
#define GST_BONES	96	/* bones named by a file */
#define GST_ROT		48	/* bones one gesture turns */
#define GST_POS		8	/* bones one gesture also moves */
#define GST_SLOTS	10	/* gestures and look poses playing at once */

typedef struct
{
	char	name[28];
	u16	nframes;
	u8	nrot, npos;
	u32	frames_ofs;
	u8	bone[GST_ROT + GST_POS];	/* studio bone, 0xff = not in this model; turned, then moved */
} gst_gesture_t;

/* MEM1 is down to a few KB of heap on Lost Coast, so nothing here is static
 * data: the directory sits in what the map-load arena has left over, and
 * the two frames a playing gesture needs are read from ARAM onto the stack
 * each time (a few hundred bytes a gesture). */
static struct
{
	int		state;	/* 0 untried, 1 ready, 2 streaming, -1 failed */
	const model_t	*model;
	int		asset;
	int		ngest;
	gst_gesture_t	*gest;	/* GST_MAX, map-load arena tail */
} gst;

/* One disc slice per picture, shared with the face file. */
#define GST_SLICE		(32u * 1024u)
static file_t		*gst_file;
static char		gst_path[64];
static u32		gst_size, gst_copied, gst_names_ofs, gst_dir_ofs;
static u32		gst_bones_ofs[GST_MAX];
static int		gst_own, gst_from_aram, gst_slices, gst_phase;
static int		gst_name_i, gst_dir_i, gst_carry_n, gst_nbones;
static int		gst_slice_frame = -1;
static u64		gst_t0;
static u8		gst_bonemap[GST_BONES];
static u8		gst_bone_raw[GST_MAX][GST_ROT + GST_POS];
static u8		gst_bone_fill[GST_MAX];
static u8		gst_bone_got[GST_MAX];
static byte		gst_carry[48];

static u32 GstU32( const byte *p ) { return ((u32)p[0] << 24 ) | ((u32)p[1] << 16 ) | ((u32)p[2] << 8 ) | p[3]; }
static u16 GstU16( const byte *p ) { return (u16)(( p[0] << 8 ) | p[1] ); }

/* True once this picture has already moved a studio-file slice. */
qboolean R_GXStudioSliceClaim( void )
{
	if( gst_slice_frame == tr.realframecount )
		return false;
	gst_slice_frame = tr.realframecount;
	return true;
}

/* True while this model's gesture file is still coming off the disc. */
qboolean R_GXGestureBusy( const model_t *mod )
{
	return gst.state == 2 && gst.model == mod;
}

static void GstFail( void )
{
	gc_aram_cache_t *cache = GC_AramAssetCacheGet();

	if( gst_file )
	{
		gEngfuncs.fsapi->Close( gst_file );
		gst_file = NULL;
	}
	if( gst_own && gst.asset >= 0 && cache )
		GC_AramCacheAbort( cache, gst.asset );
	gst_own = 0;
	gst.asset = -1;
	gst.state = -1;
	gEngfuncs.Con_Reportf( "Xash3D GameCube: gestures %s: load failed\n", gst_path[0] ? gst_path : "?" );
}

static void GstCatchBones( u32 at, const byte *p, u32 n )
{
	int i;

	for( i = 0; i < gst_dir_i; i++ )
	{
		const u32 ofs = gst_bones_ofs[i];
		const u32 len = (u32)gst.gest[i].nrot + gst.gest[i].npos;
		u32 lo, hi, k;

		if( !len || gst_bone_got[i] )
			continue;
		if( at + n <= ofs || at >= ofs + len )
			continue;
		lo = ofs > at ? ofs : at;
		hi = ( ofs + len ) < ( at + n ) ? ( ofs + len ) : ( at + n );
		for( k = lo; k < hi; k++ )
			gst_bone_raw[i][k - ofs] = p[k - at];
		gst_bone_fill[i] += (u8)( hi - lo );
		if( gst_bone_fill[i] >= len )
		{
			for( k = 0; k < len; k++ )
				gst.gest[i].bone[k] = gst_bone_raw[i][k] < gst_nbones ? gst_bonemap[gst_bone_raw[i][k]] : 0xff;
			gst_bone_got[i] = 1;
		}
	}
}

/* Header, bone names and the directory, as the bytes stream past. */
static void GstAccept( u32 at, const byte *p, u32 n, const studiohdr_t *hdr )
{
	const mstudiobone_t *bones = (const mstudiobone_t *)((const byte *)hdr + hdr->boneindex );
	u32 off = 0;

	while( off < n && gst_phase >= 0 )
	{
		if( gst_phase == 0 )
		{
			const u32 take = Q_min( 32u - (u32)gst_carry_n, n - off );

			memcpy( gst_carry + gst_carry_n, p + off, take );
			gst_carry_n += (int)take;
			off += take;
			if( gst_carry_n < 32 )
				return;
			if( memcmp( gst_carry, "GCGS", 4 ) || GstU16( gst_carry + 4 ) != 2 )
			{
				gst_phase = -1;
				return;
			}
			gst.ngest = GstU16( gst_carry + 6 );
			gst_nbones = GstU16( gst_carry + 8 );
			gst_names_ofs = GstU32( gst_carry + 12 );
			gst_dir_ofs = GstU32( gst_carry + 16 );
			gst_carry_n = 0;
			if( gst.ngest < 1 || gst.ngest > GST_MAX || gst_nbones < 1 || gst_nbones > GST_BONES )
			{
				gst_phase = -1;
				return;
			}
			gst_phase = 1;
		}
		else if( gst_phase == 1 )
		{
			if( at + off < gst_names_ofs )
			{
				off += Q_min( gst_names_ofs - ( at + off ), n - off );
				continue;
			}
			gst_phase = 2;
		}
		else if( gst_phase == 2 )
		{
			const u32 take = Q_min( 32u - (u32)gst_carry_n, n - off );
			int j;

			memcpy( gst_carry + gst_carry_n, p + off, take );
			gst_carry_n += (int)take;
			off += take;
			if( gst_carry_n < 32 )
				return;
			gst_carry[31] = 0;
			gst_bonemap[gst_name_i] = 0xff;
			for( j = 0; j < hdr->numbones; j++ )
			{
				if( !Q_stricmp( bones[j].name, (const char *)gst_carry ))
				{
					gst_bonemap[gst_name_i] = (u8)j;
					break;
				}
			}
			gst_name_i++;
			gst_carry_n = 0;
			if( gst_name_i >= gst_nbones )
				gst_phase = 3;
		}
		else if( gst_phase == 3 )
		{
			if( at + off < gst_dir_ofs )
			{
				off += Q_min( gst_dir_ofs - ( at + off ), n - off );
				continue;
			}
			gst_phase = 4;
		}
		else if( gst_phase == 4 )
		{
			const u32 take = Q_min( 48u - (u32)gst_carry_n, n - off );
			gst_gesture_t *g;

			memcpy( gst_carry + gst_carry_n, p + off, take );
			gst_carry_n += (int)take;
			off += take;
			if( gst_carry_n < 48 )
				return;
			g = &gst.gest[gst_dir_i];
			memcpy( g->name, gst_carry, sizeof( g->name ));
			g->name[sizeof( g->name ) - 1] = 0;
			g->nframes = GstU16( gst_carry + 28 );
			g->nrot = gst_carry[30];
			g->npos = gst_carry[31];
			gst_bones_ofs[gst_dir_i] = GstU32( gst_carry + 36 );
			g->frames_ofs = GstU32( gst_carry + 40 );
			memset( g->bone, 0xff, sizeof( g->bone ));
			if( g->nrot > GST_ROT || g->npos > GST_POS || g->nframes < 1 )
			{
				gst_phase = -1;
				return;
			}
			if( g->nrot + g->npos == 0 )
				gst_bone_got[gst_dir_i] = 1;
			gst_dir_i++;
			gst_carry_n = 0;
			if( gst_dir_i >= gst.ngest )
				gst_phase = 5;
		}
		else
			return;
	}
}

static qboolean GstBonesReady( void )
{
	int i;

	if( gst_phase != 5 )
		return false;
	for( i = 0; i < gst.ngest; i++ )
	{
		if( !gst_bone_got[i] )
			return false;
	}
	return true;
}

static void GstCommit( void )
{
	gc_aram_cache_t *cache = GC_AramAssetCacheGet();

	if( gst_own )
	{
		if( !cache || !GC_AramCacheCommit( cache, gst.asset ))
		{
			GstFail();
			return;
		}
		gst_own = 0;
	}
	if( cache )
		GC_AramCachePin( cache, gst.asset );
	if( gst_file )
	{
		gEngfuncs.fsapi->Close( gst_file );
		gst_file = NULL;
	}
	gst.state = 1;
	gEngfuncs.Con_Reportf( "Xash3D GameCube: gestures %s: %d gestures, %u bytes in ARAM over %d slices in %u ms\n",
		gst_path, gst.ngest, (unsigned)gst_size, gst_slices,
		(unsigned)ticks_to_millisecs( diff_ticks( gst_t0, gettime() )));
}

static qboolean GstFeed( const byte *buf, u32 n, const studiohdr_t *hdr, int from_aram )
{
	gc_aram_cache_t *cache = GC_AramAssetCacheGet();

	if( !from_aram && ( !cache || !GC_AramCacheWrite( cache, gst.asset, gst_copied, buf, n )))
		return false;
	GstAccept( gst_copied, buf, n, hdr );
	if( gst_phase < 0 )
		return false;
	GstCatchBones( gst_copied, buf, n );
	gst_copied += n;
	return true;
}

/* Open the file and reserve ARAM. The bytes move in GstPump. */
static qboolean GstOpen( const model_t *mod )
{
	gc_aram_cache_t *cache = GC_AramAssetCacheGet();
	char base[32];
	fs_offset_t sz;
	int index;

	gst.state = -1;
	gst.model = mod;
	gst.asset = -1;
	gst_own = 0;
	gst_from_aram = 0;
	gst_copied = 0;
	gst_phase = 0;
	gst_name_i = gst_dir_i = gst_carry_n = gst_nbones = 0;
	gst_slices = 0;
	gst.ngest = 0;
	memset( gst_bone_got, 0, sizeof( gst_bone_got ));
	memset( gst_bone_fill, 0, sizeof( gst_bone_fill ));
	memset( gst_bonemap, 0xff, sizeof( gst_bonemap ));
	if( !cache )
		return false;
	if( !gst.gest && GC_MapLoadBufferTailPeak() != 0 )
		gst.gest = (gst_gesture_t *)GC_MapLoadBufferTailAlloc(
			Q_max( GC_MapLoadBufferTailHighwater(), GC_MapLoadBufferTailPeak()), sizeof( gst_gesture_t ) * GST_MAX );
	if( !gst.gest )
		return false;
	memset( gst.gest, 0, sizeof( gst_gesture_t ) * GST_MAX );
	COM_FileBase( mod->name, base, sizeof( base ));
	Q_snprintf( gst_path, sizeof( gst_path ), "scripts/lc/%s.gst", base );
	index = GC_AramCacheFind( cache, gst_path );
	if( index >= 0 )
	{
		gst.asset = index;
		gst_size = GC_AramCacheSize( cache, index );
		gst_from_aram = 1;
		gst_t0 = gettime();
		gst.state = 2;
		return gst_size >= 32;
	}
	gst_file = gEngfuncs.fsapi->Open( gst_path, "rb", false );
	if( !gst_file )
		return false;
	sz = gEngfuncs.fsapi->FileLength( gst_file );
	if( sz < 32 || sz > (fs_offset_t)( 1024 * 1024 ))
		return false;
	gst_size = (u32)sz;
	index = GC_AramCacheBegin( cache, gst_path, gst_size );
	if( index < 0 )
		return false;
	gst.asset = index;
	gst_own = 1;
	gst_t0 = gettime();
	gst.state = 2;
	return true;
}

static void R_GXGesturePump( const model_t *mod, const studiohdr_t *hdr )
{
	gc_aram_cache_t *cache = GC_AramAssetCacheGet();
	byte buf[1024];
	u32 budget;

	extern int R_GXOpeningPictures( void );

	if( !mod || !hdr )
		return;
	/* Still drawing the first two pictures. The file starts on the next one. */
	if( gst.state != 2 && R_GXOpeningPictures() )
	{
		static qboolean waited;

		if( !waited )
		{
			waited = true;
			gEngfuncs.Con_Reportf( "Xash3D GameCube: gestures wait for the second picture\n" );
		}
		return;
	}
	if(( gst.state == 1 || gst.state == -1 ) && gst.model == mod )
		return;
	if( gst.state == 2 && gst.model != mod )
		return;
	if( gst.state != 2 )
	{
		if( !R_GXStudioSliceClaim() )
			return;
		if( !GstOpen( mod ))
		{
			GstFail();
			return;
		}
	}
	else if( !R_GXStudioSliceClaim() )
		return;

	budget = gst_from_aram ? gst_size : GST_SLICE;
	if( !gst_from_aram )
		gst_slices++;
	while( gst_copied < gst_size && budget )
	{
		const u32 n = Q_min( gst_size - gst_copied, Q_min( budget, (u32)sizeof( buf )));

		if( gst_from_aram )
		{
			if( !cache || !GC_AramCacheRead( cache, gst.asset, gst_copied, buf, n ))
			{
				GstFail();
				return;
			}
		}
		else if( gEngfuncs.fsapi->Read( gst_file, buf, n ) != (fs_offset_t)n )
		{
			GstFail();
			return;
		}
		if( !GstFeed( buf, n, hdr, gst_from_aram ))
		{
			GstFail();
			return;
		}
		budget -= n;
	}
	if( gst_copied >= gst_size && GstBonesReady() )
		GstCommit();
	else if( gst_copied >= gst_size )
		GstFail();
}

/* The two frames either side of a gesture's cycle, into q. */
static qboolean R_GXGestureFrames( int gi, int frame, s16 q[2][GST_ROT + GST_POS][3] )
{
	const gst_gesture_t *g = &gst.gest[gi];
	const u32 stride = (u32)( g->nrot + g->npos ) * 6;
	const int nread = frame + 1 < g->nframes ? 2 : 1;

	if( !GC_AramCacheRead( GC_AramAssetCacheGet(), gst.asset, g->frames_ofs + (u32)frame * stride, q[0], stride * nread ))
		return false;
	if( nread == 1 )
		memcpy( q[1], q[0], stride );
	else if( g->nrot + g->npos < GST_ROT + GST_POS )
		memmove( q[1], (byte *)q[0] + stride, stride );
	return true;
}

/* q = q * d, both (x, y, z, w) */
static void GstQuatMul( float *q, const float *d )
{
	const float ax = q[0], ay = q[1], az = q[2], aw = q[3];

	q[0] = aw * d[0] + ax * d[3] + ay * d[2] - az * d[1];
	q[1] = aw * d[1] - ax * d[2] + ay * d[3] + az * d[0];
	q[2] = aw * d[2] + ax * d[1] - ay * d[0] + az * d[3];
	q[3] = aw * d[3] - ax * d[0] - ay * d[1] - az * d[2];
}

/* Turn the bones of e by every gesture playing on it. q is the studio pose
 * (local rotations) before the bone matrices are built. */
void R_GXGestureApply( const cl_entity_t *e, const studiohdr_t *hdr, vec4_t *q, vec3_t *pos, float time )
{
	const char *names[GST_SLOTS];
	float cycles[GST_SLOTS], weights[GST_SLOTS];
	int i, j, n;

	if( !e || e->index <= 0 || !e->model )
		return;
	n = GC_ActorGesturesAt( e->index, time, names, cycles, weights, GST_SLOTS );
	/* Keep a copy that has already started moving, even between gestures. */
	if( gst.state == 2 && gst.model == e->model )
		R_GXGesturePump( e->model, hdr );
	else if( n > 0 && ( gst.state == 0 || ( gst.state == -1 && gst.model != e->model )))
		R_GXGesturePump( e->model, hdr );
	if( n <= 0 || gst.state != 1 || gst.model != e->model )
		return;
	for( i = 0; i < n; i++ )
	{
		const gst_gesture_t *g = NULL;
		s16 fq[2][GST_ROT + GST_POS][3];
		float f, t, w = weights[i];
		int gi, frame;

		for( gi = 0; gi < gst.ngest; gi++ )
		{
			if( !Q_stricmp( gst.gest[gi].name, names[i] ))
			{
				g = &gst.gest[gi];
				break;
			}
		}
		if( !g || w <= 0.0f )
			continue;
		f = bound( 0.0f, cycles[i], 1.0f ) * ( g->nframes - 1 );
		frame = Q_min( (int)f, g->nframes - 1 );
		t = f - frame;
		if( !R_GXGestureFrames( gi, frame, fq ))
			continue;
		for( j = 0; j < g->nrot; j++ )
		{
			const int b = g->bone[j];
			float d[4], ww, len;

			if( b == 0xff || b >= hdr->numbones )
				continue;
			d[0] = ( fq[0][j][0] + ( fq[1][j][0] - fq[0][j][0] ) * t ) * ( w / 32767.0f );
			d[1] = ( fq[0][j][1] + ( fq[1][j][1] - fq[0][j][1] ) * t ) * ( w / 32767.0f );
			d[2] = ( fq[0][j][2] + ( fq[1][j][2] - fq[0][j][2] ) * t ) * ( w / 32767.0f );
			/* w of the unit delta, then eased toward identity by the weight */
			ww = 1.0f - ( d[0] * d[0] + d[1] * d[1] + d[2] * d[2] ) / ( w * w );
			ww = ww > 0.0f ? sqrtf( ww ) : 0.0f;
			d[3] = 1.0f + ( ww - 1.0f ) * w;
			len = sqrtf( d[0] * d[0] + d[1] * d[1] + d[2] * d[2] + d[3] * d[3] );
			if( len < 0.0001f )
				continue;
			d[0] /= len; d[1] /= len; d[2] /= len; d[3] /= len;
			GstQuatMul( q[b], d );
		}
		/* and the bones it moves: the hat off the head, the hips in a shift */
		for( j = g->nrot; j < g->nrot + g->npos; j++ )
		{
			const int b = g->bone[j];
			int k;

			if( b == 0xff || b >= hdr->numbones )
				continue;
			for( k = 0; k < 3; k++ )
				pos[b][k] += ( fq[0][j][k] + ( fq[1][j][k] - fq[0][j][k] ) * t ) * ( w / 256.0f );
		}
	}
}

/* Start (or keep) streaming the model's gestures. One slice per picture. */
void R_GXGestureWarm( const model_t *mod, const studiohdr_t *hdr )
{
	if( !mod || !hdr )
		return;
	if( gst.state == 0 || ( gst.state == 2 && gst.model == mod ))
		R_GXGesturePump( mod, hdr );
}

void R_GXGestureReset( void )
{
	if( gst_file )
	{
		gEngfuncs.fsapi->Close( gst_file );
		gst_file = NULL;
	}
	if( gst_own && gst.asset >= 0 )
	{
		gc_aram_cache_t *cache = GC_AramAssetCacheGet();

		if( cache )
			GC_AramCacheAbort( cache, gst.asset );
	}
	gst_own = 0;
	memset( &gst, 0, sizeof( gst ));	/* the arena block goes with the map */
	gst.asset = -1;
}

#endif // XASH_GAMECUBE
